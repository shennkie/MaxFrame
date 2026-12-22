#include "core/capture_dda.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <chrono>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

constexpr char kCursorHlsl[] = R"HLSL(
Texture2D<float4> gCursor : register(t0);
SamplerState gSamp : register(s0);
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VS_Cursor(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
float4 PS_Cursor(VSOut i) : SV_Target {
    return gCursor.Sample(gSamp, i.uv);
}
)HLSL";

} // namespace

CaptureDda::~CaptureDda() {
    Stop();
}

void CaptureDda::SetTargetFps(uint32_t fpsNum, uint32_t fpsDen) {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    m_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    if (fpsNum == 0 || fpsDen == 0) {
        m_minCopyIntervalQpc.store(0, std::memory_order_release);
        return;
    }
    // Throttle at 0.45x target frame period (2.22x recording FPS) to coalesce 240-360Hz
    // presents WITHOUT causing vsync aliasing drops on 144Hz/165Hz monitors (0.85x aliased 144Hz->48/72 FPS!).
    const int64_t minTicks = static_cast<int64_t>((0.45L * static_cast<long double>(m_qpcFreq) * fpsDen) / fpsNum);
    m_minCopyIntervalQpc.store(std::max<int64_t>(0, minTicks), std::memory_order_release);
}

HRESULT CaptureDda::InitCursorPipeline() {
    if (m_cursorReady) return S_OK;
    if (!m_device) return E_FAIL;

    ComPtr<ID3DBlob> vsBlob, psBlob, err;
    HRESULT hr = D3DCompile(kCursorHlsl, sizeof(kCursorHlsl) - 1, "cursor.hlsl", nullptr, nullptr,
                            "VS_Cursor", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &err);
    if (FAILED(hr)) return hr;
    hr = D3DCompile(kCursorHlsl, sizeof(kCursorHlsl) - 1, "cursor.hlsl", nullptr, nullptr,
                    "PS_Cursor", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &err);
    if (FAILED(hr)) return hr;
    hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_cursorVs);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_cursorPs);
    if (FAILED(hr)) return hr;

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = m_device->CreateBlendState(&bd, &m_cursorBlend);
    if (FAILED(hr)) return hr;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = m_device->CreateSamplerState(&sd, &m_cursorSampler);
    if (FAILED(hr)) return hr;

    m_cursorReady = true;
    return S_OK;
}

