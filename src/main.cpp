#include "clip_manager/discord_export.h"
#include "clip_manager/trimmer.h"
#include "core/audio_dsp.h"
#include "core/audio_resampler.h"
#include "core/audio_wasapi.h"
#include "core/capture_dda.h"
#include "core/capture_wgc.h"
#include "core/dxgi_adapter.h"
#include "core/flac_encoder.h"
#include "core/muxer_fmp4.h"
#include "core/nvdec_decoder.h"
#include "core/nvenc_encoder.h"
#include "core/ring_buffer.h"
#include "core/smart_highlights.h"
#include "core/video_processor.h"
#include "core/watchdog.h"
#include "ui/game_detector.h"
#include "ui/hotkey_manager.h"
#include "updater/github_updater.h"

#include <windows.h>
#include <d3d11_1.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <psapi.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

std::atomic<bool> g_stopRequested{false};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

bool ParseFps(const std::wstring& s, uint32_t& outNum, uint32_t& outDen) {
    if (s == L"59.94") { outNum = 60000; outDen = 1001; return true; }
    if (s == L"29.97") { outNum = 30000; outDen = 1001; return true; }
    if (s == L"119.88") { outNum = 120000; outDen = 1001; return true; }
    if (s == L"23.976") { outNum = 24000; outDen = 1001; return true; }
    const double val = _wtof(s.c_str());
    if (val <= 0.0 || val > 240.0) {
        return false;
    }
    const double rounded = std::round(val);
    if (std::fabs(val - rounded) < 0.001) {
        outNum = static_cast<uint32_t>(rounded);
        outDen = 1;
        return true;
    }
    outNum = static_cast<uint32_t>(std::llround(val * 1000.0));
    outDen = 1000;
    return true;
}

zerocap::NvencPreset ParsePreset(const std::wstring& s) {
    const std::wstring l = ToLower(s);
    if (l == L"p1") return zerocap::NvencPreset::P1;
    if (l == L"p2") return zerocap::NvencPreset::P2;
    if (l == L"p3") return zerocap::NvencPreset::P3;
    if (l == L"p4") return zerocap::NvencPreset::P4;
    if (l == L"p6") return zerocap::NvencPreset::P6;
    if (l == L"p7") return zerocap::NvencPreset::P7;
    return zerocap::NvencPreset::P5;
}

zerocap::ToneMapMode ParseToneMap(const std::wstring& s) {
    const std::wstring l = ToLower(s);
    if (l == L"bt2390") return zerocap::ToneMapMode::Bt2390;
    if (l == L"mobius") return zerocap::ToneMapMode::Mobius;
    if (l == L"hable") return zerocap::ToneMapMode::Hable;
    if (l == L"reinhard") return zerocap::ToneMapMode::Reinhard;
    return zerocap::ToneMapMode::None;
}

zerocap::NvencTuning ParseTuning(const std::wstring& s) {
    const std::wstring l = ToLower(s);
    if (l == L"uhq") return zerocap::NvencTuning::UltraHighQuality;
    if (l == L"ll") return zerocap::NvencTuning::LowLatency;
    if (l == L"ull") return zerocap::NvencTuning::UltraLowLatency;
    return zerocap::NvencTuning::HighQuality;
}

zerocap::ScaleFilter ParseScaleFilter(const std::wstring& s) {
    const std::wstring l = ToLower(s);
    if (l == L"lanczos2") return zerocap::ScaleFilter::Lanczos2;
    if (l == L"bilinear") return zerocap::ScaleFilter::Bilinear;
    return zerocap::ScaleFilter::Auto;
}

std::wstring MakeIndexedOutputPath(const std::wstring& basePath, size_t indexOneBased, size_t totalSaves) {
    if (totalSaves <= 1) return basePath;
    const size_t dotPos = basePath.find_last_of(L'.');
    const size_t slashPos = basePath.find_last_of(L"\\/");
    const bool hasExt = (dotPos != std::wstring::npos) && (slashPos == std::wstring::npos || dotPos > slashPos);
    const std::wstring suffix = L"_" + std::to_wstring(indexOneBased);
    if (hasExt) {
        return basePath.substr(0, dotPos) + suffix + basePath.substr(dotPos);
    }
    return basePath + suffix + L".mp4";
}

void PrintUsage() {
    std::wprintf(L"ZeroCap v%s CLI — Pure NVIDIA NVENC/NVDEC Instant Replay & Game Recorder\n\n", zerocap::kZeroCapVersion);
    std::wprintf(L"Usage:\n");
    std::wprintf(L"  zerocap_cli --probe\n");
    std::wprintf(L"  zerocap_cli --test-drift\n");
    std::wprintf(L"  zerocap_cli --test-tonemap [--out-dir <dir>]\n");
    std::wprintf(L"  zerocap_cli --test-nvenc-1080p [--out-dir <dir>]\n");
    std::wprintf(L"  zerocap_cli --test-trim [--out-dir <dir>]\n");
    std::wprintf(L"  zerocap_cli --test-qa [--out-dir <dir>]\n");
    std::wprintf(L"  zerocap_cli --test-blackwell [--out-dir <dir>]\n");
    std::wprintf(L"  zerocap_cli --test-updater\n");
    std::wprintf(L"  zerocap_cli --verify-file <path> [--expected-sha256 <hex>]\n");
    std::wprintf(L"  zerocap_cli --check-update [--repo <owner/repo>]\n");
    std::wprintf(L"  zerocap_cli --record [options]\n");
    std::wprintf(L"  zerocap_cli --replay [options]\n");
    std::wprintf(L"  zerocap_cli --trim --in <in.mp4> --start <sec> --end <sec> --out <out.mp4> [--smart-cut]\n");
    std::wprintf(L"  zerocap_cli --discord-export --in <in.mp4> --out <out.mp4> [--codec auto|h264|hevc|av1]\n");
    std::wprintf(L"              [--tonemap bt2390|mobius|hable|reinhard] [--target-mb <N>] [--vertical]\n");
    std::wprintf(L"              [--start <sec>] [--end <sec>]\n\n");
    std::wprintf(L"Capture & NVENC Options:\n");
    std::wprintf(L"  --capture <wgc|dda>            Capture backend (default: wgc)\n");
    std::wprintf(L"  --seconds <N>                  Duration in seconds (default: 10)\n");
    std::wprintf(L"  --fps <30|59.94|60|120|144|240> Constant frame rate (default: 60)\n");
    std::wprintf(L"  --codec <auto|av1|hevc|h264>   NVENC codec selection (default: auto)\n");
    std::wprintf(L"  --preset <p1..p7>              NVENC preset (default: p5)\n");
    std::wprintf(L"  --tuning <hq|uhq|ll|ull>       NVENC tuning (uhq = Blackwell/Ada Ultra High Quality)\n");
    std::wprintf(L"  --rc <vbr|cqp|cbr>             Rate control mode (default: vbr)\n");
    std::wprintf(L"  --cqp <12..40>                 Constant QP when --rc cqp (default: 20)\n");
    std::wprintf(L"  --bframes <0..7>               B-frame count (default: 2; >=4 for Temporal Filter)\n");
    std::wprintf(L"  --lookahead <0..31>            Lookahead frames (default: 8)\n");
    std::wprintf(L"  --tf                           Enable Blackwell hardware Temporal Filtering (TF=4)\n");
    std::wprintf(L"  --roi                          Enable Competitive HUD/Crosshair QP-Delta ROI map\n");
    std::wprintf(L"  --10bit-sdr                    Encode 10-bit BT.709 P010 SDR (AV1/HEVC)\n");
    std::wprintf(L"  --scale <auto|lanczos2|bilinear> GPU downscale filter (default: auto)\n");
    std::wprintf(L"  --vfr                          VRR / G-SYNC native Variable Frame Rate pacing\n");
    std::wprintf(L"  --no-hybrid                    Keep raw fMP4 instead of OBS-class Hybrid flat moov\n");
    std::wprintf(L"  --bitrate <kbps>               Target bitrate override (0 = auto)\n");
    std::wprintf(L"  --hdr <off|on|auto>            HDR10 FP16 capture mode (default: auto)\n");
    std::wprintf(L"  --tonemap <none|bt2390|mobius|hable|reinhard>\n");
    std::wprintf(L"  --monitor <idx>                Monitor index from --probe (default: 0)\n");
    std::wprintf(L"  --hwnd <hex>                   Target window HWND instead of monitor\n");
    std::wprintf(L"  --no-cursor                    Hide mouse cursor in capture\n");
    std::wprintf(L"  --out <path.mp4>               Output fragmented MP4 path (default: out.mp4)\n\n");
    std::wprintf(L"Audio Options (up to 6 discrete 48 kHz AAC-LC tracks):\n");
    std::wprintf(L"  --audio-master                 Add Track 1 Master Mix with soft limiter\n");
    std::wprintf(L"  --audio-system                 Add system loopback (excludes ZeroCap PID)\n");
    std::wprintf(L"  --audio-pid <pid>              Include process tree audio (repeatable)\n");
    std::wprintf(L"  --audio-exclude-pid <pid>      Exclude process tree from loopback (repeatable)\n");
    std::wprintf(L"  --audio-include-exe <exe>      Include process audio by .exe name (repeatable)\n");
    std::wprintf(L"  --audio-exclude-exe <exe>      Exclude process audio by .exe name (repeatable)\n");
    std::wprintf(L"  --audio-mic [index|default]    Capture microphone endpoint\n");
    std::wprintf(L"  --audio-flac                   Encode all audio tracks as RFC 9639 FLAC Lossless\n\n");
    std::wprintf(L"Replay & Watchdog Options:\n");
    std::wprintf(L"  --replay-storage <ram|disk>    Replay buffer backend (default: ram; disk = optional SSD cache)\n");
    std::wprintf(L"  --replay-cache-dir <dir>       Temp SSD folder when --replay-storage disk\n");
    std::wprintf(L"  --window <sec>                 Replay buffer window in seconds (default: 60, max: 3600)\n");
    std::wprintf(L"  --max-ram-mb <mb>              Max RAM buffer cap in MiB (default: 2048)\n");
    std::wprintf(L"  --max-disk-mb <mb>             Max SSD cache cap in MiB when disk mode (default: 8192)\n");
    std::wprintf(L"  --save-at <sec>                Trigger replay save at elapsed second (repeatable)\n");
    std::wprintf(L"  --no-reset-on-save             Keep buffered GOPs after SaveReplay\n");
    std::wprintf(L"  --no-chimes                    Mute audible feedback chimes\n");
    std::wprintf(L"  --simulate-device-lost <sec>   Inject DXGI_ERROR_DEVICE_REMOVED to test recovery\n");
}

int RunProbe() {
    const auto adapters = zerocap::EnumerateAdapters();
    const auto monitors = zerocap::EnumerateMonitors(adapters);

    std::wprintf(L"=== DXGI GPU Adapters (%zu) ===\n", adapters.size());
    for (const auto& a : adapters) {
        std::wprintf(L"  [%u] %s (Vendor=%s 0x%04X, VRAM=%llu MiB, LUID=%08lX:%08lX, Outputs=%zu)%s\n",
            a.index,
            a.description.c_str(),
            zerocap::VendorToString(a.vendor),
            a.vendorId,
            static_cast<unsigned long long>(a.dedicatedVideoMemory / (1024ULL * 1024ULL)),
            a.luid.HighPart,
            a.luid.LowPart,
            a.outputs.size(),
            a.vendorId == 0x10DE ? L"  [NVIDIA TARGET]" : L"");
    }

    std::wprintf(L"\n=== Monitors (%zu) ===\n", monitors.size());
    for (size_t i = 0; i < monitors.size(); ++i) {
        const auto& m = monitors[i].monitor;
        const double hz = (m.refreshDen > 0) ? (static_cast<double>(m.refreshNum) / m.refreshDen) : 60.0;
        std::wprintf(L"  [%zu] %s (%s) %ux%u @ %u/%u (%.3f Hz) %s %s %s (MaxLum=%.0f nits, MinLum=%.3f nits, SDRWhite=%.0f nits, Adapter=%d)\n",
            i,
            m.friendlyName.empty() ? m.deviceName.c_str() : m.friendlyName.c_str(),
            m.deviceName.c_str(),
            m.width,
            m.height,
            m.refreshNum,
            m.refreshDen,
            hz,
            m.isPrimary ? L"[PRIMARY]" : L"",
            m.isHdr ? L"[HDR10]" : L"[SDR]",
            m.ownedByNvidia ? L"[NV-DIRECT]" : L"[CROSS-GPU]",
            m.maxLuminanceNits,
            m.minLuminanceNits,
            m.sdrWhiteNits,
            monitors[i].adapterIndex);
    }

    const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
    if (nvIdx < 0) {
        std::wprintf(L"\n=== NVIDIA NVENC / NVDEC ===\n  ERROR: No NVIDIA GPU (VendorId 0x10DE) detected!\n");
        return 1;
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx);
    if (FAILED(hr)) {
        std::wprintf(L"\n=== NVIDIA NVENC / NVDEC ===\n  ERROR: CreateD3D11DeviceForAdapter failed (0x%08lX)\n", hr);
        return 1;
    }

    const auto enc = zerocap::ProbeNvidiaEncoders(dev.Get());
    std::wprintf(L"\n=== Native NVIDIA NVENC (nvEncodeAPI64.dll) ===\n");
    std::wprintf(L"  Driver Loaded : %s (API %u.%u)\n", enc.driverLoaded ? L"YES" : L"NO", enc.apiMaxMajor, enc.apiMaxMinor);
    if (!enc.error.empty()) {
        std::wprintf(L"  Note          : %s\n", enc.error.c_str());
    }
    auto printCodec = [&](const wchar_t* name, const zerocap::NvencCodecCaps& c, zerocap::VideoCodec vc) {
        std::wprintf(L"  %-5s : %-3s | 10-bit=%s | YUV422=%s | UHQ=%s | TF=%s | B=%d(Ref=%s) | LA=%s(L%d) | Eng=%d | Max=%ux%u%s\n",
            name,
            c.supported ? L"YES" : L"NO",
            c.supports10Bit ? L"YES" : L"NO",
            c.supportsYuv422 ? L"YES" : L"NO",
            c.supportsUhq ? L"YES" : L"NO",
            c.supportsTemporalFilter ? L"YES" : L"NO",
            c.maxBFrames,
            c.supportsBRef ? L"YES" : L"NO",
            c.supportsLookahead ? L"YES" : L"NO",
            c.maxLookaheadLevel,
            c.numEncoderEngines,
            c.maxWidth,
            c.maxHeight,
            (c.supported && enc.recommendedCodec == vc) ? L"  <-- AUTO DEFAULT" : L"");
    };
    printCodec(L"AV1", enc.av1, zerocap::VideoCodec::Av1);
    printCodec(L"HEVC", enc.hevc, zerocap::VideoCodec::Hevc);
    printCodec(L"H.264", enc.h264, zerocap::VideoCodec::H264);

    const auto dec = zerocap::ProbeNvdecCapabilities(dev.Get());
    std::wprintf(L"\n=== Native NVIDIA NVDEC (nvcuda.dll + nvcuvid.dll) ===\n");
    std::wprintf(L"  Driver Loaded : %s\n", dec.driverLoaded ? L"YES" : L"NO");
    std::wprintf(L"  H.264         : %s\n", dec.h264Supported ? L"YES" : L"NO");
    std::wprintf(L"  HEVC 8/10-bit : %s / %s\n", dec.hevc8Supported ? L"YES" : L"NO", dec.hevc10Supported ? L"YES" : L"NO");
    std::wprintf(L"  AV1  8/10-bit : %s / %s (dav1d 1.5.1 fallback: %s)\n",
        dec.av1_8Supported ? L"YES" : L"NO",
        dec.av1_10Supported ? L"YES" : L"NO",
        dec.dav1dFallbackAvailable ? L"YES" : L"NO");

    const auto renderEndpoints = zerocap::EnumerateAudioEndpoints(false);
    const auto captureEndpoints = zerocap::EnumerateAudioEndpoints(true);
    std::wstring aacName;
    const bool hasAac = zerocap::ProbeAacEncoder(aacName);

    std::wprintf(L"\n=== WASAPI Render Endpoints (%zu) ===\n", renderEndpoints.size());
    for (const auto& e : renderEndpoints) {
        std::wprintf(L"  [%u] %s%s\n      ID: %s\n", e.index, e.friendlyName.c_str(), e.isDefault ? L"  [DEFAULT]" : L"", e.id.c_str());
    }

    std::wprintf(L"\n=== WASAPI Capture Endpoints (%zu) ===\n", captureEndpoints.size());
    for (const auto& e : captureEndpoints) {
        std::wprintf(L"  [%u] %s%s\n      ID: %s\n", e.index, e.friendlyName.c_str(), e.isDefault ? L"  [DEFAULT]" : L"", e.id.c_str());
    }

    std::wprintf(L"\n=== Audio Encoders & Mic DSP ===\n");
    std::wprintf(L"  MF AAC-LC          : %s%s%s\n",
        hasAac ? L"YES (" : L"NO",
        hasAac ? aacName.c_str() : L"",
        hasAac ? L")" : L"");
    std::wprintf(L"  RFC 9639 FLAC      : YES (Built-in C++20 48 kHz 16-bit Lossless)\n");
    std::wprintf(L"  Mic Denoiser       : Built-in 256-pt STFT Spectral Wiener FFT (2.67 ms)\n");
    std::wstring bcPath;
    const bool hasBc = zerocap::ProbeNvidiaBroadcastAudioSdk(bcPath);
    std::wprintf(L"  NVIDIA Broadcast   : %s%s%s\n",
        hasBc ? L"DETECTED (" : L"Not Installed (using built-in STFT FFT denoiser)",
        hasBc ? bcPath.c_str() : L"",
        hasBc ? L")" : L"");

    return 0;
}

int RunDriftTest() {
    std::vector<zerocap::DriftTestResult> results;
    const bool ok = zerocap::RunClockDriftSelfTest(results);
    std::wprintf(L"=== 120-Minute QPC Clock-Drift Resampler Self-Test (7,200 s @ 48 kHz, 1 kHz sine) ===\n");
    for (const auto& r : results) {
        std::wprintf(L"  Skew %+6.1f ppm | Uncorrected drift: %+8.2f ms | Residual drift: %+7.3f ms | Max corr: %5.1f ppm | %s\n",
            r.skewPpm,
            r.uncorrectedDriftMs,
            r.residualDriftMs,
            r.maxCorrectionPpm,
            r.passed ? L"PASS" : L"FAIL");
    }
    return ok ? 0 : 1;
}

