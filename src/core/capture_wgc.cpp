#include "core/capture_wgc.h"

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace zerocap {

CaptureWgc::~CaptureWgc() {
    Stop();
}

void CaptureWgc::SetTargetFps(uint32_t fpsNum, uint32_t fpsDen) {
    m_targetFpsNum.store(fpsNum, std::memory_order_release);
    m_targetFpsDen.store(fpsDen > 0 ? fpsDen : 1, std::memory_order_release);
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const int64_t qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    if (fpsNum == 0 || fpsDen == 0) {
        m_minCopyIntervalQpc.store(0, std::memory_order_release);
        return;
    }
    // 0.45x throttle factor avoids 144Hz/165Hz vsync aliasing (0.85x aliased 144Hz -> 48/72 FPS!).
    const int64_t minTicks = static_cast<int64_t>((0.45L * static_cast<long double>(qpcFreq) * fpsDen) / fpsNum);
    m_minCopyIntervalQpc.store(std::max<int64_t>(0, minTicks), std::memory_order_release);

    std::lock_guard<std::mutex> lock(m_mutex);
    try {
        if (m_session && winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
            const int64_t interval100ns = std::max<int64_t>(
                10000LL, static_cast<int64_t>((4500000.0 * fpsDen) / fpsNum));
            m_session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{interval100ns});
        }
    } catch (...) {}
}

int64_t CaptureWgc::SystemRelativeTimeToQpc(int64_t srt100ns) {
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    if (srt100ns <= 0) {
        return nowQpc.QuadPart;
    }
    if (m_baseSrt100ns < 0) {
        m_baseSrt100ns = srt100ns;
        m_baseQpc = nowQpc.QuadPart;
        return m_baseQpc;
    }
    const int64_t delta100ns = srt100ns - m_baseSrt100ns;
    const int64_t deltaQpc = static_cast<int64_t>((static_cast<long double>(delta100ns) * m_qpcFreq) / 10000000.0L);
    const int64_t candidate = m_baseQpc + deltaQpc;
    // Guard against clock epoch discontinuity (> 2 seconds off from wall QPC)
    if (std::llabs(nowQpc.QuadPart - candidate) > m_qpcFreq * 2) {
        m_baseSrt100ns = srt100ns;
        m_baseQpc = nowQpc.QuadPart;
        return nowQpc.QuadPart;
    }
    return candidate;
}

HRESULT CaptureWgc::StartForMonitor(ID3D11Device* device, ID3D11DeviceContext* context, HMONITOR monitor, bool hdrCapture, bool captureCursor) {
    if (!device || !context || !monitor) return E_INVALIDARG;
    try {
        auto interopFactory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interopFactory->CreateForMonitor(
            monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item));
        if (FAILED(hr) || !item) return FAILED(hr) ? hr : E_FAIL;
        return StartWithItem(device, context, item, hdrCapture, captureCursor);
    } catch (const winrt::hresult_error& e) {
        return e.code();
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT CaptureWgc::StartForWindow(ID3D11Device* device, ID3D11DeviceContext* context, HWND hwnd, bool hdrCapture, bool captureCursor) {
    if (!device || !context || !hwnd) return E_INVALIDARG;
    try {
        auto interopFactory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interopFactory->CreateForWindow(
            hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item));
        if (FAILED(hr) || !item) return FAILED(hr) ? hr : E_FAIL;
        return StartWithItem(device, context, item, hdrCapture, captureCursor);
    } catch (const winrt::hresult_error& e) {
        return e.code();
    } catch (...) {
        return E_FAIL;
    }
}

void CaptureWgc::SetCursorCapture(bool enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    try {
        if (m_session && winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
            m_session.IsCursorCaptureEnabled(enabled);
        }
    } catch (...) {
    }
}

