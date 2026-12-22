#include "core/ring_buffer.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace zerocap {

namespace {

constexpr uint64_t kLowRamThresholdBytes = 1024ULL * 1024ULL * 1024ULL;
constexpr uint64_t kLowDiskThresholdBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
// Optimal lean SSD segment targets:
// Flush once every ~2s (1 GOP) or 4 MiB (whichever comes first) in ONE sequential write at
// Windows IoPriorityVeryLow (THREAD_MODE_BACKGROUND_BEGIN). Keeps total ring RAM <10 MiB while
// keeping NVMe write amplification near 1.0x and never competing with game SSD reads!
constexpr int64_t kDiskCoalesceSpan100ns = 20000000LL;         // 2.0 seconds (1 GOP)
constexpr uint64_t kDiskCoalesceBytes = 4ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxPendingDiskRamBytes = 8ULL * 1024ULL * 1024ULL;
constexpr uint32_t kSegMagic = 0x4753435Au; // "ZCSG"
constexpr uint32_t kSegVersion = 1u;

#pragma pack(push, 1)
struct SegFileHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t videoCount;
    uint32_t audioTotalCount;
};

struct SegVideoRecHeader {
    uint8_t type;       // 1
    uint8_t isKeyFrame;
    uint16_t reserved;
    uint32_t payloadSize;
    int64_t pts100ns;
    int64_t dts100ns;
    int64_t duration100ns;
};

struct SegAudioRecHeader {
    uint8_t type;       // 2
    uint8_t reserved1;
    uint16_t reserved2;
    uint32_t trackIndex;
    uint32_t durationSamples;
    uint32_t payloadSize;
    int64_t pts100ns;
    uint64_t sampleIndex;
};
#pragma pack(pop)

bool WriteAllToHandle(HANDLE h, const uint8_t* data, size_t size) {
    size_t off = 0;
    while (off < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - off, 64ULL * 1024ULL * 1024ULL));
        DWORD wr = 0;
        if (!WriteFile(h, data + off, chunk, &wr, nullptr) || wr == 0) {
            return false;
        }
        off += wr;
    }
    return true;
}

bool ReadAllFromHandle(HANDLE h, uint8_t* data, size_t size) {
    size_t off = 0;
    while (off < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - off, 64ULL * 1024ULL * 1024ULL));
        DWORD rd = 0;
        if (!ReadFile(h, data + off, chunk, &rd, nullptr) || rd == 0) {
            return false;
        }
        off += rd;
    }
    return true;
}

bool EnsureDirectoryTree(const std::wstring& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) return true;
    std::filesystem::create_directories(dir, ec);
    return !ec && std::filesystem::is_directory(dir, ec);
}

std::wstring MakeRingPath(const std::wstring& dir, uint64_t gen) {
    wchar_t name[96];
    std::swprintf(name, 96, L"zc_ring_%lu_%llu.zcring",
                  static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long long>(gen));
    if (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        return dir + name;
    }
    return dir + L"\\" + name;
}

} // namespace

// Single rolling circular temp file backed by FILE_ATTRIBUTE_TEMPORARY + FILE_FLAG_DELETE_ON_CLOSE.
// Zero NTFS create/delete churn and Windows Defender re-scanning per GOP; Windows Cache Manager
// keeps hot writes in free/standby OS RAM and only spills to SSD NAND when games need RAM.
struct RingBuffer::RingFile {
    HANDLE hFile = INVALID_HANDLE_VALUE;
    uint64_t generation = 0;
    std::wstring path;

    // stateMutex is strictly leaf-level (never blocks on I/O, never acquires RingBuffer::m_mutex).
    std::mutex stateMutex;
    std::mutex ioMutex;

    struct LiveSpan {
        uint64_t id = 0;
        uint64_t offset = 0;
        uint64_t size = 0;
    };
    std::vector<LiveSpan> liveSpans;
    uint64_t nextSpanId = 1;
    uint64_t liveBytes = 0;
    uint64_t writeHead = 0;

    static std::shared_ptr<RingFile> Open(const std::wstring& filePath, uint64_t gen) {
        HANDLE h = CreateFileW(
            filePath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return nullptr;
        }
        auto rf = std::make_shared<RingFile>();
        rf->hFile = h;
        rf->generation = gen;
        rf->path = filePath;
        return rf;
    }

    ~RingFile() {
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
    }

    bool AllocateSpan(uint64_t size, uint64_t softLimitBytes, uint64_t& outSpanId, uint64_t& outOffset) {
        if (size == 0) return false;
        std::lock_guard<std::mutex> lock(stateMutex);
        auto overlaps = [&](uint64_t off, uint64_t sz) -> bool {
            for (const auto& s : liveSpans) {
                if (off < (s.offset + s.size) && s.offset < (off + sz)) {
                    return true;
                }
            }
            return false;
        };

        if (liveSpans.empty()) {
            writeHead = 0;
        }
        uint64_t maxLiveEnd = 0;
        for (const auto& s : liveSpans) {
            const uint64_t end = s.offset + s.size;
            if (end > maxLiveEnd) maxLiveEnd = end;
        }
        const uint64_t wrapTarget = std::min<uint64_t>(
            softLimitBytes,
            std::max<uint64_t>(32ULL * 1024ULL * 1024ULL, liveBytes + liveBytes / 2 + 16ULL * 1024ULL * 1024ULL));
        if (writeHead >= wrapTarget && !overlaps(0, size)) {
            writeHead = 0;
        }

        uint64_t chosen = 0;
        if (!overlaps(writeHead, size)) {
            chosen = writeHead;
            writeHead += size;
        } else if (!overlaps(0, size)) {
            chosen = 0;
            writeHead = size;
        } else {
            chosen = maxLiveEnd;
            writeHead = maxLiveEnd + size;
        }

        const uint64_t id = nextSpanId++;
        liveSpans.push_back({id, chosen, size});
        liveBytes += size;
        outSpanId = id;
        outOffset = chosen;
        return true;
    }

    void ReleaseSpan(uint64_t spanId) {
        if (spanId == 0) return;
        std::lock_guard<std::mutex> lock(stateMutex);
        for (size_t i = 0; i < liveSpans.size(); ++i) {
            if (liveSpans[i].id == spanId) {
                const uint64_t sz = liveSpans[i].size;
                liveBytes = (liveBytes >= sz) ? (liveBytes - sz) : 0;
                liveSpans[i] = liveSpans.back();
                liveSpans.pop_back();
                return;
            }
        }
    }