bool GenerateSyntheticClip(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    const std::wstring& outPath,
    zerocap::VideoCodec codec,
    uint32_t width,
    uint32_t height,
    uint32_t fpsNum,
    uint32_t fpsDen,
    uint32_t numFrames,
    bool hdr10,
    uint32_t bFrames,
    uint64_t& outFramesMuxed,
    uint64_t& outBytes,
    std::wstring& outSummary) {
    outFramesMuxed = 0;
    outBytes = 0;

    zerocap::VideoProcessor vp;
    HRESULT hr = vp.InitializeEx(
        device, context, width, height, width, height, fpsNum, fpsDen,
        hdr10 ? zerocap::VideoOutputFormat::P010 : zerocap::VideoOutputFormat::Nv12);
    if (FAILED(hr)) {
        outSummary = L"VideoProcessor init failed";
        return false;
    }

    // Create a static gradient/moving pattern BGRA or scRGB FP16 texture updated via RTV clears & subrects.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = hdr10 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> srcTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = device->CreateTexture2D(&td, nullptr, &srcTex);
    if (FAILED(hr) || FAILED(device->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv))) {
        vp.Shutdown();
        outSummary = L"Source texture/RTV creation failed";
        return false;
    }

    zerocap::MuxerFmp4 muxer;
    if (!muxer.Open(outPath, codec, width, height, fpsNum, fpsDen, 2.0, {}, hdr10, vp.EncodedWidth(), vp.EncodedHeight(), 1000.0f, 0.01f)) {
        vp.Shutdown();
        outSummary = L"MuxerFmp4::Open failed";
        return false;
    }

    zerocap::EncoderConfig ec{};
    ec.codec = codec;
    ec.srcWidth = width;
    ec.srcHeight = height;
    ec.encWidth = vp.EncodedWidth();
    ec.encHeight = vp.EncodedHeight();
    ec.fpsNum = fpsNum;
    ec.fpsDen = fpsDen;
    ec.rateControl = zerocap::RateControlMode::PeakConstrainedVbr;
    ec.preset = zerocap::NvencPreset::P5;
    ec.gopSeconds = 2;
    ec.bFrames = bFrames;
    ec.spatialAq = true;
    ec.temporalAq = true;
    ec.lookaheadFrames = 8;
    ec.splitFrameAuto = true;
    ec.hdr10 = hdr10;

    std::atomic<bool> muxErr{false};
    zerocap::NvencEncoder enc;
    hr = enc.Initialize(device, &vp, ec, [&](zerocap::EncodedPacket&& pkt) {
        if (!muxer.WritePacket(pkt)) {
            muxErr.store(true, std::memory_order_release);
        }
    });
    if (FAILED(hr)) {
        muxer.Finalize();
        vp.Shutdown();
        outSummary = L"NvencEncoder::Initialize failed: " + enc.LastErrorText();
        return false;
    }

    for (uint32_t i = 0; i < numFrames; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(std::max<uint32_t>(1, numFrames));
        const float lum = hdr10 ? (1.0f + 4.0f * (0.5f + 0.5f * std::sinf(t * 6.28318f))) : (0.15f + 0.65f * t);
        const float color[4] = {
            hdr10 ? lum : (0.1f + 0.8f * t),
            hdr10 ? (lum * 0.65f) : (0.2f + 0.5f * std::sinf(t * 3.14159f)),
            hdr10 ? (lum * 0.35f) : (0.85f - 0.6f * t),
            1.0f
        };
        context->ClearRenderTargetView(rtv.Get(), color);

        // Animated moving vertical bar using CopySubresourceRegion? Better: scissor + ClearView if available.
        ComPtr<ID3D11DeviceContext1> ctx1;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&ctx1))) && ctx1) {
            const LONG barX = static_cast<LONG>((static_cast<uint64_t>(i) * 24ULL) % (width - 120));
            D3D11_RECT bar{barX, static_cast<LONG>(height / 4), barX + 120, static_cast<LONG>(height * 3 / 4)};
            const float barCol[4] = {hdr10 ? 12.0f : 0.46f, hdr10 ? 12.0f : 0.73f, hdr10 ? 12.0f : 0.0f, 1.0f};
            ctx1->ClearView(rtv.Get(), barCol, &bar, 1);
        }

        ComPtr<ID3D11Texture2D> encSurf;
        size_t slot = 0;
        int waitedMs = 0;
        do {
            hr = vp.ConvertTexture(
                srcTex.Get(),
                0,
                hdr10 ? zerocap::HdrInputSpace::ScRgbFp16 : zerocap::HdrInputSpace::SdrBgra,
                zerocap::ToneMapMode::None,
                200.0f,
                1000.0f,
                &encSurf,
                &slot);
            if (hr == E_PENDING) {
                Sleep(1);
                ++waitedMs;
            }
        } while (hr == E_PENDING && waitedMs < 2000);
        if (FAILED(hr)) {
            wchar_t buf[128];
            std::swprintf(buf, 128, L"ConvertTexture failed at frame %u (hr=0x%08lX)", i, hr);
            enc.Shutdown();
            muxer.Finalize();
            vp.Shutdown();
            outSummary = buf;
            return false;
        }
        const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L * fpsDen) / fpsNum);
        const int64_t nPts = static_cast<int64_t>((static_cast<long double>(i + 1) * 10000000.0L * fpsDen) / fpsNum);
        hr = enc.SubmitGpuFrame(encSurf.Get(), slot, pts, nPts - pts);
        if (FAILED(hr)) {
            enc.Shutdown();
            muxer.Finalize();
            vp.Shutdown();
            outSummary = L"SubmitGpuFrame failed: " + enc.LastErrorText();
            return false;
        }
    }

    enc.Shutdown();
    const bool finOk = muxer.Finalize();
    vp.Shutdown();

    outFramesMuxed = muxer.FramesWritten();
    outBytes = muxer.BytesWritten();
    outSummary = enc.Summary();
    return finOk && !muxErr.load() && !muxer.HasWriteError() && outFramesMuxed > 0;
}

int RunNvenc1080pTest(const std::wstring& outDir) {
    const auto adapters = zerocap::EnumerateAdapters();
    const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
    if (nvIdx < 0) {
        std::fwprintf(stderr, L"Error: No NVIDIA GPU found.\n");
        return 1;
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx))) {
        std::fwprintf(stderr, L"Error: Failed to create D3D11 device on NVIDIA adapter.\n");
        return 1;
    }

    const auto probe = zerocap::ProbeNvidiaEncoders(dev.Get());
    CreateDirectoryW(outDir.c_str(), nullptr);

    struct TestCase { zerocap::VideoCodec codec; const wchar_t* file; bool supported; };
    const TestCase cases[] = {
        {zerocap::VideoCodec::H264, L"nvenc_test_h264.mp4", probe.h264.supported},
        {zerocap::VideoCodec::Hevc, L"nvenc_test_hevc.mp4", probe.hevc.supported},
        {zerocap::VideoCodec::Av1,  L"nvenc_test_av1.mp4",  probe.av1.supported},
    };

    std::wprintf(L"=== Pure NVIDIA NVENC 1080p60 Self-Test (exact 1920x1080, B-frames=2, AQ, Lookahead) ===\n");
    bool allOk = true;
    for (const auto& tc : cases) {
        if (!tc.supported) {
            std::wprintf(L"  %-5s : SKIPPED (not supported by GPU)\n", zerocap::CodecToString(tc.codec));
            continue;
        }
        const std::wstring outPath = outDir + L"\\" + tc.file;
        uint64_t frames = 0, bytes = 0;
        std::wstring summary;
        const bool ok = GenerateSyntheticClip(dev.Get(), ctx.Get(), outPath, tc.codec, 1920, 1080, 60, 1, 120, false, 2, frames, bytes, summary);
        std::wprintf(L"  %-5s : %s | frames=%llu | size=%.2f MiB | %s | %s\n",
            zerocap::CodecToString(tc.codec),
            ok ? L"PASS" : L"FAIL",
            static_cast<unsigned long long>(frames),
            static_cast<double>(bytes) / (1024.0 * 1024.0),
            outPath.c_str(),
            summary.c_str());
        if (!ok) allOk = false;
    }
    return allOk ? 0 : 1;
}

int RunTrimSelfTest(const std::wstring& outDir) {
    const auto adapters = zerocap::EnumerateAdapters();
    const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
    if (nvIdx < 0) {
        std::fwprintf(stderr, L"Error: No NVIDIA GPU found.\n");
        return 1;
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx))) {
        std::fwprintf(stderr, L"Error: Failed to create D3D11 device.\n");
        return 1;
    }

    CreateDirectoryW(outDir.c_str(), nullptr);
    const std::wstring srcH264 = outDir + L"\\trim_src_h264.mp4";
    uint64_t frames = 0, bytes = 0;
    std::wstring summary;
    std::wprintf(L"=== Trimmer Self-Test (Lossless Keyframe + GPU Smart-Cut) ===\n");
    if (!GenerateSyntheticClip(dev.Get(), ctx.Get(), srcH264, zerocap::VideoCodec::H264, 1920, 1080, 60, 1, 240, false, 2, frames, bytes, summary)) {
        std::fwprintf(stderr, L"  FAIL generating source clip: %s\n", summary.c_str());
        return 1;
    }

    const std::wstring outLossless = outDir + L"\\trim_out_lossless.mp4";
    const auto r1 = zerocap::TrimClipLossless(srcH264, outLossless, 0.75, 3.25, false);
    std::wprintf(L"  Lossless  : %s | %.3f..%.3fs | copied=%llu | %.2f MiB | %.1f ms | %s\n",
        r1.ok ? L"PASS" : L"FAIL",
        r1.actualStartSec, r1.actualEndSec,
        static_cast<unsigned long long>(r1.videoFramesCopied),
        static_cast<double>(r1.bytesWritten) / (1024.0 * 1024.0),
        r1.elapsedMs,
        r1.ok ? outLossless.c_str() : r1.error.c_str());

    const std::wstring outSmart = outDir + L"\\trim_out_smartcut.mp4";
    const auto r2 = zerocap::TrimClipLossless(srcH264, outSmart, 0.75, 3.25, true);
    std::wprintf(L"  Smart-Cut : %s | usedSmart=%s | %.3f..%.3fs | reenc=%llu copied=%llu | %.2f MiB | %.1f ms | %s\n",
        r2.ok ? L"PASS" : L"FAIL",
        r2.usedSmartCut ? L"YES" : L"NO",
        r2.actualStartSec, r2.actualEndSec,
        static_cast<unsigned long long>(r2.videoFramesReencoded),
        static_cast<unsigned long long>(r2.videoFramesCopied),
        static_cast<double>(r2.bytesWritten) / (1024.0 * 1024.0),
        r2.elapsedMs,
        r2.ok ? outSmart.c_str() : r2.error.c_str());

    bool ok = r1.ok && r2.ok;

    // Also test 10-bit HEVC HDR10 clip generation + lossless trim if GPU supports HEVC.
    const auto probe = zerocap::ProbeNvidiaEncoders(dev.Get());
    if (probe.hevc.supported && probe.hevc.supports10Bit) {
        const std::wstring srcHdr = outDir + L"\\trim_src_hevc_hdr10.mp4";
        const bool gHdr = GenerateSyntheticClip(dev.Get(), ctx.Get(), srcHdr, zerocap::VideoCodec::Hevc, 1920, 1080, 60, 1, 240, true, 2, frames, bytes, summary);
        if (gHdr) {
            const std::wstring outHdrTrim = outDir + L"\\trim_out_hevc_hdr10.mp4";
            const auto r3 = zerocap::TrimClipLossless(srcHdr, outHdrTrim, 0.5, 3.0, false);
            std::wprintf(L"  HDR10 HEVC: %s | %.3f..%.3fs | copied=%llu | %.2f MiB | %s\n",
                r3.ok ? L"PASS" : L"FAIL",
                r3.actualStartSec, r3.actualEndSec,
                static_cast<unsigned long long>(r3.videoFramesCopied),
                static_cast<double>(r3.bytesWritten) / (1024.0 * 1024.0),
                r3.ok ? outHdrTrim.c_str() : r3.error.c_str());
            if (!r3.ok) ok = false;
        }
    }

    return ok ? 0 : 1;
}

bool SynthesizeAacFrames(uint32_t numFrames, uint32_t bitrateBps, float freqHz,
                         std::vector<uint8_t>& outAsc,
                         std::vector<std::shared_ptr<std::vector<uint8_t>>>& outPackets) {
    outAsc = {0x11, 0x90};
    outPackets.clear();
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                         nullptr, &outInfo, &acts, &count)) || !acts || count == 0) {
        if (acts) CoTaskMemFree(acts);
        return false;
    }
    ComPtr<IMFActivate> chosen;
    chosen.Attach(acts[0]);
    for (UINT32 i = 1; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);

    ComPtr<IMFTransform> mft;
    if (FAILED(chosen->ActivateObject(IID_PPV_ARGS(&mft))) || !mft) return false;

    ComPtr<IMFMediaType> outMt;
    MFCreateMediaType(&outMt);
    outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    outMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, std::max<uint32_t>(12000u, bitrateBps / 8u));
    outMt->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    outMt->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    if (FAILED(mft->SetOutputType(0, outMt.Get(), 0))) return false;

    ComPtr<IMFMediaType> inMt;
    MFCreateMediaType(&inMt);
    inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    inMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    inMt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    inMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
    if (FAILED(mft->SetInputType(0, inMt.Get(), 0))) return false;

    ComPtr<IMFMediaType> curOut;
    if (SUCCEEDED(mft->GetOutputCurrentType(0, &curOut)) && curOut) {
        UINT32 sz = 0;
        if (SUCCEEDED(curOut->GetBlobSize(MF_MT_USER_DATA, &sz)) && sz >= 14) {
            std::vector<uint8_t> blob(sz);
            if (SUCCEEDED(curOut->GetBlob(MF_MT_USER_DATA, blob.data(), sz, &sz)) && sz >= 14) {
                outAsc.assign(blob.begin() + 12, blob.end());
            }
        }
    }

    MFT_OUTPUT_STREAM_INFO si{};
    mft->GetOutputStreamInfo(0, &si);
    const bool provides = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    const DWORD outCap = std::max<DWORD>(si.cbSize, 4096);

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    outPackets.reserve(numFrames);
    double phase = 0.0;
    const double dPhase = (6.283185307179586 * freqHz) / 48000.0;
    for (uint32_t f = 0; f < numFrames + 2; ++f) {
        ComPtr<IMFMediaBuffer> inBuf;
        MFCreateMemoryBuffer(1024 * 4, &inBuf);
        BYTE* ptr = nullptr;
        inBuf->Lock(&ptr, nullptr, nullptr);
        auto* s16 = reinterpret_cast<int16_t*>(ptr);
        for (int n = 0; n < 1024; ++n) {
            const int16_t v = static_cast<int16_t>(std::lround(std::sin(phase) * 5000.0));
            s16[n * 2] = v;
            s16[n * 2 + 1] = v;
            phase += dPhase;
        }
        inBuf->Unlock();
        inBuf->SetCurrentLength(1024 * 4);

        ComPtr<IMFSample> inSamp;
        MFCreateSample(&inSamp);
        inSamp->AddBuffer(inBuf.Get());
        inSamp->SetSampleTime(static_cast<LONGLONG>((static_cast<uint64_t>(f) * 1024ULL * 10000000ULL) / 48000ULL));
        inSamp->SetSampleDuration(static_cast<LONGLONG>((1024ULL * 10000000ULL) / 48000ULL));
        mft->ProcessInput(0, inSamp.Get(), 0);

        while (true) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            ComPtr<IMFSample> outSamp;
            if (!provides) {
                ComPtr<IMFMediaBuffer> ob;
                MFCreateMemoryBuffer(outCap, &ob);
                MFCreateSample(&outSamp);
                outSamp->AddBuffer(ob.Get());
                odb.pSample = outSamp.Get();
            }
            DWORD status = 0;
            const HRESULT hr = mft->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
                if (odb.pEvents) odb.pEvents->Release();
                break;
            }
            ComPtr<IMFSample> resSamp;
            if (provides) resSamp.Attach(odb.pSample);
            else resSamp = outSamp;
            if (odb.pEvents) odb.pEvents->Release();
            if (resSamp && outPackets.size() < numFrames) {
                ComPtr<IMFMediaBuffer> mb;
                if (SUCCEEDED(resSamp->ConvertToContiguousBuffer(&mb)) && mb) {
                    BYTE* d = nullptr; DWORD len = 0;
                    if (SUCCEEDED(mb->Lock(&d, nullptr, &len)) && len > 0) {
                        outPackets.push_back(std::make_shared<std::vector<uint8_t>>(d, d + len));
                    }
                    mb->Unlock();
                }
            }
        }
    }
    return outPackets.size() >= numFrames;
}