HRESULT CaptureWgc::StartWithItem(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    wgc::GraphicsCaptureItem item,
    bool hdrCapture,
    bool captureCursor) {
    Stop();

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    m_baseQpc = 0;
    m_baseSrt100ns = -1;
    m_device = device;
    m_context = context;
    m_hdrCapture = hdrCapture;
    m_captureFormat = hdrCapture ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    m_closed.store(false, std::memory_order_release);
    m_hasFrame.store(false, std::memory_order_release);
    m_framesCaptured.store(0, std::memory_order_release);

    try {
        ComPtr<IDXGIDevice> dxgiDevice;
        HRESULT hr = m_device.As(&dxgiDevice);
        if (FAILED(hr)) return hr;

        winrt::com_ptr<::IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put());
        if (FAILED(hr)) return hr;
        m_winrtDevice = inspectable.as<wgd3d::IDirect3DDevice>();
        m_item = item;

        const auto size = m_item.Size();
        if (size.Width <= 0 || size.Height <= 0) return E_INVALIDARG;

        m_lastPoolSize = size;
        m_width.store(static_cast<uint32_t>(size.Width), std::memory_order_release);
        m_height.store(static_cast<uint32_t>(size.Height), std::memory_order_release);

        const auto poolFmt = m_hdrCapture
            ? wgdx::DirectXPixelFormat::R16G16B16A16Float
            : wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;

        m_framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            m_winrtDevice, poolFmt, 3, m_lastPoolSize);

        m_closedRevoker = m_item.Closed(winrt::auto_revoke, [this](auto&&, auto&&) {
            m_closed.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
        });

        m_frameArrivedRevoker = m_framePool.FrameArrived(winrt::auto_revoke, {this, &CaptureWgc::OnFrameArrived});
        m_session = m_framePool.CreateCaptureSession(m_item);

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                m_session.IsBorderRequired(false);
            }
        } catch (...) {}

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
                m_session.IsCursorCaptureEnabled(captureCursor);
            }
        } catch (...) {}

        // Windows 11 22H2+/24H2+: Throttle WGC capture rate at 0.45x period so 240-360Hz games
        // are coalesced cleanly without aliasing 144Hz/165Hz monitors!
        const uint32_t tfNum = m_targetFpsNum.load(std::memory_order_acquire);
        const uint32_t tfDen = m_targetFpsDen.load(std::memory_order_acquire);
        if (tfNum > 0 && tfDen > 0) {
            try {
                if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                        L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
                    const int64_t interval100ns = std::max<int64_t>(
                        10000LL, static_cast<int64_t>((4500000.0 * tfDen) / tfNum));
                    m_session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{interval100ns});
                }
            } catch (...) {}
        }

        m_lastCopiedQpc = 0;
        m_running.store(true, std::memory_order_release);
        m_session.StartCapture();
        return S_OK;
    } catch (const winrt::hresult_error& e) {
        m_running.store(false, std::memory_order_release);
        m_frameArrivedRevoker.revoke();
        m_closedRevoker.revoke();
        if (m_session) { try { m_session.Close(); } catch (...) {} }
        if (m_framePool) { try { m_framePool.Close(); } catch (...) {} }
        m_device.Reset();
        m_context.Reset();
        m_item = nullptr;
        m_framePool = nullptr;
        m_session = nullptr;
        m_winrtDevice = nullptr;
        return e.code();
    } catch (...) {
        m_running.store(false, std::memory_order_release);
        m_frameArrivedRevoker.revoke();
        m_closedRevoker.revoke();
        if (m_session) { try { m_session.Close(); } catch (...) {} }
        if (m_framePool) { try { m_framePool.Close(); } catch (...) {} }
        m_device.Reset();
        m_context.Reset();
        m_item = nullptr;
        m_framePool = nullptr;
        m_session = nullptr;
        m_winrtDevice = nullptr;
        return E_FAIL;
    }
}

void CaptureWgc::Stop() {
    m_running.store(false, std::memory_order_release);

    // Revoke event subscriptions first, then lock m_mutex so any in-flight
    // OnFrameArrived completes cleanly before m_device/m_context/m_framePool are reset.
    m_frameArrivedRevoker.revoke();
    m_closedRevoker.revoke();

    std::lock_guard<std::mutex> lock(m_mutex);
    try {
        if (m_session) {
            m_session.Close();
            m_session = nullptr;
        }
        if (m_framePool) {
            m_framePool.Close();
            m_framePool = nullptr;
        }
    } catch (...) {}

    m_item = nullptr;
    m_winrtDevice = nullptr;

    for (auto& slot : m_ring) {
        slot = FrameSlot{};
    }
    m_writeIndex = 0;
    m_baseSrt100ns = -1;
    m_hasFrame.store(false, std::memory_order_release);
    m_device.Reset();
    m_context.Reset();
}

void CaptureWgc::EnsureSlotTextureLocked(FrameSlot& slot, uint32_t width, uint32_t height) {
    if (slot.texture && slot.width == width && slot.height == height) return;
    if (!m_device) return;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = m_captureFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> tex;
    if (SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, &tex))) {
        slot.texture = tex;
        slot.width = width;
        slot.height = height;
    }
}