HRESULT CaptureDda::StartForMonitor(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    HMONITOR monitor,
    bool hdrCapture,
    bool captureCursor) {
    Stop();
    if (!device || !context || !monitor) return E_INVALIDARG;

    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIOutput1> targetOutput1;
    uint32_t outW = 0, outH = 0;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIOutput> output;
        hr = adapter->EnumOutputs(i, &output);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr) || !output) continue;

        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
            outW = static_cast<uint32_t>(std::max<LONG>(0, desc.DesktopCoordinates.right - desc.DesktopCoordinates.left));
            outH = static_cast<uint32_t>(std::max<LONG>(0, desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top));
            output.As(&targetOutput1);
            break;
        }
    }

    if (!targetOutput1) return DXGI_ERROR_NOT_FOUND;

    ComPtr<IDXGIOutputDuplication> dup;
    if (hdrCapture) {
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(targetOutput1.As(&output5)) && output5) {
            const DXGI_FORMAT hdrFormats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
            hr = output5->DuplicateOutput1(device, 0, 2, hdrFormats, &dup);
        }
        if (!dup) {
            hr = targetOutput1->DuplicateOutput(device, &dup);
        }
    } else {
        // Prefer standard DuplicateOutput for SDR displays (avoids extra format-negotiation/VRR
        // handshakes on RTX 50-series 240Hz OLEDs under Win11 24H2), falling back to DuplicateOutput1.
        hr = targetOutput1->DuplicateOutput(device, &dup);
        if (!dup) {
            ComPtr<IDXGIOutput5> output5;
            if (SUCCEEDED(targetOutput1.As(&output5)) && output5) {
                const DXGI_FORMAT sdrFormats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
                hr = output5->DuplicateOutput1(device, 0, 1, sdrFormats, &dup);
            }
        }
    }
    if (FAILED(hr) || !dup) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    DXGI_OUTDUPL_DESC dupDesc{};
    dup->GetDesc(&dupDesc);
    // Rotated portrait monitors are auto-rotated cleanly by WGC; fall back rather than recording sideways!
    if (dupDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY && dupDesc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (dupDesc.ModeDesc.Width > 0 && dupDesc.ModeDesc.Height > 0) {
        outW = dupDesc.ModeDesc.Width;
        outH = dupDesc.ModeDesc.Height;
    }

    m_device = device;
    m_context = context;
    m_duplication = dup;
    m_monitor = monitor;
    m_wantHdrCapture = hdrCapture;
    m_captureFormat.store(DXGI_FORMAT_B8G8R8A8_UNORM, std::memory_order_release);
    m_hdrCapture.store(hdrCapture, std::memory_order_release);
    m_captureCursor.store(captureCursor, std::memory_order_release);
    m_cursorVisible = false;
    m_cursorShapeBuf.clear();
    m_cursorTex.Reset();
    m_cursorSrv.Reset();
    m_lastDesktopTex.Reset();
    m_width.store(outW, std::memory_order_release);
    m_height.store(outH, std::memory_order_release);
    m_framesCaptured.store(0, std::memory_order_release);
    m_directConvertedCount.store(0, std::memory_order_release);
    m_hasFrame.store(false, std::memory_order_release);
    m_closed.store(false, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);

    if (captureCursor) {
        InitCursorPipeline();
    }

    m_thread = std::thread(&CaptureDda::CaptureLoop, this);
    return S_OK;
}

void CaptureDda::Stop() {
    m_stopRequested.store(true, std::memory_order_release);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_running.store(false, std::memory_order_release);
    m_duplication.Reset();

    DirectConvertedFrame leftover{};
    DirectReleaseCallback relCb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_directReady.valid) {
            leftover = std::move(m_directReady);
            m_directReady = {};
        }
        relCb = m_directReleaseCb;
        for (auto& slot : m_ring) slot = FrameSlot{};
        m_writeIndex = 0;
        m_lastDesktopTex.Reset();
        m_cursorSrv.Reset();
        m_cursorTex.Reset();
        m_cursorSampler.Reset();
        m_cursorBlend.Reset();
        m_cursorPs.Reset();
        m_cursorVs.Reset();
        m_cursorReady = false;
        m_hasFrame.store(false, std::memory_order_release);
        m_device.Reset();
        m_context.Reset();
    }
    if (leftover.valid && relCb) {
        relCb(leftover.poolIndex);
    }
}

void CaptureDda::EnsureSlotTextureLocked(FrameSlot& slot, uint32_t width, uint32_t height, DXGI_FORMAT fmt) {
    if (slot.texture && slot.width == width && slot.height == height && slot.format == fmt) return;
    if (!m_device) return;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> tex;
    if (SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, &tex))) {
        slot.texture = tex;
        slot.rtv.Reset();
        m_device->CreateRenderTargetView(tex.Get(), nullptr, &slot.rtv);
        slot.width = width;
        slot.height = height;
        slot.format = fmt;
    }
}

