#pragma once

#include "core/dxgi_adapter.h"
#include "core/video_processor.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zerocap {

enum class VideoCodec {
    Av1,
    Hevc,
    H264
};

enum class RateControlMode {
    PeakConstrainedVbr,
    QualityCqp,
    Cbr
};

enum class NvencPreset {
    P1 = 1,
    P2 = 2,
    P3 = 3,
    P4 = 4,
    P5 = 5,
    P6 = 6,
    P7 = 7
};

enum class NvencTuning {
    HighQuality,
    LowLatency,
    UltraLowLatency,
    UltraHighQuality
};

enum class NvencMultiPass {
    Disabled,
    QuarterRes,
    FullRes
};

const wchar_t* CodecToString(VideoCodec codec);
const wchar_t* PresetToString(NvencPreset preset);
const wchar_t* TuningToString(NvencTuning tuning);

struct NvencCodecCaps {
    bool supported = false;
    bool supports10Bit = false;
    bool supportsYuv422 = false;
    bool supportsBFrames = false;
    int maxBFrames = 0;
    bool supportsBRef = false;
    bool supportsLookahead = false;
    int maxLookaheadLevel = 0;
    bool supportsTemporalAq = false;
    bool supportsTemporalFilter = false;
    bool supportsUnidirectionalB = false;
    bool supportsUhq = false;
    int numEncoderEngines = 1;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
};

struct NvidiaProbeReport {
    bool driverLoaded = false;
    uint32_t apiMaxMajor = 0;
    uint32_t apiMaxMinor = 0;
    NvencCodecCaps av1;
    NvencCodecCaps hevc;
    NvencCodecCaps h264;
    VideoCodec recommendedCodec = VideoCodec::H264;
    std::wstring error;

    const NvencCodecCaps& CapsFor(VideoCodec c) const {
        switch (c) {
            case VideoCodec::Av1:  return av1;
            case VideoCodec::Hevc: return hevc;
            default:               return h264;
        }
    }
};

using PacketBytes = std::shared_ptr<const std::vector<uint8_t>>;

struct EncodedPacket {
    PacketBytes data;
    int64_t pts100ns = 0;
    int64_t dts100ns = 0;
    int64_t duration100ns = 0;
    bool isKeyFrame = false;

    bool Empty() const { return !data || data->empty(); }
    size_t Size() const { return data ? data->size() : 0; }
    const uint8_t* Data() const { return data ? data->data() : nullptr; }
};

struct EncoderConfig {
    VideoCodec codec = VideoCodec::Av1;
    uint32_t srcWidth = 1920;
    uint32_t srcHeight = 1080;
    uint32_t encWidth = 1920;
    uint32_t encHeight = 1080;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitrateKbps = 0; // 0 = auto baseline
    RateControlMode rateControl = RateControlMode::PeakConstrainedVbr;
    uint32_t cqpQp = 20;      // Constant QP 14..32 for CQP mode
    NvencPreset preset = NvencPreset::P4;
    NvencTuning tuning = NvencTuning::HighQuality;
    NvencMultiPass multiPass = NvencMultiPass::Disabled;
    uint32_t gopSeconds = 2;
    uint32_t bFrames = 0;
    bool spatialAq = false;
    bool temporalAq = false;
    uint32_t lookaheadFrames = 0;
    uint32_t lookaheadLevel = 0;      // 0..3 or 15 = AUTOSELECT (NVENC 13+)
    bool temporalFilter = false;      // Blackwell hardware Temporal Filtering (auto-enables B>=4)
    bool roiCompetitiveMode = false;  // NVENC hardware QP-Delta Map (Crosshair + HUD priority)
    bool tenBitSdr = false;           // 10-bit BT.709 P010 SDR encoding (eliminates dark banding)
    bool multipassQuarter = false;    // Legacy alias; prefer multiPass
    bool splitFrameAuto = false;
    bool hdr10 = false;
    float maxLuminanceNits = 1000.0f;
    float minLuminanceNits = 0.01f;
    uint32_t maxCll = 1000;
    uint32_t maxFall = 400;
};

// Probes native NVIDIA NVENC capabilities directly from nvEncodeAPI64.dll.
NvidiaProbeReport ProbeNvidiaEncoders(ID3D11Device* device);

VideoCodec SelectNvidiaCodec(const NvidiaProbeReport& report, const std::wstring& codecOpt);

// Computes recommended bitrate (kbps) scaled from 4K60 baselines (AV1 20M, HEVC 30M, H.264 50M).
uint32_t ComputeDefaultBitrateKbps(VideoCodec codec, uint32_t width, uint32_t height, uint32_t fpsNum, uint32_t fpsDen);

// Direct native NVIDIA NVENC hardware encoder (runtime LoadLibraryW("nvEncodeAPI64.dll")).
// Zero added binary bloat, zero-copy D3D11 surface registration, B-frames, AQ, Lookahead,
// Split-Frame Dual-NVENC, AV1/HEVC 10-bit HDR10, and instant forced IDR keyframes.
class NvencEncoder {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;

    NvencEncoder();
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    HRESULT Initialize(
        ID3D11Device* device,
        VideoProcessor* videoProcessor,
        const EncoderConfig& config,
        PacketCallback onPacket);

    // Submits a GPU-resident NV12 or P010 pool texture produced by VideoProcessor.
    // Ownership of poolIndex transfers to NvencEncoder, released as soon as NVENC consumes it.
    HRESULT SubmitGpuFrame(
        ID3D11Texture2D* tex,
        size_t poolIndex,
        int64_t pts100ns,
        int64_t duration100ns);

    // Forces the very next submitted frame to be an IDR/Key frame with SPS/PPS/SeqHdr.
    void RequestForceIdr() { m_forceIdr.store(true, std::memory_order_release); }

    void Finish();
    void Shutdown();

    uint64_t FramesSubmitted() const { return m_framesSubmitted.load(std::memory_order_acquire); }
    uint64_t FramesEncoded() const { return m_framesEncoded.load(std::memory_order_acquire); }
    uint32_t BitrateKbps() const { return m_effectiveBitrateKbps; }
    VideoCodec Codec() const { return m_config.codec; }
    NvencPreset Preset() const { return m_config.preset; }
    bool IsSplitFrameEnabled() const { return m_splitFrameActive; }
    bool IsBFramesEnabled() const { return m_actualBFrames > 0; }
    bool IsUhqActive() const { return m_uhqActive; }
    bool IsTemporalFilterActive() const { return m_temporalFilterActive; }
    bool IsRoiActive() const { return m_roiActive; }
    bool IsTenBitActive() const { return m_tenBitActive; }
    HRESULT LastError() const { return m_lastError.load(std::memory_order_acquire); }
    std::wstring LastErrorText() const;
    std::wstring Summary() const { return m_summary; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    EncoderConfig m_config{};
    uint32_t m_effectiveBitrateKbps = 0;
    uint32_t m_actualBFrames = 0;
    bool m_splitFrameActive = false;
    bool m_uhqActive = false;
    bool m_temporalFilterActive = false;
    bool m_roiActive = false;
    bool m_tenBitActive = false;
    std::wstring m_summary;

    std::atomic<bool> m_forceIdr{false};
    std::atomic<uint64_t> m_framesSubmitted{0};
    std::atomic<uint64_t> m_framesEncoded{0};
    std::atomic<HRESULT> m_lastError{S_OK};
};

} // namespace zerocap