void CaptureWgc::OnFrameArrived(wgc::Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const&) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_running.load(std::memory_order_acquire) || !m_device || !m_context) {
        return;
    }

    bool needRecreate = false;
    winrt::Windows::Graphics::SizeInt32 newSize{};

    try {
        // Drain queued frames and keep ONLY the newest frame (prevents copying stale frames at 240Hz!).
        wgc::Direct3D11CaptureFrame frame{nullptr};
        while (auto next = sender.TryGetNextFrame()) {
            if (frame) frame.Close();
            frame = std::move(next);
        }
        if (!frame) return;

        int64_t srt100ns = 0;
        try {
            srt100ns = frame.SystemRelativeTime().count();
        } catch (...) {}
        const int64_t frameQpc = SystemRelativeTimeToQpc(srt100ns);

        const auto contentSize = frame.ContentSize();
        if (contentSize.Width > 0 && contentSize.Height > 0 &&
            (contentSize.Width != m_lastPoolSize.Width || contentSize.Height != m_lastPoolSize.Height)) {
            needRecreate = true;
            newSize = contentSize;
        }

        // Software copy-rate gate (fallback on OS builds ignoring MinUpdateInterval):
        // skip redundant 240Hz GPU copies when we already captured within the recording interval.
        const int64_t minInterval = m_minCopyIntervalQpc.load(std::memory_order_acquire);
        const bool shouldCopy = needRecreate || !m_hasFrame.load(std::memory_order_acquire) ||
                                (minInterval <= 0) || ((frameQpc - m_lastCopiedQpc) >= minInterval);

        if (shouldCopy) {
            auto surface = frame.Surface();
            if (surface) {
                auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> srcTex;
                if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&srcTex))) && srcTex) {
                    D3D11_TEXTURE2D_DESC srcDesc{};
                    srcTex->GetDesc(&srcDesc);

                    const uint32_t copyW = (contentSize.Width > 0)
                        ? std::min(static_cast<uint32_t>(contentSize.Width), srcDesc.Width)
                        : srcDesc.Width;
                    const uint32_t copyH = (contentSize.Height > 0)
                        ? std::min(static_cast<uint32_t>(contentSize.Height), srcDesc.Height)
                        : srcDesc.Height;

                    if (copyW > 0 && copyH > 0) {
                        FrameSlot& slot = m_ring[m_writeIndex];
                        EnsureSlotTextureLocked(slot, copyW, copyH);
                        if (slot.texture) {
                            if (srcDesc.Width == copyW && srcDesc.Height == copyH) {
                                m_context->CopyResource(slot.texture.Get(), srcTex.Get());
                            } else {
                                D3D11_BOX box{0, 0, 0, copyW, copyH, 1};
                                m_context->CopySubresourceRegion(slot.texture.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
                            }
                            slot.qpcTimestamp = frameQpc;
                            slot.sequence = m_nextSequence++;
                            slot.valid = true;
                            m_writeIndex = (m_writeIndex + 1) % kRingSize;
                            m_lastCopiedQpc = frameQpc;

                            m_width.store(copyW, std::memory_order_release);
                            m_height.store(copyH, std::memory_order_release);
                            m_framesCaptured.fetch_add(1, std::memory_order_release);
                            m_hasFrame.store(true, std::memory_order_release);
                        }
                    }
                }
            }
        }

        frame.Close();

        if (needRecreate && m_framePool && m_winrtDevice && m_running.load(std::memory_order_acquire)) {
            const auto poolFmt = m_hdrCapture
                ? wgdx::DirectXPixelFormat::R16G16B16A16Float
                : wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
            m_framePool.Recreate(m_winrtDevice, poolFmt, 3, newSize);
            m_lastPoolSize = newSize;
        }
    } catch (...) {}
}

bool CaptureWgc::WaitForFirstFrame(uint32_t timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (!m_hasFrame.load(std::memory_order_acquire) && !m_closed.load(std::memory_order_acquire)) {
        if (GetTickCount64() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return m_hasFrame.load(std::memory_order_acquire);
}

const CaptureWgc::FrameSlot* CaptureWgc::SelectBestSlotLocked(int64_t targetQpc) const {
    const FrameSlot* best = nullptr;
    const FrameSlot* newest = nullptr;
    for (const auto& slot : m_ring) {
        if (!slot.valid || !slot.texture) continue;
        if (!newest || slot.sequence > newest->sequence) newest = &slot;
        if (slot.qpcTimestamp <= targetQpc) {
            if (!best || slot.sequence > best->sequence) best = &slot;
        }
    }
    return best ? best : newest;
}

bool CaptureWgc::AcquireLatestTexture(
    int64_t targetQpc,
    ComPtr<ID3D11Texture2D>& outTexture,
    uint32_t& outWidth,
    uint32_t& outHeight,
    int64_t& outQpcTimestamp,
    uint64_t& outFrameSeq) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const FrameSlot* chosen = SelectBestSlotLocked(targetQpc);
    if (!chosen) return false;
    outTexture = chosen->texture;
    outWidth = chosen->width;
    outHeight = chosen->height;
    outQpcTimestamp = chosen->qpcTimestamp;
    outFrameSeq = chosen->sequence;
    return true;
}

bool CaptureWgc::AcquireFrameForPacing(
    ID3D11Texture2D* destTexture,
    uint32_t destWidth,
    uint32_t destHeight,
    int64_t targetQpc,
    int64_t& outQpcTimestamp,
    uint64_t& outFrameSeq) {
    if (!destTexture) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_device || !m_context) return false;
    const FrameSlot* chosen = SelectBestSlotLocked(targetQpc);
    if (!chosen) return false;

    if (chosen->width == destWidth && chosen->height == destHeight) {
        m_context->CopyResource(destTexture, chosen->texture.Get());
    } else {
        // Clear destination so shrunk windows never leave stale pixels behind.
        ComPtr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(m_device->CreateRenderTargetView(destTexture, nullptr, &rtv)) && rtv) {
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            m_context->ClearRenderTargetView(rtv.Get(), black);
        }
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