void CaptureDda::UpdateCursorShape(const DXGI_OUTDUPL_FRAME_INFO& frameInfo) {
    if (frameInfo.PointerShapeBufferSize == 0 || !m_duplication || !m_device) return;

    m_cursorShapeBuf.resize(frameInfo.PointerShapeBufferSize);
    UINT reqSize = 0;
    HRESULT hr = m_duplication->GetFramePointerShape(
        frameInfo.PointerShapeBufferSize, m_cursorShapeBuf.data(), &reqSize, &m_cursorShapeInfo);
    if (FAILED(hr) || m_cursorShapeInfo.Width == 0 || m_cursorShapeInfo.Height == 0) return;

    const UINT w = m_cursorShapeInfo.Width;
    const UINT h = (m_cursorShapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
        ? (m_cursorShapeInfo.Height / 2)
        : m_cursorShapeInfo.Height;
    if (h == 0 || reqSize == 0 || m_cursorShapeInfo.Pitch == 0) return;

    std::vector<uint32_t> rgba(static_cast<size_t>(w) * h, 0);
    if (m_cursorShapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        if (m_cursorShapeInfo.Pitch < w * 4 || static_cast<size_t>(m_cursorShapeInfo.Pitch) * h > reqSize) return;
        const uint8_t* src = m_cursorShapeBuf.data();
        for (UINT y = 0; y < h; ++y) {
            std::memcpy(&rgba[static_cast<size_t>(y) * w], src + static_cast<size_t>(y) * m_cursorShapeInfo.Pitch, w * 4);
        }
    } else if (m_cursorShapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const size_t minRow = (static_cast<size_t>(w) + 7) / 8;
        if (m_cursorShapeInfo.Pitch < minRow || static_cast<size_t>(m_cursorShapeInfo.Pitch) * h * 2 > reqSize) return;
        const uint8_t* andMask = m_cursorShapeBuf.data();
        const uint8_t* xorMask = andMask + static_cast<size_t>(m_cursorShapeInfo.Pitch) * h;
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                const uint8_t bit = 0x80u >> (x & 7);
                const uint8_t aBit = (andMask[y * m_cursorShapeInfo.Pitch + (x >> 3)] & bit) ? 1 : 0;
                const uint8_t xBit = (xorMask[y * m_cursorShapeInfo.Pitch + (x >> 3)] & bit) ? 1 : 0;
                if (aBit == 0 && xBit == 0) rgba[y * w + x] = 0xFF000000u;      // solid black
                else if (aBit == 0 && xBit == 1) rgba[y * w + x] = 0xFFFFFFFFu; // solid white
                else if (aBit == 1 && xBit == 1) rgba[y * w + x] = 0x99FFFFFFu; // inverted fallback
                else rgba[y * w + x] = 0x00000000u;                             // transparent
            }
        }
    } else if (m_cursorShapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        if (m_cursorShapeInfo.Pitch < w * 4 || static_cast<size_t>(m_cursorShapeInfo.Pitch) * h > reqSize) return;
        const uint8_t* src = m_cursorShapeBuf.data();
        for (UINT y = 0; y < h; ++y) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * m_cursorShapeInfo.Pitch);
            for (UINT x = 0; x < w; ++x) {
                const uint32_t px = row[x];
                const uint32_t mask = (px >> 24) & 0xFFu;
                const uint32_t rgb = px & 0x00FFFFFFu;
                // Per DXGI docs: mask != 0 with RGB == 0 means XOR 0 = fully transparent (NOT an opaque black box!).
                if (mask == 0) rgba[y * w + x] = rgb | 0xFF000000u;
                else if (rgb == 0) rgba[y * w + x] = 0x00000000u;
                else rgba[y * w + x] = rgb | 0xCC000000u;
            }
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{rgba.data(), w * 4, 0};

    ComPtr<ID3D11Texture2D> newTex;
    if (SUCCEEDED(m_device->CreateTexture2D(&td, &init, &newTex))) {
        ComPtr<ID3D11ShaderResourceView> newSrv;
        if (SUCCEEDED(m_device->CreateShaderResourceView(newTex.Get(), nullptr, &newSrv))) {
            m_cursorTex = newTex;
            m_cursorSrv = newSrv;
        }
    }
}

