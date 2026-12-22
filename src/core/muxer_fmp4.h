#pragma once

#include "core/audio_wasapi.h"
#include "core/nvenc_encoder.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zerocap {

struct AudioTrackConfig {
    std::string name;
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint32_t bitrateBps = 192000;
    uint32_t primingSamples = 1024;
    std::vector<uint8_t> audioSpecificConfig;
    AudioCodec codec = AudioCodec::AacLc;
    std::vector<uint8_t> flacStreamInfo;
};

struct CodecInitParams {
    std::vector<std::vector<uint8_t>> spsList;
    std::vector<std::vector<uint8_t>> ppsList;
    std::vector<std::vector<uint8_t>> vpsList;
    std::vector<uint8_t> av1SeqHeaderObu;

    bool IsComplete(VideoCodec codec) const {
        switch (codec) {
            case VideoCodec::H264: return !spsList.empty() && !ppsList.empty();
            case VideoCodec::Hevc: return !vpsList.empty() && !spsList.empty() && !ppsList.empty();
            case VideoCodec::Av1:  return !av1SeqHeaderObu.empty();
            default:               return false;
        }
    }
};

struct ChapterMarker {
    int64_t pts100ns = 0;
    std::string title;
};

// Pure C++20 Hybrid Crash-Safe Multi-Track ISO BMFF Fragmented MP4 (fMP4) writer:
// - Real QPC/PTS/DTS timestamps (trun v1 signed CTO for B-frames + per-sample duration)
// - AAC priming delay edit lists (elst), HDR10 mdcv/clli static metadata, clap box
// - Mandatory H.264 High Profile avcC suffix, accurate hvcC temporal layers, udta/name NLE labels
// - Dedicated async disk writer thread (zero hot-path FlushFileBuffers stalls!)
// - Finalized with mfra/tfra/mfro seek index + patched mehd/mvhd durations for instant seeking
class MuxerFmp4 {
public:
    MuxerFmp4() = default;
    ~MuxerFmp4();

    MuxerFmp4(const MuxerFmp4&) = delete;
    MuxerFmp4& operator=(const MuxerFmp4&) = delete;

    bool Open(
        const std::wstring& path,
        VideoCodec codec,
        uint32_t displayWidth,
        uint32_t displayHeight,
        uint32_t fpsNum,
        uint32_t fpsDen,
        double fragmentSeconds = 2.0,
        const std::vector<AudioTrackConfig>& audioTracks = {},
        bool isHdr10 = false,
        uint32_t codedWidth = 0,
        uint32_t codedHeight = 0,
        float maxLuminanceNits = 1000.0f,
        float minLuminanceNits = 0.01f);

    void SetCodecInitParams(const CodecInitParams& params);
    CodecInitParams GetCodecInitParams() const;
    void AddChapter(int64_t pts100ns, const std::string& title);
    // Updates HDR10 clli (MaxCLL / MaxFALL) with live GPU-measured light levels before Finalize().
    void UpdateHdrLightLevel(uint16_t maxCll, uint16_t maxFall);
    // Enables OBS-class Hybrid MP4 finalization (crash-safe fMP4 live -> classic flat moov on clean stop).
    void SetHybridFlatMoov(bool enable) { m_hybridFlatMoov = enable; }
    bool IsHybridFlatMoov() const { return m_hybridFlatMoov; }
    // Batch mode (for Replay saves to .part): skips per-fragment FlushFileBuffers and flushes once at Finalize().
    void SetBatchWriteMode(bool enable) { m_batchWriteMode = enable; }
    bool FinalizedAsClassicMp4() const { return m_finalizedClassicMp4; }

    bool WritePacket(const EncodedPacket& packet);
    bool WriteAudioPacket(const EncodedAudioPacket& packet);

    bool Finalize();

    uint64_t FramesWritten() const { return m_framesWritten.load(std::memory_order_acquire); }
    uint64_t AudioPacketsWritten(uint32_t trackIndex) const;
    uint32_t FragmentsFlushed() const { return m_fragmentsFlushed.load(std::memory_order_acquire); }
    uint64_t BytesWritten() const { return m_bytesWritten.load(std::memory_order_acquire); }
    uint32_t Timescale() const { return m_timescale; }
    uint32_t FrameDurationTicks() const { return m_frameDurationTicks; }
    bool HeaderWritten() const { return m_headerWritten.load(std::memory_order_acquire); }
    bool HasWriteError() const { return m_writeError.load(std::memory_order_acquire); }

    static void ExtractCodecInitParamsFromPacket(
        VideoCodec codec,
        const std::vector<uint8_t>& rawData,
        CodecInitParams& ioParams);
    static void ExtractCodecInitParamsFromPacket(
        VideoCodec codec,
        const uint8_t* rawData,
        size_t size,
        CodecInitParams& ioParams);

private:
    struct PendingSample {
        std::vector<uint8_t> payload;
        bool isKeyFrame = false;
        uint32_t durationTicks = 0;
        int32_t ctoTicks = 0;
        int64_t dtsTicks = 0;
        int64_t ptsTicks = 0;
    };

    struct PendingAudioSample {
        PacketBytes payload;
        uint32_t durationSamples = 1024;
    };

    struct FragIndexEntry {
        uint64_t moofOffset = 0;
        uint64_t timeTicks = 0;
    };