    bool WriteAt(uint64_t offset, const uint8_t* data, size_t size) {
        std::lock_guard<std::mutex> lock(ioMutex);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) {
            return false;
        }
        return WriteAllToHandle(hFile, data, size);
    }

    bool ReadAt(uint64_t offset, uint8_t* dst, size_t size) {
        std::lock_guard<std::mutex> lock(ioMutex);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) {
            return false;
        }
        return ReadAllFromHandle(hFile, dst, size);
    }
};

struct RingBuffer::DiskSegment {
    std::shared_ptr<RingFile> ringFile;
    uint64_t spanId = 0;
    uint64_t fileOffset = 0;
    uint64_t seq = 0;
    int64_t startPts = 0;
    int64_t endPts = 0;
    size_t videoPacketCount = 0;
    uint64_t diskBytes = 0;
    CodecInitParams params;

    ~DiskSegment() {
        if (ringFile && spanId != 0) {
            ringFile->ReleaseSpan(spanId);
        }
    }
};

struct RingBuffer::PendingSegment {
    uint64_t seq = 0;
    int64_t startPts = 0;
    int64_t endPts = 0;
    uint64_t payloadBytes = 0;
    CodecInitParams params;
    std::vector<EncodedPacket> videoPackets;
    std::vector<std::vector<EncodedAudioPacket>> audioPackets;
};

namespace {

bool SerializePendingSegment(
    uint32_t videoCount,
    uint32_t audioTotal,
    const std::vector<EncodedPacket>& videoPackets,
    const std::vector<std::vector<EncodedAudioPacket>>& audioPackets,
    std::vector<uint8_t>& scratch) {
    size_t totalBytes = sizeof(SegFileHeader);
    for (const auto& vp : videoPackets) {
        totalBytes += sizeof(SegVideoRecHeader) + vp.Size();
    }
    for (const auto& track : audioPackets) {
        for (const auto& ap : track) {
            totalBytes += sizeof(SegAudioRecHeader) + ap.Size();
        }
    }

    scratch.resize(totalBytes);
    uint8_t* dst = scratch.data();

    SegFileHeader fh{};
    fh.magic = kSegMagic;
    fh.version = kSegVersion;
    fh.videoCount = videoCount;
    fh.audioTotalCount = audioTotal;
    std::memcpy(dst, &fh, sizeof(fh));
    dst += sizeof(fh);

    for (const auto& vp : videoPackets) {
        SegVideoRecHeader vh{};
        vh.type = 1;
        vh.isKeyFrame = vp.isKeyFrame ? 1 : 0;
        vh.reserved = 0;
        vh.payloadSize = static_cast<uint32_t>(vp.Size());
        vh.pts100ns = vp.pts100ns;
        vh.dts100ns = vp.dts100ns;
        vh.duration100ns = vp.duration100ns;
        std::memcpy(dst, &vh, sizeof(vh));
        dst += sizeof(vh);
        if (vh.payloadSize > 0 && vp.Data()) {
            std::memcpy(dst, vp.Data(), vh.payloadSize);
            dst += vh.payloadSize;
        }
    }

    for (const auto& track : audioPackets) {
        for (const auto& ap : track) {
            SegAudioRecHeader ah{};
            ah.type = 2;
            ah.reserved1 = 0;
            ah.reserved2 = 0;
            ah.trackIndex = ap.trackIndex;
            ah.durationSamples = ap.durationSamples;
            ah.payloadSize = static_cast<uint32_t>(ap.Size());
            ah.pts100ns = ap.pts100ns;
            ah.sampleIndex = ap.sampleIndex;
            std::memcpy(dst, &ah, sizeof(ah));
            dst += sizeof(ah);
            if (ah.payloadSize > 0 && ap.Data()) {
                std::memcpy(dst, ap.Data(), ah.payloadSize);
                dst += ah.payloadSize;
            }
        }
    }
    return !scratch.empty();
}

template <typename ReadFn>
bool ReadRingSpan(
    bool valid,
    uint64_t diskBytes,
    size_t audioTrackCount,
    std::vector<uint8_t>& raw,
    ReadFn&& readFn,
    std::vector<EncodedPacket>& outVids,
    std::vector<std::vector<EncodedAudioPacket>>& outAuds) {
    outVids.clear();
    outAuds.assign(audioTrackCount, {});

    if (!valid || diskBytes < sizeof(SegFileHeader) || diskBytes > (512ULL * 1024ULL * 1024ULL)) {
        return false;
    }

    raw.resize(static_cast<size_t>(diskBytes));
    if (!readFn(raw.data(), raw.size())) {
        return false;
    }

    SegFileHeader fh{};
    std::memcpy(&fh, raw.data(), sizeof(fh));
    if (fh.magic != kSegMagic || fh.version != kSegVersion) {
        return false;
    }

    outVids.reserve(fh.videoCount);
    size_t pos = sizeof(SegFileHeader);
    while (pos < raw.size()) {
        const uint8_t recType = raw[pos];
        if (recType == 1) {
            if (pos + sizeof(SegVideoRecHeader) > raw.size()) return false;
            SegVideoRecHeader vh{};
            std::memcpy(&vh, raw.data() + pos, sizeof(vh));
            pos += sizeof(vh);
            if (pos + vh.payloadSize > raw.size()) return false;
            EncodedPacket vp;
            vp.data = std::make_shared<const std::vector<uint8_t>>(raw.begin() + static_cast<ptrdiff_t>(pos),
                                                                    raw.begin() + static_cast<ptrdiff_t>(pos + vh.payloadSize));
            vp.pts100ns = vh.pts100ns;
            vp.dts100ns = vh.dts100ns;
            vp.duration100ns = vh.duration100ns;
            vp.isKeyFrame = (vh.isKeyFrame != 0);
            pos += vh.payloadSize;
            outVids.push_back(std::move(vp));
        } else if (recType == 2) {
            if (pos + sizeof(SegAudioRecHeader) > raw.size()) return false;
            SegAudioRecHeader ah{};
            std::memcpy(&ah, raw.data() + pos, sizeof(ah));
            pos += sizeof(ah);
            if (pos + ah.payloadSize > raw.size()) return false;
            if (ah.trackIndex < outAuds.size()) {
                EncodedAudioPacket ap;
                ap.trackIndex = ah.trackIndex;
                ap.data = std::make_shared<const std::vector<uint8_t>>(raw.begin() + static_cast<ptrdiff_t>(pos),
                                                                        raw.begin() + static_cast<ptrdiff_t>(pos + ah.payloadSize));
                ap.pts100ns = ah.pts100ns;
                ap.sampleIndex = ah.sampleIndex;
                ap.durationSamples = ah.durationSamples;
                outAuds[ah.trackIndex].push_back(std::move(ap));
            }
            pos += ah.payloadSize;
        } else {
            return false;
        }
    }
    return !outVids.empty();
}

} // namespace