void CaptureDda::CompositeCursorOntoSlot(FrameSlot& slot, uint32_t texW, uint32_t texH) {
    if (!m_captureCursor.load(std::memory_order_acquire) || !m_cursorVisible || !m_cursorSrv || !slot.texture) {
        return;
    }
    if (!m_cursorReady) {
        if (FAILED(InitCursorPipeline()) || !m_cursorReady) return;
    }
    D3D11_TEXTURE2D_DESC cd{};
    m_cursorTex->GetDesc(&cd);
    if (cd.Width == 0 || cd.Height == 0) return;

    if (!slot.rtv) {
        if (FAILED(m_device->CreateRenderTargetView(slot.texture.Get(), nullptr, &slot.rtv)) || !slot.rtv) return;
    }
    ID3D11RenderTargetView* rtv = slot.rtv.Get();

    // Per DXGI docs, DXGI_OUTDUPL_POINTER_POSITION::Position is ALREADY the top-left corner (do NOT subtract HotSpot!).
    const float x = static_cast<float>(m_cursorPos.x);
    const float y = static_cast<float>(m_cursorPos.y);
    D3D11_VIEWPORT vp{x, y, static_cast<float>(cd.Width), static_cast<float>(cd.Height), 0.0f, 1.0f};
    if (vp.TopLeftX + vp.Width <= 0 || vp.TopLeftY + vp.Height <= 0 ||
        vp.TopLeftX >= static_cast<float>(texW) || vp.TopLeftY >= static_cast<float>(texH)) {
        return;
    }

    ComPtr<ID3D11Multithread> d3dMt;
    m_device.As(&d3dMt);
    if (d3dMt) d3dMt->Enter();
    const float blendFactor[4] = {0, 0, 0, 0};
    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_context->RSSetViewports(1, &vp);
    m_context->VSSetShader(m_cursorVs.Get(), nullptr, 0);
    m_context->PSSetShader(m_cursorPs.Get(), nullptr, 0);
    m_context->PSSetSamplers(0, 1, m_cursorSampler.GetAddressOf());
    m_context->PSSetShaderResources(0, 1, m_cursorSrv.GetAddressOf());
    m_context->OMSetBlendState(m_cursorBlend.Get(), blendFactor, 0xFFFFFFFF);
    m_context->OMSetRenderTargets(1, &rtv, nullptr);
    m_context->Draw(3, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    m_context->PSSetShaderResources(0, 1, &nullSrv);
    m_context->OMSetRenderTargets(1, &nullRtv, nullptr);
    m_context->OMSetBlendState(nullptr, blendFactor, 0xFFFFFFFF);
    m_context->VSSetShader(nullptr, nullptr, 0);
    m_context->PSSetShader(nullptr, nullptr, 0);
    if (d3dMt) d3dMt->Leave();
}

bool CaptureDda::TryReduplicateInPlace() {
    if (!m_device || !m_monitor || m_device->GetDeviceRemovedReason() != S_OK) return false;
    m_duplication.Reset();

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(m_device.As(&dxgiDevice)) || !dxgiDevice) return false;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter)) || !adapter) return false;

    ComPtr<IDXGIOutput1> targetOutput1;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIOutput> output;
        const HRESULT ehr = adapter->EnumOutputs(i, &output);
        if (ehr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(ehr) || !output) continue;
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == m_monitor) {
            output.As(&targetOutput1);
            break;
        }
    }
    if (!targetOutput1) return false;

    for (int attempt = 0; attempt < 3 && !m_stopRequested.load(std::memory_order_acquire); ++attempt) {
        if (attempt > 0) Sleep(120);
        ComPtr<IDXGIOutputDuplication> dup;
        if (m_wantHdrCapture) {
            ComPtr<IDXGIOutput5> output5;
            if (SUCCEEDED(targetOutput1.As(&output5)) && output5) {
                const DXGI_FORMAT hdrFormats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
                output5->DuplicateOutput1(m_device.Get(), 0, 2, hdrFormats, &dup);
            }
            if (!dup) targetOutput1->DuplicateOutput(m_device.Get(), &dup);
        } else {
            targetOutput1->DuplicateOutput(m_device.Get(), &dup);
            if (!dup) {
                ComPtr<IDXGIOutput5> output5;
                if (SUCCEEDED(targetOutput1.As(&output5)) && output5) {
                    const DXGI_FORMAT sdrFormats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
                    output5->DuplicateOutput1(m_device.Get(), 0, 1, sdrFormats, &dup);
                }
            }
        }
        if (dup) {
            m_duplication = dup;
            m_cursorVisible = false;
            m_cursorShapeBuf.clear();
            m_lastDesktopFresh = false;
            return true;
        }
    }
    return false;
}