    struct HybridSampleRec {
        uint32_t size = 0;
        uint32_t duration = 0;
        int32_t cto = 0;
        bool isKey = false;
    };

    struct HybridChunkRec {
        uint64_t fileOffset = 0;
        uint32_t sampleCount = 0;
    };

    struct WriteJob {
        std::vector<uint8_t> header; // moof + mdat header
        std::vector<std::vector<uint8_t>> videoPayloads;
        std::vector<PacketBytes> audioPayloads;
        bool flushDisk = false;
    };

    void StartWriterThread();
    void StopWriterThread();
    void WriterLoop();
    bool EnqueueWrite(WriteJob&& job);
    bool WriteAllRaw(const void* data, size_t size);
    bool BuildAndWriteHeader(const std::vector<uint8_t>& codecConfigBox);
    bool FlushFragment();
    bool WriteMfraAndPatchDurations();
    bool FinalizeHybridFlatMoov();

    bool ProcessH264Packet(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample);
    bool ProcessHevcPacket(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample);
    bool ProcessAv1Packet(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample);

    std::vector<uint8_t> BuildAvcCBox() const;
    std::vector<uint8_t> BuildHvcCBox() const;
    std::vector<uint8_t> BuildAv1CBox() const;
    std::vector<uint8_t> BuildEsdsBox(uint16_t trackId, const AudioTrackConfig& at) const;
    std::vector<uint8_t> BuildDflaBox(const AudioTrackConfig& at) const;

    mutable std::mutex m_mutex;
    HANDLE m_file = INVALID_HANDLE_VALUE;
    VideoCodec m_codec = VideoCodec::H264;
    uint32_t m_displayWidth = 0;
    uint32_t m_displayHeight = 0;
    uint32_t m_codedWidth = 0;
    uint32_t m_codedHeight = 0;
    uint32_t m_timescale = 60000;
    uint32_t m_frameDurationTicks = 1000;
    uint64_t m_fragmentTargetTicks = 120000;
    float m_maxLumNits = 1000.0f;
    float m_minLumNits = 0.01f;

    // Positions for duration/metadata patching on Finalize()
    uint64_t m_initMoovPos = 0;
    uint64_t m_clliPos = 0;
    uint64_t m_mvhdDurationPos = 0;
    uint64_t m_vTkhdDurationPos = 0;
    uint64_t m_vMdhdDurationPos = 0;
    uint64_t m_vElstDurationPos = 0;
    uint64_t m_mehdDurationPos = 0;
    std::vector<uint64_t> m_aTkhdDurationPos;
    std::vector<uint64_t> m_aMdhdDurationPos;
    std::vector<uint64_t> m_aElstDurationPos;

    // Live-measured HDR10 light level metadata (0 = use static display fallback)
    uint16_t m_measuredMaxCll = 0;
    uint16_t m_measuredMaxFall = 0;

    // OBS-class Hybrid MP4 flat-moov index state
    bool m_hybridFlatMoov = true;
    bool m_batchWriteMode = false;
    bool m_finalizedClassicMp4 = false;
    std::vector<uint8_t> m_cachedCodecConfigBox;
    std::vector<uint64_t> m_moofPositions;
    std::vector<HybridSampleRec> m_videoHybridSamples;
    std::vector<HybridChunkRec> m_videoHybridChunks;
    std::vector<std::vector<HybridSampleRec>> m_audioHybridSamples;
    std::vector<std::vector<HybridChunkRec>> m_audioHybridChunks;

    // Logical file offset tracking (independent of async writer thread)
    uint64_t m_logicalFileOffset = 0;
    std::vector<FragIndexEntry> m_videoFragIndex;
    std::vector<ChapterMarker> m_chapters;

    std::atomic<bool> m_headerWritten{false};
    std::atomic<bool> m_writeError{false};
    uint32_t m_nextSequenceNumber = 1;
    uint64_t m_nextDecodeTime = 0;
    int64_t m_videoBaseDts100ns = INT64_MIN;
    int64_t m_videoBasePts100ns = INT64_MIN;
    int64_t m_videoFirstPtsTicks = 0;
    bool m_hasHeldVideo = false;
    PendingSample m_heldVideoSample;
    std::vector<int64_t> m_audioFirstPts100ns;
    std::vector<int64_t> m_audioStartDelay100ns;
    std::atomic<uint64_t> m_framesWritten{0};
    std::atomic<uint32_t> m_fragmentsFlushed{0};
    std::atomic<uint64_t> m_bytesWritten{0};

    CodecInitParams m_params;
    std::vector<AudioTrackConfig> m_audioTracks;
    bool m_isHdr10 = false;

    std::vector<PendingSample> m_fragmentSamples;
    uint64_t m_fragmentDurationTicks = 0;
    std::vector<std::vector<PendingAudioSample>> m_audioFragments;
    std::vector<uint64_t> m_audioNextDecodeTime;
    std::vector<uint64_t> m_audioPacketsWritten;
    uint64_t m_audioMaxDuration100ns = 0;

    // Async disk writer queue (bounded blocking backpressure — never errors on long replay saves!)
    std::mutex m_writerMutex;
    std::condition_variable m_writerCv;
    std::condition_variable m_writerSpaceCv;
    std::deque<WriteJob> m_writerQueue;
    bool m_writerStop = false;
    bool m_writerRunning = false;
    std::thread m_writerThread;
};

} // namespace zerocap