int RunQaSuite(const std::wstring& outDir) {
    CreateDirectoryW(outDir.c_str(), nullptr);
    bool allOk = true;
    std::wprintf(L"=== ZeroCap NVIDIA QA Automated Suite ===\n");

    // 1. HotkeyManager suite (bare F10, repeat suppression, Alt+Shift+F10, Alt+F9/B/M, PTT)
    {
        zerocap::HotkeyManager hk;
        zerocap::HotkeyConfig cfg;
        cfg.pushToTalk = {VK_XBUTTON1, false, false, false, true};
        std::vector<zerocap::HotkeyAction> actions;
        std::vector<bool> pttEvents;
        hk.Register(nullptr, cfg,
            [&](zerocap::HotkeyAction a) { actions.push_back(a); },
            [&](bool p) { pttEvents.push_back(p); });
        // Ignore registration return if desktop lacks raw input in headless mode — test ProcessKeyEvent directly.
        const bool dispOk = (cfg.saveReplay.ToDisplayString() == L"F10") &&
                            (cfg.toggleReplay.ToDisplayString() == L"Alt+Shift+F10") &&
                            (cfg.toggleRecord.ToDisplayString() == L"Alt+F9");
        hk.ProcessKeyEvent(VK_F10, true, false, false, false);
        hk.ProcessKeyEvent(VK_F10, true, false, false, false); // repeat — must NOT re-fire!
        hk.ProcessKeyEvent(VK_F10, false, false, false, false);
        hk.ProcessKeyEvent(VK_F10, true, false, true, true);   // Alt+Shift+F10 -> ToggleReplay
        hk.ProcessKeyEvent(VK_F10, false, false, true, true);
        hk.ProcessKeyEvent(VK_F9, true, false, true, false);   // Alt+F9 -> ToggleRecord
        hk.ProcessKeyEvent(VK_F9, false, false, true, false);
        hk.ProcessKeyEvent('B', true, false, true, false);     // Alt+B -> Bookmark
        hk.ProcessKeyEvent('B', false, false, true, false);
        hk.ProcessKeyEvent('M', true, false, true, false);     // Alt+M -> MuteMic
        hk.ProcessKeyEvent('M', false, false, true, false);
        hk.ProcessKeyEvent(VK_XBUTTON1, true, false, false, false);
        hk.ProcessKeyEvent(VK_XBUTTON1, false, false, false, false);

        const bool seqOk = actions.size() == 5 &&
            actions[0] == zerocap::HotkeyAction::SaveReplay &&
            actions[1] == zerocap::HotkeyAction::ToggleReplay &&
            actions[2] == zerocap::HotkeyAction::ToggleRecord &&
            actions[3] == zerocap::HotkeyAction::Bookmark &&
            actions[4] == zerocap::HotkeyAction::MuteMic;
        const bool pttOk = pttEvents.size() == 2 && pttEvents[0] && !pttEvents[1];
        const bool hkOk = dispOk && seqOk && pttOk;
        std::wprintf(L"  [1] Hotkeys (F10 + repeat + combos + PTT) : %s (disp=%d seq=%d ptt=%d fired=%zu)\n",
            hkOk ? L"PASS" : L"FAIL", dispOk ? 1 : 0, seqOk ? 1 : 0, pttOk ? 1 : 0, actions.size());
        if (!hkOk) allOk = false;
    }

    // 2. 20-minute (1200s) RingBuffer simulation (feed 21 min = 1260s, verify cap at ~1200s, tail save, full save)
    {
        zerocap::RingBuffer rb;
        std::vector<zerocap::AudioTrackConfig> aTracks = {
            {"MasterMix", 48000, 2, 192000, 0, {0x11, 0x90}},
            {"SystemAudio", 48000, 2, 192000, 0, {0x11, 0x90}}
        };
        rb.Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 1200.0, 512ULL * 1024ULL * 1024ULL, false, aTracks, false, 1000.0f, 0.01f);
        auto dummyKey = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x0A, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00});
        auto dummyDelta = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x32, 0x01, 0x00});
        auto dummyAud = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x21, 0x10, 0x04, 0x60});
        // Feed 1260s in 2s GOPs (630 GOPs)
        for (int g = 0; g < 630; ++g) {
            const int64_t gPts = static_cast<int64_t>(g) * 20000000LL;
            zerocap::EncodedPacket kp;
            kp.data = dummyKey; kp.pts100ns = gPts; kp.dts100ns = gPts; kp.duration100ns = 10000000LL; kp.isKeyFrame = true;
            rb.PushVideoPacket(std::move(kp));
            zerocap::EncodedPacket dp;
            dp.data = dummyDelta; dp.pts100ns = gPts + 10000000LL; dp.dts100ns = gPts + 10000000LL; dp.duration100ns = 10000000LL; dp.isKeyFrame = false;
            rb.PushVideoPacket(std::move(dp));
            for (uint32_t t = 0; t < 2; ++t) {
                zerocap::EncodedAudioPacket ap;
                ap.trackIndex = t; ap.data = dummyAud; ap.pts100ns = gPts; ap.durationSamples = 1024;
                rb.PushAudioPacket(std::move(ap));
            }
            if (g == 100 || g == 400 || g == 620) rb.AddChapter(gPts, "Highlight");
        }
        const double dur = rb.BufferedDurationSeconds();
        const bool rbOk = (dur >= 1190.0 && dur <= 1205.0);
        std::wprintf(L"  [2] 20-Min RingBuffer (21m fed -> evicted): %s (buffered=%.1fs / 1200.0s, ram=%.2f MiB)\n",
            rbOk ? L"PASS" : L"FAIL", dur, static_cast<double>(rb.TotalRamBytes()) / (1024.0 * 1024.0));
        if (!rbOk) allOk = false;
    }

    // 3. Large ~40s (2400-frame) 1080p60 CBR 20 Mbps NVENC AV1 + 2 real AAC tracks Replay via RingBuffer::SaveReplay
    {
        const auto adapters = zerocap::EnumerateAdapters();
        const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
        if (nvIdx < 0) {
            std::wprintf(L"  [3] Large 40s AV1 Replay Generation       : FAIL (no NVIDIA GPU)\n");
            allOk = false;
        } else {
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            HRESULT hr = zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx);
            zerocap::VideoProcessor vp;
            if (SUCCEEDED(hr)) {
                hr = vp.InitializeEx(dev.Get(), ctx.Get(), 1920, 1080, 1920, 1080, 60, 1, zerocap::VideoOutputFormat::Nv12);
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> srcTex;
            ComPtr<ID3D11RenderTargetView> rtv;
            if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&td, nullptr, &srcTex);
            if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

            std::vector<uint8_t> asc0, asc1;
            std::vector<std::shared_ptr<std::vector<uint8_t>>> aPkts0, aPkts1;
            const uint32_t aFrames = static_cast<uint32_t>((40ULL * 48000ULL) / 1024ULL);
            const bool aacOk = SynthesizeAacFrames(aFrames, 192000, 440.0f, asc0, aPkts0) &&
                               SynthesizeAacFrames(aFrames, 192000, 660.0f, asc1, aPkts1);

            std::vector<zerocap::AudioTrackConfig> aCfgs = {
                {"MasterMix", 48000, 2, 192000, 0, asc0},
                {"SystemAudio", 48000, 2, 192000, 0, asc1}
            };
            zerocap::RingBuffer rb;
            rb.Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 1200.0, 1024ULL * 1024ULL * 1024ULL, false, aCfgs, false, 1000.0f, 0.01f);

            const std::wstring diskCacheDir = outDir + L"\\qa_ssd_cache_tmp";
            auto rbDisk = std::make_unique<zerocap::RingBuffer>();
            rbDisk->SetStorageMode(zerocap::ReplayStorageMode::Disk, diskCacheDir, 512ULL * 1024ULL * 1024ULL);
            rbDisk->Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 1200.0, 128ULL * 1024ULL * 1024ULL, false, aCfgs, false, 1000.0f, 0.01f);

            zerocap::EncoderConfig ec{};
            ec.codec = zerocap::VideoCodec::Av1;
            ec.srcWidth = 1920; ec.srcHeight = 1080;
            ec.encWidth = 1920; ec.encHeight = 1080;
            ec.fpsNum = 60; ec.fpsDen = 1;
            ec.rateControl = zerocap::RateControlMode::Cbr;
            ec.bitrateKbps = 20000;
            ec.preset = zerocap::NvencPreset::P4;
            ec.gopSeconds = 2;
            ec.bFrames = 2;
            ec.spatialAq = true;
            ec.temporalAq = true;
            ec.lookaheadFrames = 8;

            size_t nextAudioIdx = 0;
            auto pushAudioUpTo = [&](int64_t limitPts) {
                while (nextAudioIdx < aPkts0.size()) {
                    const int64_t apts = static_cast<int64_t>((static_cast<uint64_t>(nextAudioIdx) * 1024ULL * 10000000ULL) / 48000ULL);
                    if (apts > limitPts) break;
                    zerocap::EncodedAudioPacket p0; p0.trackIndex = 0; p0.data = aPkts0[nextAudioIdx]; p0.pts100ns = apts; p0.durationSamples = 1024;
                    zerocap::EncodedAudioPacket dp0 = p0;
                    rb.PushAudioPacket(std::move(p0));
                    rbDisk->PushAudioPacket(std::move(dp0));
                    zerocap::EncodedAudioPacket p1; p1.trackIndex = 1; p1.data = aPkts1[nextAudioIdx]; p1.pts100ns = apts; p1.durationSamples = 1024;
                    zerocap::EncodedAudioPacket dp1 = p1;
                    rb.PushAudioPacket(std::move(p1));
                    rbDisk->PushAudioPacket(std::move(dp1));
                    ++nextAudioIdx;
                }
            };

            zerocap::NvencEncoder enc;
            if (SUCCEEDED(hr) && aacOk) {
                hr = enc.Initialize(dev.Get(), &vp, ec, [&](zerocap::EncodedPacket&& pkt) {
                    pushAudioUpTo(pkt.pts100ns);
                    zerocap::EncodedPacket dcp = pkt;
                    rb.PushVideoPacket(std::move(pkt));
                    rbDisk->PushVideoPacket(std::move(dcp));
                });
            }
            if (SUCCEEDED(hr) && aacOk) {
                for (uint32_t i = 0; i < 2400; ++i) {
                    const float t = static_cast<float>(i) / 2400.0f;
                    const float col[4] = {0.15f + 0.7f * (0.5f + 0.5f * std::sinf(t * 25.0f)),
                                          0.25f + 0.5f * (0.5f + 0.5f * std::cosf(t * 17.0f)),
                                          0.45f, 1.0f};
                    ctx->ClearRenderTargetView(rtv.Get(), col);
                    ComPtr<ID3D11DeviceContext1> ctx1;
                    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1))) && ctx1) {
                        const LONG bx = static_cast<LONG>((static_cast<uint64_t>(i) * 32ULL) % (1920 - 160));
                        D3D11_RECT bar{bx, 240, bx + 160, 840};
                        const float bc[4] = {0.46f, 0.73f, 0.0f, 1.0f};
                        ctx1->ClearView(rtv.Get(), bc, &bar, 1);
                    }
                    ComPtr<ID3D11Texture2D> surf;
                    size_t slot = 0;
                    int waited = 0;
                    do {
                        hr = vp.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra,
                                               zerocap::ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot);
                        if (hr == E_PENDING) { Sleep(1); ++waited; }
                    } while (hr == E_PENDING && waited < 2000);
                    if (FAILED(hr)) break;
                    const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L) / 60.0L);
                    const int64_t nPts = static_cast<int64_t>((static_cast<long double>(i + 1) * 10000000.0L) / 60.0L);
                    enc.SubmitGpuFrame(surf.Get(), slot, pts, nPts - pts);
                }
                enc.Shutdown();

                pushAudioUpTo(INT64_MAX);
                rbDisk->AddChapter(100000000LL, "DiskHighlight");
                rbDisk->FlushPendingDiskWrites();
            }
            vp.Shutdown();

            const std::wstring largePath = outDir + L"\\qa_large_replay_av1.mp4";
            const auto sr = rb.SaveReplay(largePath, 0.0);
            const std::wstring tailPath = outDir + L"\\qa_tail10_replay_av1.mp4";
            const auto srt = rb.SaveReplay(tailPath, 10.0);
            const bool lgOk = SUCCEEDED(hr) && aacOk && sr.ok && sr.firstFrameIsKey &&
                              sr.framesWritten == 2400 && sr.audioTracks == 2 &&
                              sr.bytesWritten >= (1ULL * 1024ULL * 1024ULL) && srt.ok && srt.firstFrameIsKey;
            std::wprintf(L"  [3] Large 40s AV1+2xAAC Replay (RAM Buf)  : %s (frames=%llu, tracks=%zu, size=%.2f MiB, tail=%llu)\n",
                lgOk ? L"PASS" : L"FAIL",
                static_cast<unsigned long long>(sr.framesWritten),
                sr.audioTracks,
                static_cast<double>(sr.bytesWritten) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(srt.framesWritten));
            if (!lgOk) allOk = false;

            // [3b] Optional SSD Disk Replay Buffer verification (single rolling FILE_ATTRIBUTE_TEMPORARY ring + wrap-around + cleanup)
            const uint64_t diskBytesUsed = rbDisk->TotalDiskBytes();
            const uint64_t diskModeRamUsed = rbDisk->TotalRamBytes();
            const std::wstring diskFullPath = outDir + L"\\qa_disk_replay_av1.mp4";
            const auto dsr = rbDisk->SaveReplay(diskFullPath, 0.0);
            const std::wstring diskTailPath = outDir + L"\\qa_disk_tail10_av1.mp4";
            const auto dsrt = rbDisk->SaveReplay(diskTailPath, 10.0);
            const auto diskChaps = zerocap::ReadMp4Chapters(diskFullPath);

            auto countSegFiles = [&](const std::wstring& dir) -> size_t {
                size_t cnt = 0;
                const wchar_t* pats[] = { L"\\zc_ring_*.zcring", L"\\zc_seg_*.zcseg" };
                for (const wchar_t* pat : pats) {
                    WIN32_FIND_DATAW fd{};
                    HANDLE hf = FindFirstFileW((dir + pat).c_str(), &fd);
                    if (hf != INVALID_HANDLE_VALUE) {
                        do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ++cnt; } while (FindNextFileW(hf, &fd));
                        FindClose(hf);
                    }
                }
                return cnt;
            };
            const size_t activeRingFiles = countSegFiles(diskCacheDir);
            rbDisk.reset(); // Must close FILE_FLAG_DELETE_ON_CLOSE handle and delete the ring file automatically!

            const size_t leftoversAfterDtor = countSegFiles(diskCacheDir);
            // Also verify CleanupStaleDiskCache removes orphaned ring AND legacy segment files
            const std::wstring orphanSeg = diskCacheDir + L"\\zc_seg_99999_1_00000001.zcseg";
            const std::wstring orphanRing = diskCacheDir + L"\\zc_ring_99999_1.zcring";
            HANDLE ho1 = CreateFileW(orphanSeg.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (ho1 != INVALID_HANDLE_VALUE) CloseHandle(ho1);
            HANDLE ho2 = CreateFileW(orphanRing.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (ho2 != INVALID_HANDLE_VALUE) CloseHandle(ho2);
            zerocap::RingBuffer::CleanupStaleDiskCache(diskCacheDir);
            const size_t leftoversAfterClean = countSegFiles(diskCacheDir);
            RemoveDirectoryW(diskCacheDir.c_str());

            // Also verify Disk mode window eviction AND circular wrap-around past 32 MiB soft target
            bool diskEvictOk = false;
            size_t wrapRingFiles = 0;
            size_t wrapLeftovers = 0;
            uint64_t wrapSavedFrames = 0;
            {
                const std::wstring evDir = outDir + L"\\qa_ssd_evict_tmp";
                const std::wstring evOut = outDir + L"\\qa_ssd_wrap_check.mp4";
                zerocap::RingBuffer rbEv;
                rbEv.SetStorageMode(zerocap::ReplayStorageMode::Disk, evDir, 128ULL * 1024ULL * 1024ULL);
                rbEv.Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 10.0, 64ULL * 1024ULL * 1024ULL, false, {}, false, 1000.0f, 0.01f);
                // 48 GOPs * ~1 MiB each = ~48 MiB written (> 32 MiB wrapTarget) into a 10s rolling window!
                std::vector<uint8_t> bigKey(1024ULL * 1024ULL, 0x32);
                bigKey[0] = 0x0A; bigKey[1] = 0x05; bigKey[2] = 0x00; bigKey[3] = 0x00; bigKey[4] = 0x00;
                auto dk = std::make_shared<const std::vector<uint8_t>>(std::move(bigKey));
                auto dd = std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{0x32, 0x01, 0x00});
                for (int g = 0; g < 48; ++g) {
                    const int64_t gPts = static_cast<int64_t>(g) * 20000000LL;
                    zerocap::EncodedPacket kp; kp.data = dk; kp.pts100ns = gPts; kp.dts100ns = gPts; kp.duration100ns = 10000000LL; kp.isKeyFrame = true;
                    rbEv.PushVideoPacket(std::move(kp));
                    zerocap::EncodedPacket dp; dp.data = dd; dp.pts100ns = gPts + 10000000LL; dp.dts100ns = gPts + 10000000LL; dp.duration100ns = 10000000LL; dp.isKeyFrame = false;
                    rbEv.PushVideoPacket(std::move(dp));
                }
                rbEv.FlushPendingDiskWrites();
                wrapRingFiles = countSegFiles(evDir);
                const double evDur = rbEv.BufferedDurationSeconds();
                const auto wsr = rbEv.SaveReplay(evOut, 0.0);
                wrapSavedFrames = wsr.framesWritten;
                diskEvictOk = (evDur >= 7.5 && evDur <= 12.5) && (rbEv.TotalDiskBytes() > 0) &&
                              (wrapRingFiles == 1) && wsr.ok && wsr.firstFrameIsKey && wsr.framesWritten >= 8;
                rbEv.Shutdown();
                wrapLeftovers = countSegFiles(evDir);
                RemoveDirectoryW(evDir.c_str());
                DeleteFileW(evOut.c_str());
            }

            const bool diskOk = SUCCEEDED(hr) && aacOk && diskEvictOk &&
                                activeRingFiles == 1 && wrapLeftovers == 0 &&
                                diskBytesUsed >= (1ULL * 1024ULL * 1024ULL) &&
                                diskModeRamUsed < (diskBytesUsed / 2) &&
                                dsr.ok && dsr.firstFrameIsKey && dsr.framesWritten == 2400 && dsr.audioTracks == 2 &&
                                dsrt.ok && dsrt.firstFrameIsKey && dsrt.framesWritten >= 480 && dsrt.framesWritten <= 900 &&
                                !diskChaps.empty() && leftoversAfterDtor == 0 && leftoversAfterClean == 0;
            std::wprintf(L"  [3b] SSD Ring File (40s+Wrap+TempCache)   : %s (ringFiles=%zu/%zu, disk=%.2f MiB, ram=%.2f MiB, frames=%llu, tail=%llu, wrapF=%llu, ch=%zu, leaks=%zu)\n",
                diskOk ? L"PASS" : L"FAIL",
                activeRingFiles,
                wrapRingFiles,
                static_cast<double>(diskBytesUsed) / (1024.0 * 1024.0),
                static_cast<double>(diskModeRamUsed) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(dsr.framesWritten),
                static_cast<unsigned long long>(dsrt.framesWritten),
                static_cast<unsigned long long>(wrapSavedFrames),
                diskChaps.size(),
                leftoversAfterDtor + leftoversAfterClean + wrapLeftovers);
            if (!diskOk) allOk = false;

            // [3c] Variable-FPS / Dropped-Frame A/V Sync + Audio elst Offset Alignment verification
            {
                const std::wstring vfrPath = outDir + L"\\qa_vfr_sync_check.mp4";
                zerocap::AudioTrackConfig aCfg;
                aCfg.name = "SyncAudio";
                aCfg.sampleRate = 48000;
                aCfg.channels = 2;
                aCfg.bitrateBps = 192000;
                aCfg.primingSamples = 1024;
                aCfg.audioSpecificConfig = {0x11, 0x90};

                zerocap::MuxerFmp4 vfrMux;
                vfrMux.SetHybridFlatMoov(true);
                vfrMux.SetBatchWriteMode(true);
                bool openOk = vfrMux.Open(vfrPath, zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 2.0, {aCfg}, false, 1920, 1080);

                auto kData = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x0A, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00});
                auto dData = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x32, 0x01, 0x00});
                auto aData = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x21, 0x10, 0x04, 0x60, 0x8C, 0x1C});

                // Simulate wildly varying FPS: 60 FPS -> 500ms hitch -> 20 FPS -> 120 FPS -> 350ms hitch -> 60 FPS
                // Video starts at PTS=50ms while audio starts at PTS=120ms (+70ms empty edit in elst).
                std::vector<int64_t> videoPts;
                int64_t curPts = 500000LL; // 50 ms
                for (int i = 0; i < 30; ++i) { videoPts.push_back(curPts); curPts += 166667LL; }   // 0.50s @ 60fps
                curPts += 5000000LL;                                                                // +0.50s hitch!
                for (int i = 0; i < 20; ++i) { videoPts.push_back(curPts); curPts += 500000LL; }   // 1.00s @ 20fps
                for (int i = 0; i < 60; ++i) { videoPts.push_back(curPts); curPts += 83333LL; }    // 0.50s @ 120fps
                curPts += 3500000LL;                                                                // +0.35s hitch!
                for (int i = 0; i < 60; ++i) { videoPts.push_back(curPts); curPts += 166667LL; }   // 1.00s @ 60fps
                const double expectedVidDurSec = static_cast<double>(curPts - videoPts.front()) / 10000000.0;

                // Push pre-video stale audio (PTS=0ms) + late-starting audio (PTS=120ms -> end)
                if (openOk) {
                    for (size_t i = 0; i < videoPts.size(); ++i) {
                        zerocap::EncodedPacket vpkt;
                        vpkt.data = (i == 0 || (i % 60) == 0) ? kData : dData;
                        vpkt.pts100ns = videoPts[i];
                        vpkt.dts100ns = videoPts[i];
                        // Deliberately pass WRONG nominal duration (1/60s) to prove lookbehind computes exact DTS deltas!
                        vpkt.duration100ns = 166667LL;
                        vpkt.isKeyFrame = (i == 0 || (i % 60) == 0);
                        vfrMux.WritePacket(vpkt);
                    }
                    // Audio starting at 120ms (+70ms after first video frame)
                    for (int k = 0; k < 180; ++k) {
                        zerocap::EncodedAudioPacket ap;
                        ap.trackIndex = 0;
                        ap.data = aData;
                        ap.pts100ns = 1200000LL + static_cast<int64_t>((static_cast<uint64_t>(k) * 1024ULL * 10000000ULL) / 48000ULL);
                        ap.durationSamples = 1024;
                        vfrMux.WriteAudioPacket(ap);
                    }
                }
                const bool finOk = openOk && vfrMux.Finalize();
                zerocap::DemuxedVideoTrack dt;
                std::wstring dErr;
                const bool demuxOk = finOk && zerocap::DemuxMp4VideoTrack(vfrPath, dt, dErr);
                const double errMs = std::fabs(dt.durationSec - expectedVidDurSec) * 1000.0;
                const bool vfrOk = demuxOk && (dt.samples.size() == videoPts.size()) && (errMs < 25.0);
                std::wprintf(L"  [3c] Variable-FPS & Hitch A/V Sync Timing : %s (frames=%zu, dur=%.3fs vs %.3fs, err=%.1f ms)\n",
                    vfrOk ? L"PASS" : L"FAIL", dt.samples.size(), dt.durationSec, expectedVidDurSec, errMs);
                if (!vfrOk) allOk = false;
            }

            // [3d] >32-Fragment (80s) Long Replay Save + Back-to-Back resetOnSave SSD Recovery Test
            {
                const std::wstring longDir = outDir + L"\\qa_ssd_long_tmp";
                const std::wstring longOut1 = outDir + L"\\qa_long_80s_replay.mp4";
                const std::wstring longOut2 = outDir + L"\\qa_reset_second_save.mp4";
                zerocap::RingBuffer rbLong;
                rbLong.SetStorageMode(zerocap::ReplayStorageMode::Disk, longDir, 512ULL * 1024ULL * 1024ULL);
                rbLong.Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 120.0, 64ULL * 1024ULL * 1024ULL,
                                 true /* resetOnSave */, {}, false, 1000.0f, 0.01f);
                rbLong.SetHybridFlatMoov(true);

                auto kData = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(4096), static_cast<uint8_t>(0x0A));
                auto dData = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(1024), static_cast<uint8_t>(0x32));
                // 40 GOPs * 2 seconds = 80 seconds (40 fragments > old 32-fragment hard failure limit!)
                for (int g = 0; g < 40; ++g) {
                    const int64_t basePts = static_cast<int64_t>(g) * 20000000LL;
                    for (int f = 0; f < 4; ++f) {
                        zerocap::EncodedPacket p;
                        p.data = (f == 0) ? kData : dData;
                        p.pts100ns = basePts + static_cast<int64_t>(f) * 5000000LL;
                        p.dts100ns = p.pts100ns;
                        p.duration100ns = 5000000LL;
                        p.isKeyFrame = (f == 0);
                        rbLong.PushVideoPacket(std::move(p));
                    }
                }
                rbLong.FlushPendingDiskWrites();
                const uint64_t ramBeforeSave = rbLong.TotalRamBytes();
                const auto sr1 = rbLong.SaveReplay(longOut1, 0.0);

                // Immediately push orphaned non-keyframes followed by a fresh keyframe GOP (post-resetOnSave)
                for (int f = 0; f < 3; ++f) {
                    zerocap::EncodedPacket orphan;
                    orphan.data = dData;
                    orphan.pts100ns = 800000000LL + static_cast<int64_t>(f) * 5000000LL;
                    orphan.dts100ns = orphan.pts100ns;
                    orphan.duration100ns = 5000000LL;
                    orphan.isKeyFrame = false;
                    rbLong.PushVideoPacket(std::move(orphan));
                }
                for (int f = 0; f < 4; ++f) {
                    zerocap::EncodedPacket fresh;
                    fresh.data = (f == 0) ? kData : dData;
                    fresh.pts100ns = 820000000LL + static_cast<int64_t>(f) * 5000000LL;
                    fresh.dts100ns = fresh.pts100ns;
                    fresh.duration100ns = 5000000LL;
                    fresh.isKeyFrame = (f == 0);
                    rbLong.PushVideoPacket(std::move(fresh));
                }
                rbLong.FlushPendingDiskWrites();
                const auto sr2 = rbLong.SaveReplay(longOut2, 0.0);
                rbLong.Shutdown();
                RemoveDirectoryW(longDir.c_str());

                const bool longOk = sr1.ok && sr1.firstFrameIsKey && sr1.framesWritten == 160 &&
                                    sr2.ok && sr2.firstFrameIsKey && sr2.framesWritten == 4 &&
                                    ramBeforeSave < (24ULL * 1024ULL * 1024ULL);
                std::wprintf(L"  [3d] 80s (>32-Frag) & resetOnSave SSD Save: %s (save1=%llu, save2=%llu, ram=%.2f MiB)\n",
                    longOk ? L"PASS" : L"FAIL",
                    static_cast<unsigned long long>(sr1.framesWritten),
                    static_cast<unsigned long long>(sr2.framesWritten),
                    static_cast<double>(ramBeforeSave) / (1024.0 * 1024.0));
                if (!longOk) allOk = false;
            }

            // [3e] Single-GOP Smart-Cut Audio Preservation + Capture DSP Zero-Click/Zero-Buzz Regression
            {
                const std::wstring singleGopOut = outDir + L"\\qa_single_gop_smartcut.mp4";
                // Trim strictly inside the first 2.0s GOP (0.40s .. 1.40s) of qa_disk_replay_av1.mp4 (2s GOP, 2 AAC tracks)
                const auto scRes = zerocap::TrimClipLossless(diskFullPath, singleGopOut, 0.40, 1.40, true);
                const bool scOk = scRes.ok && scRes.usedSmartCut && scRes.videoFramesReencoded >= 50 &&
                                  scRes.videoFramesCopied == 0 && scRes.audioTracksCopied == 2;

                // Capture DSP Studio Click-Free / Stereo-Linked Limiter / Smooth Mono-Auto-Solo / Peak-Hold Check
                zerocap::TrackDspProcessor micDsp;
                micDsp.Reset(48000);
                zerocap::TrackDspConfig dcfg{};
                dcfg.monoDownmix = true;
                dcfg.highPass80Hz = true;
                dcfg.noiseGateEnabled = true;
                dcfg.gateThresholdDb = -40.0f;
                dcfg.compressorEnabled = true;
                micDsp.SetConfig(dcfg);

                // Feed 1.0s mono-left 1 kHz tone (tests smooth auto-solo RMS envelope without per-sample zero-crossing buzz!)
                std::vector<int16_t> pcm(480 * 2, 0);
                float maxStepJump = 0.0f;
                int16_t prevL = 0;
                for (int blk = 0; blk < 100; ++blk) {
                    for (int n = 0; n < 480; ++n) {
                        const double t = static_cast<double>(blk * 480 + n) / 48000.0;
                        const int16_t s = static_cast<int16_t>(std::lround(std::sin(2.0 * 3.1415926535 * 1000.0 * t) * 20000.0));
                        pcm[n * 2] = s;
                        pcm[n * 2 + 1] = 0; // Left-only XLR mic input
                    }
                    micDsp.ProcessStereoInPlace(pcm.data(), 480);
                    if (blk >= 30) {
                        for (int n = 0; n < 480; ++n) {
                            const float d = std::fabs(static_cast<float>(pcm[n * 2]) - static_cast<float>(prevL)) / 32768.0f;
                            if (d > maxStepJump) maxStepJump = d;
                            prevL = pcm[n * 2];
                        }
                    } else {
                        prevL = pcm[479 * 2];
                    }
                }
                const float peakHold = micDsp.ConsumePeakDb();
                // Stereo-linked MasterMixLimiter check: asymmetric L=+1.8x FS / R=+0.4x FS must maintain exact L/R gain ratio!
                zerocap::MasterMixLimiter mlim;
                mlim.Reset();
                int16_t oL = 0, oR = 0;
                for (int n = 0; n < 240; ++n) mlim.ProcessStereo(58982, 13107, oL, oR);
                const float lrRatio = (oR != 0) ? (static_cast<float>(oL) / static_cast<float>(oR)) : 0.0f;
                const bool dspOk = (maxStepJump < 0.16f) && (peakHold > -12.0f) &&
                                   (lrRatio > 4.2f && lrRatio < 4.8f); // 1.8 / 0.4 = 4.5 preserved!
                const bool ok3e = scOk && dspOk;
                std::wprintf(L"  [3e] Single-GOP Smart-Cut & DSP Click QA  : %s (reenc=%llu copy=%llu aud=%zu, step=%.3f, pk=%.1fdB, LR=%.2f)\n",
                    ok3e ? L"PASS" : L"FAIL",
                    static_cast<unsigned long long>(scRes.videoFramesReencoded),
                    static_cast<unsigned long long>(scRes.videoFramesCopied),
                    scRes.audioTracksCopied, maxStepJump, peakHold, lrRatio);
                if (!ok3e) allOk = false;
            }

            // [3f] Discord Export Upfront Feasibility Guard check (blocks impossible durations before encoding!)
            {
                const auto badLong = zerocap::EvaluateDiscordExportFeasibility(738.0, true, 9.95);
                const auto okShort = zerocap::EvaluateDiscordExportFeasibility(30.0, true, 9.95);
                const auto okBig = zerocap::EvaluateDiscordExportFeasibility(738.0, true, 100.0);
                const bool fOk = !badLong.canFit && !badLong.reason.empty() &&
                                 okShort.canFit && okShort.estVideoKbps > 1500 &&
                                 okBig.canFit && okBig.estVideoKbps > 500;
                std::wprintf(L"  [3f] Discord Upfront Feasibility Guard    : %s (12m@10MB=%s, 30s@10MB=%u kbps, 12m@100MB=%u kbps)\n",
                    fOk ? L"PASS" : L"FAIL",
                    badLong.canFit ? L"ALLOW" : L"BLOCKED",
                    okShort.estVideoKbps, okBig.estVideoKbps);
                if (!fOk) allOk = false;
            }

            // [3g] Settings Audit (Audio Tracks, PTT Gate, LALT PTT, MaxFrame Self-Ignore)
            {
                zerocap::AudioRoutingParams p1{};
                p1.audioMaster = true; p1.audioSystem = true; p1.audioMic = false;
                p1.audioSystemId = L"{test-render-id}";
                const auto t1 = zerocap::BuildAudioTrackSpecsFromRouting(p1);
                const bool c1 = (t1.size() == 2 && t1[0].mode == zerocap::AudioTrackMode::MasterMix &&
                                 t1[1].mode == zerocap::AudioTrackMode::SystemLoopback &&
                                 t1[1].systemDeviceId == L"{test-render-id}");

                zerocap::AudioRoutingParams p2{};
                p2.audioMaster = true; p2.audioSystem = false; p2.audioMic = false;
                const auto t2 = zerocap::BuildAudioTrackSpecsFromRouting(p2);
                const bool c2 = t2.empty();

                zerocap::AudioRoutingParams p3{};
                p3.audioMaster = true; p3.audioSystem = true; p3.audioMic = true; p3.excludeExe = L"discord.exe";
                const auto t3 = zerocap::BuildAudioTrackSpecsFromRouting(p3);
                const bool c3 = (t3.size() == 3 &&
                                 t3[0].mode == zerocap::AudioTrackMode::MasterMix &&
                                 t3[1].mode == zerocap::AudioTrackMode::ProcessExclude &&
                                 t3[2].mode == zerocap::AudioTrackMode::Microphone);

                zerocap::AudioRoutingParams p4{};
                p4.audioMaster = false; p4.audioSystem = false; p4.audioMic = true;
                const auto t4 = zerocap::BuildAudioTrackSpecsFromRouting(p4);
                const bool c4 = (t4.size() == 1 && t4[0].mode == zerocap::AudioTrackMode::Microphone);

                zerocap::TrackDspProcessor pttDsp;
                pttDsp.Reset(48000);
                zerocap::TrackDspConfig pc{};
                pc.pushToTalk = true;
                pc.highPass80Hz = false;
                pc.compressorEnabled = false;
                pttDsp.SetConfig(pc);
                pttDsp.SetPttActive(false);
                std::vector<int16_t> closedBuf(480 * 2, 10000);
                for (int b = 0; b < 8; ++b) pttDsp.ProcessStereoInPlace(closedBuf.data(), 480);
                double closedSq = 0.0;
                for (int16_t s : closedBuf) { const double v = s / 32768.0; closedSq += v * v; }
                const double closedRms = std::sqrt(closedSq / closedBuf.size());

                pttDsp.SetPttActive(true);
                std::vector<int16_t> openBuf(480 * 2, 10000);
                for (int b = 0; b < 8; ++b) pttDsp.ProcessStereoInPlace(openBuf.data(), 480);
                double openSq = 0.0;
                for (int16_t s : openBuf) { const double v = s / 32768.0; openSq += v * v; }
                const double openRms = std::sqrt(openSq / openBuf.size());

                // Verify Left Alt modifier PTT works in HotkeyManager
                int pttEvents = 0; bool lastPtt = false;
                zerocap::HotkeyManager hm;
                zerocap::HotkeyConfig hc{};
                hc.pushToTalk = {VK_LMENU, false, false, false, true};
                hm.Register(nullptr, hc, nullptr, [&](bool down) { ++pttEvents; lastPtt = down; });
                hm.ProcessKeyEvent(VK_LMENU, true, false, true, false);
                const bool laltDownOk = (pttEvents == 1 && lastPtt);
                hm.ProcessKeyEvent(VK_LMENU, false, false, false, false);
                const bool laltUpOk = (pttEvents == 2 && !lastPtt);

                const bool ignoreOk = zerocap::IsIgnoredGameExe(L"MaxFrame.exe") &&
                                      zerocap::IsIgnoredGameExe(L"maxframe_cli.exe") &&
                                      !zerocap::IsIgnoredGameExe(L"r5apex.exe");

                // Live endpoint-specific WASAPI loopback sanity test on default render endpoint
                uint64_t liveLoopPkts = 0;
                bool loopInitOk = false;
                {
                    zerocap::AudioEngine loopEng;
                    zerocap::AudioTrackSpec ls{};
                    ls.mode = zerocap::AudioTrackMode::SystemLoopback;
                    ls.name = L"SystemAudio";
                    ls.aacBitrateBps = 192000;
                    ls.codec = zerocap::AudioCodec::AacLc;
                    std::vector<zerocap::AudioTrackInfo> infos;
                    LARGE_INTEGER qNow{};
                    QueryPerformanceCounter(&qNow);
                    const HRESULT ihr = loopEng.Initialize({ls}, qNow.QuadPart, [](zerocap::EncodedAudioPacket&&) {}, infos);
                    if (SUCCEEDED(ihr) && SUCCEEDED(loopEng.Start())) {
                        Sleep(350);
                        liveLoopPkts = loopEng.TrackPacketsEncoded(0);
                        loopInitOk = (liveLoopPkts >= 10);
                    }
                    loopEng.Stop();
                }

                const bool ok3g = c1 && c2 && c3 && c4 && (closedRms < 0.005) && (openRms > 0.15) &&
                                  laltDownOk && laltUpOk && ignoreOk && loopInitOk;
                std::wprintf(L"  [3g] Settings Audit & Loopback Endpoint   : %s (t=%d/%d/%d/%d, ptt=%.4f/%.3f, lalt=%d/%d, ign=%d, loopPkts=%llu)\n",
                    ok3g ? L"PASS" : L"FAIL", c1, c2, c3, c4, closedRms, openRms, laltDownOk, laltUpOk, ignoreOk,
                    static_cast<unsigned long long>(liveLoopPkts));
                if (!ok3g) allOk = false;
            }

            // [3h] Low-RAM Pure-ASIC SSD Replay Footprint (runs in a clean child process so [3e] CUDA/NVDEC
            // doesn't pollute PrivateUsage, proving real-world MaxFrame SSD Replay RAM < 200 MB!)
            {
                wchar_t selfExe[MAX_PATH]{};
                GetModuleFileNameW(nullptr, selfExe, MAX_PATH);
                std::wstring cmdLine = L"\"" + std::wstring(selfExe) + L"\" --test-lowram-ssd --out-dir \"" + outDir + L"\"";
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                PROCESS_INFORMATION pi{};
                bool childOk = false;
                if (CreateProcessW(selfExe, cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                    WaitForSingleObject(pi.hProcess, 30000);
                    DWORD childEc = 1;
                    GetExitCodeProcess(pi.hProcess, &childEc);
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                    childOk = (childEc == 0);
                }
                std::wprintf(L"  [3h] Low-RAM SSD Replay (Pure ASIC 1P)    : %s (isolated process)\n",
                    childOk ? L"PASS" : L"FAIL");
                if (!childOk) allOk = false;
            }
        }
    }

    // 4. Path-traversal rejection check
    {
        auto validName = [](const std::wstring& n) -> bool {
            if (n.empty() || n.size() > 240) return false;
            return n.find(L"..") == std::wstring::npos &&
                   n.find(L'\\') == std::wstring::npos &&
                   n.find(L'/') == std::wstring::npos &&
                   n.find(L':') == std::wstring::npos;
        };
        const bool secOk = !validName(L"") && !validName(L"..\\secret.mp4") &&
                           !validName(L"a/b.mp4") && !validName(L"C:\\x.mp4") &&
                           validName(L"Replay_20261220_231148.mp4");
        std::wprintf(L"  [4] Clip Basename Path-Traversal Guard    : %s\n", secOk ? L"PASS" : L"FAIL");
        if (!secOk) allOk = false;
    }

    // 5. Game Detector (EAC-Safe known-game recognition, zero DLL injection)
    {
        const bool apexOk = zerocap::IsKnownGameExe(L"r5apex.exe") &&
                            zerocap::IsKnownGameExe(L"r5apex_dx12.exe") &&
                            zerocap::IsKnownGameExe(L"VALORANT-Win64-Shipping.exe") &&
                            !zerocap::IsKnownGameExe(L"chrome.exe") &&
                            !zerocap::IsKnownGameExe(L"ZeroCap.exe");
        const auto active = zerocap::DetectActiveGame();
        std::wprintf(L"  [5] Game Detector (Apex/EAC-Safe WGC)     : %s (active=%s)\n",
            apexOk ? L"PASS" : L"FAIL",
            active.isGame ? active.displayTitle.c_str() : L"<none>");
        if (!apexOk) allOk = false;
    }

    std::wprintf(L"=== QA Suite Overall: %s ===\n", allOk ? L"PASS" : L"FAIL");
    return allOk ? 0 : 1;
}