void CaptureDda::CaptureLoop() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const int64_t qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    int64_t lastCopyQpc = 0;

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        // Throttle AcquireNextFrame so DXGI DDA coalesces 240-300Hz game frames in DWM
        // instead of burning GPU VRAM copy bandwidth copying frames the encoder discards!
        const int64_t minInterval = m_minCopyIntervalQpc.load(std::memory_order_acquire);
        if (minInterval > 0 && lastCopyQpc > 0 && m_hasFrame.load(std::memory_order_acquire)) {
            LARGE_INTEGER nowQpc{};
            QueryPerformanceCounter(&nowQpc);
            const int64_t remainQpc = (lastCopyQpc + minInterval) - nowQpc.QuadPart;
            if (remainQpc > 0) {
                const int64_t wait100ns = (remainQpc * 10000000LL) / qpcFreq;
                if (wait100ns > 5000 && paceTimer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -wait100ns;
                    if (SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
                        WaitForSingleObject(paceTimer, 100);
                    }
                } else if (wait100ns > 10000) {
                    Sleep(static_cast<DWORD>(wait100ns / 10000));
                }
                if (m_stopRequested.load(std::memory_order_acquire)) break;
            }
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopRes;
        HRESULT hr = m_duplication->AcquireNextFrame(16, &frameInfo, &desktopRes);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            // Transient desktop-composition / UAC / mode transition: re-acquire ONLY IDXGIOutputDuplication
            // in-place without tearing down D3D11Device + NVENC (avoids heavy GPU reset flashes!).
            Sleep(120);
            if (TryReduplicateInPlace()) {
                continue;
            }
            m_closed.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            break;
        }
        if (hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET ||
            hr == DXGI_ERROR_INVALID_CALL) {
            m_closed.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            break;
        }
        if (FAILED(hr) || !desktopRes) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        const bool desktopUpdated = (frameInfo.LastPresentTime.QuadPart != 0);
        const bool pointerUpdated = (frameInfo.LastMouseUpdateTime.QuadPart != 0);
        const bool prevCursorVis = m_cursorVisible;
        if (pointerUpdated) {
            m_cursorVisible = frameInfo.PointerPosition.Visible != FALSE;
            m_cursorPos = frameInfo.PointerPosition.Position;
            if (frameInfo.PointerShapeBufferSize > 0) {
                if (!m_cursorReady) InitCursorPipeline();
                UpdateCursorShape(frameInfo);
            }
        }

        const bool wantCursor = m_captureCursor.load(std::memory_order_acquire);
        const bool drawCursor = wantCursor && m_cursorVisible && m_cursorSrv && m_cursorReady;
        const bool cursorJustHid = wantCursor && prevCursorVis && !m_cursorVisible;

        // Ignore mouse-only updates when cursor is hidden (e.g., 1000-8000Hz FPS aiming in Apex Legends!),
        // EXCEPT on the single transition frame where cursor hides so no frozen ghost cursor lingers!
        if (!desktopUpdated && !drawCursor && !cursorJustHid) {
            m_duplication->ReleaseFrame();
            continue;
        }

        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const int64_t frameQpc = desktopUpdated ? frameInfo.LastPresentTime.QuadPart : nowQpc.QuadPart;

        if (desktopUpdated && !drawCursor) {
            // Fast Zero-Double-Copy Path (active during 99.9% of FPS gameplay when cursor is hidden!):
            // Copy srcTex DIRECTLY into the ring slot in ONE single GPU CopyResource!
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(desktopRes.As(&srcTex)) && srcTex) {
                D3D11_TEXTURE2D_DESC desc{};
                srcTex->GetDesc(&desc);
                const bool supportedFmt = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                           desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                                           desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
                if (desc.Width > 0 && desc.Height > 0 && supportedFmt) {
                    DirectConvertCallback convertCb;
                    DirectReleaseCallback releaseCb;
                    uint64_t directSeq = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_directConvertCb) {
                            convertCb = m_directConvertCb;
                            releaseCb = m_directReleaseCb;
                            directSeq = m_nextSequence++;
                        }
                    }
                    if (convertCb) {
                        ComPtr<ID3D11Texture2D> directSurf;
                        size_t directSlot = 0;
                        const HRESULT chr = convertCb(
                            srcTex.Get(), desc.Width, desc.Height, desc.Format, directSeq, directSurf, directSlot);
                        if (chr == S_OK && directSurf) {
                            srcTex.Reset();
                            desktopRes.Reset();
                            m_duplication->ReleaseFrame();
                            DirectConvertedFrame displaced{};
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                if (m_directReady.valid) {
                                    displaced = std::move(m_directReady);
                                }
                                m_directReady.surface = std::move(directSurf);
                                m_directReady.poolIndex = directSlot;
                                m_directReady.qpcTimestamp = frameQpc;
                                m_directReady.sequence = directSeq;
                                m_directReady.valid = true;
                                m_lastDesktopW = desc.Width;
                                m_lastDesktopH = desc.Height;
                                m_lastDesktopFmt = desc.Format;
                                m_lastDesktopFresh = false;
                                m_captureFormat.store(desc.Format, std::memory_order_release);
                                m_hdrCapture.store(desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT, std::memory_order_release);
                                m_width.store(desc.Width, std::memory_order_release);
                                m_height.store(desc.Height, std::memory_order_release);
                                m_framesCaptured.fetch_add(1, std::memory_order_release);
                                m_directConvertedCount.fetch_add(1, std::memory_order_release);
                                m_hasFrame.store(true, std::memory_order_release);
                                lastCopyQpc = nowQpc.QuadPart;
                            }
                            if (displaced.valid && releaseCb) {
                                releaseCb(displaced.poolIndex);
                            }
                            continue;
                        }
                        if (chr == E_PENDING) {
                            srcTex.Reset();
                            desktopRes.Reset();
                            m_duplication->ReleaseFrame();
                            continue;
                        }
                    }

                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        FrameSlot& slot = m_ring[m_writeIndex];
                        EnsureSlotTextureLocked(slot, desc.Width, desc.Height, desc.Format);
                        if (slot.texture) {
                            m_context->CopyResource(slot.texture.Get(), srcTex.Get());
                            slot.qpcTimestamp = frameQpc;
                            slot.sequence = m_nextSequence++;
                            slot.valid = true;
                            m_writeIndex = (m_writeIndex + 1) % kRingSize;

                            m_lastDesktopW = desc.Width;
                            m_lastDesktopH = desc.Height;
                            m_lastDesktopFmt = desc.Format;
                            m_lastDesktopFresh = false;
                            m_captureFormat.store(desc.Format, std::memory_order_release);
                            m_hdrCapture.store(desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT, std::memory_order_release);
                            m_width.store(desc.Width, std::memory_order_release);
                            m_height.store(desc.Height, std::memory_order_release);
                            m_framesCaptured.fetch_add(1, std::memory_order_release);
                            m_hasFrame.store(true, std::memory_order_release);
                            lastCopyQpc = nowQpc.QuadPart;
                        }
                    }
                }
            }
            m_duplication->ReleaseFrame();
            continue;
        }

        if (desktopUpdated) {
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(desktopRes.As(&srcTex)) && srcTex) {
                D3D11_TEXTURE2D_DESC desc{};
                srcTex->GetDesc(&desc);
                const bool supportedFmt = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                           desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                                           desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
                if (desc.Width > 0 && desc.Height > 0 && supportedFmt) {
                    if (!m_lastDesktopTex || m_lastDesktopW != desc.Width || m_lastDesktopH != desc.Height || m_lastDesktopFmt != desc.Format) {
                        D3D11_TEXTURE2D_DESC ld{};
                        ld.Width = desc.Width; ld.Height = desc.Height;
                        ld.MipLevels = 1; ld.ArraySize = 1;
                        ld.Format = desc.Format; ld.SampleDesc.Count = 1;
                        ld.Usage = D3D11_USAGE_DEFAULT;
                        ld.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        ComPtr<ID3D11Texture2D> newLast;
                        if (SUCCEEDED(m_device->CreateTexture2D(&ld, nullptr, &newLast)) && newLast) {
                            m_lastDesktopTex = newLast;
                            m_lastDesktopW = desc.Width;
                            m_lastDesktopH = desc.Height;
                            m_lastDesktopFmt = desc.Format;
                        }
                    }
                    if (m_lastDesktopTex) {
                        m_context->CopyResource(m_lastDesktopTex.Get(), srcTex.Get());
                        m_lastDesktopFresh = true;
                    }
                    m_captureFormat.store(desc.Format, std::memory_order_release);
                    m_hdrCapture.store(desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT, std::memory_order_release);
                }
            }
        }

        // Release DWM desktop texture promptly WITHOUT calling Flush() under mutex.
        m_duplication->ReleaseFrame();

        if (desktopUpdated || pointerUpdated) {
            std::lock_guard<std::mutex> lock(m_mutex);
            // If cursor just appeared after fast single-copy frames, seed m_lastDesktopTex from latest ring slot.
            if (!desktopUpdated && !m_lastDesktopFresh && m_lastDesktopW > 0 && m_lastDesktopH > 0) {
                const FrameSlot* newest = nullptr;
                for (const auto& s : m_ring) {
                    if (s.valid && s.texture && (!newest || s.sequence > newest->sequence)) newest = &s;
                }
                if (newest) {
                    if (!m_lastDesktopTex || m_lastDesktopW != newest->width || m_lastDesktopH != newest->height || m_lastDesktopFmt != newest->format) {
                        D3D11_TEXTURE2D_DESC ld{};
                        ld.Width = newest->width; ld.Height = newest->height;
                        ld.MipLevels = 1; ld.ArraySize = 1;
                        ld.Format = newest->format; ld.SampleDesc.Count = 1;
                        ld.Usage = D3D11_USAGE_DEFAULT;
                        ld.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        m_device->CreateTexture2D(&ld, nullptr, &m_lastDesktopTex);
                        m_lastDesktopW = newest->width;
                        m_lastDesktopH = newest->height;
                        m_lastDesktopFmt = newest->format;
                    }
                    if (m_lastDesktopTex) {
                        m_context->CopyResource(m_lastDesktopTex.Get(), newest->texture.Get());
                        m_lastDesktopFresh = true;
                    }
                }
            }
            if (m_lastDesktopTex) {
                FrameSlot& slot = m_ring[m_writeIndex];
                EnsureSlotTextureLocked(slot, m_lastDesktopW, m_lastDesktopH, m_lastDesktopFmt);
                if (slot.texture) {
                    m_context->CopyResource(slot.texture.Get(), m_lastDesktopTex.Get());
                    CompositeCursorOntoSlot(slot, m_lastDesktopW, m_lastDesktopH);
                    slot.qpcTimestamp = frameQpc;
                    slot.sequence = m_nextSequence++;
                    slot.valid = true;
                    m_writeIndex = (m_writeIndex + 1) % kRingSize;

                    m_width.store(m_lastDesktopW, std::memory_order_release);
                    m_height.store(m_lastDesktopH, std::memory_order_release);
                    m_framesCaptured.fetch_add(1, std::memory_order_release);
                    m_hasFrame.store(true, std::memory_order_release);
                    lastCopyQpc = nowQpc.QuadPart;
                }
            }
        }
    }
    if (paceTimer) CloseHandle(paceTimer);
}

