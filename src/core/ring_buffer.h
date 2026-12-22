#pragma once

#include "core/audio_wasapi.h"
#include "core/nvenc_encoder.h"
#include "core/muxer_fmp4.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zerocap {

enum class ReplayStorageMode {
    Ram,
    Disk
};

struct ReplaySaveResult {
    bool ok = false;
    uint64_t framesWritten = 0;
    uint64_t bytesWritten = 0;
    uint32_t fragmentsFlushed = 0;
    double durationSeconds = 0.0;
    size_t audioTracks = 0;
    bool firstFrameIsKey = false;
    std::wstring error;
};

// Zero-copy bounded GOP-aligned circular buffer for Instant Replay.
// - RAM mode (default): stores encoded packets in DRAM via shared_ptr with zero SSD wear,
//   <1 ms save snapshots, and automatic <1 GiB low-RAM safety trimming.
// - Disk mode (optional): stages only the active ~2s GOP in RAM (~5-15 MB) and flushes
//   completed GOP segments asynchronously to a rotating SSD temp cache (auto-deleted via RAII).
class RingBuffer {
public:
    RingBuffer() = default;
    ~RingBuffer();

    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    // Configure storage backend before Configure(). Defaults to ReplayStorageMode::Ram.
    void SetStorageMode(
        ReplayStorageMode mode,
        const std::wstring& diskCacheDir = L"",
        uint64_t maxDiskBytes = 8192ULL * 1024ULL * 1024ULL);

    void Configure(
        VideoCodec codec,
        uint32_t displayWidth,
        uint32_t displayHeight,
        uint32_t fpsNum,
        uint32_t fpsDen,
        double windowSeconds,
        uint64_t maxRamBytes,
        bool resetOnSave,
        const std::vector<AudioTrackConfig>& audioTracks = {},
        bool isHdr10 = false,
        float maxLuminanceNits = 1000.0f,
        float minLuminanceNits = 0.01f);

    void Shutdown();
    void FlushPendingDiskWrites();

    void PushVideoPacket(EncodedPacket&& pkt);
    void PushAudioPacket(EncodedAudioPacket&& pkt);
    void AddChapter(int64_t pts100ns, const std::string& title);
    void UpdateHdrLightLevel(uint16_t maxCll, uint16_t maxFall);
    void SetHybridFlatMoov(bool enable);
    void SetResetOnSave(bool enable);

    // Saves buffered GOP-aligned window (optionally capped to last maxDurationSec if > 0).
    ReplaySaveResult SaveReplay(const std::wstring& path, double maxDurationSec = 0.0);

    size_t VideoPacketCount() const;
    uint64_t TotalRamBytes() const;
    uint64_t TotalDiskBytes() const;
    ReplayStorageMode StorageMode() const;
    double BufferedDurationSeconds() const;
    bool LowRamWarning() const;
    bool DiskWarning() const;

    // Removes orphaned temp segment files (zc_seg_*.zcseg) left behind after a crash/power loss.
    static void CleanupStaleDiskCache(const std::wstring& diskCacheDir);

private:
    struct DiskSegment;
    struct PendingSegment;

    static bool WritePendingSegmentToDisk(
        const PendingSegment& seg,
        const std::wstring& path,
        std::vector<uint8_t>& scratch,
        uint64_t& outFileBytes);

    void StartDiskWriterLocked();
    void StopDiskWriter();
    void DiskWriterLoop();
    void EvictLocked(std::vector<std::shared_ptr<DiskSegment>>& toRelease);
    void EvictRamLocked();
    void EvictDiskLocked(std::vector<std::shared_ptr<DiskSegment>>& toRelease);
    bool HasAnyVideoLocked() const;
    int64_t EarliestVideoPtsLocked() const;
    int64_t LatestVideoPtsLocked() const;

    mutable std::mutex m_mutex;
    ReplayStorageMode m_storageMode = ReplayStorageMode::Ram;
    std::wstring m_diskCacheDir;
    uint64_t m_maxDiskBytes = 8192ULL * 1024ULL * 1024ULL;
    uint64_t m_generation = 0;
    uint64_t m_nextSegSeq = 1;

    VideoCodec m_codec = VideoCodec::Av1;
    uint32_t m_displayWidth = 0;
    uint32_t m_displayHeight = 0;
    uint32_t m_fpsNum = 60;
    uint32_t m_fpsDen = 1;
    double m_windowSeconds = 60.0;
    uint64_t m_maxRamBytes = 2048ULL * 1024ULL * 1024ULL;
    bool m_resetOnSave = true;
    bool m_isHdr10 = false;
    bool m_hybridFlatMoov = true;
    float m_maxLumNits = 1000.0f;
    float m_minLumNits = 0.01f;
    uint16_t m_measuredMaxCll = 0;
    uint16_t m_measuredMaxFall = 0;

    std::vector<AudioTrackConfig> m_audioTracks;
    CodecInitParams m_cachedParams;
    std::vector<ChapterMarker> m_chapters;

    // Active RAM queue (full window in Ram mode; active in-progress GOP only in Disk mode)
    std::deque<EncodedPacket> m_videoQueue;
    std::vector<std::deque<EncodedAudioPacket>> m_audioQueues;
    uint64_t m_activeRamBytes = 0;

    // Disk mode state (protected by m_mutex)
    std::deque<std::shared_ptr<DiskSegment>> m_diskSegments;
    std::shared_ptr<PendingSegment> m_inFlightWriteSeg;
    std::deque<std::shared_ptr<PendingSegment>> m_diskWriteQueue;
    uint64_t m_pendingRamBytes = 0;
    uint64_t m_totalDiskBytes = 0;
    int64_t m_resetFloorPts = INT64_MIN;

    // Async disk writer thread
    std::condition_variable m_diskCv;
    std::condition_variable m_diskIdleCv;
    bool m_diskStop = false;
    std::thread m_diskWriterThread;

    // Resource guards
    uint64_t m_lastMemCheckTick = 0;
    bool m_cachedSystemLowRam = false;
    bool m_lowRamWarning = false;
    uint64_t m_lastDiskCheckTick = 0;
    bool m_cachedSystemLowDisk = false;
    bool m_diskWarning = false;
};

} // namespace zerocap