int RunBlackwellSuite(const std::wstring& outDir) {
    CreateDirectoryW(outDir.c_str(), nullptr);
    const auto adapters = zerocap::EnumerateAdapters();
    const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
    if (nvIdx < 0) {
        std::fwprintf(stderr, L"Error: No NVIDIA GPU found.\n");
        return 1;
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx))) {
        std::fwprintf(stderr, L"Error: Failed to create D3D11 device.\n");
        return 1;
    }

    const auto probe = zerocap::ProbeNvidiaEncoders(dev.Get());
    bool allOk = true;
    std::wprintf(L"=== ZeroCap v%s Blackwell & Next-Gen Architecture Hardware QA Suite ===\n", zerocap::kZeroCapVersion);
    std::wprintf(L"  GPU : %s | NVENC API %u.%u | Engines=%d | AV1-UHQ=%s | TF=%s\n",
        adapters[nvIdx].description.c_str(), probe.apiMaxMajor, probe.apiMaxMinor,
        probe.av1.numEncoderEngines, probe.av1.supportsUhq ? L"YES" : L"NO",
        probe.av1.supportsTemporalFilter ? L"YES" : L"NO");

    // [1] Compute Shader + Wide-Gamut scRGB + Live GPU MaxCLL/MaxFALL + OBS-Class Hybrid MP4 + Chapters
    {
        bool ok = false;
        const std::wstring outPath = outDir + L"\\bw_test1_hdr_hybrid.mp4";
        zerocap::VideoProcessor vp;
        HRESULT hr = vp.InitializeEx(dev.Get(), ctx.Get(), 1920, 1080, 1920, 1080, 60, 1, zerocap::VideoOutputFormat::P010);
        const bool csActive = SUCCEEDED(hr) && vp.IsComputeShaderActive();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> srcTex;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&td, nullptr, &srcTex);
        if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

        zerocap::MuxerFmp4 muxer;
        muxer.SetHybridFlatMoov(true);
        const zerocap::VideoCodec hdrCodec = probe.hevc.supported ? zerocap::VideoCodec::Hevc : zerocap::VideoCodec::Av1;
        bool openOk = SUCCEEDED(hr) && muxer.Open(outPath, hdrCodec, 1920, 1080, 60, 1, 1.0, {}, true, 1920, 1080, 1000.0f, 0.01f);

        zerocap::EncoderConfig ec{};
        ec.codec = hdrCodec;
        ec.srcWidth = 1920; ec.srcHeight = 1080; ec.encWidth = 1920; ec.encHeight = 1080;
        ec.fpsNum = 60; ec.fpsDen = 1;
        ec.preset = zerocap::NvencPreset::P5;
        ec.bFrames = 2; ec.lookaheadFrames = 8; ec.hdr10 = true;

        zerocap::NvencEncoder enc;
        if (openOk) {
            hr = enc.Initialize(dev.Get(), &vp, ec, [&](zerocap::EncodedPacket&& pkt) { muxer.WritePacket(pkt); });
        }
        if (openOk && SUCCEEDED(hr)) {
            vp.ResetHdrStats();
            muxer.AddChapter(5000000LL, "Manual Bookmark");
            muxer.AddChapter(10000000LL, "Auto-Highlight (Clutch)");
            for (uint32_t i = 0; i < 90; ++i) {
                // Wide-gamut scRGB (~500 nits green with negative red channel)
                const float col[4] = {-0.8f, 6.25f, 0.35f, 1.0f};
                ctx->ClearRenderTargetView(rtv.Get(), col);
                ComPtr<ID3D11Texture2D> surf;
                size_t slot = 0;
                int w = 0;
                do {
                    hr = vp.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::ScRgbFp16,
                                           zerocap::ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot);
                    if (hr == E_PENDING) { Sleep(1); ++w; }
                } while (hr == E_PENDING && w < 1000);
                if (FAILED(hr)) break;
                const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L) / 60.0L);
                const int64_t nPts = static_cast<int64_t>((static_cast<long double>(i + 1) * 10000000.0L) / 60.0L);
                enc.SubmitGpuFrame(surf.Get(), slot, pts, nPts - pts);
            }
            enc.Shutdown();
            const auto hs = vp.ReadHdrStats();
            if (hs.valid) muxer.UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
            const bool finOk = muxer.Finalize();
            vp.Shutdown();

            const auto chapters = zerocap::ReadMp4Chapters(outPath);
            zerocap::DemuxedVideoTrack dt;
            std::wstring dErr;
            const bool demuxOk = zerocap::DemuxMp4VideoTrack(outPath, dt, dErr);
            ok = finOk && csActive && muxer.FinalizedAsClassicMp4() &&
                 hs.valid && hs.maxCll >= 350 && hs.maxCll <= 650 &&
                 chapters.size() == 2 && chapters[1].title == "Auto-Highlight (Clutch)" &&
                 demuxOk && dt.samples.size() == 90 && dt.isHdr10;
            std::wprintf(L"  [1] CS + Wide-Gamut + GPU clli + Hybrid MP4 + Chapters : %s (CS=%s, clli=%u/%u, flat=%s, ch=%zu, demux=%zu)\n",
                ok ? L"PASS" : L"FAIL", csActive ? L"YES" : L"NO", hs.maxCll, hs.maxFall,
                muxer.FinalizedAsClassicMp4() ? L"YES" : L"NO", chapters.size(), dt.samples.size());
        } else {
            vp.Shutdown();
            std::wprintf(L"  [1] CS + Wide-Gamut + GPU clli + Hybrid MP4 + Chapters : FAIL (init hr=0x%08lX)\n", hr);
        }
        if (!ok) allOk = false;
    }

    // [2] Blackwell NVENC 13.1: UHQ + Temporal Filter (B=4, TF=4) + Competitive ROI + 10-bit SDR AV1 + Lanczos2 1440p->1080p
    {
        bool ok = false;
        if (!probe.av1.supported) {
            std::wprintf(L"  [2] Blackwell AV1 UHQ+TF+ROI+10-bit SDR+Lanczos2       : SKIP (no AV1 NVENC)\n");
        } else {
            const std::wstring outPath = outDir + L"\\bw_test2_av1_uhq_tf_roi_10bitsdr.mp4";
            zerocap::VideoProcessor vp;
            vp.SetScaleFilter(zerocap::ScaleFilter::Lanczos2);
            HRESULT hr = vp.InitializeEx(dev.Get(), ctx.Get(), 2560, 1440, 1920, 1080, 60, 1, zerocap::VideoOutputFormat::P010Sdr);

            D3D11_TEXTURE2D_DESC td{};
            td.Width = 2560; td.Height = 1440; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> srcTex;
            ComPtr<ID3D11RenderTargetView> rtv;
            if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&td, nullptr, &srcTex);
            if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

            zerocap::MuxerFmp4 muxer;
            muxer.SetHybridFlatMoov(true);
            bool openOk = SUCCEEDED(hr) && muxer.Open(outPath, zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 2.0, {}, false, 1920, 1080);

            zerocap::EncoderConfig ec{};
            ec.codec = zerocap::VideoCodec::Av1;
            ec.srcWidth = 2560; ec.srcHeight = 1440; ec.encWidth = 1920; ec.encHeight = 1080;
            ec.fpsNum = 60; ec.fpsDen = 1;
            ec.rateControl = zerocap::RateControlMode::PeakConstrainedVbr;
            ec.bitrateKbps = 12000;
            ec.preset = zerocap::NvencPreset::P6;
            ec.tuning = zerocap::NvencTuning::UltraHighQuality;
            ec.bFrames = 4;
            ec.lookaheadFrames = 20;
            ec.lookaheadLevel = 15;
            ec.temporalFilter = true;
            ec.roiCompetitiveMode = true;
            ec.tenBitSdr = true;
            ec.splitFrameAuto = true;

            zerocap::NvencEncoder enc;
            if (openOk) hr = enc.Initialize(dev.Get(), &vp, ec, [&](zerocap::EncodedPacket&& pkt) { muxer.WritePacket(pkt); });
            if (openOk && SUCCEEDED(hr)) {
                for (uint32_t i = 0; i < 120; ++i) {
                    const float t = static_cast<float>(i) / 120.0f;
                    const float col[4] = {0.06f + 0.25f * t, 0.08f + 0.2f * std::sinf(t * 6.28f), 0.14f, 1.0f};
                    ctx->ClearRenderTargetView(rtv.Get(), col);
                    ComPtr<ID3D11DeviceContext1> ctx1;
                    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1))) && ctx1) {
                        const LONG bx = static_cast<LONG>((i * 28) % 2300);
                        D3D11_RECT bar{bx, 320, bx + 200, 1120};
                        const float bc[4] = {0.46f, 0.73f, 0.0f, 1.0f};
                        ctx1->ClearView(rtv.Get(), bc, &bar, 1);
                    }
                    ComPtr<ID3D11Texture2D> surf;
                    size_t slot = 0;
                    int w = 0;
                    do {
                        hr = vp.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra,
                                               zerocap::ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot);
                        if (hr == E_PENDING) { Sleep(1); ++w; }
                    } while (hr == E_PENDING && w < 2000);
                    if (FAILED(hr)) break;
                    const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L) / 60.0L);
                    const int64_t nPts = static_cast<int64_t>((static_cast<long double>(i + 1) * 10000000.0L) / 60.0L);
                    enc.SubmitGpuFrame(surf.Get(), slot, pts, nPts - pts);
                }
                const bool uhqOn = enc.IsUhqActive();
                const bool tfOn = enc.IsTemporalFilterActive();
                const bool roiOn = enc.IsRoiActive();
                const bool b10On = enc.IsTenBitActive();
                const std::wstring sum = enc.Summary();
                enc.Shutdown();
                const bool finOk = muxer.Finalize();
                vp.Shutdown();

                zerocap::DemuxedVideoTrack dt;
                std::wstring dErr;
                const bool demuxOk = zerocap::DemuxMp4VideoTrack(outPath, dt, dErr);
                const bool expectUhq = !probe.av1.supportsUhq || uhqOn;
                const bool expectTf = !probe.av1.supportsTemporalFilter || tfOn;

                // Verify 10-bit SDR P010 clip exports cleanly via Discord Export (SdrBt709P010 — NOT PQ HDR10!)
                const std::wstring sdr10Exp = outDir + L"\\bw_test2_10bitsdr_discord.mp4";
                zerocap::DiscordExportOptions sdrOpt;
                sdrOpt.inputPath = outPath;
                sdrOpt.outputPath = sdr10Exp;
                sdrOpt.codecOpt = L"h264";
                sdrOpt.toneMap = zerocap::ToneMapMode::Bt2390;
                sdrOpt.targetSizeMb = 9.95;
                const auto sdrExpRes = zerocap::ExportForDiscord(sdrOpt);
                const bool sdr10ExpOk = sdrExpRes.ok && !sdrExpRes.plan.inputIsHdr && sdrExpRes.framesEncoded == 120;

                ok = finOk && demuxOk && dt.samples.size() == 120 && dt.is10Bit && !dt.isHdr10 &&
                     b10On && roiOn && expectUhq && expectTf && muxer.FinalizedAsClassicMp4() && sdr10ExpOk;
                std::wprintf(L"  [2] Blackwell AV1 UHQ+TF+ROI+10-bit SDR+Lanczos2       : %s (%s | demux=%zu 10b=%d sdrExp=%s)\n",
                    ok ? L"PASS" : L"FAIL", sum.c_str(), dt.samples.size(), dt.is10Bit ? 1 : 0,
                    sdr10ExpOk ? L"PASS" : L"FAIL");
            } else {
                vp.Shutdown();
                std::wprintf(L"  [2] Blackwell AV1 UHQ+TF+ROI+10-bit SDR+Lanczos2       : FAIL (%s)\n", enc.LastErrorText().c_str());
            }
            if (!ok) allOk = false;
        }
    }

    // [3] Pure C++20 RFC 9639 FLAC Lossless (Bit-Perfect MF Decode Round-Trip) + 256-pt STFT FFT Denoiser
    {
        const std::wstring flacMp4 = outDir + L"\\bw_test3_flac_lossless.mp4";
        zerocap::FlacLosslessEncoder flac;
        flac.Reset();
        constexpr uint32_t kBlocks = 48; // 49,152 stereo frames (~1.024s)
        std::vector<int16_t> origPcm(kBlocks * 1024 * 2);
        std::vector<std::shared_ptr<const std::vector<uint8_t>>> flacPkts;
        uint64_t rawBytes = origPcm.size() * sizeof(int16_t);
        uint64_t encBytes = 0;

        for (uint32_t b = 0; b < kBlocks; ++b) {
            int16_t* blk = origPcm.data() + static_cast<size_t>(b) * 1024 * 2;
            for (uint32_t n = 0; n < 1024; ++n) {
                const double t = static_cast<double>(b * 1024 + n) / 48000.0;
                const double l = 0.45 * std::sin(2.0 * 3.1415926535 * 440.0 * t) + 0.18 * std::sin(2.0 * 3.1415926535 * 1320.0 * t);
                const double r = 0.40 * std::sin(2.0 * 3.1415926535 * 554.37 * t) + 0.15 * std::cos(2.0 * 3.1415926535 * 880.0 * t);
                blk[n * 2]     = static_cast<int16_t>(std::lround(l * 24000.0));
                blk[n * 2 + 1] = static_cast<int16_t>(std::lround(r * 24000.0));
            }
            auto pkt = flac.EncodeFrame1024(blk);
            encBytes += pkt->size();
            flacPkts.push_back(std::move(pkt));
        }

        zerocap::AudioTrackConfig flacCfg;
        flacCfg.name = "LosslessMaster";
        flacCfg.sampleRate = 48000;
        flacCfg.channels = 2;
        flacCfg.bitrateBps = 1536000;
        flacCfg.primingSamples = 0;
        flacCfg.codec = zerocap::AudioCodec::Flac;
        flacCfg.flacStreamInfo = zerocap::FlacLosslessEncoder::BuildStreamInfo();

        zerocap::VideoProcessor vp;
        vp.InitializeEx(dev.Get(), ctx.Get(), 640, 360, 640, 360, 60, 1, zerocap::VideoOutputFormat::Nv12);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 640; td.Height = 360; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> srcTex; ComPtr<ID3D11RenderTargetView> rtv;
        dev->CreateTexture2D(&td, nullptr, &srcTex);
        dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

        zerocap::MuxerFmp4 muxer;
        muxer.SetHybridFlatMoov(true);
        bool openOk = muxer.Open(flacMp4, zerocap::VideoCodec::H264, 640, 360, 60, 1, 1.0, {flacCfg}, false, 640, 360);
        zerocap::EncoderConfig ec{};
        ec.codec = zerocap::VideoCodec::H264; ec.srcWidth = 640; ec.srcHeight = 360; ec.encWidth = 640; ec.encHeight = 360;
        ec.fpsNum = 60; ec.fpsDen = 1; ec.preset = zerocap::NvencPreset::P4; ec.bFrames = 0; ec.lookaheadFrames = 0;
        zerocap::NvencEncoder enc;
        HRESULT hr = openOk ? enc.Initialize(dev.Get(), &vp, ec, [&](zerocap::EncodedPacket&& pkt) { muxer.WritePacket(pkt); }) : E_FAIL;
        if (SUCCEEDED(hr)) {
            for (uint32_t i = 0; i < 60; ++i) {
                const float col[4] = {0.1f, 0.35f, 0.2f, 1.0f};
                ctx->ClearRenderTargetView(rtv.Get(), col);
                ComPtr<ID3D11Texture2D> surf; size_t slot = 0;
                if (SUCCEEDED(vp.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra, zerocap::ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot))) {
                    const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L) / 60.0L);
                    enc.SubmitGpuFrame(surf.Get(), slot, pts, 166667LL);
                }
            }
            enc.Shutdown();
            for (size_t k = 0; k < flacPkts.size(); ++k) {
                zerocap::EncodedAudioPacket ap;
                ap.trackIndex = 0; ap.data = flacPkts[k];
                ap.pts100ns = static_cast<int64_t>((static_cast<uint64_t>(k) * 1024ULL * 10000000ULL) / 48000ULL);
                ap.durationSamples = 1024;
                muxer.WriteAudioPacket(ap);
            }
            muxer.Finalize();
        }
        vp.Shutdown();

        // Decode FLAC back from MP4 via Windows Media Foundation SourceReader and verify 0-sample-error bit-exact match!
        std::vector<int16_t> decPcm;
        ComPtr<IMFSourceReader> reader;
        HRESULT mfHr = MFCreateSourceReaderFromURL(flacMp4.c_str(), nullptr, &reader);
        if (SUCCEEDED(mfHr) && reader) {
            reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
            reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
            ComPtr<IMFMediaType> pcmType;
            MFCreateMediaType(&pcmType);
            pcmType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            pcmType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcmType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            pcmType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            pcmType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            mfHr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, pcmType.Get());
            if (SUCCEEDED(mfHr)) {
                while (true) {
                    DWORD sIdx = 0, flags = 0; LONGLONG ts = 0;
                    ComPtr<IMFSample> samp;
                    if (FAILED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &sIdx, &flags, &ts, &samp))) break;
                    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
                    if (!samp) continue;
                    ComPtr<IMFMediaBuffer> mb;
                    if (SUCCEEDED(samp->ConvertToContiguousBuffer(&mb)) && mb) {
                        BYTE* ptr = nullptr; DWORD len = 0;
                        if (SUCCEEDED(mb->Lock(&ptr, nullptr, &len)) && len >= 2) {
                            const size_t nS = len / sizeof(int16_t);
                            const auto* s16 = reinterpret_cast<const int16_t*>(ptr);
                            decPcm.insert(decPcm.end(), s16, s16 + nS);
                        }
                        mb->Unlock();
                    }
                }
            }
        }
        int maxErr = 999999;
        if (decPcm.size() >= origPcm.size()) {
            maxErr = 0;
            for (size_t i = 0; i < origPcm.size(); ++i) {
                const int d = std::abs(static_cast<int>(decPcm[i]) - static_cast<int>(origPcm[i]));
                if (d > maxErr) maxErr = d;
            }
        }
        const double ratio = static_cast<double>(encBytes) / static_cast<double>(rawBytes);
        const bool flacOk = (maxErr == 0) && (ratio < 0.80);

        // STFT 256-pt FFT Denoiser SNR verification
        zerocap::TrackDspProcessor dsp;
        dsp.Reset(48000);
        zerocap::TrackDspConfig dc{};
        dc.noiseSuppressEnabled = true;
        dsp.SetConfig(dc);
        uint32_t rng = 0x12345678u;
        auto nextNoise = [&]() -> int16_t {
            rng = rng * 1664525u + 1013904223u;
            const float u = (static_cast<float>(rng >> 8) / 16777216.0f) * 2.0f - 1.0f;
            return static_cast<int16_t>(u * 2200.0f);
        };
        double inNoiseSq = 0.0, outNoiseSq = 0.0;
        std::vector<int16_t> buf(480 * 2);
        for (int blk = 0; blk < 100; ++blk) { // 1.0 second of stationary noise
            for (size_t i = 0; i < 480; ++i) {
                const int16_t n = nextNoise();
                buf[i * 2] = n; buf[i * 2 + 1] = n;
                if (blk >= 60) inNoiseSq += static_cast<double>(n) * n;
            }
            dsp.ProcessStereoInPlace(buf.data(), 480);
            if (blk >= 60) {
                for (size_t i = 0; i < 480; ++i) outNoiseSq += static_cast<double>(buf[i * 2]) * buf[i * 2];
            }
        }
        const double noiseSuppressDb = (outNoiseSq > 1.0) ? (10.0 * std::log10(inNoiseSq / outNoiseSq)) : 40.0;
        const bool stftOk = noiseSuppressDb >= 10.0;

        const bool ok3 = flacOk && stftOk;
        std::wprintf(L"  [3] RFC 9639 FLAC Bit-Perfect + STFT FFT Denoiser      : %s (FLAC maxErr=%d, ratio=%.2f, STFT=-%.1f dB)\n",
            ok3 ? L"PASS" : L"FAIL", maxErr, ratio, noiseSuppressDb);
        if (!ok3) allOk = false;
    }

    // [4] Dual-NVENC Parallel Capture (1440p60 AV1 + 720p30 H.264 Instant Discord Proxy Ring Flush)
    {
        bool ok = false;
        if (probe.av1.numEncoderEngines < 2 || !probe.av1.supported || !probe.h264.supported) {
            std::wprintf(L"  [4] Dual-NVENC Parallel + Instant Discord Proxy        : SKIP (<2 NVENC engines)\n");
        } else {
            zerocap::VideoProcessor vpMain, vpProxy;
            HRESULT hr1 = vpMain.InitializeEx(dev.Get(), ctx.Get(), 2560, 1440, 2560, 1440, 60, 1, zerocap::VideoOutputFormat::Nv12);
            HRESULT hr2 = vpProxy.InitializeEx(dev.Get(), ctx.Get(), 2560, 1440, 1280, 720, 30, 1, zerocap::VideoOutputFormat::Nv12);

            D3D11_TEXTURE2D_DESC td{};
            td.Width = 2560; td.Height = 1440; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> srcTex; ComPtr<ID3D11RenderTargetView> rtv;
            dev->CreateTexture2D(&td, nullptr, &srcTex);
            dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

            zerocap::RingBuffer proxyRing;
            proxyRing.Configure(zerocap::VideoCodec::H264, 1280, 720, 30, 1, 30.0, 24ULL * 1024ULL * 1024ULL, false);
            proxyRing.SetHybridFlatMoov(true);
            std::atomic<uint64_t> mainEncoded{0};

            zerocap::EncoderConfig ecM{}, ecP{};
            ecM.codec = zerocap::VideoCodec::Av1; ecM.srcWidth = 2560; ecM.srcHeight = 1440; ecM.encWidth = 2560; ecM.encHeight = 1440;
            ecM.fpsNum = 60; ecM.fpsDen = 1; ecM.preset = zerocap::NvencPreset::P5; ecM.bFrames = 2; ecM.lookaheadFrames = 8;
            ecP.codec = zerocap::VideoCodec::H264; ecP.srcWidth = 2560; ecP.srcHeight = 1440; ecP.encWidth = 1280; ecP.encHeight = 720;
            ecP.fpsNum = 30; ecP.fpsDen = 1; ecP.bitrateKbps = 2300; ecP.preset = zerocap::NvencPreset::P4;
            ecP.tuning = zerocap::NvencTuning::LowLatency; ecP.bFrames = 0; ecP.lookaheadFrames = 0; ecP.splitFrameAuto = false;

            zerocap::NvencEncoder encMain, encProxy;
            if (SUCCEEDED(hr1) && SUCCEEDED(hr2)) {
                hr1 = encMain.Initialize(dev.Get(), &vpMain, ecM, [&](zerocap::EncodedPacket&&) { mainEncoded.fetch_add(1); });
                hr2 = encProxy.Initialize(dev.Get(), &vpProxy, ecP, [&](zerocap::EncodedPacket&& pkt) { proxyRing.PushVideoPacket(std::move(pkt)); });
            }
            if (SUCCEEDED(hr1) && SUCCEEDED(hr2)) {
                uint64_t pIdx = 0;
                for (uint32_t i = 0; i < 120; ++i) {
                    const float col[4] = {0.2f + 0.5f * (i / 120.0f), 0.3f, 0.6f, 1.0f};
                    ctx->ClearRenderTargetView(rtv.Get(), col);
                    ComPtr<ID3D11Texture2D> s1; size_t sl1 = 0;
                    HRESULT cv1 = E_PENDING;
                    for (int w = 0; w < 2000; ++w) {
                        cv1 = vpMain.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra, zerocap::ToneMapMode::None, 200.0f, 1000.0f, &s1, &sl1);
                        if (cv1 != E_PENDING) break;
                        Sleep(1);
                    }
                    if (SUCCEEDED(cv1)) {
                        encMain.SubmitGpuFrame(s1.Get(), sl1, static_cast<int64_t>(i) * 166667LL, 166667LL);
                    }
                    if ((i % 2) == 0) {
                        ComPtr<ID3D11Texture2D> s2; size_t sl2 = 0;
                        HRESULT cv2 = E_PENDING;
                        for (int w = 0; w < 2000; ++w) {
                            cv2 = vpProxy.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra, zerocap::ToneMapMode::None, 200.0f, 1000.0f, &s2, &sl2);
                            if (cv2 != E_PENDING) break;
                            Sleep(1);
                        }
                        if (SUCCEEDED(cv2)) {
                            encProxy.SubmitGpuFrame(s2.Get(), sl2, static_cast<int64_t>(pIdx++) * 333333LL, 333333LL);
                        }
                    }
                }
                encMain.Shutdown();
                encProxy.Shutdown();
                vpMain.Shutdown();
                vpProxy.Shutdown();

                const std::wstring proxyOut = outDir + L"\\bw_test4_discord_proxy.mp4";
                const ULONGLONG t0 = GetTickCount64();
                const auto sr = proxyRing.SaveReplay(proxyOut, 30.0);
                const ULONGLONG flushMs = GetTickCount64() - t0;
                ok = (mainEncoded.load() == 120) && sr.ok && sr.firstFrameIsKey && sr.framesWritten == 60 &&
                     sr.bytesWritten < (10ULL * 1024ULL * 1024ULL);
                std::wprintf(L"  [4] Dual-NVENC Parallel + Instant Discord Proxy        : %s (main=%llu, proxy=%llu, %.2f MB in %llu ms)\n",
                    ok ? L"PASS" : L"FAIL", static_cast<unsigned long long>(mainEncoded.load()),
                    static_cast<unsigned long long>(sr.framesWritten),
                    static_cast<double>(sr.bytesWritten) / (1024.0 * 1024.0), static_cast<unsigned long long>(flushMs));
            } else {
                vpMain.Shutdown(); vpProxy.Shutdown();
                std::wprintf(L"  [4] Dual-NVENC Parallel + Instant Discord Proxy        : FAIL (hr1=0x%08lX hr2=0x%08lX)\n", hr1, hr2);
            }
            if (!ok) allOk = false;
        }
    }

    // [5] Bug-Fix Regression: Mod-16 Vertical Export + Zero B-Frame Ghost Duplicates + Smart Auto-Highlight Detector
    {
        const std::wstring hdrIn = outDir + L"\\bw_test5_src_hdr_b2.mp4";
        const std::wstring vertOut = outDir + L"\\bw_test5_vert_export.mp4";
        uint64_t genFrames = 0, genBytes = 0;
        std::wstring genSum;
        const bool genOk = GenerateSyntheticClip(dev.Get(), ctx.Get(), hdrIn,
            probe.hevc.supported ? zerocap::VideoCodec::Hevc : zerocap::VideoCodec::H264,
            1920, 1080, 60, 1, 120, probe.hevc.supported, 2, genFrames, genBytes, genSum);

        zerocap::DiscordExportOptions dopt;
        dopt.inputPath = hdrIn;
        dopt.outputPath = vertOut;
        dopt.codecOpt = L"h264";
        dopt.toneMap = zerocap::ToneMapMode::Bt2390;
        dopt.targetSizeMb = 9.95;
        dopt.verticalCrop9x16 = true;
        const auto dr = genOk ? zerocap::ExportForDiscord(dopt) : zerocap::DiscordExportResult{};
        const bool mod16Ok = dr.ok && (dr.plan.outWidth % 16 == 0) && (dr.plan.outWidth > 0);
        const bool exactFrameOk = dr.ok && (dr.framesEncoded == 120);

        // Smart Auto-Highlight Detector unit verification
        zerocap::SmartHighlightDetector det;
        det.Configure(zerocap::HighlightSensitivity::Balanced, 15.0);
        bool falsePos = false;
        for (int i = 0; i < 180; ++i) {
            det.ObserveAudioPeaks(-32.0f, -52.0f);
            const auto ev = det.ObserveVideoPacket(static_cast<int64_t>(i) * 166667LL, 18000 + (i % 5) * 400, (i % 120) == 0);
            if (ev.triggered) falsePos = true;
        }
        det.ObserveAudioPeaks(-3.0f, -6.0f);
        const auto hit = det.ObserveVideoPacket(181LL * 166667LL, 85000, false);
        const auto cooldownSuppressed = det.ObserveVideoPacket(182LL * 166667LL, 95000, false);
        const bool hlOk = !falsePos && hit.triggered && !cooldownSuppressed.triggered && det.TotalTriggered() == 1;

        const bool ok5 = mod16Ok && exactFrameOk && hlOk;
        std::wprintf(L"  [5] Mod-16 Vertical + Exact 120/120 B-Frame + AutoHL   : %s (%ux%u, frames=%llu/120, HL=%s)\n",
            ok5 ? L"PASS" : L"FAIL", dr.plan.outWidth, dr.plan.outHeight,
            static_cast<unsigned long long>(dr.framesEncoded),
            hlOk ? L"PASS" : L"FAIL");
        if (!ok5) allOk = false;
    }

    std::wprintf(L"=== Blackwell QA Suite Overall: %s ===\n", allOk ? L"PASS" : L"FAIL");
    return allOk ? 0 : 1;
}