RingBuffer::~RingBuffer() {
    Shutdown();
}

void RingBuffer::CleanupStaleDiskCache(const std::wstring& diskCacheDir) {
    if (diskCacheDir.empty()) return;
    std::wstring baseDir = diskCacheDir;
    if (baseDir.back() != L'\\' && baseDir.back() != L'/') baseDir.push_back(L'\\');

    const wchar_t* patterns[] = { L"zc_ring_*.zcring", L"zc_seg_*.zcseg" };
    for (const wchar_t* pat : patterns) {
        std::wstring pattern = baseDir + pat;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::wstring full = baseDir + fd.cFileName;
            DeleteFileW(full.c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
}

void RingBuffer::SetStorageMode(
    ReplayStorageMode mode,
    const std::wstring& diskCacheDir,
    uint64_t maxDiskBytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_storageMode = mode;
    m_diskCacheDir = diskCacheDir;
    m_maxDiskBytes = std::max<uint64_t>(128ULL * 1024ULL * 1024ULL, maxDiskBytes);
}

void RingBuffer::StartDiskWriterLocked() {
    if (m_diskWriterThread.joinable()) return;
    m_diskStop = false;
    m_diskWriterThread = std::thread(&RingBuffer::DiskWriterLoop, this);
}

void RingBuffer::StopDiskWriter() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_diskStop = true;
    }
    m_diskCv.notify_all();
    if (m_diskWriterThread.joinable()) {
        m_diskWriterThread.join();
    }
}

void RingBuffer::Shutdown() {
    StopDiskWriter();
    std::deque<std::shared_ptr<DiskSegment>> oldDiskSegs;
    std::shared_ptr<RingFile> oldRingFile;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_generation;
        oldDiskSegs = std::move(m_diskSegments);
        m_diskSegments.clear();
        oldRingFile = std::move(m_ringFile);
        m_inFlightWriteSeg.reset();
        m_diskWriteQueue.clear();
        m_videoQueue.clear();
        m_audioQueues.clear();
        m_chapters.clear();
        m_activeRamBytes = 0;
        m_pendingRamBytes = 0;
        m_totalDiskBytes = 0;
        m_resetFloorPts = INT64_MIN;
    }
    // Release spans and close FILE_FLAG_DELETE_ON_CLOSE handle outside m_mutex.
    oldDiskSegs.clear();
    oldRingFile.reset();
}

void RingBuffer::FlushPendingDiskWrites() {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_storageMode != ReplayStorageMode::Disk || !m_diskWriterThread.joinable()) return;
    m_diskIdleCv.wait(lock, [&]() {
        return m_diskStop || (m_diskWriteQueue.empty() && !m_inFlightWriteSeg);
    });
}

void RingBuffer::DiskWriterLoop() {
    // Windows background I/O mode + Hybrid-Core EcoQoS keeps SSD writes on efficiency cores
    // at VeryLow I/O priority so game asset/texture streaming ALWAYS preempts ZeroCap!
    THREAD_POWER_THROTTLING_STATE eco{};
    eco.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    eco.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    eco.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &eco, sizeof(eco));
    const bool bgModeOk = (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != FALSE);
    if (!bgModeOk) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
    std::vector<uint8_t> scratch;
    scratch.reserve(2 * 1024 * 1024);
    std::shared_ptr<RingFile> activeRing;

    while (true) {
        std::shared_ptr<PendingSegment> seg;
        std::wstring cacheDir;
        uint64_t gen = 0;
        uint64_t maxDiskBytes = 8192ULL * 1024ULL * 1024ULL;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_diskCv.wait(lock, [&]() { return m_diskStop || !m_diskWriteQueue.empty(); });
            if (m_diskStop && m_diskWriteQueue.empty()) break;
            if (m_diskWriteQueue.empty()) continue;
            seg = m_diskWriteQueue.front();
            m_diskWriteQueue.pop_front();
            m_inFlightWriteSeg = seg;
            cacheDir = m_diskCacheDir;
            gen = m_generation;
            maxDiskBytes = m_maxDiskBytes;
        }

        if (!activeRing || activeRing->generation != gen) {
            activeRing = RingFile::Open(MakeRingPath(cacheDir, gen), gen);
            if (activeRing) {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_generation == gen && !m_diskStop) {
                    m_ringFile = activeRing;
                }
            }
        }

        uint32_t audioTotal = 0;
        for (const auto& track : seg->audioPackets) {
            audioTotal += static_cast<uint32_t>(track.size());
        }
        bool ok = false;
        uint64_t spanId = 0;
        uint64_t fileOffset = 0;
        uint64_t writtenBytes = 0;
        if (activeRing &&
            SerializePendingSegment(static_cast<uint32_t>(seg->videoPackets.size()), audioTotal,
                                    seg->videoPackets, seg->audioPackets, scratch) &&
            activeRing->AllocateSpan(scratch.size(), maxDiskBytes, spanId, fileOffset)) {
            if (activeRing->WriteAt(fileOffset, scratch.data(), scratch.size())) {
                writtenBytes = static_cast<uint64_t>(scratch.size());
                ok = true;
            } else {
                activeRing->ReleaseSpan(spanId);
                spanId = 0;
            }
        }

        std::vector<std::shared_ptr<DiskSegment>> toRelease;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_inFlightWriteSeg.reset();
            if (m_pendingRamBytes >= seg->payloadBytes) m_pendingRamBytes -= seg->payloadBytes;
            else m_pendingRamBytes = 0;

            if (ok && m_generation == gen && !m_diskStop && seg->endPts > m_resetFloorPts) {
                auto ds = std::make_shared<DiskSegment>();
                ds->ringFile = activeRing;
                ds->spanId = spanId;
                ds->fileOffset = fileOffset;
                ds->seq = seg->seq;
                ds->startPts = seg->startPts;
                ds->endPts = seg->endPts;
                ds->videoPacketCount = seg->videoPackets.size();
                ds->diskBytes = writtenBytes;
                ds->params = seg->params;
                m_diskSegments.push_back(std::move(ds));
                m_totalDiskBytes += writtenBytes;
                spanId = 0; // Ownership transferred to DiskSegment.
                EvictLocked(toRelease);
            } else {
                if (!ok && !m_diskWarning) {
                    m_diskWarning = true;
                    std::fwprintf(stderr, L"[RingBuffer] Failed writing SSD replay ring buffer in %s\n", cacheDir.c_str());
                }
            }
        }
        if (spanId != 0 && activeRing) {
            activeRing->ReleaseSpan(spanId);
        }
        toRelease.clear();
        // Keep scratch buffer lean so transient bitrate spikes never pin large RAM!
        if (scratch.capacity() > 6ULL * 1024ULL * 1024ULL) {
            std::vector<uint8_t>().swap(scratch);
            scratch.reserve(2 * 1024 * 1024);
        }
        m_diskIdleCv.notify_all();
    }
    activeRing.reset();
    if (bgModeOk) {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
}