bool CaptureDda::WaitForFirstFrame(uint32_t timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (!m_hasFrame.load(std::memory_order_acquire) && !m_closed.load(std::memory_order_acquire)) {
        if (GetTickCount64() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return m_hasFrame.load(std::memory_order_acquire);
}

void CaptureDda::SetDirectConverter(DirectConvertCallback convertCb, DirectReleaseCallback releaseCb) {
    DirectConvertedFrame displaced{};
    DirectReleaseCallback oldRelCb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_directReady.valid) {
            displaced = std::move(m_directReady);
            m_directReady = {};
        }
        oldRelCb = m_directReleaseCb;
        m_directConvertCb = std::move(convertCb);
        m_directReleaseCb = std::move(releaseCb);
    }
    if (displaced.valid && oldRelCb) {
        oldRelCb(displaced.poolIndex);
    }
}

void CaptureDda::ClearDirectConverter() {
    SetDirectConverter(nullptr, nullptr);
}

bool CaptureDda::AcquireDirectConverted(DirectConvertedFrame& outFrame) {
    outFrame = {};
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_directReady.valid || !m_directReady.surface) {
        return false;
    }
    outFrame = std::move(m_directReady);
    m_directReady = {};
    return true;
}

bool CaptureDda::AcquireLatestTexture(
    int64_t targetQpc,
    ComPtr<ID3D11Texture2D>& outTexture,
    uint32_t& outWidth,
    uint32_t& outHeight,
    int64_t& outQpcTimestamp,
    uint64_t& outFrameSeq) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const FrameSlot* best = nullptr;
    const FrameSlot* newest = nullptr;
    for (const auto& slot : m_ring) {
        if (!slot.valid || !slot.texture) continue;
        if (!newest || slot.sequence > newest->sequence) newest = &slot;
        if (slot.qpcTimestamp <= targetQpc) {
            if (!best || slot.sequence > best->sequence) best = &slot;
        }
    }
    const FrameSlot* chosen = best ? best : newest;
    if (!chosen) return false;
    outTexture = chosen->texture;
    outWidth = chosen->width;
    outHeight = chosen->height;
    outQpcTimestamp = chosen->qpcTimestamp;
    outFrameSeq = chosen->sequence;
    return true;
}