struct CliOptions {
    bool probe = false;
    bool record = false;
    bool replay = false;
    bool testDrift = false;
    bool testToneMap = false;
    bool testNvenc1080p = false;
    bool testTrim = false;
    bool testQa = false;
    bool testLowRamSsd = false;
    bool testBlackwell = false;
    bool trim = false;
    bool smartCut = false;
    bool discordExport = false;
    bool vertical = false;
    bool testUpdater = false;
    bool verifyFile = false;
    bool checkUpdate = false;
    std::wstring captureMode = L"wgc";
    std::wstring expectedSha256;
    std::wstring updateRepo = L"shennkie/MaxFrame";
    double seconds = 10.0;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    std::wstring codec = L"auto";
    zerocap::NvencPreset preset = zerocap::NvencPreset::P5;
    zerocap::NvencTuning tuning = zerocap::NvencTuning::HighQuality;
    zerocap::ScaleFilter scaleFilter = zerocap::ScaleFilter::Auto;
    uint32_t bitrateKbps = 0;
    uint32_t cqpQp = 20;
    uint32_t bFrames = 2;
    uint32_t lookaheadFrames = 8;
    bool temporalFilter = false;
    bool roiCompetitiveMode = false;
    bool tenBitSdr = false;
    bool vfr = false;
    bool hybridMp4 = true;
    bool audioFlac = false;
    zerocap::RateControlMode rc = zerocap::RateControlMode::PeakConstrainedVbr;
    size_t monitorIndex = 0;
    HWND targetHwnd = nullptr;
    bool captureCursor = true;
    std::wstring outPath = L"out.mp4";
    std::wstring inPath;
    std::wstring outDir = L".";
    std::wstring hdrMode = L"auto";
    zerocap::ToneMapMode toneMap = zerocap::ToneMapMode::None;
    double trimStartSec = 0.0;
    double trimEndSec = -1.0;
    double targetMb = 9.95;