void RingBuffer::Configure(
    VideoCodec codec,
    uint32_t displayWidth,
    uint32_t displayHeight,
    uint32_t fpsNum,
    uint32_t fpsDen,
    double windowSeconds,
    uint64_t maxRamBytes,
    bool resetOnSave,
    const std::vector<AudioTrackConfig>& audioTracks,
    bool isHdr10,
    float maxLuminanceNits,
    float minLuminanceNits) {
    StopDiskWriter();

    std::deque<std::shared_ptr<DiskSegment>> oldDiskSegs;
    std::shared_ptr<RingFile> oldRingFile;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_generation;
        m_nextSegSeq = 1;
        oldDiskSegs = std::move(m_diskSegments);
        m_diskSegments.clear();
        oldRingFile = std::move(m_ringFile);
        m_inFlightWriteSeg.reset();
        m_diskWriteQueue.clear();

        m_codec = codec;
        m_displayWidth = displayWidth;
        m_displayHeight = displayHeight;
        m_fpsNum = fpsNum > 0 ? fpsNum : 60;
        m_fpsDen = fpsDen > 0 ? fpsDen : 1;
        m_windowSeconds = std::max(2.0, windowSeconds);
        m_maxRamBytes = std::max<uint64_t>(16ULL * 1024ULL * 1024ULL, maxRamBytes);
        m_resetOnSave = resetOnSave;
        m_isHdr10 = isHdr10;
        m_maxLumNits = maxLuminanceNits;
        m_minLumNits = minLuminanceNits;
        m_measuredMaxCll = 0;
        m_measuredMaxFall = 0;
        m_audioTracks = audioTracks;
        m_cachedParams = CodecInitParams{};
        m_chapters.clear();
        m_videoQueue.clear();
        m_audioQueues.assign(audioTracks.size(), {});
        m_activeRamBytes = 0;
        m_pendingRamBytes = 0;
        m_totalDiskBytes = 0;
        m_resetFloorPts = INT64_MIN;
        m_lastMemCheckTick = 0;
        m_cachedSystemLowRam = false;
        m_lowRamWarning = false;
        m_lastDiskCheckTick = 0;
        m_cachedSystemLowDisk = false;
        m_diskWarning = false;

        if (m_storageMode == ReplayStorageMode::Disk) {
            if (m_diskCacheDir.empty() || !EnsureDirectoryTree(m_diskCacheDir)) {
                wchar_t tmpDir[MAX_PATH]{};
                if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
                    m_diskCacheDir = std::wstring(tmpDir) + L"ZeroCapReplayCache";
                    EnsureDirectoryTree(m_diskCacheDir);
                }
            }
            if (!m_diskCacheDir.empty() && EnsureDirectoryTree(m_diskCacheDir)) {
                StartDiskWriterLocked();
            } else {
                // Graceful fallback to RAM if no writable temp folder exists.
                m_storageMode = ReplayStorageMode::Ram;
                m_diskWarning = true;
            }
        }
    }
    oldDiskSegs.clear();
    oldRingFile.reset();
}

bool RingBuffer::HasAnyVideoLocked() const {
    return !m_videoQueue.empty() || !m_diskSegments.empty() || m_inFlightWriteSeg || !m_diskWriteQueue.empty();
}

int64_t RingBuffer::EarliestVideoPtsLocked() const {
    if (!m_diskSegments.empty()) return m_diskSegments.front()->startPts;
    if (m_inFlightWriteSeg) return m_inFlightWriteSeg->startPts;
    if (!m_diskWriteQueue.empty()) return m_diskWriteQueue.front()->startPts;
    if (!m_videoQueue.empty()) return m_videoQueue.front().pts100ns;
    return 0;
}

int64_t RingBuffer::LatestVideoPtsLocked() const {
    if (!m_videoQueue.empty()) return m_videoQueue.back().pts100ns;
    if (!m_diskWriteQueue.empty()) return m_diskWriteQueue.back()->endPts;
    if (m_inFlightWriteSeg) return m_inFlightWriteSeg->endPts;
    if (!m_diskSegments.empty()) return m_diskSegments.back()->endPts;
    return 0;
}