bool CaptureDda::AcquireFrameForPacing(
    ID3D11Texture2D* destTexture,
    uint32_t destWidth,
    uint32_t destHeight,
    int64_t targetQpc,
    int64_t& outQpcTimestamp,
    uint64_t& outFrameSeq) {
    if (!destTexture) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_context) return false;
    const FrameSlot* best = nullptr;
    const FrameSlot* newest = nullptr;
    for (const auto& slot : m_ring) {
        if (!slot.valid || !slot.texture) continue;
        if (!newest || slot.sequence > newest->sequence) newest = &slot;
        if (slot.qpcTimestamp <= targetQpc) {
            if (!best || slot.sequence > best->sequence) best = &slot;
        }
    }
    const FrameSlot* chosen = best ? best : newest;
    if (!chosen) return false;

    if (chosen->width == destWidth && chosen->height == destHeight) {
        m_context->CopyResource(destTexture, chosen->texture.Get());
    } else {
        const uint32_t copyW = std::min(chosen->width, destWidth);
        const uint32_t copyH = std::min(chosen->height, destHeight);
        D3D11_BOX box{0, 0, 0, copyW, copyH, 1};
        m_context->CopySubresourceRegion(destTexture, 0, 0, 0, 0, chosen->texture.Get(), 0, &box);
    }

    outQpcTimestamp = chosen->qpcTimestamp;
    outFrameSeq = chosen->sequence;
    return true;
}

} // namespace zerocap