    bool audioMaster = false;
    bool audioSystem = false;
    std::vector<DWORD> audioIncludePids;
    std::vector<DWORD> audioExcludePids;
    std::vector<std::wstring> audioIncludeExes;
    std::vector<std::wstring> audioExcludeExes;
    bool audioMic = false;
    int audioMicIndex = -1;

    std::wstring replayStorage = L"ram";
    std::wstring replayCacheDir;
    double windowSeconds = 60.0;
    uint64_t maxRamMb = 2048;
    uint64_t maxDiskMb = 8192;
    std::vector<double> saveAtSeconds;
    bool resetOnSave = true;
    bool chimesEnabled = true;
    double simulateDeviceLostSec = -1.0;
};

bool ParseArgs(int argc, wchar_t** argv, CliOptions& opts) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--probe") opts.probe = true;
        else if (arg == L"--record") opts.record = true;
        else if (arg == L"--replay") opts.replay = true;
        else if (arg == L"--test-drift") opts.testDrift = true;
        else if (arg == L"--test-tonemap") opts.testToneMap = true;
        else if (arg == L"--test-nvenc-1080p") opts.testNvenc1080p = true;
        else if (arg == L"--test-qa") opts.testQa = true;
        else if (arg == L"--test-lowram-ssd") opts.testLowRamSsd = true;
        else if (arg == L"--test-blackwell") opts.testBlackwell = true;
        else if (arg == L"--test-trim") opts.testTrim = true;
        else if (arg == L"--trim") opts.trim = true;
        else if (arg == L"--smart-cut") opts.smartCut = true;
        else if (arg == L"--discord-export") opts.discordExport = true;
        else if (arg == L"--vertical") opts.vertical = true;
        else if (arg == L"--test-updater") opts.testUpdater = true;
        else if (arg == L"--verify-file" && i + 1 < argc) { opts.verifyFile = true; opts.inPath = argv[++i]; }
        else if (arg == L"--expected-sha256" && i + 1 < argc) opts.expectedSha256 = argv[++i];
        else if (arg == L"--check-update") opts.checkUpdate = true;
        else if (arg == L"--repo" && i + 1 < argc) opts.updateRepo = argv[++i];
        else if (arg == L"--capture" && i + 1 < argc) opts.captureMode = ToLower(argv[++i]);
        else if (arg == L"--in" && i + 1 < argc) opts.inPath = argv[++i];
        else if (arg == L"--out-dir" && i + 1 < argc) opts.outDir = argv[++i];
        else if (arg == L"--start" && i + 1 < argc) opts.trimStartSec = _wtof(argv[++i]);
        else if (arg == L"--end" && i + 1 < argc) opts.trimEndSec = _wtof(argv[++i]);
        else if (arg == L"--target-mb" && i + 1 < argc) opts.targetMb = _wtof(argv[++i]);
        else if (arg == L"--hdr" && i + 1 < argc) opts.hdrMode = ToLower(argv[++i]);
        else if (arg == L"--tonemap" && i + 1 < argc) opts.toneMap = ParseToneMap(argv[++i]);
        else if (arg == L"--seconds" && i + 1 < argc) opts.seconds = _wtof(argv[++i]);
        else if (arg == L"--fps" && i + 1 < argc) {
            if (!ParseFps(argv[++i], opts.fpsNum, opts.fpsDen)) {
                std::fwprintf(stderr, L"Invalid --fps value\n");
                return false;
            }
        } else if (arg == L"--codec" && i + 1 < argc) opts.codec = ToLower(argv[++i]);
        else if (arg == L"--preset" && i + 1 < argc) opts.preset = ParsePreset(argv[++i]);
        else if (arg == L"--tuning" && i + 1 < argc) opts.tuning = ParseTuning(argv[++i]);
        else if (arg == L"--scale" && i + 1 < argc) opts.scaleFilter = ParseScaleFilter(argv[++i]);
        else if (arg == L"--bitrate" && i + 1 < argc) opts.bitrateKbps = static_cast<uint32_t>(std::max(0, _wtoi(argv[++i])));
        else if (arg == L"--cqp" && i + 1 < argc) opts.cqpQp = static_cast<uint32_t>(std::clamp(_wtoi(argv[++i]), 12, 40));
        else if (arg == L"--bframes" && i + 1 < argc) opts.bFrames = static_cast<uint32_t>(std::clamp(_wtoi(argv[++i]), 0, 7));
        else if (arg == L"--lookahead" && i + 1 < argc) opts.lookaheadFrames = static_cast<uint32_t>(std::clamp(_wtoi(argv[++i]), 0, 31));
        else if (arg == L"--tf") opts.temporalFilter = true;
        else if (arg == L"--roi") opts.roiCompetitiveMode = true;
        else if (arg == L"--10bit-sdr") opts.tenBitSdr = true;
        else if (arg == L"--vfr") opts.vfr = true;
        else if (arg == L"--no-hybrid") opts.hybridMp4 = false;
        else if (arg == L"--audio-flac") opts.audioFlac = true;
        else if (arg == L"--rc" && i + 1 < argc) {
            const std::wstring rc = ToLower(argv[++i]);
            if (rc == L"cqp") opts.rc = zerocap::RateControlMode::QualityCqp;
            else if (rc == L"cbr") opts.rc = zerocap::RateControlMode::Cbr;
            else opts.rc = zerocap::RateControlMode::PeakConstrainedVbr;
        } else if (arg == L"--monitor" && i + 1 < argc) {
            const int idx = _wtoi(argv[++i]);
            if (idx < 0) { std::fwprintf(stderr, L"Invalid --monitor index\n"); return false; }
            opts.monitorIndex = static_cast<size_t>(idx);
        } else if (arg == L"--hwnd" && i + 1 < argc) {
            opts.targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(std::wcstoull(argv[++i], nullptr, 0)));
        } else if (arg == L"--no-cursor") opts.captureCursor = false;
        else if (arg == L"--out" && i + 1 < argc) opts.outPath = argv[++i];
        else if (arg == L"--audio-master") opts.audioMaster = true;
        else if (arg == L"--audio-system") opts.audioSystem = true;
        else if (arg == L"--audio-pid" && i + 1 < argc) opts.audioIncludePids.push_back(static_cast<DWORD>(std::wcstoul(argv[++i], nullptr, 0)));
        else if (arg == L"--audio-exclude-pid" && i + 1 < argc) opts.audioExcludePids.push_back(static_cast<DWORD>(std::wcstoul(argv[++i], nullptr, 0)));
        else if (arg == L"--audio-include-exe" && i + 1 < argc) opts.audioIncludeExes.push_back(argv[++i]);
        else if (arg == L"--audio-exclude-exe" && i + 1 < argc) opts.audioExcludeExes.push_back(argv[++i]);
        else if (arg == L"--audio-mic") {
            opts.audioMic = true;
            opts.audioMicIndex = -1;
            if (i + 1 < argc && argv[i + 1][0] != L'-') {
                const std::wstring val = ToLower(argv[++i]);
                if (val != L"default") opts.audioMicIndex = _wtoi(val.c_str());
            }
        } else if (arg == L"--replay-storage" && i + 1 < argc) opts.replayStorage = ToLower(argv[++i]);
        else if (arg == L"--replay-cache-dir" && i + 1 < argc) opts.replayCacheDir = argv[++i];
        else if (arg == L"--window" && i + 1 < argc) opts.windowSeconds = _wtof(argv[++i]);
        else if (arg == L"--max-ram-mb" && i + 1 < argc) opts.maxRamMb = static_cast<uint64_t>(std::max(16, _wtoi(argv[++i])));
        else if (arg == L"--max-disk-mb" && i + 1 < argc) opts.maxDiskMb = static_cast<uint64_t>(std::max(128, _wtoi(argv[++i])));
        else if (arg == L"--save-at" && i + 1 < argc) opts.saveAtSeconds.push_back(_wtof(argv[++i]));
        else if (arg == L"--no-reset-on-save") opts.resetOnSave = false;
        else if (arg == L"--no-chimes") opts.chimesEnabled = false;
        else if (arg == L"--simulate-device-lost" && i + 1 < argc) opts.simulateDeviceLostSec = _wtof(argv[++i]);
        else if (arg == L"--help" || arg == L"-h") return false;
        else {
            std::fwprintf(stderr, L"Unknown or incomplete argument: %s\n", arg.c_str());
            return false;
        }
    }

    if ((opts.record || opts.replay) && opts.seconds <= 0.0) {
        std::fwprintf(stderr, L"Invalid --seconds value (must be > 0)\n");
        return false;
    }
    if (opts.trim && opts.trimEndSec > 0.0 && opts.trimEndSec <= opts.trimStartSec) {
        std::fwprintf(stderr, L"Invalid trim range (--end must be > --start)\n");
        return false;
    }
    if (opts.discordExport && opts.targetMb <= 0.5) {
        std::fwprintf(stderr, L"Invalid --target-mb value (must be > 0.5)\n");
        return false;
    }

    return opts.probe || opts.record || opts.replay || opts.testDrift ||
           opts.testToneMap || opts.testNvenc1080p || opts.testTrim || opts.testQa ||
           opts.testLowRamSsd || opts.testBlackwell || opts.trim || opts.discordExport ||
           opts.testUpdater || opts.verifyFile || opts.checkUpdate;
}