void RingBuffer::PushVideoPacket(EncodedPacket&& pkt) {
    if (pkt.Empty()) return;

    std::vector<std::shared_ptr<DiskSegment>> toRelease;
    bool notifyWriter = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        CodecInitParams prevParams;
        const bool needPrevParams = (m_storageMode == ReplayStorageMode::Disk && pkt.isKeyFrame && !m_videoQueue.empty());
        if (needPrevParams) {
            prevParams = m_cachedParams;
        }
        // Refresh CodecInitParams on every IDR so post-GPU-recovery replays never carry stale SPS/PPS/SeqHdr!
        if (pkt.isKeyFrame) {
            CodecInitParams fresh{};
            MuxerFmp4::ExtractCodecInitParamsFromPacket(m_codec, pkt.Data(), pkt.Size(), fresh);
            if (fresh.IsComplete(m_codec)) {
                m_cachedParams = std::move(fresh);
            }
        }

        if (!HasAnyVideoLocked() && !pkt.isKeyFrame) {
            return;
        }

        auto subClamped = [](uint64_t& dst, uint64_t delta) {
            dst = (dst >= delta) ? (dst - delta) : 0;
        };

        // In Disk mode, coalesce completed GOPs into ~4-second (or 16 MiB) keyframe-aligned
        // sequential blocks and flush asynchronously so SSD WAF stays ~1.0x and RAM stays <24 MiB!
        if (m_storageMode == ReplayStorageMode::Disk && pkt.isKeyFrame && !m_videoQueue.empty()) {
            // Guarantee segment always begins on a clean IDR keyframe.
            while (!m_videoQueue.empty() && !m_videoQueue.front().isKeyFrame) {
                subClamped(m_activeRamBytes, m_videoQueue.front().Size());
                m_videoQueue.pop_front();
            }
            const int64_t activeSpan = !m_videoQueue.empty() ? (pkt.pts100ns - m_videoQueue.front().pts100ns) : 0;
            const bool readyToSpill = !m_videoQueue.empty() &&
                (activeSpan >= kDiskCoalesceSpan100ns || m_activeRamBytes >= kDiskCoalesceBytes);
            if (readyToSpill) {
                auto seg = std::make_shared<PendingSegment>();
                seg->seq = m_nextSegSeq++;
                seg->startPts = m_videoQueue.front().pts100ns;
                int64_t maxPts = seg->startPts;
                seg->params = prevParams.IsComplete(m_codec) ? prevParams : m_cachedParams;
                seg->videoPackets.reserve(m_videoQueue.size());
                uint64_t movedBytes = 0;
                while (!m_videoQueue.empty()) {
                    if (m_videoQueue.front().pts100ns > maxPts) maxPts = m_videoQueue.front().pts100ns;
                    movedBytes += m_videoQueue.front().Size();
                    seg->videoPackets.push_back(std::move(m_videoQueue.front()));
                    m_videoQueue.pop_front();
                }
                seg->endPts = maxPts;
                seg->audioPackets.resize(m_audioQueues.size());
                for (size_t k = 0; k < m_audioQueues.size(); ++k) {
                    while (!m_audioQueues[k].empty() && m_audioQueues[k].front().pts100ns < pkt.pts100ns) {
                        movedBytes += m_audioQueues[k].front().Size();
                        seg->audioPackets[k].push_back(std::move(m_audioQueues[k].front()));
                        m_audioQueues[k].pop_front();
                    }
                }
                seg->payloadBytes = movedBytes;
                subClamped(m_activeRamBytes, movedBytes);

                // Backpressure guard: cap pending async write queue tightly at 24 MiB.
                // If an older queued segment must be dropped, also evict older on-disk segments
                // preceding it so the saved replay timeline stays contiguous (no 4s A/V hole!).
                bool droppedPending = false;
                while (!m_diskWriteQueue.empty() && (m_pendingRamBytes + movedBytes) > kMaxPendingDiskRamBytes) {
                    subClamped(m_pendingRamBytes, m_diskWriteQueue.front()->payloadBytes);
                    m_diskWriteQueue.pop_front();
                    m_diskWarning = true;
                    droppedPending = true;
                }
                if (droppedPending) {
                    while (!m_diskSegments.empty()) {
                        auto oldSeg = std::move(m_diskSegments.front());
                        m_diskSegments.pop_front();
                        subClamped(m_totalDiskBytes, oldSeg->diskBytes);
                        toRelease.push_back(std::move(oldSeg));
                    }
                }
                m_pendingRamBytes += movedBytes;
                m_diskWriteQueue.push_back(std::move(seg));
                notifyWriter = true;
            }
        }

        m_activeRamBytes += pkt.Size();
        m_videoQueue.push_back(std::move(pkt));
        EvictLocked(toRelease);
    }
    if (notifyWriter) m_diskCv.notify_one();
    toRelease.clear();
}

void RingBuffer::PushAudioPacket(EncodedAudioPacket&& pkt) {
    if (pkt.Empty()) return;

    std::vector<std::shared_ptr<DiskSegment>> toRelease;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (pkt.trackIndex >= m_audioQueues.size()) return;
        m_activeRamBytes += pkt.Size();
        m_audioQueues[pkt.trackIndex].push_back(std::move(pkt));
        EvictLocked(toRelease);
    }
    toRelease.clear();
}

void RingBuffer::AddChapter(int64_t pts100ns, const std::string& title) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_chapters.push_back({pts100ns, title});
}

void RingBuffer::UpdateHdrLightLevel(uint16_t maxCll, uint16_t maxFall) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (maxCll > m_measuredMaxCll) m_measuredMaxCll = maxCll;
    if (maxFall > m_measuredMaxFall) m_measuredMaxFall = maxFall;
}

void RingBuffer::SetHybridFlatMoov(bool enable) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hybridFlatMoov = enable;
}

void RingBuffer::SetResetOnSave(bool enable) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_resetOnSave = enable;
}

void RingBuffer::EvictLocked(std::vector<std::shared_ptr<DiskSegment>>& toRelease) {
    if (m_storageMode == ReplayStorageMode::Disk) {
        EvictDiskLocked(toRelease);
    } else {
        EvictRamLocked();
    }
}

void RingBuffer::EvictRamLocked() {
    const ULONGLONG nowTick = GetTickCount64();
    if (m_lastMemCheckTick == 0 || (nowTick - m_lastMemCheckTick) >= 1000) {
        m_lastMemCheckTick = nowTick;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            m_cachedSystemLowRam = (ms.ullAvailPhys < kLowRamThresholdBytes);
            if (m_cachedSystemLowRam && !m_lowRamWarning) {
                m_lowRamWarning = true;
                std::fwprintf(stderr, L"[RingBuffer] Low system RAM warning (<1 GiB free); trimming oldest GOPs.\n");
            }
        }
    }

    // Bound audio queues even when video queue is still waiting for its first IDR.
    if (m_videoQueue.empty()) {
        const uint64_t audioCap = std::min<uint64_t>(m_maxRamBytes / 4, 64ULL * 1024ULL * 1024ULL);
        for (auto& aq : m_audioQueues) {
            while (!aq.empty() && m_activeRamBytes > audioCap) {
                const size_t sz = aq.front().Size();
                m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                aq.pop_front();
            }
        }
        return;
    }

    const int64_t window100ns = static_cast<int64_t>(m_windowSeconds * 10000000.0);
    auto findNextKeyframe = [&]() -> size_t {
        for (size_t i = 1; i < m_videoQueue.size(); ++i) {
            if (m_videoQueue[i].isKeyFrame) return i;
        }
        return 0;
    };

    while (m_videoQueue.size() > 1) {
        const int64_t span100ns = m_videoQueue.back().pts100ns - m_videoQueue.front().pts100ns;
        const bool overWindow = span100ns > window100ns;
        const bool overRam = (m_activeRamBytes > m_maxRamBytes) || (m_cachedSystemLowRam && m_activeRamBytes > (m_maxRamBytes / 2));
        if (!overWindow && !overRam) break;

        const size_t nextKey = findNextKeyframe();
        if (nextKey == 0) {
            // Hard safety valve: if a single GOP exceeds 2x RAM cap, drop oldest frames to prevent OOM.
            if (m_activeRamBytes > m_maxRamBytes * 2) {
                const size_t sz = m_videoQueue.front().Size();
                m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                m_videoQueue.pop_front();
                continue;
            }
            break;
        }

        if (overWindow && !overRam) {
            const int64_t remainingSpan = m_videoQueue.back().pts100ns - m_videoQueue[nextKey].pts100ns;
            if (remainingSpan < static_cast<int64_t>(window100ns * 0.75)) break;
        }

        for (size_t i = 0; i < nextKey; ++i) {
            const size_t sz = m_videoQueue.front().Size();
            m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
            m_videoQueue.pop_front();
        }
    }

    const int64_t floorPts = m_videoQueue.front().pts100ns;
    // Keep 1 AAC priming pre-roll packet (~22 ms) before floorPts so elst media_time=1024 never trims real audio!
    const int64_t audioFloorPts = floorPts - 250000LL;
    for (auto& aq : m_audioQueues) {
        while (!aq.empty() && aq.front().pts100ns < audioFloorPts) {
            const size_t sz = aq.front().Size();
            m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
            aq.pop_front();
        }
    }
    while (!m_chapters.empty() && m_chapters.front().pts100ns < floorPts) {
        m_chapters.erase(m_chapters.begin());
    }
}

void RingBuffer::EvictDiskLocked(std::vector<std::shared_ptr<DiskSegment>>& toRelease) {
    const ULONGLONG nowTick = GetTickCount64();
    if (m_lastDiskCheckTick == 0 || (nowTick - m_lastDiskCheckTick) >= 2000) {
        m_lastDiskCheckTick = nowTick;
        ULARGE_INTEGER avail{};
        if (!m_diskCacheDir.empty() && GetDiskFreeSpaceExW(m_diskCacheDir.c_str(), &avail, nullptr, nullptr)) {
            m_cachedSystemLowDisk = (avail.QuadPart < kLowDiskThresholdBytes);
            if (m_cachedSystemLowDisk && !m_diskWarning) {
                m_diskWarning = true;
                std::fwprintf(stderr, L"[RingBuffer] Low free SSD space (<2 GiB); trimming oldest cache segments.\n");
            }
        }
    }

    // Bound audio queues if waiting for first keyframe.
    if (!HasAnyVideoLocked()) {
        const uint64_t audioCap = 32ULL * 1024ULL * 1024ULL;
        for (auto& aq : m_audioQueues) {
            while (!aq.empty() && m_activeRamBytes > audioCap) {
                const size_t sz = aq.front().Size();
                m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                aq.pop_front();
            }
        }
        return;
    }

    const int64_t window100ns = static_cast<int64_t>(m_windowSeconds * 10000000.0);
    const int64_t latestPts = LatestVideoPtsLocked();

    while (!m_diskSegments.empty()) {
        const bool hasFollowup = (m_diskSegments.size() > 1) || m_inFlightWriteSeg || !m_diskWriteQueue.empty() || !m_videoQueue.empty();
        if (!hasFollowup) break;

        const int64_t span100ns = latestPts - m_diskSegments.front()->startPts;
        const bool overWindow = span100ns > window100ns;
        const bool overDisk = (m_totalDiskBytes > m_maxDiskBytes) || (m_cachedSystemLowDisk && m_totalDiskBytes > (m_maxDiskBytes / 2));
        if (!overWindow && !overDisk) break;

        if (overWindow && !overDisk) {
            int64_t nextStartPts = latestPts;
            if (m_diskSegments.size() > 1) nextStartPts = m_diskSegments[1]->startPts;
            else if (m_inFlightWriteSeg) nextStartPts = m_inFlightWriteSeg->startPts;
            else if (!m_diskWriteQueue.empty()) nextStartPts = m_diskWriteQueue.front()->startPts;
            else if (!m_videoQueue.empty()) nextStartPts = m_videoQueue.front().pts100ns;
            const int64_t remainingSpan = latestPts - nextStartPts;
            if (remainingSpan < static_cast<int64_t>(window100ns * 0.75)) break;
        }

        auto oldSeg = std::move(m_diskSegments.front());
        m_diskSegments.pop_front();
        if (m_totalDiskBytes >= oldSeg->diskBytes) m_totalDiskBytes -= oldSeg->diskBytes;
        else m_totalDiskBytes = 0;
        toRelease.push_back(std::move(oldSeg));
    }

    const int64_t floorPts = EarliestVideoPtsLocked();
    const int64_t audioFloorPts = floorPts - 250000LL;
    for (auto& aq : m_audioQueues) {
        while (!aq.empty() && aq.front().pts100ns < audioFloorPts) {
            const size_t sz = aq.front().Size();
            m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
            aq.pop_front();
        }
    }
    while (!m_chapters.empty() && m_chapters.front().pts100ns < floorPts) {
        m_chapters.erase(m_chapters.begin());
    }
}