std::vector<zerocap::AudioTrackSpec> BuildAudioSpecs(const CliOptions& opts) {
    std::vector<zerocap::AudioTrackSpec> specs;
    const bool hasAnySource = opts.audioSystem || !opts.audioIncludePids.empty() ||
        !opts.audioExcludePids.empty() || !opts.audioIncludeExes.empty() ||
        !opts.audioExcludeExes.empty() || opts.audioMic;

    if (opts.audioMaster) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::MasterMix;
        s.name = L"MasterMix";
        specs.push_back(std::move(s));
    }
    if (opts.audioSystem || (opts.audioMaster && !hasAnySource)) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::SystemLoopback;
        s.name = L"SystemAudio";
        specs.push_back(std::move(s));
    }
    for (DWORD pid : opts.audioIncludePids) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::ProcessInclude;
        s.targetPid = pid;
        s.name = L"Include_PID_" + std::to_wstring(pid);
        specs.push_back(std::move(s));
    }
    for (DWORD pid : opts.audioExcludePids) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::ProcessExclude;
        s.targetPid = pid;
        s.name = L"Exclude_PID_" + std::to_wstring(pid);
        specs.push_back(std::move(s));
    }
    for (const auto& exe : opts.audioIncludeExes) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::ProcessInclude;
        s.targetExeName = exe;
        s.name = L"Game_" + exe;
        specs.push_back(std::move(s));
    }
    for (const auto& exe : opts.audioExcludeExes) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::ProcessExclude;
        s.targetExeName = exe;
        s.name = L"Excl_" + exe;
        specs.push_back(std::move(s));
    }
    if (opts.audioMic) {
        zerocap::AudioTrackSpec s;
        s.mode = zerocap::AudioTrackMode::Microphone;
        s.micEndpointIndex = opts.audioMicIndex;
        s.name = L"Microphone";
        specs.push_back(std::move(s));
    }
    if (opts.audioFlac) {
        for (auto& s : specs) s.codec = zerocap::AudioCodec::Flac;
    }
    return specs;
}