ReplaySaveResult RingBuffer::SaveReplay(const std::wstring& path, double maxDurationSec) {
    ReplaySaveResult res;

    // Copy snapshot metadata & shared_ptr refs under lock (< 1 ms, ZERO byte duplication!).
    ReplayStorageMode modeSnap = ReplayStorageMode::Ram;
    VideoCodec codecSnap = VideoCodec::Av1;
    uint32_t wSnap = 0, hSnap = 0, fpsNumSnap = 60, fpsDenSnap = 1;
    bool hdrSnap = false;
    bool hybridSnap = true;
    float maxLumSnap = 1000.0f, minLumSnap = 0.01f;
    uint16_t maxCllSnap = 0, maxFallSnap = 0;
    CodecInitParams paramsSnap;
    std::vector<AudioTrackConfig> tracksSnap;
    std::vector<ChapterMarker> chaptersSnap;

    // RAM-mode snapshot OR active open GOP in Disk mode
    std::vector<EncodedPacket> videoSnap;
    std::vector<std::vector<EncodedAudioPacket>> audioSnap;

    // Disk-mode snapshot (RAII keeps temp files alive even if ring evicts while saving!)
    std::vector<std::shared_ptr<DiskSegment>> diskSegsSnap;
    std::vector<std::shared_ptr<PendingSegment>> pendingSegsSnap;
    int64_t startPts = 0;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!HasAnyVideoLocked() || !m_cachedParams.IsComplete(m_codec)) {
            res.error = L"Replay buffer warming up — wait a moment";
            return res;
        }

        modeSnap = m_storageMode;
        codecSnap = m_codec;
        wSnap = m_displayWidth;
        hSnap = m_displayHeight;
        fpsNumSnap = m_fpsNum;
        fpsDenSnap = m_fpsDen;
        hdrSnap = m_isHdr10;
        hybridSnap = m_hybridFlatMoov;
        maxLumSnap = m_maxLumNits;
        minLumSnap = m_minLumNits;
        maxCllSnap = m_measuredMaxCll;
        maxFallSnap = m_measuredMaxFall;
        paramsSnap = m_cachedParams;
        tracksSnap = m_audioTracks;

        if (modeSnap == ReplayStorageMode::Ram) {
            size_t startIdx = 0;
            if (maxDurationSec > 0.5) {
                const int64_t cutoffPts = m_videoQueue.back().pts100ns - static_cast<int64_t>(maxDurationSec * 10000000.0);
                for (size_t i = 0; i < m_videoQueue.size(); ++i) {
                    if (m_videoQueue[i].isKeyFrame && m_videoQueue[i].pts100ns <= cutoffPts) {
                        startIdx = i;
                    }
                }
            }
            while (startIdx < m_videoQueue.size() && !m_videoQueue[startIdx].isKeyFrame) {
                ++startIdx;
            }
            if (startIdx >= m_videoQueue.size()) {
                res.error = L"No complete keyframe in replay buffer";
                return res;
            }

            startPts = m_videoQueue[startIdx].pts100ns;
            videoSnap.reserve(m_videoQueue.size() - startIdx);
            for (size_t i = startIdx; i < m_videoQueue.size(); ++i) {
                videoSnap.push_back(m_videoQueue[i]); // O(1) shared_ptr ref bump!
            }
            audioSnap.resize(m_audioQueues.size());
            const int64_t aStartPts = startPts - 220000LL; // 1 AAC pre-roll packet for priming
            for (size_t k = 0; k < m_audioQueues.size(); ++k) {
                for (const auto& ap : m_audioQueues[k]) {
                    if (ap.pts100ns >= aStartPts) {
                        audioSnap[k].push_back(ap);
                    }
                }
            }
        } else {
            // Disk mode: build ordered snapshot across DiskSegments -> in-flight -> writeQueue -> active GOP
            std::vector<std::shared_ptr<DiskSegment>> allDisk(m_diskSegments.begin(), m_diskSegments.end());
            std::vector<std::shared_ptr<PendingSegment>> allPending;
            if (m_inFlightWriteSeg) allPending.push_back(m_inFlightWriteSeg);
            for (const auto& ps : m_diskWriteQueue) allPending.push_back(ps);

            // Identify earliest chunk or tail-aligned starting chunk (every segment begins with an IDR!)
            enum class StartKind { Disk, Pending, Active };
            StartKind startKind = StartKind::Active;
            size_t startIdx = 0;
            bool foundStart = false;

            if (!allDisk.empty()) { startKind = StartKind::Disk; startIdx = 0; foundStart = true; }
            else if (!allPending.empty()) { startKind = StartKind::Pending; startIdx = 0; foundStart = true; }
            else if (!m_videoQueue.empty() && m_videoQueue.front().isKeyFrame) { startKind = StartKind::Active; startIdx = 0; foundStart = true; }

            if (maxDurationSec > 0.5 && foundStart) {
                const int64_t cutoffPts = LatestVideoPtsLocked() - static_cast<int64_t>(maxDurationSec * 10000000.0);
                for (size_t i = 0; i < allDisk.size(); ++i) {
                    if (allDisk[i]->startPts <= cutoffPts) { startKind = StartKind::Disk; startIdx = i; }
                }
                for (size_t i = 0; i < allPending.size(); ++i) {
                    if (allPending[i]->startPts <= cutoffPts) { startKind = StartKind::Pending; startIdx = i; }
                }
                for (size_t i = 0; i < m_videoQueue.size(); ++i) {
                    if (m_videoQueue[i].isKeyFrame && m_videoQueue[i].pts100ns <= cutoffPts) {
                        startKind = StartKind::Active;
                        startIdx = i;
                    }
                }
            }

            if (!foundStart) {
                res.error = L"No complete keyframe in replay buffer";
                return res;
            }

            if (startKind == StartKind::Disk) {
                startPts = allDisk[startIdx]->startPts;
                if (allDisk[startIdx]->params.IsComplete(m_codec)) paramsSnap = allDisk[startIdx]->params;
                for (size_t i = startIdx; i < allDisk.size(); ++i) diskSegsSnap.push_back(allDisk[i]);
                pendingSegsSnap = std::move(allPending);
                videoSnap.assign(m_videoQueue.begin(), m_videoQueue.end());
            } else if (startKind == StartKind::Pending) {
                startPts = allPending[startIdx]->startPts;
                if (allPending[startIdx]->params.IsComplete(m_codec)) paramsSnap = allPending[startIdx]->params;
                for (size_t i = startIdx; i < allPending.size(); ++i) pendingSegsSnap.push_back(allPending[i]);
                videoSnap.assign(m_videoQueue.begin(), m_videoQueue.end());
            } else {
                while (startIdx < m_videoQueue.size() && !m_videoQueue[startIdx].isKeyFrame) ++startIdx;
                if (startIdx >= m_videoQueue.size()) {
                    res.error = L"No complete keyframe in replay buffer";
                    return res;
                }
                startPts = m_videoQueue[startIdx].pts100ns;
                videoSnap.assign(m_videoQueue.begin() + static_cast<ptrdiff_t>(startIdx), m_videoQueue.end());
            }

            audioSnap.resize(m_audioQueues.size());
            const int64_t aStartPts = startPts - 220000LL; // 1 AAC pre-roll packet for priming
            for (size_t k = 0; k < m_audioQueues.size(); ++k) {
                for (const auto& ap : m_audioQueues[k]) {
                    if (ap.pts100ns >= aStartPts) {
                        audioSnap[k].push_back(ap);
                    }
                }
            }
        }

        for (const auto& ch : m_chapters) {
            if (ch.pts100ns >= startPts) {
                chaptersSnap.push_back({ch.pts100ns - startPts, ch.title});
            }
        }
    }

    MuxerFmp4 muxer;
    muxer.SetHybridFlatMoov(hybridSnap);
    muxer.SetBatchWriteMode(true); // .part atomic write: flush once at Finalize() instead of 600x per-fragment!
    if (!muxer.Open(path, codecSnap, wSnap, hSnap, fpsNumSnap, fpsDenSnap, 2.0, tracksSnap, hdrSnap, 0, 0, maxLumSnap, minLumSnap)) {
        res.error = L"Failed to create replay file on disk";
        return res;
    }
    muxer.SetCodecInitParams(paramsSnap);
    if (maxCllSnap > 0) {
        muxer.UpdateHdrLightLevel(maxCllSnap, maxFallSnap);
    }
    for (const auto& ch : chaptersSnap) {
        muxer.AddChapter(ch.pts100ns, ch.title);
    }

    bool firstWritten = false;
    int64_t savedEndPts = startPts;
    std::vector<std::deque<EncodedAudioPacket>> pendingAud(tracksSnap.size());

    auto writeChunk = [&](const std::vector<EncodedPacket>& vids,
                          const std::vector<std::vector<EncodedAudioPacket>>& auds) -> bool {
        const int64_t aStartPts = startPts - 220000LL;
        for (size_t k = 0; k < auds.size() && k < pendingAud.size(); ++k) {
            for (const auto& ap : auds[k]) {
                if (ap.pts100ns >= aStartPts) {
                    pendingAud[k].push_back(ap);
                }
            }
        }
        for (const auto& vp : vids) {
            if (!firstWritten) {
                if (!vp.isKeyFrame) continue;
                res.firstFrameIsKey = true;
                firstWritten = true;
            }
            if (!muxer.WritePacket(vp)) {
                muxer.Finalize();
                res.error = L"Disk write error while saving replay";
                return false;
            }
            if (vp.pts100ns > savedEndPts) savedEndPts = vp.pts100ns;
            for (size_t k = 0; k < pendingAud.size(); ++k) {
                while (!pendingAud[k].empty() && pendingAud[k].front().pts100ns <= vp.pts100ns) {
                    if (!muxer.WriteAudioPacket(pendingAud[k].front())) {
                        muxer.Finalize();
                        res.error = L"Disk write error while saving replay audio";
                        return false;
                    }
                    pendingAud[k].pop_front();
                }
            }
        }
        return true;
    };

    if (modeSnap == ReplayStorageMode::Disk) {
        std::vector<EncodedPacket> segVids;
        std::vector<std::vector<EncodedAudioPacket>> segAuds;
        std::vector<uint8_t> rawReadBuf;
        rawReadBuf.reserve(2 * 1024 * 1024);
        for (const auto& ds : diskSegsSnap) {
            const bool spanValid = (ds && ds->ringFile);
            if (!ReadRingSpan(spanValid, ds ? ds->diskBytes : 0, tracksSnap.size(), rawReadBuf,
                              [&](uint8_t* dst, size_t sz) { return ds->ringFile->ReadAt(ds->fileOffset, dst, sz); },
                              segVids, segAuds)) {
                muxer.Finalize();
                res.error = L"Failed to read SSD replay ring buffer segment";
                return res;
            }
            if (!writeChunk(segVids, segAuds)) return res;
        }
        for (const auto& ps : pendingSegsSnap) {
            if (!writeChunk(ps->videoPackets, ps->audioPackets)) return res;
        }
    }

    if (!videoSnap.empty() || !audioSnap.empty()) {
        if (!writeChunk(videoSnap, audioSnap)) return res;
    }

    for (size_t k = 0; k < pendingAud.size(); ++k) {
        while (!pendingAud[k].empty()) {
            if (!muxer.WriteAudioPacket(pendingAud[k].front())) {
                muxer.Finalize();
                res.error = L"Disk write error while flushing replay audio";
                return res;
            }
            pendingAud[k].pop_front();
        }
    }

    if (!muxer.Finalize() || muxer.HasWriteError()) {
        res.error = L"Failed to finalize replay file";
        return res;
    }

    // ONLY clear buffer after successful write & finalize (never lose user's replay on disk error!).
    if (m_resetOnSave && maxDurationSec <= 0.0 && firstWritten) {
        std::vector<std::shared_ptr<DiskSegment>> toRelease;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (savedEndPts > m_resetFloorPts) m_resetFloorPts = savedEndPts;
            while (!m_diskSegments.empty() && m_diskSegments.front()->endPts <= savedEndPts) {
                auto old = std::move(m_diskSegments.front());
                m_diskSegments.pop_front();
                if (m_totalDiskBytes >= old->diskBytes) m_totalDiskBytes -= old->diskBytes;
                else m_totalDiskBytes = 0;
                toRelease.push_back(std::move(old));
            }
            while (!m_diskWriteQueue.empty() && m_diskWriteQueue.front()->endPts <= savedEndPts) {
                const uint64_t pb = m_diskWriteQueue.front()->payloadBytes;
                if (m_pendingRamBytes >= pb) m_pendingRamBytes -= pb;
                else m_pendingRamBytes = 0;
                m_diskWriteQueue.pop_front();
            }
            while (!m_videoQueue.empty() && m_videoQueue.front().pts100ns <= savedEndPts) {
                const size_t sz = m_videoQueue.front().Size();
                m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                m_videoQueue.pop_front();
            }
            // Strip any orphaned non-keyframes left at front of m_videoQueue so next SaveReplay
            // ALWAYS starts cleanly on an IDR keyframe!
            while (!m_videoQueue.empty() && !m_videoQueue.front().isKeyFrame) {
                const size_t sz = m_videoQueue.front().Size();
                m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                m_videoQueue.pop_front();
            }
            for (auto& aq : m_audioQueues) {
                while (!aq.empty() && aq.front().pts100ns <= savedEndPts) {
                    const size_t sz = aq.front().Size();
                    m_activeRamBytes = (m_activeRamBytes >= sz) ? (m_activeRamBytes - sz) : 0;
                    aq.pop_front();
                }
            }
        }
        toRelease.clear();
    }

    res.ok = muxer.FramesWritten() > 0;
    res.framesWritten = muxer.FramesWritten();
    res.bytesWritten = muxer.BytesWritten();
    res.fragmentsFlushed = muxer.FragmentsFlushed();
    const double ptsSpanSec = (savedEndPts > startPts)
        ? (static_cast<double>(savedEndPts - startPts) / 10000000.0 + static_cast<double>(fpsDenSnap) / fpsNumSnap)
        : 0.0;
    res.durationSeconds = (ptsSpanSec > 0.05) ? ptsSpanSec : ((static_cast<double>(res.framesWritten) * fpsDenSnap) / fpsNumSnap);
    res.audioTracks = tracksSnap.size();
    return res;
}

size_t RingBuffer::VideoPacketCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = m_videoQueue.size();
    for (const auto& ds : m_diskSegments) count += ds->videoPacketCount;
    if (m_inFlightWriteSeg) count += m_inFlightWriteSeg->videoPackets.size();
    for (const auto& ps : m_diskWriteQueue) count += ps->videoPackets.size();
    return count;
}

uint64_t RingBuffer::TotalRamBytes() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_activeRamBytes + m_pendingRamBytes;
}

uint64_t RingBuffer::TotalDiskBytes() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_totalDiskBytes;
}

ReplayStorageMode RingBuffer::StorageMode() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_storageMode;
}

double RingBuffer::BufferedDurationSeconds() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!HasAnyVideoLocked()) return 0.0;
    const int64_t span = LatestVideoPtsLocked() - EarliestVideoPtsLocked();
    if (span <= 0) return 0.0;
    return static_cast<double>(span) / 10000000.0;
}

bool RingBuffer::LowRamWarning() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lowRamWarning;
}

bool RingBuffer::DiskWarning() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_diskWarning;
}

} // namespace zerocap