int RunSession(const CliOptions& opts) {
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    const auto adapters = zerocap::EnumerateAdapters();
    if (adapters.empty()) {
        std::fwprintf(stderr, L"Error: No DXGI adapters found.\n");
        return 1;
    }
    const auto monitors = zerocap::EnumerateMonitors(adapters);
    HMONITOR targetMonitor = nullptr;
    if (opts.targetHwnd) {
        if (!IsWindow(opts.targetHwnd)) {
            std::fwprintf(stderr, L"Error: Invalid --hwnd handle.\n");
            return 1;
        }
        targetMonitor = MonitorFromWindow(opts.targetHwnd, MONITOR_DEFAULTTOPRIMARY);
    } else {
        if (monitors.empty()) {
            std::fwprintf(stderr, L"Error: No attached monitors found.\n");
            return 1;
        }
        if (opts.monitorIndex >= monitors.size()) {
            std::fwprintf(stderr, L"Error: --monitor %zu out of range (0..%zu).\n", opts.monitorIndex, monitors.size() - 1);
            return 1;
        }
        targetMonitor = monitors[opts.monitorIndex].monitor.handle;
    }

    const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters, targetMonitor);
    if (nvIdx < 0) {
        std::fwprintf(stderr, L"Error: ZeroCap requires an NVIDIA GeForce GPU (VendorId 0x10DE).\n");
        return 1;
    }

    bool monitorIsHdr = false;
    float monMaxNits = 1000.0f, monMinNits = 0.01f, monSdrWhite = 200.0f;
    if (targetMonitor) {
        zerocap::QueryMonitorHdrState(targetMonitor, monitorIsHdr, monMaxNits, monMinNits, monSdrWhite);
    }
    const bool useHdrCapture = (opts.hdrMode == L"on") || (opts.hdrMode == L"auto" && monitorIsHdr);
    const bool encodeHdr10P010 = useHdrCapture && (opts.toneMap == zerocap::ToneMapMode::None);
    const bool monOwnedByNvidia = targetMonitor && zerocap::IsMonitorOwnedByNvidia(adapters, targetMonitor);
    bool usingDda = (opts.captureMode == L"dda") && !opts.targetHwnd && monOwnedByNvidia;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    zerocap::CaptureWgc captureWgc;
    zerocap::CaptureDda captureDda;
    zerocap::VideoProcessor vp;
    zerocap::NvencEncoder encoder;
    zerocap::MuxerFmp4 muxer;
    zerocap::RingBuffer ringBuffer;
    zerocap::AudioEngine audioEngine;
    zerocap::PipelineWatchdog watchdog;

    zerocap::VideoCodec chosenCodec = zerocap::VideoCodec::H264;
    uint32_t srcW = 0, srcH = 0, encW = 0, encH = 0;
    const uint32_t fpsNum = opts.fpsNum;
    const uint32_t fpsDen = opts.fpsDen;

    std::atomic<bool> muxError{false};
    std::atomic<uint64_t> totalCaptured{0};
    std::atomic<uint64_t> totalSubmitted{0};
    std::atomic<uint64_t> totalEncoded{0};

    auto videoPacketSink = [&](zerocap::EncodedPacket&& pkt) {
        watchdog.NotifyFrameActivity();
        totalEncoded.fetch_add(1, std::memory_order_release);
        if (opts.replay) {
            ringBuffer.PushVideoPacket(std::move(pkt));
        } else if (!muxer.WritePacket(pkt)) {
            muxError.store(true, std::memory_order_release);
        }
    };

    auto initVideoPipeline = [&](bool isRecovery) -> HRESULT {
        const auto curAdapters = zerocap::EnumerateAdapters();
        const int curNv = zerocap::FindPrimaryNvidiaAdapter(curAdapters, targetMonitor);
        if (curNv < 0) return DXGI_ERROR_NOT_FOUND;

        HRESULT hr = zerocap::CreateD3D11DeviceForAdapter(curAdapters[curNv], device, context);
        if (FAILED(hr)) return hr;
        zerocap::ConfigureBackgroundGpuPriority(device.Get(), 0);
        captureWgc.SetTargetFps(fpsNum, fpsDen);
        captureDda.SetTargetFps(fpsNum, fpsDen);

        const auto nvProbe = zerocap::ProbeNvidiaEncoders(device.Get());
        if (!nvProbe.driverLoaded) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        chosenCodec = zerocap::SelectNvidiaCodec(nvProbe, opts.codec);

        if (usingDda) {
            hr = captureDda.StartForMonitor(device.Get(), context.Get(), targetMonitor, useHdrCapture, opts.captureCursor);
            if (FAILED(hr)) {
                std::fwprintf(stderr, L"[Capture] DDA unavailable (0x%08lX); falling back to WGC.\n", hr);
                usingDda = false;
                hr = captureWgc.StartForMonitor(device.Get(), context.Get(), targetMonitor, useHdrCapture, opts.captureCursor);
            }
        } else {
            hr = opts.targetHwnd
                ? captureWgc.StartForWindow(device.Get(), context.Get(), opts.targetHwnd, useHdrCapture, opts.captureCursor)
                : captureWgc.StartForMonitor(device.Get(), context.Get(), targetMonitor, useHdrCapture, opts.captureCursor);
        }
        if (FAILED(hr)) return hr;

        const bool firstOk = usingDda ? captureDda.WaitForFirstFrame(3000) : captureWgc.WaitForFirstFrame(3000);
        if (!firstOk) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

        const uint32_t capW = usingDda ? captureDda.Width() : captureWgc.Width();
        const uint32_t capH = usingDda ? captureDda.Height() : captureWgc.Height();
        if (!isRecovery || srcW == 0) {
            srcW = capW;
            srcH = capH;
            encW = zerocap::VideoProcessor::AlignDimensionWidth(srcW);
            encH = zerocap::VideoProcessor::AlignDimensionHeight(srcH);
        }

        const auto& chosenCaps = nvProbe.CapsFor(chosenCodec);
        const bool want10BitSdr = opts.tenBitSdr && !encodeHdr10P010 && (chosenCodec != zerocap::VideoCodec::H264) && chosenCaps.supports10Bit;
        const auto vpFmt = encodeHdr10P010 ? zerocap::VideoOutputFormat::P010
                         : want10BitSdr    ? zerocap::VideoOutputFormat::P010Sdr
                                           : zerocap::VideoOutputFormat::Nv12;
        vp.SetScaleFilter(opts.scaleFilter);
        hr = vp.InitializeEx(device.Get(), context.Get(), srcW, srcH, encW, encH, fpsNum, fpsDen, vpFmt);
        if (FAILED(hr)) return hr;

        zerocap::EncoderConfig ec{};
        ec.codec = chosenCodec;
        ec.srcWidth = srcW;
        ec.srcHeight = srcH;
        ec.encWidth = vp.EncodedWidth();
        ec.encHeight = vp.EncodedHeight();
        ec.fpsNum = fpsNum;
        ec.fpsDen = fpsDen;
        ec.bitrateKbps = opts.bitrateKbps;
        ec.rateControl = opts.rc;
        ec.cqpQp = opts.cqpQp;
        ec.preset = opts.preset;
        ec.tuning = opts.tuning;
        ec.multiPass = zerocap::NvencMultiPass::Disabled;
        ec.gopSeconds = 2;
        ec.bFrames = opts.bFrames;
        ec.spatialAq = false;
        ec.temporalAq = false;
        ec.lookaheadFrames = opts.lookaheadFrames;
        ec.temporalFilter = opts.temporalFilter;
        ec.roiCompetitiveMode = opts.roiCompetitiveMode;
        ec.tenBitSdr = want10BitSdr;
        ec.splitFrameAuto = false;
        ec.hdr10 = encodeHdr10P010;
        ec.maxLuminanceNits = monMaxNits;
        ec.minLuminanceNits = monMinNits;

        return encoder.Initialize(device.Get(), &vp, ec, videoPacketSink);
    };

    HRESULT hr = initVideoPipeline(false);
    if (FAILED(hr)) {
        std::fwprintf(stderr, L"Error: Video pipeline init failed (0x%08lX).\n", hr);
        zerocap::PlayChime(zerocap::ChimeType::Error, opts.chimesEnabled);
        return 1;
    }

    std::wprintf(L"Mode    : %s\n", opts.replay
        ? (opts.replayStorage == L"disk" ? L"INSTANT REPLAY (SSD Disk Cache Ring Buffer)" : L"INSTANT REPLAY (RAM-only Ring Buffer)")
        : L"RECORD (Crash-safe fMP4)");
    std::wprintf(L"Adapter : [%u] %s (NVIDIA)\n", adapters[nvIdx].index, adapters[nvIdx].description.c_str());
    std::wprintf(L"Encoder : %s\n", encoder.Summary().c_str());
    std::wprintf(L"Capture : %s %ux%u -> %ux%u @ %u/%u (%.3f FPS), Bitrate=%u kbps\n",
        usingDda ? L"[DXGI DDA]" : L"[WGC]",
        srcW, srcH, vp.EncodedWidth(), vp.EncodedHeight(), fpsNum, fpsDen,
        static_cast<double>(fpsNum) / fpsDen, encoder.BitrateKbps());

    const auto audioSpecs = BuildAudioSpecs(opts);
    std::vector<zerocap::AudioTrackInfo> audioInfos;
    std::vector<zerocap::AudioTrackConfig> audioConfigs;

    LARGE_INTEGER qpcFreq{}, qpcStart{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    if (!audioSpecs.empty()) {
        auto audioSink = [&](zerocap::EncodedAudioPacket&& pkt) {
            if (opts.replay) ringBuffer.PushAudioPacket(std::move(pkt));
            else muxer.WriteAudioPacket(pkt);
        };
        hr = audioEngine.Initialize(audioSpecs, qpcStart.QuadPart, audioSink, audioInfos);
        if (FAILED(hr)) {
            std::fwprintf(stderr, L"Error: AudioEngine::Initialize failed (0x%08lX).\n", hr);
            encoder.Shutdown();
            captureWgc.Stop();
            captureDda.Stop();
            vp.Shutdown();
            return 1;
        }
        for (const auto& ai : audioInfos) {
            zerocap::AudioTrackConfig cfg{ai.name, ai.sampleRate, ai.channels, ai.bitrateBps, ai.primingSamples, ai.audioSpecificConfig, ai.codec, ai.flacStreamInfo};
            audioConfigs.push_back(std::move(cfg));
        }
    }

    ringBuffer.SetHybridFlatMoov(opts.hybridMp4);
    muxer.SetHybridFlatMoov(opts.hybridMp4);
    if (opts.replay) {
        if (opts.replayStorage == L"disk") {
            ringBuffer.SetStorageMode(zerocap::ReplayStorageMode::Disk, opts.replayCacheDir, opts.maxDiskMb * 1024ULL * 1024ULL);
        } else {
            ringBuffer.SetStorageMode(zerocap::ReplayStorageMode::Ram);
        }
        ringBuffer.Configure(chosenCodec, srcW, srcH, fpsNum, fpsDen, opts.windowSeconds,
                             opts.maxRamMb * 1024ULL * 1024ULL, opts.resetOnSave, audioConfigs,
                             encodeHdr10P010, monMaxNits, monMinNits);
    } else if (!muxer.Open(opts.outPath, chosenCodec, srcW, srcH, fpsNum, fpsDen, 2.0, audioConfigs,
                           encodeHdr10P010, vp.EncodedWidth(), vp.EncodedHeight(), monMaxNits, monMinNits)) {
        std::fwprintf(stderr, L"Error: Could not open output file: %s\n", opts.outPath.c_str());
        encoder.Shutdown();
        captureWgc.Stop();
        captureDda.Stop();
        vp.Shutdown();
        return 1;
    }

    // Re-anchor shared QPC clock right before starting audio & video capture loops
    QueryPerformanceCounter(&qpcStart);
    if (!audioSpecs.empty()) {
        audioEngine.SetSessionStartQpc(qpcStart.QuadPart);
        audioEngine.Start();
    }
    encoder.RequestForceIdr();
    watchdog.Start(device.Get(), &encoder, usingDda ? nullptr : &captureWgc, usingDda ? &captureDda : nullptr,
                   opts.replay ? nullptr : &muxer, L"",
                   [](const std::wstring& reason, HRESULT errHr) {
                       std::fwprintf(stderr, L"[Watchdog] FAULT: %s (0x%08lX)\n", reason.c_str(), errHr);
                   }, 5);
    zerocap::PlayChime(zerocap::ChimeType::Start, opts.chimesEnabled);

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    const double fpsDouble = static_cast<double>(fpsNum) / fpsDen;
    const uint64_t totalFrames = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(opts.seconds * fpsDouble)));
    uint64_t droppedPoolBusy = 0;
    uint64_t lastEncodedSeq = 0;
    int64_t lastEncodedPts = -1;

    std::vector<double> saveSchedule = opts.saveAtSeconds;
    std::sort(saveSchedule.begin(), saveSchedule.end());
    size_t nextSaveIdx = 0;
    uint32_t savesCompleted = 0;
    bool simFaultInjected = false;
    uint32_t recoveriesSucceeded = 0;

    for (uint64_t frameIdx = 0;
         frameIdx < totalFrames && !g_stopRequested.load(std::memory_order_acquire) && !muxError.load(std::memory_order_acquire);
         ++frameIdx) {
        const double elapsedSec = (static_cast<double>(frameIdx) * fpsDen) / fpsNum;

        if (!simFaultInjected && opts.simulateDeviceLostSec > 0.0 && elapsedSec >= opts.simulateDeviceLostSec) {
            simFaultInjected = true;
            watchdog.InjectSimulatedDeviceLoss();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        if (watchdog.IsFatalExhausted()) {
            std::fwprintf(stderr, L"[Watchdog] Fatal exhaustion: %s\n", watchdog.LastFaultReason().c_str());
            break;
        }
        if (watchdog.IsRecoveryRequested()) {
            zerocap::PlayChime(zerocap::ChimeType::Error, opts.chimesEnabled);
            watchdog.UpdatePipeline(nullptr, nullptr, nullptr, nullptr, nullptr);
            totalCaptured.fetch_add(usingDda ? captureDda.FramesCaptured() : captureWgc.FramesCaptured(), std::memory_order_relaxed);
            totalSubmitted.fetch_add(encoder.FramesSubmitted(), std::memory_order_relaxed);
            encoder.Shutdown();
            captureWgc.Stop();
            captureDda.Stop();
            vp.Shutdown();
            context.Reset();
            device.Reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (FAILED(initVideoPipeline(true))) {
                if (!watchdog.ClearRecoveryRequest()) break;
                continue;
            }
            watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &captureWgc, usingDda ? &captureDda : nullptr, opts.replay ? nullptr : &muxer);
            watchdog.ClearRecoveryRequest();
            ++recoveriesSucceeded;
        }

        if (opts.replay && nextSaveIdx < saveSchedule.size() && elapsedSec >= saveSchedule[nextSaveIdx]) {
            const std::wstring savePath = MakeIndexedOutputPath(opts.outPath, nextSaveIdx + 1, saveSchedule.size());
            const auto sr = ringBuffer.SaveReplay(savePath);
            if (sr.ok) {
                zerocap::PlayChime(zerocap::ChimeType::ReplaySaved, opts.chimesEnabled);
                ++savesCompleted;
                std::wprintf(L"[Replay] Saved %s (%llu frames, %.2fs, %.2f MiB)\n",
                    savePath.c_str(), static_cast<unsigned long long>(sr.framesWritten),
                    sr.durationSeconds, static_cast<double>(sr.bytesWritten) / (1024.0 * 1024.0));
            }
            ++nextSaveIdx;
        }

        const int64_t framePeriodQpc = std::max<int64_t>(1, (qpcFreq.QuadPart * fpsDen) / fpsNum);
        int64_t targetOffsetQpc = static_cast<int64_t>((static_cast<long double>(frameIdx) * qpcFreq.QuadPart * fpsDen) / fpsNum);
        int64_t targetQpc = qpcStart.QuadPart + targetOffsetQpc;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t remainQpc = targetQpc - now.QuadPart;
        if (remainQpc > 0) {
            const int64_t wait100ns = (remainQpc * 10000000LL) / qpcFreq.QuadPart - 2500;
            if (wait100ns > 1000 && timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait100ns;
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer, 100);
                }
            }
            do {
                _mm_pause();
                QueryPerformanceCounter(&now);
            } while (now.QuadPart < targetQpc && !g_stopRequested.load(std::memory_order_acquire));
        } else if (!opts.vfr && (-remainQpc) > framePeriodQpc * 2) {
            const uint64_t wallIdx = static_cast<uint64_t>((static_cast<long double>(now.QuadPart - qpcStart.QuadPart) * fpsNum) / (static_cast<long double>(qpcFreq.QuadPart) * fpsDen));
            if (wallIdx > frameIdx) {
                frameIdx = std::min(wallIdx, totalFrames - 1);
                targetOffsetQpc = static_cast<int64_t>((static_cast<long double>(frameIdx) * qpcFreq.QuadPart * fpsDen) / fpsNum);
                targetQpc = qpcStart.QuadPart + targetOffsetQpc;
            }
        }
        if (g_stopRequested.load(std::memory_order_acquire)) break;

        ComPtr<ID3D11Texture2D> capTex;
        uint32_t capW = 0, capH = 0;
        int64_t frameQpc = 0;
        uint64_t frameSeq = 0;
        const bool got = usingDda
            ? captureDda.AcquireLatestTexture(targetQpc, capTex, capW, capH, frameQpc, frameSeq)
            : captureWgc.AcquireLatestTexture(targetQpc, capTex, capW, capH, frameQpc, frameSeq);
        if (!got || !capTex) continue;

        int64_t pts100ns = 0;
        int64_t dur100ns = 0;
        if (opts.vfr) {
            const int64_t nowPts = std::max<int64_t>(0, ((now.QuadPart - qpcStart.QuadPart) * 10000000LL) / qpcFreq.QuadPart);
            const bool isNew = (lastEncodedPts < 0) || (frameSeq != lastEncodedSeq) || ((nowPts - lastEncodedPts) >= 2500000LL);
            if (!isNew) continue;
            pts100ns = (lastEncodedPts < 0) ? nowPts : std::max<int64_t>(lastEncodedPts + 20000LL, nowPts);
            const int64_t nominal = (10000000LL * fpsDen) / fpsNum;
            dur100ns = (lastEncodedPts < 0) ? nominal : std::max<int64_t>(20000LL, pts100ns - lastEncodedPts);
        } else {
            pts100ns = static_cast<int64_t>((static_cast<long double>(frameIdx) * 10000000.0L * fpsDen) / fpsNum);
            const int64_t nextPts100ns = static_cast<int64_t>((static_cast<long double>(frameIdx + 1) * 10000000.0L * fpsDen) / fpsNum);
            dur100ns = nextPts100ns - pts100ns;
        }

        ComPtr<ID3D11Texture2D> encSurf;
        size_t poolIndex = 0;
        const zerocap::HdrInputSpace inSpace = useHdrCapture ? zerocap::HdrInputSpace::ScRgbFp16 : zerocap::HdrInputSpace::SdrBgra;
        hr = vp.ConvertTexture(capTex.Get(), 0, inSpace, opts.toneMap, monSdrWhite, monMaxNits, &encSurf, &poolIndex, nullptr, capW, capH);
        if (hr == E_PENDING) { ++droppedPoolBusy; continue; }
        if (FAILED(hr)) { watchdog.InjectSimulatedDeviceLoss(); continue; }

        if (SUCCEEDED(encoder.SubmitGpuFrame(encSurf.Get(), poolIndex, pts100ns, dur100ns))) {
            lastEncodedSeq = frameSeq;
            lastEncodedPts = pts100ns;
        }
    }

    if (timer) CloseHandle(timer);
    watchdog.Stop();

    totalCaptured.fetch_add(usingDda ? captureDda.FramesCaptured() : captureWgc.FramesCaptured(), std::memory_order_relaxed);
    totalSubmitted.fetch_add(encoder.FramesSubmitted(), std::memory_order_relaxed);

    encoder.Shutdown();
    audioEngine.Stop();

    if (opts.replay && saveSchedule.empty() && !g_stopRequested.load(std::memory_order_acquire)) {
        if (encodeHdr10P010) {
            const auto hs = vp.ReadHdrStats();
            if (hs.valid) ringBuffer.UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
        }
        const auto sr = ringBuffer.SaveReplay(opts.outPath);
        if (sr.ok) {
            zerocap::PlayChime(zerocap::ChimeType::ReplaySaved, opts.chimesEnabled);
            ++savesCompleted;
        }
    } else if (!opts.replay) {
        if (encodeHdr10P010) {
            const auto hs = vp.ReadHdrStats();
            if (hs.valid) muxer.UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
        }
        muxer.Finalize();
    }

    captureWgc.Stop();
    captureDda.Stop();
    vp.Shutdown();
    zerocap::PlayChime(zerocap::ChimeType::Stop, opts.chimesEnabled);

    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));

    std::wprintf(L"\n=== Run Summary ===\n");
    std::wprintf(L"  Captured frames     : %llu\n", static_cast<unsigned long long>(totalCaptured.load()));
    std::wprintf(L"  Frames submitted    : %llu (pool busy skips: %llu)\n", static_cast<unsigned long long>(totalSubmitted.load()), static_cast<unsigned long long>(droppedPoolBusy));
    std::wprintf(L"  Frames encoded      : %llu\n", static_cast<unsigned long long>(totalEncoded.load()));
    std::wprintf(L"  Watchdog recoveries : %u\n", recoveriesSucceeded);
    std::wprintf(L"  Peak Working Set    : %.2f MiB\n", static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0));
    if (opts.replay) return (savesCompleted > 0 && !muxError.load()) ? 0 : 1;
    return (!muxError.load() && !muxer.HasWriteError() && muxer.FramesWritten() > 0) ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    CliOptions opts;
    if (!ParseArgs(argc, argv, opts)) {
        PrintUsage();
        return (argc <= 1) ? 0 : 1;
    }

    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        std::fwprintf(stderr, L"Error: MFStartup failed (0x%08lX).\n", hr);
        return 1;
    }

    int rc = 0;
    if (opts.probe) {
        rc = RunProbe();
    } else if (opts.testDrift) {
        rc = RunDriftTest();
    } else if (opts.testNvenc1080p) {
        rc = RunNvenc1080pTest(opts.outDir);
    } else if (opts.testTrim) {
        rc = RunTrimSelfTest(opts.outDir);
    } else if (opts.testQa) {
        rc = RunQaSuite(opts.outDir);
    } else if (opts.testBlackwell) {
        rc = RunBlackwellSuite(opts.outDir);
    } else if (opts.testUpdater) {
        wchar_t selfPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
        std::wstring report;
        const bool ok = zerocap::RunUpdaterSelfTest(selfPath, report);
        std::wprintf(L"=== Updater Cryptographic Self-Test ===\n%s  Result             : %s\n", report.c_str(), ok ? L"PASS" : L"FAIL");
        rc = ok ? 0 : 1;
    } else if (opts.verifyFile) {
        std::wstring hex, hErr, signer, sErr;
        const bool hOk = zerocap::ComputeFileSha256(opts.inPath, hex, hErr);
        const bool sOk = zerocap::VerifyAuthenticodeSignature(opts.inPath, signer, sErr);
        std::wprintf(L"=== File Verification ===\n  File         : %s\n  SHA-256      : %s\n",
            opts.inPath.c_str(), hOk ? hex.c_str() : hErr.c_str());
        bool matchOk = true;
        if (!opts.expectedSha256.empty()) {
            const std::wstring exp = ToLower(opts.expectedSha256);
            matchOk = hOk && (hex == exp);
            std::wprintf(L"  Hash Match   : %s\n", matchOk ? L"PASS" : L"MISMATCH");
        }
        std::wprintf(L"  Authenticode : %s (%s)\n", sOk ? L"VALID" : L"INVALID", sOk ? signer.c_str() : sErr.c_str());
        rc = (hOk && matchOk && sOk) ? 0 : 1;
    } else if (opts.checkUpdate) {
        const size_t sl = opts.updateRepo.find(L'/');
        if (sl == std::wstring::npos) {
            std::fwprintf(stderr, L"Invalid --repo format (expected owner/repo)\n");
            rc = 1;
        } else {
            const auto res = zerocap::CheckForGitHubUpdate(
                opts.updateRepo.substr(0, sl), opts.updateRepo.substr(sl + 1), zerocap::kZeroCapVersion);
            if (res.ok) {
                std::wprintf(L"Current: v%s | Latest: %s | Update available: %s\n",
                    res.currentVersion.c_str(), res.latestVersion.c_str(), res.updateAvailable ? L"YES" : L"NO");
                rc = 0;
            } else {
                std::fwprintf(stderr, L"Update check failed: %s\n", res.error.c_str());
                rc = 1;
            }
        }
    } else if (opts.testToneMap) {
        zerocap::ToneMapTestResult tr;
        const bool ok = zerocap::RunHdrToneMapSelfTest(opts.outDir, tr);
        std::wprintf(L"=== HDR10 P010 & Single-Pass HLSL Tone-Mapping GPU Test ===\n");
        std::wprintf(L"  BT.2390  : 200 nit -> Y=%.1f | 1000 nit -> Y=%.1f\n", tr.bt2390_200, tr.bt2390_1000);
        std::wprintf(L"  Mobius   : 200 nit -> Y=%.1f | 1000 nit -> Y=%.1f\n", tr.mobius200, tr.mobius1000);
        std::wprintf(L"  Hable    : 200 nit -> Y=%.1f | 1000 nit -> Y=%.1f\n", tr.hable200, tr.hable1000);
        std::wprintf(L"  Reinhard : 200 nit -> Y=%.1f | 1000 nit -> Y=%.1f\n", tr.reinhard200, tr.reinhard1000);
        std::wprintf(L"  P010 UV Downscale Full Frame : %s\n", tr.downscaleFullFrameOk ? L"PASS" : L"FAIL");
        std::wprintf(L"  Wide-Gamut scRGB Preservation: %s\n", tr.wideGamutPreserved ? L"PASS" : L"FAIL");
        std::wprintf(L"  Single-Pass Compute Shader   : %s\n", tr.computePathUsed ? L"ACTIVE" : L"PS Fallback");
        std::wprintf(L"  GPU HDR10 MaxCLL / MaxFALL   : %u / %u nits\n", tr.measuredMaxCll, tr.measuredMaxFall);
        std::wprintf(L"  Result   : %s (%s)\n", ok ? L"PASS" : L"FAIL", tr.summary.c_str());
        rc = ok ? 0 : 1;
    } else if (opts.trim) {
        if (opts.inPath.empty()) {
            std::fwprintf(stderr, L"Error: --trim requires --in <path.mp4>\n");
            rc = 1;
        } else {
            const auto tr = zerocap::TrimClipLossless(opts.inPath, opts.outPath, opts.trimStartSec, opts.trimEndSec, opts.smartCut);
            std::wprintf(L"=== %s Trim ===\n", opts.smartCut ? L"Smart-Cut" : L"Lossless Keyframe-Aligned");
            std::wprintf(L"  Input   : %s\n  Output  : %s\n", opts.inPath.c_str(), opts.outPath.c_str());
            if (tr.ok) {
                std::wprintf(L"  Range   : requested %.2f..%.2fs -> actual %.3f..%.3fs (smartCutUsed=%s)\n",
                    tr.requestedStartSec, tr.requestedEndSec, tr.actualStartSec, tr.actualEndSec, tr.usedSmartCut ? L"YES" : L"NO");
                std::wprintf(L"  Frames  : copied=%llu, reencoded=%llu, audioTracks=%zu, %.2f MiB in %.1f ms\n",
                    static_cast<unsigned long long>(tr.videoFramesCopied),
                    static_cast<unsigned long long>(tr.videoFramesReencoded),
                    tr.audioTracksCopied,
                    static_cast<double>(tr.bytesWritten) / (1024.0 * 1024.0),
                    tr.elapsedMs);
                rc = 0;
            } else {
                std::fwprintf(stderr, L"  FAIL: %s\n", tr.error.c_str());
                rc = 1;
            }
        }
    } else if (opts.discordExport) {
        if (opts.inPath.empty()) {
            std::fwprintf(stderr, L"Error: --discord-export requires --in <path.mp4>\n");
            rc = 1;
        } else {
            zerocap::DiscordExportOptions dopt;
            dopt.inputPath = opts.inPath;
            dopt.outputPath = opts.outPath;
            dopt.codecOpt = opts.codec;
            dopt.toneMap = (opts.toneMap == zerocap::ToneMapMode::None) ? zerocap::ToneMapMode::Bt2390 : opts.toneMap;
            dopt.targetSizeMb = opts.targetMb;
            dopt.verticalCrop9x16 = opts.vertical;
            dopt.startSec = opts.trimStartSec;
            dopt.endSec = opts.trimEndSec;
            const auto dr = zerocap::ExportForDiscord(dopt);
            std::wprintf(L"=== Pure NVIDIA Discord/Social Auto-Fit Export (target %.2f MB) ===\n", opts.targetMb);
            std::wprintf(L"  Input   : %s\n  Output  : %s\n", opts.inPath.c_str(), opts.outPath.c_str());
            if (dr.ok) {
                std::wprintf(L"  Decoder : %s\n  Encoder : %s (%s)\n",
                    dr.decoderName.c_str(), zerocap::CodecToString(dr.plan.codec), dr.encoderName.c_str());
                std::wprintf(L"  Target  : %ux%u @ %u/%u | V=%u kbps, A=%u kbps | HDR=%s | ToneMap=%s | Vertical=%s\n",
                    dr.plan.outWidth, dr.plan.outHeight, dr.plan.fpsNum, dr.plan.fpsDen,
                    dr.plan.videoBitrateKbps, dr.plan.audioBitrateKbps,
                    dr.plan.inputIsHdr ? L"YES" : L"NO",
                    zerocap::ToneMapToString(dopt.toneMap),
                    opts.vertical ? L"9:16" : L"NO");
                std::wprintf(L"  Result  : %llu bytes (%.3f MB) | %llu frames, %llu audio pkts | Passes=%u | PASS\n",
                    static_cast<unsigned long long>(dr.outputBytes),
                    static_cast<double>(dr.outputBytes) / (1024.0 * 1024.0),
                    static_cast<unsigned long long>(dr.framesEncoded),
                    static_cast<unsigned long long>(dr.audioPacketsEncoded),
                    dr.passesUsed);
                rc = 0;
            } else {
                std::fwprintf(stderr, L"  FAIL: %s (bytes=%llu, passes=%u)\n",
                    dr.error.c_str(), static_cast<unsigned long long>(dr.outputBytes), dr.passesUsed);
                rc = 1;
            }
        }
    } else if (opts.testLowRamSsd) {
        CreateDirectoryW(opts.outDir.c_str(), nullptr);
        const auto adapters = zerocap::EnumerateAdapters();
        const int nvIdx = zerocap::FindPrimaryNvidiaAdapter(adapters);
        if (nvIdx < 0) {
            std::fwprintf(stderr, L"[LowRamSSD] FAIL: No NVIDIA GPU found\n");
            rc = 1;
        } else {
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            HRESULT lhr = zerocap::CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx);
            zerocap::VideoProcessor lvp;
            if (SUCCEEDED(lhr)) lhr = lvp.InitializeEx(dev.Get(), ctx.Get(), 1920, 1080, 1920, 1080, 60, 1, zerocap::VideoOutputFormat::Nv12);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> srcTex;
            ComPtr<ID3D11RenderTargetView> rtv;
            if (SUCCEEDED(lhr)) lhr = dev->CreateTexture2D(&td, nullptr, &srcTex);
            if (SUCCEEDED(lhr)) lhr = dev->CreateRenderTargetView(srcTex.Get(), nullptr, &rtv);

            const std::wstring ramCacheDir = opts.outDir + L"\\qa_lowram_ssd_tmp";
            const std::wstring ramOutPath = opts.outDir + L"\\qa_lowram_ssd.mp4";
            zerocap::RingBuffer lrb;
            lrb.SetStorageMode(zerocap::ReplayStorageMode::Disk, ramCacheDir, 512ULL * 1024ULL * 1024ULL);
            lrb.Configure(zerocap::VideoCodec::Av1, 1920, 1080, 60, 1, 120.0, 64ULL * 1024ULL * 1024ULL, false, {}, false, 1000.0f, 0.01f);

            zerocap::EncoderConfig lec{};
            lec.codec = zerocap::VideoCodec::Av1;
            lec.srcWidth = 1920; lec.srcHeight = 1080;
            lec.encWidth = 1920; lec.encHeight = 1080;
            lec.fpsNum = 60; lec.fpsDen = 1;
            lec.rateControl = zerocap::RateControlMode::PeakConstrainedVbr;
            lec.bitrateKbps = 20000;
            lec.preset = zerocap::NvencPreset::P4;
            lec.tuning = zerocap::NvencTuning::HighQuality;
            lec.multiPass = zerocap::NvencMultiPass::Disabled;
            lec.gopSeconds = 2;
            lec.bFrames = 0;
            lec.spatialAq = false;
            lec.temporalAq = false;
            lec.lookaheadFrames = 0;

            zerocap::NvencEncoder lenc;
            if (SUCCEEDED(lhr)) {
                lhr = lenc.Initialize(dev.Get(), &lvp, lec, [&](zerocap::EncodedPacket&& pkt) {
                    lrb.PushVideoPacket(std::move(pkt));
                });
            }
            bool reuseOk = true;
            if (SUCCEEDED(lhr)) {
                uint64_t reuseHits = 0;
                uint64_t lastSeq = 0;
                for (uint32_t i = 0; i < 360; ++i) {
                    ComPtr<ID3D11Texture2D> surf;
                    size_t slot = 0;
                    const bool isRepeat = (i > 0 && (i % 6) == 3);
                    if (isRepeat && lastSeq != 0) {
                        int waited = 0;
                        HRESULT rhr = S_FALSE;
                        do {
                            rhr = lvp.TryReuseLastConverted(lastSeq, &surf, &slot);
                            if (rhr == S_FALSE) { Sleep(1); ++waited; }
                        } while (rhr == S_FALSE && waited < 500);
                        if (rhr == S_OK) {
                            ++reuseHits;
                            lhr = S_OK;
                        } else {
                            reuseOk = false;
                            lhr = E_FAIL;
                            break;
                        }
                    } else {
                        const float col[4] = {0.1f + 0.002f * i, 0.35f, 0.5f, 1.0f};
                        ctx->ClearRenderTargetView(rtv.Get(), col);
                        lastSeq = static_cast<uint64_t>(i) + 1ULL;
                        int waited = 0;
                        do {
                            // Also exercises non-cached SRV direct-DDA conversion path (cacheInputView = false).
                            lhr = lvp.ConvertTexture(srcTex.Get(), 0, zerocap::HdrInputSpace::SdrBgra,
                                                     zerocap::ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot,
                                                     nullptr, 0, 0, nullptr, /*cacheInputView=*/false, /*contentSeq=*/lastSeq);
                            if (lhr == E_PENDING) { Sleep(1); ++waited; }
                        } while (lhr == E_PENDING && waited < 2000);
                    }
                    if (FAILED(lhr)) break;
                    const int64_t pts = static_cast<int64_t>((static_cast<long double>(i) * 10000000.0L) / 60.0L);
                    const int64_t nPts = static_cast<int64_t>((static_cast<long double>(i + 1) * 10000000.0L) / 60.0L);
                    lenc.SubmitGpuFrame(surf.Get(), slot, pts, nPts - pts);
                }
                // Confirm mismatched sequence ID is cleanly rejected with S_FALSE.
                ComPtr<ID3D11Texture2D> badSurf;
                size_t badSlot = 0;
                const HRESULT missHr = lvp.TryReuseLastConverted(9999999ULL, &badSurf, &badSlot);
                if (missHr != S_FALSE || reuseHits < 50) reuseOk = false;
            }
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
            const double activeWsMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
            const double activePrivMb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
            const double ringRamMb = static_cast<double>(lrb.TotalRamBytes()) / (1024.0 * 1024.0);

            lenc.Shutdown();
            lvp.Shutdown();
            lrb.FlushPendingDiskWrites();
            const double ringDiskMb = static_cast<double>(lrb.TotalDiskBytes()) / (1024.0 * 1024.0);
            const auto lsr = lrb.SaveReplay(ramOutPath, 0.0);
            lrb.Shutdown();
            RemoveDirectoryW(ramCacheDir.c_str());

            const bool ok = SUCCEEDED(lhr) && reuseOk && lsr.ok && lsr.framesWritten == 360 &&
                            ringRamMb < 12.0 && activeWsMb < 200.0 && activePrivMb < 220.0;
            std::wprintf(L"  [LowRamSSD] Pure ASIC 1P SSD Replay       : %s (ws=%.1f MiB, priv=%.1f MiB, ringRam=%.2f MiB, disk=%.2f MiB, f=%llu, reuse=%d)\n",
                ok ? L"PASS" : L"FAIL", activeWsMb, activePrivMb, ringRamMb, ringDiskMb,
                static_cast<unsigned long long>(lsr.framesWritten), reuseOk ? 1 : 0);
            rc = ok ? 0 : 1;
        }
    } else if (opts.record || opts.replay) {
        rc = RunSession(opts);
    }

    zerocap::StopAllChimes();
    MFShutdown();
    winrt::uninit_apartment();
    return rc;
}
