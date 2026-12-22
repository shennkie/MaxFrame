#include "core/muxer_fmp4.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace zerocap {

namespace {

class BoxWriter {
public:
    std::vector<uint8_t> data;

    void WriteU8(uint8_t v) { data.push_back(v); }
    void WriteU16(uint16_t v) {
        data.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        data.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void WriteU24(uint32_t v) {
        data.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        data.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        data.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void WriteU32(uint32_t v) {
        data.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        data.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        data.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        data.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void WriteU64(uint64_t v) {
        WriteU32(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
        WriteU32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    }
    void WriteFourCC(const char cc[4]) {
        data.push_back(static_cast<uint8_t>(cc[0]));
        data.push_back(static_cast<uint8_t>(cc[1]));
        data.push_back(static_cast<uint8_t>(cc[2]));
        data.push_back(static_cast<uint8_t>(cc[3]));
    }
    void WriteBytes(const void* ptr, size_t n) {
        if (n == 0) {
            return;
        }
        const uint8_t* p = static_cast<const uint8_t*>(ptr);
        data.insert(data.end(), p, p + n);
    }
    void WriteZeros(size_t n) {
        data.insert(data.end(), n, 0);
    }
    size_t BeginBox(const char cc[4]) {
        const size_t offset = data.size();
        WriteU32(0);
        WriteFourCC(cc);
        return offset;
    }
    void EndBox(size_t offset) {
        const uint32_t sz = static_cast<uint32_t>(data.size() - offset);
        PatchU32(offset, sz);
    }
    void PatchU32(size_t offset, uint32_t v) {
        data[offset + 0] = static_cast<uint8_t>((v >> 24) & 0xFF);
        data[offset + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
        data[offset + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
        data[offset + 3] = static_cast<uint8_t>(v & 0xFF);
    }
    void WriteIdentityMatrix() {
        WriteU32(0x00010000); WriteU32(0); WriteU32(0);
        WriteU32(0); WriteU32(0x00010000); WriteU32(0);
        WriteU32(0); WriteU32(0); WriteU32(0x40000000);
    }
};

std::vector<uint8_t> WrapMp4Descriptor(uint8_t tag, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.push_back(tag);
    // 4-byte expandable MPEG-4 descriptor length (compatible with all ISO BMFF parsers).
    const uint32_t len = static_cast<uint32_t>(payload.size());
    out.push_back(static_cast<uint8_t>(0x80 | ((len >> 21) & 0x7F)));
    out.push_back(static_cast<uint8_t>(0x80 | ((len >> 14) & 0x7F)));
    out.push_back(static_cast<uint8_t>(0x80 | ((len >> 7) & 0x7F)));
    out.push_back(static_cast<uint8_t>(len & 0x7F));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    bool HasBits(size_t n) const {
        return (m_bitPos + n) <= (m_size * 8);
    }

    uint32_t ReadBits(size_t n) {
        uint32_t val = 0;
        for (size_t i = 0; i < n; ++i) {
            val <<= 1;
            if (m_bitPos < m_size * 8) {
                const uint8_t b = m_data[m_bitPos >> 3];
                val |= (b >> (7 - (m_bitPos & 7))) & 1;
                ++m_bitPos;
            }
        }
        return val;
    }

    uint64_t ReadBits64(size_t n) {
        uint64_t val = 0;
        for (size_t i = 0; i < n; ++i) {
            val <<= 1;
            if (m_bitPos < m_size * 8) {
                const uint8_t b = m_data[m_bitPos >> 3];
                val |= (b >> (7 - (m_bitPos & 7))) & 1;
                ++m_bitPos;
            }
        }
        return val;
    }

    uint32_t ReadBit() { return ReadBits(1); }

    uint32_t ReadUE() {
        uint32_t zeros = 0;
        while (HasBits(1) && ReadBit() == 0 && zeros < 31) {
            ++zeros;
        }
        if (zeros == 0) {
            return 0;
        }
        return ((1u << zeros) - 1u) + ReadBits(zeros);
    }

    uint32_t ReadUvlc() {
        uint32_t leadingZeros = 0;
        while (HasBits(1) && ReadBit() == 0 && leadingZeros < 32) {
            ++leadingZeros;
        }
        if (leadingZeros >= 32) {
            return 0xFFFFFFFFu;
        }
        const uint32_t value = ReadBits(leadingZeros);
        return value + (1u << leadingZeros) - 1u;
    }

private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_bitPos = 0;
};

std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* src, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (i + 2 < len && src[i] == 0x00 && src[i + 1] == 0x00 && src[i + 2] == 0x03) {
            out.push_back(0x00);
            out.push_back(0x00);
            i += 2;
        } else {
            out.push_back(src[i]);
        }
    }
    return out;
}

struct NalSlice {
    const uint8_t* ptr;
    size_t len;
};

std::vector<NalSlice> SplitAnnexB(const std::vector<uint8_t>& buf) {
    std::vector<NalSlice> nals;
    const uint8_t* data = buf.data();
    const size_t size = buf.size();

    auto findStartCode = [&](size_t from, size_t& scPos, size_t& scLen) -> bool {
        for (size_t i = from; i + 2 < size; ++i) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                if (i > from && data[i - 1] == 0) {
                    scPos = i - 1;
                    scLen = 4;
                } else {
                    scPos = i;
                    scLen = 3;
                }
                return true;
            }
        }
        return false;
    };

    size_t scPos = 0;
    size_t scLen = 0;
    if (!findStartCode(0, scPos, scLen)) {
        return nals;
    }

    while (true) {
        const size_t nalStart = scPos + scLen;
        size_t nextPos = 0;
        size_t nextLen = 0;
        const bool foundNext = findStartCode(nalStart, nextPos, nextLen);
        size_t nalEnd = foundNext ? nextPos : size;
        while (nalEnd > nalStart && data[nalEnd - 1] == 0) {
            if (!foundNext) {
                break;
            }
            --nalEnd;
        }
        if (nalEnd > nalStart) {
            nals.push_back({data + nalStart, nalEnd - nalStart});
        }
        if (!foundNext) {
            break;
        }
        scPos = nextPos;
        scLen = nextLen;
    }

    return nals;
}

void AppendLengthPrefixedNal(std::vector<uint8_t>& out, const uint8_t* data, size_t len) {
    const uint32_t l = static_cast<uint32_t>(len);
    out.push_back(static_cast<uint8_t>((l >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((l >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((l >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(l & 0xFF));
    out.insert(out.end(), data, data + len);
}

void AppendUnique(std::vector<std::vector<uint8_t>>& list, const uint8_t* data, size_t len) {
    for (const auto& existing : list) {
        if (existing.size() == len && std::memcmp(existing.data(), data, len) == 0) {
            return;
        }
    }
    list.emplace_back(data, data + len);
}

uint64_t ReadLeb128(const uint8_t* data, size_t size, size_t& pos, bool& ok) {
    uint64_t val = 0;
    ok = false;
    for (int i = 0; i < 8 && pos < size; ++i) {
        const uint8_t b = data[pos++];
        val |= static_cast<uint64_t>(b & 0x7F) << (i * 7);
        if ((b & 0x80) == 0) {
            ok = true;
            return val;
        }
    }
    return val;
}

void AppendLeb128(std::vector<uint8_t>& out, uint64_t value) {
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) {
            byte |= 0x80;
        }
        out.push_back(byte);
    } while (value != 0);
}

struct Av1SeqInfo {
    uint8_t seqProfile = 0;
    uint8_t seqLevelIdx0 = 8;
    uint8_t seqTier0 = 0;
    uint8_t highBitdepth = 0;
    uint8_t twelveBit = 0;
    uint8_t monochrome = 0;
    uint8_t subsamplingX = 1;
    uint8_t subsamplingY = 1;
    uint8_t chromaSamplePos = 0;
};

Av1SeqInfo ParseAv1SequenceHeaderPayload(const uint8_t* payload, size_t len) {
    Av1SeqInfo info;
    if (!payload || len < 4) {
        return info;
    }

    BitReader cc(payload, len);
    info.seqProfile = static_cast<uint8_t>(cc.ReadBits(3));
    cc.ReadBit(); // still_picture
    const uint32_t rshp = cc.ReadBit();
    if (rshp) {
        info.seqLevelIdx0 = static_cast<uint8_t>(cc.ReadBits(5));
    } else {
        const uint32_t tip = cc.ReadBit();
        uint32_t dmip = 0;
        uint32_t bdlm1 = 0;
        if (tip) {
            cc.ReadBits(32); cc.ReadBits(32);
            if (cc.ReadBit()) cc.ReadUvlc();
            dmip = cc.ReadBit();
            if (dmip) { bdlm1 = cc.ReadBits(5); cc.ReadBits(32); cc.ReadBits(5); cc.ReadBits(5); }
        }
        const uint32_t iddp = cc.ReadBit();
        const uint32_t opcm1 = cc.ReadBits(5);
        for (uint32_t i = 0; i <= opcm1; ++i) {
            cc.ReadBits(12);
            const uint8_t level = static_cast<uint8_t>(cc.ReadBits(5));
            uint8_t tier = 0;
            if (level > 7) {
                tier = static_cast<uint8_t>(cc.ReadBit());
            }
            if (i == 0) {
                info.seqLevelIdx0 = level;
                info.seqTier0 = tier;
            }
            if (dmip && cc.ReadBit()) { cc.ReadBits64(bdlm1 + 1); cc.ReadBits64(bdlm1 + 1); cc.ReadBit(); }
            if (iddp && cc.ReadBit()) cc.ReadBits(4);
        }
    }
    const uint32_t fwbm1 = cc.ReadBits(4);
    const uint32_t fhbm1 = cc.ReadBits(4);
    cc.ReadBits(fwbm1 + 1);
    cc.ReadBits(fhbm1 + 1);
    if (!rshp && cc.ReadBit()) { cc.ReadBits(4); cc.ReadBits(3); }
    cc.ReadBits(3); // superblock, filter_intra, intra_edge
    if (!rshp) {
        cc.ReadBits(4); // interintra, masked, warped, dual
        const uint32_t eoh = cc.ReadBit();
        if (eoh) cc.ReadBits(2);
        uint32_t sfsc = 2;
        if (!cc.ReadBit()) sfsc = cc.ReadBit();
        if (sfsc > 0 && !cc.ReadBit()) cc.ReadBit();
        if (eoh) cc.ReadBits(3);
    }
    cc.ReadBits(3); // superres, cdef, restoration

    if (!cc.HasBits(1)) {
        return info;
    }
    info.highBitdepth = static_cast<uint8_t>(cc.ReadBit());
    if (info.seqProfile == 2 && info.highBitdepth) {
        info.twelveBit = static_cast<uint8_t>(cc.ReadBit());
    }
    if (info.seqProfile != 1) {
        info.monochrome = static_cast<uint8_t>(cc.ReadBit());
    }
    uint32_t colorDescPresent = cc.ReadBit();
    uint32_t cp = 2, tc = 2, mc = 2;
    if (colorDescPresent) {
        cp = cc.ReadBits(8);
        tc = cc.ReadBits(8);
        mc = cc.ReadBits(8);
    }
    if (info.monochrome) {
        cc.ReadBit();
        info.subsamplingX = 1;
        info.subsamplingY = 1;
        info.chromaSamplePos = 0;
    } else if (cp == 1 && tc == 13 && mc == 0) {
        info.subsamplingX = 0;
        info.subsamplingY = 0;
    } else {
        cc.ReadBit();
        if (info.seqProfile == 0) {
            info.subsamplingX = 1;
            info.subsamplingY = 1;
        } else if (info.seqProfile == 1) {
            info.subsamplingX = 0;
            info.subsamplingY = 0;
        } else {
            if (info.twelveBit) {
                info.subsamplingX = static_cast<uint8_t>(cc.ReadBit());
                info.subsamplingY = info.subsamplingX ? static_cast<uint8_t>(cc.ReadBit()) : 0;
            } else {
                info.subsamplingX = 1;
                info.subsamplingY = 0;
            }
        }
        if (info.subsamplingX && info.subsamplingY) {
            info.chromaSamplePos = static_cast<uint8_t>(cc.ReadBits(2));
        }
    }
    return info;
}

} // namespace

MuxerFmp4::~MuxerFmp4() {
    Finalize();
}

void MuxerFmp4::ExtractCodecInitParamsFromPacket(
    VideoCodec codec,
    const std::vector<uint8_t>& rawData,
    CodecInitParams& ioParams) {
    ExtractCodecInitParamsFromPacket(codec, rawData.data(), rawData.size(), ioParams);
}

void MuxerFmp4::ExtractCodecInitParamsFromPacket(
    VideoCodec codec,
    const uint8_t* data,
    size_t size,
    CodecInitParams& ioParams) {
    if (!data || size == 0) {
        return;
    }
    const std::vector<uint8_t> rawData(data, data + size);

    if (codec == VideoCodec::H264) {
        const auto nals = SplitAnnexB(rawData);
        for (const auto& nal : nals) {
            if (nal.len == 0) continue;
            const uint8_t t = nal.ptr[0] & 0x1F;
            if (t == 7) AppendUnique(ioParams.spsList, nal.ptr, nal.len);
            else if (t == 8) AppendUnique(ioParams.ppsList, nal.ptr, nal.len);
        }
    } else if (codec == VideoCodec::Hevc) {
        const auto nals = SplitAnnexB(rawData);
        for (const auto& nal : nals) {
            if (nal.len < 2) continue;
            const uint8_t t = (nal.ptr[0] >> 1) & 0x3F;
            if (t == 32) AppendUnique(ioParams.vpsList, nal.ptr, nal.len);
            else if (t == 33) AppendUnique(ioParams.spsList, nal.ptr, nal.len);
            else if (t == 34) AppendUnique(ioParams.ppsList, nal.ptr, nal.len);
        }
    } else if (codec == VideoCodec::Av1 && ioParams.av1SeqHeaderObu.empty()) {
        const uint8_t* ptr = rawData.data();
        const size_t len = rawData.size();
        size_t pos = 0;
        while (pos < len) {
            const uint8_t hdr = ptr[pos++];
            if (hdr & 0x80) break;
            const uint8_t obuType = (hdr >> 3) & 0x0F;
            const bool hasExt = (hdr & 0x04) != 0;
            const bool hasSize = (hdr & 0x02) != 0;
            uint8_t extByte = 0;
            if (hasExt) {
                if (pos >= len) break;
                extByte = ptr[pos++];
            }
            size_t payloadSize = 0;
            if (hasSize) {
                bool ok = false;
                payloadSize = static_cast<size_t>(ReadLeb128(ptr, len, pos, ok));
                if (!ok || pos + payloadSize > len) break;
            } else {
                payloadSize = len - pos;
            }
            if (obuType == 1) {
                ioParams.av1SeqHeaderObu.push_back(static_cast<uint8_t>(hdr | 0x02));
                if (hasExt) ioParams.av1SeqHeaderObu.push_back(extByte);
                AppendLeb128(ioParams.av1SeqHeaderObu, payloadSize);
                ioParams.av1SeqHeaderObu.insert(ioParams.av1SeqHeaderObu.end(), ptr + pos, ptr + pos + payloadSize);
                break;
            }
            pos += payloadSize;
        }
    }
}

bool MuxerFmp4::Open(
    const std::wstring& path,
    VideoCodec codec,
    uint32_t displayWidth,
    uint32_t displayHeight,
    uint32_t fpsNum,
    uint32_t fpsDen,
    double fragmentSeconds,
    const std::vector<AudioTrackConfig>& audioTracks,
    bool isHdr10,
    uint32_t codedWidth,
    uint32_t codedHeight,
    float maxLuminanceNits,
    float minLuminanceNits) {
    Finalize();

    std::lock_guard<std::mutex> lock(m_mutex);
    m_file = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (m_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    m_codec = codec;
    m_displayWidth = displayWidth;
    m_displayHeight = displayHeight;
    m_codedWidth = (codedWidth > 0) ? codedWidth : displayWidth;
    m_codedHeight = (codedHeight > 0) ? codedHeight : displayHeight;
    m_maxLumNits = (maxLuminanceNits > 0.0f) ? maxLuminanceNits : 1000.0f;
    m_minLumNits = (minLuminanceNits >= 0.0f) ? minLuminanceNits : 0.01f;

    const uint32_t safeNum = (fpsNum > 0) ? fpsNum : 60u;
    const uint32_t safeDen = (fpsDen > 0) ? fpsDen : 1u;
    if (safeDen <= 1) {
        m_timescale = safeNum * 1000u;
        m_frameDurationTicks = 1000u;
    } else {
        m_timescale = safeNum;
        m_frameDurationTicks = safeDen;
    }
    m_fragmentTargetTicks = std::max<uint64_t>(
        m_frameDurationTicks,
        static_cast<uint64_t>(std::llround(m_timescale * std::max(0.5, fragmentSeconds))));

    m_initMoovPos = m_clliPos = 0;
    m_mvhdDurationPos = m_vTkhdDurationPos = m_vMdhdDurationPos = m_vElstDurationPos = m_mehdDurationPos = 0;
    m_aTkhdDurationPos.assign(audioTracks.size(), 0);
    m_aMdhdDurationPos.assign(audioTracks.size(), 0);
    m_aElstDurationPos.assign(audioTracks.size(), 0);
    m_measuredMaxCll = 0;
    m_measuredMaxFall = 0;
    m_finalizedClassicMp4 = false;
    m_cachedCodecConfigBox.clear();
    m_moofPositions.clear();
    m_videoHybridSamples.clear();
    m_videoHybridChunks.clear();
    m_audioHybridSamples.assign(audioTracks.size(), {});
    m_audioHybridChunks.assign(audioTracks.size(), {});
    m_logicalFileOffset = 0;
    m_videoFragIndex.clear();
    m_chapters.clear();

    m_headerWritten.store(false, std::memory_order_release);
    m_writeError.store(false, std::memory_order_release);
    m_nextSequenceNumber = 1;
    m_nextDecodeTime = 0;
    m_videoBaseDts100ns = INT64_MIN;
    m_videoBasePts100ns = INT64_MIN;
    m_videoFirstPtsTicks = 0;
    m_hasHeldVideo = false;
    m_heldVideoSample = PendingSample{};
    m_audioFirstPts100ns.assign(audioTracks.size(), INT64_MIN);
    m_audioStartDelay100ns.assign(audioTracks.size(), 0);
    m_framesWritten.store(0, std::memory_order_release);
    m_fragmentsFlushed.store(0, std::memory_order_release);
    m_bytesWritten.store(0, std::memory_order_release);
    m_params = CodecInitParams{};
    m_audioTracks = audioTracks;
    m_isHdr10 = isHdr10;
    m_fragmentSamples.clear();
    m_fragmentDurationTicks = 0;
    m_audioFragments.assign(m_audioTracks.size(), {});
    m_audioNextDecodeTime.assign(m_audioTracks.size(), 0);
    m_audioPacketsWritten.assign(m_audioTracks.size(), 0);
    m_audioMaxDuration100ns = 0;

    StartWriterThread();
    return true;
}

void MuxerFmp4::AddChapter(int64_t pts100ns, const std::string& title) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_chapters.push_back({std::max<int64_t>(0, pts100ns), title});
}

void MuxerFmp4::UpdateHdrLightLevel(uint16_t maxCll, uint16_t maxFall) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (maxCll > 0) {
        m_measuredMaxCll = std::clamp<uint16_t>(maxCll, 1, 10000);
        m_measuredMaxFall = std::clamp<uint16_t>(maxFall > 0 ? maxFall : static_cast<uint16_t>(maxCll * 0.4f), 1, m_measuredMaxCll);
    }
}

void MuxerFmp4::StartWriterThread() {
    std::lock_guard<std::mutex> lock(m_writerMutex);
    m_writerStop = false;
    m_writerQueue.clear();
    m_writerRunning = true;
    m_writerThread = std::thread(&MuxerFmp4::WriterLoop, this);
}

void MuxerFmp4::StopWriterThread() {
    {
        std::lock_guard<std::mutex> lock(m_writerMutex);
        if (!m_writerRunning) return;
        m_writerStop = true;
    }
    m_writerCv.notify_all();
    m_writerSpaceCv.notify_all();
    if (m_writerThread.joinable()) {
        m_writerThread.join();
    }
    std::lock_guard<std::mutex> lock(m_writerMutex);
    m_writerRunning = false;
    m_writerQueue.clear();
}

bool MuxerFmp4::EnqueueWrite(WriteJob&& job) {
    if (m_writeError.load(std::memory_order_acquire)) return false;
    {
        std::unique_lock<std::mutex> lock(m_writerMutex);
        // Bounded backpressure (max 4 queued fragments): blocks cleanly when streaming fast
        // replay saves instead of failing at 32 fragments or spiking RAM!
        m_writerSpaceCv.wait(lock, [&]() {
            return !m_writerRunning || m_writerStop ||
                   m_writeError.load(std::memory_order_acquire) ||
                   m_writerQueue.size() < 4;
        });
        if (!m_writerRunning || m_writerStop || m_writeError.load(std::memory_order_acquire)) {
            return false;
        }
        m_writerQueue.push_back(std::move(job));
    }
    m_writerCv.notify_one();
    return true;
}

void MuxerFmp4::WriterLoop() {
    // Win11 Hybrid-Core EcoQoS hint: steer background MP4 disk writes onto efficiency cores
    // so P-cores stay 100% free for competitive gaming.
    THREAD_POWER_THROTTLING_STATE eco{};
    eco.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    eco.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    eco.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &eco, sizeof(eco));
    // During live recording (!m_batchWriteMode), lower I/O priority so game asset streaming always wins;
    // keep SaveReplay batch mode at normal I/O priority so F10 saves finish instantaneously.
    bool bgModeOk = false;
    if (!m_batchWriteMode) {
        bgModeOk = (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != FALSE);
        if (!bgModeOk) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
    std::vector<uint8_t> writeBuf;
    writeBuf.reserve(2 * 1024 * 1024);
    while (true) {
        WriteJob job;
        {
            std::unique_lock<std::mutex> lock(m_writerMutex);
            m_writerCv.wait(lock, [&]() { return m_writerStop || !m_writerQueue.empty(); });
            if (m_writerQueue.empty() && m_writerStop) break;
            job = std::move(m_writerQueue.front());
            m_writerQueue.pop_front();
        }
        m_writerSpaceCv.notify_one();
        if (m_writeError.load(std::memory_order_acquire)) continue;

        size_t totalBytes = job.header.size();
        for (const auto& vp : job.videoPayloads) totalBytes += vp.size();
        for (const auto& ap : job.audioPayloads) {
            if (ap) totalBytes += ap->size();
        }
        writeBuf.resize(totalBytes);
        uint8_t* dst = writeBuf.data();
        if (!job.header.empty()) {
            std::memcpy(dst, job.header.data(), job.header.size());
            dst += job.header.size();
        }
        for (const auto& vp : job.videoPayloads) {
            if (!vp.empty()) {
                std::memcpy(dst, vp.data(), vp.size());
                dst += vp.size();
            }
        }
        for (const auto& ap : job.audioPayloads) {
            if (ap && !ap->empty()) {
                std::memcpy(dst, ap->data(), ap->size());
                dst += ap->size();
            }
        }

        const bool ok = WriteAllRaw(writeBuf.data(), writeBuf.size());
        if (ok && job.flushDisk && m_file != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(m_file);
        }
        if (writeBuf.capacity() > 8ULL * 1024ULL * 1024ULL) {
            std::vector<uint8_t>().swap(writeBuf);
            writeBuf.reserve(2 * 1024 * 1024);
        }
        if (!ok) {
            m_writeError.store(true, std::memory_order_release);
            m_writerSpaceCv.notify_all();
        }
    }
    if (bgModeOk) {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
}

void MuxerFmp4::SetCodecInitParams(const CodecInitParams& params) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_params = params;
}

CodecInitParams MuxerFmp4::GetCodecInitParams() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_params;
}

uint64_t MuxerFmp4::AudioPacketsWritten(uint32_t trackIndex) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (trackIndex >= m_audioPacketsWritten.size()) return 0;
    return m_audioPacketsWritten[trackIndex];
}

bool MuxerFmp4::WriteAllRaw(const void* data, size_t size) {
    if (m_file == INVALID_HANDLE_VALUE || size == 0) {
        return m_file != INVALID_HANDLE_VALUE;
    }
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 0x40000000));
        DWORD written = 0;
        if (!WriteFile(m_file, ptr, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        ptr += written;
        remaining -= written;
        m_bytesWritten.fetch_add(written, std::memory_order_release);
    }
    return true;
}

bool MuxerFmp4::ProcessH264Packet(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample) {
    std::vector<uint8_t> annexB(data, data + size);
    const auto nals = SplitAnnexB(annexB);
    outSample.clear();
    outSample.reserve(size);

    for (const auto& nal : nals) {
        if (nal.len == 0) continue;
        const uint8_t nalType = nal.ptr[0] & 0x1F;
        if (nalType == 7) {
            if (!m_headerWritten.load(std::memory_order_relaxed)) AppendUnique(m_params.spsList, nal.ptr, nal.len);
            continue;
        }
        if (nalType == 8) {
            if (!m_headerWritten.load(std::memory_order_relaxed)) AppendUnique(m_params.ppsList, nal.ptr, nal.len);
            continue;
        }
        if (nalType == 9) continue;
        if (nalType == 5) isKey = true;
        AppendLengthPrefixedNal(outSample, nal.ptr, nal.len);
    }
    return !outSample.empty();
}

bool MuxerFmp4::ProcessHevcPacket(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample) {
    std::vector<uint8_t> annexB(data, data + size);
    const auto nals = SplitAnnexB(annexB);
    outSample.clear();
    outSample.reserve(size);

    for (const auto& nal : nals) {
        if (nal.len < 2) continue;
        const uint8_t nalType = (nal.ptr[0] >> 1) & 0x3F;
        if (nalType == 32) {
            if (!m_headerWritten.load(std::memory_order_relaxed)) AppendUnique(m_params.vpsList, nal.ptr, nal.len);
            continue;
        }
        if (nalType == 33) {
            if (!m_headerWritten.load(std::memory_order_relaxed)) AppendUnique(m_params.spsList, nal.ptr, nal.len);
            continue;
        }
        if (nalType == 34) {
            if (!m_headerWritten.load(std::memory_order_relaxed)) AppendUnique(m_params.ppsList, nal.ptr, nal.len);
            continue;
        }
        if (nalType == 35) continue;
        if (nalType >= 16 && nalType <= 21) isKey = true;
        AppendLengthPrefixedNal(outSample, nal.ptr, nal.len);
    }
    return !outSample.empty();
}

bool MuxerFmp4::ProcessAv1Packet(const uint8_t* data, size_t size, bool& isKey, std::vector<uint8_t>& outSample) {
    outSample.clear();
    outSample.reserve(size + 8);
    size_t pos = 0;

    while (pos < size) {
        const uint8_t hdr = data[pos++];
        if (hdr & 0x80) break;
        const uint8_t obuType = (hdr >> 3) & 0x0F;
        const bool hasExt = (hdr & 0x04) != 0;
        const bool hasSize = (hdr & 0x02) != 0;
        uint8_t extByte = 0;
        if (hasExt) {
            if (pos >= size) break;
            extByte = data[pos++];
        }
        size_t payloadSize = 0;
        if (hasSize) {
            bool ok = false;
            payloadSize = static_cast<size_t>(ReadLeb128(data, size, pos, ok));
            if (!ok || pos + payloadSize > size) break;
        } else {
            payloadSize = size - pos;
        }
        const uint8_t* payloadPtr = data + pos;
        pos += payloadSize;
        if (obuType == 2 || obuType == 15) continue;

        auto emitSizedObu = [&](std::vector<uint8_t>& dst) {
            dst.push_back(static_cast<uint8_t>(hdr | 0x02));
            if (hasExt) dst.push_back(extByte);
            AppendLeb128(dst, payloadSize);
            dst.insert(dst.end(), payloadPtr, payloadPtr + payloadSize);
        };

        if (obuType == 1 && !m_headerWritten.load(std::memory_order_relaxed) && m_params.av1SeqHeaderObu.empty()) {
            emitSizedObu(m_params.av1SeqHeaderObu);
        }
        if ((obuType == 3 || obuType == 6) && payloadSize > 0) {
            const uint8_t first = payloadPtr[0];
            if ((first & 0x80) == 0 && ((first >> 5) & 0x03) == 0) isKey = true;
        }
        emitSizedObu(outSample);
    }
    return !outSample.empty();
}

std::vector<uint8_t> MuxerFmp4::BuildAvcCBox() const {
    BoxWriter bw;
    const size_t box = bw.BeginBox("avcC");

    const auto& sps = m_params.spsList[0];
    bw.WriteU8(1);
    bw.WriteU8(sps.size() > 1 ? sps[1] : 0x64);
    bw.WriteU8(sps.size() > 2 ? sps[2] : 0x00);
    bw.WriteU8(sps.size() > 3 ? sps[3] : 0x2A);
    bw.WriteU8(0xFF);

    const uint8_t spsCount = static_cast<uint8_t>(std::min<size_t>(m_params.spsList.size(), 31));
    bw.WriteU8(static_cast<uint8_t>(0xE0 | spsCount));
    for (size_t i = 0; i < spsCount; ++i) {
        bw.WriteU16(static_cast<uint16_t>(m_params.spsList[i].size()));
        bw.WriteBytes(m_params.spsList[i].data(), m_params.spsList[i].size());
    }

    const uint8_t profileIdc = sps.size() > 1 ? sps[1] : 0x64;
    const uint8_t ppsCount = static_cast<uint8_t>(std::min<size_t>(m_params.ppsList.size(), 255));
    bw.WriteU8(ppsCount);
    for (size_t i = 0; i < ppsCount; ++i) {
        bw.WriteU16(static_cast<uint16_t>(m_params.ppsList[i].size()));
        bw.WriteBytes(m_params.ppsList[i].data(), m_params.ppsList[i].size());
    }
    // Mandatory 4-byte suffix per ISO/IEC 14496-15 for High/High10/High422/High444 profiles.
    if (profileIdc == 100 || profileIdc == 110 || profileIdc == 122 || profileIdc == 144) {
        bw.WriteU8(0xFD); // reserved(6)=1 | chroma_format(2)=1 (4:2:0)
        bw.WriteU8(0xF8); // bit_depth_luma_minus8 = 0
        bw.WriteU8(0xF8); // bit_depth_chroma_minus8 = 0
        bw.WriteU8(0x00); // numOfSequenceParameterSetExt = 0
    }

    bw.EndBox(box);
    return bw.data;
}

std::vector<uint8_t> MuxerFmp4::BuildHvcCBox() const {
    uint8_t profileSpace = 0;
    uint8_t tierFlag = 0;
    uint8_t profileIdc = 1;
    uint32_t compatFlags = 0x60000000u;
    uint64_t constraintFlags = 0;
    uint8_t levelIdc = 120;
    uint8_t chromaFormat = 1;
    uint8_t bitDepthLumaMinus8 = 0;
    uint8_t bitDepthChromaMinus8 = 0;

    uint8_t numTemporalLayers = 1;
    uint8_t temporalIdNested = 1;
    if (!m_params.spsList.empty() && m_params.spsList[0].size() > 4) {
        const auto& sps = m_params.spsList[0];
        const auto rbsp = RemoveEmulationPrevention(sps.data() + 2, sps.size() - 2);
        BitReader br(rbsp.data(), rbsp.size());
        br.ReadBits(4);
        const uint32_t maxSubLayersMinus1 = br.ReadBits(3);
        const uint32_t tempNest = br.ReadBit();
        numTemporalLayers = static_cast<uint8_t>(std::min<uint32_t>(7, maxSubLayersMinus1 + 1));
        temporalIdNested = static_cast<uint8_t>(tempNest & 1);

        profileSpace = static_cast<uint8_t>(br.ReadBits(2));
        tierFlag = static_cast<uint8_t>(br.ReadBit());
        profileIdc = static_cast<uint8_t>(br.ReadBits(5));
        compatFlags = br.ReadBits(32);
        constraintFlags = br.ReadBits64(48);
        levelIdc = static_cast<uint8_t>(br.ReadBits(8));

        std::vector<uint32_t> subLayerProfilePresent(maxSubLayersMinus1, 0);
        std::vector<uint32_t> subLayerLevelPresent(maxSubLayersMinus1, 0);
        for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
            subLayerProfilePresent[i] = br.ReadBit();
            subLayerLevelPresent[i] = br.ReadBit();
        }
        if (maxSubLayersMinus1 > 0) {
            for (uint32_t i = maxSubLayersMinus1; i < 8; ++i) br.ReadBits(2);
        }
        for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
            if (subLayerProfilePresent[i]) { br.ReadBits64(44); br.ReadBits64(44); }
            if (subLayerLevelPresent[i]) br.ReadBits(8);
        }

        br.ReadUE();
        chromaFormat = static_cast<uint8_t>(br.ReadUE());
        if (chromaFormat == 3) br.ReadBit();
        br.ReadUE();
        br.ReadUE();
        if (br.ReadBit()) { br.ReadUE(); br.ReadUE(); br.ReadUE(); br.ReadUE(); }
        bitDepthLumaMinus8 = static_cast<uint8_t>(br.ReadUE());
        bitDepthChromaMinus8 = static_cast<uint8_t>(br.ReadUE());
    }

    BoxWriter bw;
    const size_t box = bw.BeginBox("hvcC");
    bw.WriteU8(1);
    bw.WriteU8(static_cast<uint8_t>((profileSpace << 6) | (tierFlag << 5) | (profileIdc & 0x1F)));
    bw.WriteU32(compatFlags);
    bw.WriteU16(static_cast<uint16_t>((constraintFlags >> 32) & 0xFFFF));
    bw.WriteU32(static_cast<uint32_t>(constraintFlags & 0xFFFFFFFFULL));
    bw.WriteU8(levelIdc);
    bw.WriteU16(0xF000);
    bw.WriteU8(0xFC);
    bw.WriteU8(static_cast<uint8_t>(0xFC | (chromaFormat & 0x03)));
    bw.WriteU8(static_cast<uint8_t>(0xF8 | (bitDepthLumaMinus8 & 0x07)));
    bw.WriteU8(static_cast<uint8_t>(0xF8 | (bitDepthChromaMinus8 & 0x07)));
    bw.WriteU16(0);
    // constantFrameRate(2)=0 | numTemporalLayers(3) | temporalIdNested(1) | lengthSizeMinusOne(2)=3
    bw.WriteU8(static_cast<uint8_t>(((numTemporalLayers & 0x07) << 3) | ((temporalIdNested & 0x01) << 2) | 0x03));

    uint8_t numArrays = 0;
    if (!m_params.vpsList.empty()) ++numArrays;
    if (!m_params.spsList.empty()) ++numArrays;
    if (!m_params.ppsList.empty()) ++numArrays;
    bw.WriteU8(numArrays);

    auto writeArray = [&](uint8_t nalType, const std::vector<std::vector<uint8_t>>& list) {
        if (list.empty()) return;
        bw.WriteU8(static_cast<uint8_t>(0x80 | (nalType & 0x3F)));
        bw.WriteU16(static_cast<uint16_t>(list.size()));
        for (const auto& item : list) {
            bw.WriteU16(static_cast<uint16_t>(item.size()));
            bw.WriteBytes(item.data(), item.size());
        }
    };

    writeArray(32, m_params.vpsList);
    writeArray(33, m_params.spsList);
    writeArray(34, m_params.ppsList);

    bw.EndBox(box);
    return bw.data;
}

std::vector<uint8_t> MuxerFmp4::BuildAv1CBox() const {
    Av1SeqInfo info;
    if (m_params.av1SeqHeaderObu.size() >= 2) {
        size_t pos = 0;
        const uint8_t hdr = m_params.av1SeqHeaderObu[pos++];
        if (hdr & 0x04) ++pos;
        if (hdr & 0x02) {
            bool ok = false;
            const size_t pLen = static_cast<size_t>(ReadLeb128(m_params.av1SeqHeaderObu.data(), m_params.av1SeqHeaderObu.size(), pos, ok));
            if (ok && pos + pLen <= m_params.av1SeqHeaderObu.size()) {
                info = ParseAv1SequenceHeaderPayload(m_params.av1SeqHeaderObu.data() + pos, pLen);
            }
        }
    }

    BoxWriter bw;
    const size_t box = bw.BeginBox("av1C");
    bw.WriteU8(0x81);
    bw.WriteU8(static_cast<uint8_t>(((info.seqProfile & 0x07) << 5) | (info.seqLevelIdx0 & 0x1F)));
    bw.WriteU8(static_cast<uint8_t>(
        ((info.seqTier0 & 0x01) << 7) |
        ((info.highBitdepth & 0x01) << 6) |
        ((info.twelveBit & 0x01) << 5) |
        ((info.monochrome & 0x01) << 4) |
        ((info.subsamplingX & 0x01) << 3) |
        ((info.subsamplingY & 0x01) << 2) |
        (info.chromaSamplePos & 0x03)));
    bw.WriteU8(0x00);
    bw.WriteBytes(m_params.av1SeqHeaderObu.data(), m_params.av1SeqHeaderObu.size());
    bw.EndBox(box);
    return bw.data;
}

std::vector<uint8_t> MuxerFmp4::BuildEsdsBox(uint16_t /*trackId*/, const AudioTrackConfig& at) const {
    const std::vector<uint8_t> safeAsc = at.audioSpecificConfig.empty() ? std::vector<uint8_t>{0x11, 0x90} : at.audioSpecificConfig;
    const uint32_t bps = at.bitrateBps > 0 ? at.bitrateBps : 192000u;

    const auto dsi = WrapMp4Descriptor(0x05, safeAsc);
    BoxWriter dcdBody;
    dcdBody.WriteU8(0x40);
    dcdBody.WriteU8(0x15);
    dcdBody.WriteU24(0);
    dcdBody.WriteU32(bps);
    dcdBody.WriteU32(bps);
    dcdBody.WriteBytes(dsi.data(), dsi.size());
    const auto dcd = WrapMp4Descriptor(0x04, dcdBody.data);
    const auto slc = WrapMp4Descriptor(0x06, {0x02});
    BoxWriter esBody;
    esBody.WriteU16(0); // ES_ID = 0 per ISO/IEC 14496-14
    esBody.WriteU8(0x00);
    esBody.WriteBytes(dcd.data(), dcd.size());
    esBody.WriteBytes(slc.data(), slc.size());
    const auto esd = WrapMp4Descriptor(0x03, esBody.data);

    BoxWriter bw;
    const size_t esds = bw.BeginBox("esds");
    bw.WriteU32(0);
    bw.WriteBytes(esd.data(), esd.size());
    bw.EndBox(esds);
    return bw.data;
}

std::vector<uint8_t> MuxerFmp4::BuildDflaBox(const AudioTrackConfig& at) const {
    BoxWriter bw;
    const size_t dfla = bw.BeginBox("dfLa");
    bw.WriteU32(0); // version=0, flags=0
    // METADATA_BLOCK_HEADER: last-metadata-block=1 (0x80) | type=0 (STREAMINFO), length=34
    bw.WriteU8(0x80);
    bw.WriteU24(34);
    if (at.flacStreamInfo.size() == 34) {
        bw.WriteBytes(at.flacStreamInfo.data(), 34);
    } else {
        // Fallback valid 48 kHz 16-bit stereo 1024-sample STREAMINFO
        const uint8_t defInfo[34] = {
            0x04, 0x00, 0x04, 0x00,             // min/max blocksize = 1024
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // min/max framesize = 0 (unknown)
            0x0B, 0xB8, 0x02, 0xF0,             // 48000 Hz (20b) | 2ch-1 (3b) | 16bps-1 (5b) | total_hi (4b)
            0x00, 0x00, 0x00, 0x00,             // total_lo = 0 (streamed)
            0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0     // MD5 = 0
        };
        bw.WriteBytes(defInfo, 34);
    }
    bw.EndBox(dfla);
    return bw.data;
}

bool MuxerFmp4::BuildAndWriteHeader(const std::vector<uint8_t>& codecConfigBox) {
    m_cachedCodecConfigBox = codecConfigBox;
    BoxWriter bw;

    // ftyp
    const size_t ftyp = bw.BeginBox("ftyp");
    bw.WriteFourCC("isom");
    bw.WriteU32(512);
    bw.WriteFourCC("isom");
    bw.WriteFourCC("iso5");
    bw.WriteFourCC("iso6");
    bw.WriteFourCC("mp41");
    if (m_codec == VideoCodec::Av1)       bw.WriteFourCC("av01");
    else if (m_codec == VideoCodec::Hevc) bw.WriteFourCC("hvc1");
    else                                  bw.WriteFourCC("avc1");
    bw.EndBox(ftyp);

    // moov
    const size_t moov = bw.BeginBox("moov");
    m_initMoovPos = moov;
    {
        const size_t mvhd = bw.BeginBox("mvhd");
        bw.WriteU32(0);
        bw.WriteU32(0);
        bw.WriteU32(0);
        bw.WriteU32(m_timescale);
        m_mvhdDurationPos = bw.data.size();
        bw.WriteU32(0);
        bw.WriteU32(0x00010000);
        bw.WriteU16(0x0100);
        bw.WriteU16(0);
        bw.WriteU32(0); bw.WriteU32(0);
        bw.WriteIdentityMatrix();
        bw.WriteZeros(24);
        bw.WriteU32(static_cast<uint32_t>(2 + m_audioTracks.size())); // next_track_ID
        bw.EndBox(mvhd);

        // Video trak (track_ID = 1)
        const size_t vtrak = bw.BeginBox("trak");
        {
            const size_t tkhd = bw.BeginBox("tkhd");
            bw.WriteU32(0x00000003);
            bw.WriteU32(0); bw.WriteU32(0);
            bw.WriteU32(1);
            bw.WriteU32(0);
            m_vTkhdDurationPos = bw.data.size();
            bw.WriteU32(0);
            bw.WriteU32(0); bw.WriteU32(0);
            bw.WriteU16(0); bw.WriteU16(0);
            bw.WriteU16(0); bw.WriteU16(0);
            bw.WriteIdentityMatrix();
            bw.WriteU32(m_displayWidth << 16);
            bw.WriteU32(m_displayHeight << 16);
            bw.EndBox(tkhd);

            if (m_videoFirstPtsTicks > 0 && m_codec != VideoCodec::Av1) {
                const size_t edts = bw.BeginBox("edts");
                const size_t elst = bw.BeginBox("elst");
                bw.WriteU32(0); // version 0
                bw.WriteU32(1); // entry count
                m_vElstDurationPos = bw.data.size();
                bw.WriteU32(0); // segment_duration (patched on Finalize)
                bw.WriteU32(static_cast<uint32_t>(m_videoFirstPtsTicks));
                bw.WriteU16(1); bw.WriteU16(0);
                bw.EndBox(elst);
                bw.EndBox(edts);
            }

            const size_t mdia = bw.BeginBox("mdia");
            {
                const size_t mdhd = bw.BeginBox("mdhd");
                bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU32(m_timescale);
                m_vMdhdDurationPos = bw.data.size();
                bw.WriteU32(0);
                bw.WriteU16(0x55C4);
                bw.WriteU16(0);
                bw.EndBox(mdhd);

                const size_t hdlr = bw.BeginBox("hdlr");
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteFourCC("vide");
                bw.WriteZeros(12);
                const char name[] = "VideoHandler";
                bw.WriteBytes(name, sizeof(name));
                bw.EndBox(hdlr);

                const size_t minf = bw.BeginBox("minf");
                {
                    const size_t vmhd = bw.BeginBox("vmhd");
                    bw.WriteU32(0x00000001);
                    bw.WriteU16(0);
                    bw.WriteU16(0); bw.WriteU16(0); bw.WriteU16(0);
                    bw.EndBox(vmhd);

                    const size_t dinf = bw.BeginBox("dinf");
                    {
                        const size_t dref = bw.BeginBox("dref");
                        bw.WriteU32(0); bw.WriteU32(1);
                        const size_t url = bw.BeginBox("url ");
                        bw.WriteU32(0x00000001);
                        bw.EndBox(url);
                        bw.EndBox(dref);
                    }
                    bw.EndBox(dinf);

                    const size_t stbl = bw.BeginBox("stbl");
                    {
                        const size_t stsd = bw.BeginBox("stsd");
                        bw.WriteU32(0); bw.WriteU32(1);

                        const char* sampleEntry =
                            (m_codec == VideoCodec::Av1)  ? "av01" :
                            (m_codec == VideoCodec::Hevc) ? "hvc1" : "avc1";
                        const size_t se = bw.BeginBox(sampleEntry);
                        bw.WriteZeros(6);
                        bw.WriteU16(1);
                        bw.WriteU16(0); bw.WriteU16(0);
                        bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                        bw.WriteU16(static_cast<uint16_t>(m_displayWidth));
                        bw.WriteU16(static_cast<uint16_t>(m_displayHeight));
                        bw.WriteU32(0x00480000);
                        bw.WriteU32(0x00480000);
                        bw.WriteU32(0);
                        bw.WriteU16(1);
                        bw.WriteZeros(32);
                        bw.WriteU16(0x0018);
                        bw.WriteU16(0xFFFF);

                        bw.WriteBytes(codecConfigBox.data(), codecConfigBox.size());

                        const size_t colr = bw.BeginBox("colr");
                        bw.WriteFourCC("nclx");
                        if (m_isHdr10) {
                            bw.WriteU16(9);  // BT.2020 primaries
                            bw.WriteU16(16); // SMPTE ST.2084 PQ transfer
                            bw.WriteU16(9);  // BT.2020 non-constant luminance matrix
                            bw.WriteU8(0);   // studio range (64-940)
                        } else {
                            bw.WriteU16(1);  // BT.709 primaries
                            bw.WriteU16(1);  // BT.709 transfer
                            bw.WriteU16(1);  // BT.709 matrix
                            bw.WriteU8(0);   // studio range (16-235)
                        }
                        bw.EndBox(colr);

                        const size_t pasp = bw.BeginBox("pasp");
                        bw.WriteU32(1); bw.WriteU32(1);
                        bw.EndBox(pasp);

                        // Clean Aperture box when coded dimensions differ from display dimensions.
                        if (m_codedWidth > 0 && m_codedHeight > 0 &&
                            (m_codedWidth != m_displayWidth || m_codedHeight != m_displayHeight)) {
                            const size_t clap = bw.BeginBox("clap");
                            bw.WriteU32(m_displayWidth); bw.WriteU32(1);
                            bw.WriteU32(m_displayHeight); bw.WriteU32(1);
                            const int32_t hOff = static_cast<int32_t>(m_displayWidth) - static_cast<int32_t>(m_codedWidth);
                            const int32_t vOff = static_cast<int32_t>(m_displayHeight) - static_cast<int32_t>(m_codedHeight);
                            bw.WriteU32(static_cast<uint32_t>(hOff)); bw.WriteU32(2);
                            bw.WriteU32(static_cast<uint32_t>(vOff)); bw.WriteU32(2);
                            bw.EndBox(clap);
                        }

                        // HDR10 static mastering display & MaxCLL/MaxFALL metadata (ISO/IEC 14496-12 / SMPTE ST 2086)
                        if (m_isHdr10) {
                            const size_t mdcv = bw.BeginBox("mdcv");
                            // Display P3 / BT.2020 mastering display primaries (0.00002 units): G, B, R, White(D65)
                            bw.WriteU16(8500);  bw.WriteU16(39850); // G (BT.2020)
                            bw.WriteU16(6550);  bw.WriteU16(2300);  // B
                            bw.WriteU16(35400); bw.WriteU16(14600); // R
                            bw.WriteU16(15635); bw.WriteU16(16450); // D65
                            bw.WriteU32(static_cast<uint32_t>(std::lround(std::max(1.0f, m_maxLumNits) * 10000.0f)));
                            bw.WriteU32(static_cast<uint32_t>(std::max<long>(1L, std::lround(std::max(0.0001f, m_minLumNits) * 10000.0f))));
                            bw.EndBox(mdcv);

                            const size_t clli = bw.BeginBox("clli");
                            m_clliPos = bw.data.size();
                            const uint16_t initCll = (m_measuredMaxCll > 0)
                                ? m_measuredMaxCll
                                : static_cast<uint16_t>(std::clamp(static_cast<int>(std::lround(m_maxLumNits)), 1, 10000));
                            const uint16_t initFall = (m_measuredMaxFall > 0)
                                ? m_measuredMaxFall
                                : static_cast<uint16_t>(std::clamp(static_cast<int>(std::lround(m_maxLumNits * 0.4f)), 1, 10000));
                            bw.WriteU16(initCll);
                            bw.WriteU16(initFall);
                            bw.EndBox(clli);
                        }

                        bw.EndBox(se);
                        bw.EndBox(stsd);

                        const size_t stts = bw.BeginBox("stts"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stts);
                        const size_t stsc = bw.BeginBox("stsc"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stsc);
                        const size_t stsz = bw.BeginBox("stsz"); bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stsz);
                        const size_t stco = bw.BeginBox("stco"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stco);
                    }
                    bw.EndBox(stbl);
                }
                bw.EndBox(minf);
            }
            bw.EndBox(mdia);
        }
        bw.EndBox(vtrak);

        // Discrete audio traks (track_ID = 2 + k, alternate_group = 0 so NLEs keep all tracks active)
        for (size_t k = 0; k < m_audioTracks.size(); ++k) {
            const auto& at = m_audioTracks[k];
            const uint32_t trackId = static_cast<uint32_t>(2 + k);
            const size_t atrak = bw.BeginBox("trak");
            {
                const size_t tkhd = bw.BeginBox("tkhd");
                bw.WriteU32(0x00000003); // enabled | in_movie
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU32(trackId);
                bw.WriteU32(0);
                m_aTkhdDurationPos[k] = bw.data.size();
                bw.WriteU32(0);
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU16(0); // layer
                bw.WriteU16(0); // alternate_group = 0 (discrete tracks for Resolve/Premiere)
                bw.WriteU16(0x0100); // volume 1.0
                bw.WriteU16(0);
                bw.WriteIdentityMatrix();
                bw.WriteU32(0); bw.WriteU32(0);
                bw.EndBox(tkhd);

                // Edit list compensating AAC priming delay for frame-accurate A/V sync.
                if (at.primingSamples > 0) {
                    const size_t edts = bw.BeginBox("edts");
                    const size_t elst = bw.BeginBox("elst");
                    bw.WriteU32(0); // version 0
                    bw.WriteU32(1); // entry_count
                    m_aElstDurationPos[k] = bw.data.size();
                    bw.WriteU32(0); // segment_duration (patched on Finalize)
                    bw.WriteU32(at.primingSamples);
                    bw.WriteU16(1); bw.WriteU16(0);
                    bw.EndBox(elst);
                    bw.EndBox(edts);
                }

                // NLE track label (udta/name) for DaVinci Resolve / Premiere Pro.
                const std::string tname = at.name.empty() ? ("AudioTrack" + std::to_string(k + 1)) : at.name;
                {
                    const size_t udta = bw.BeginBox("udta");
                    const size_t nm = bw.BeginBox("name");
                    bw.WriteBytes(tname.data(), tname.size());
                    bw.EndBox(nm);
                    bw.EndBox(udta);
                }

                const size_t mdia = bw.BeginBox("mdia");
                {
                    const size_t mdhd = bw.BeginBox("mdhd");
                    bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteU32(at.sampleRate);
                    m_aMdhdDurationPos[k] = bw.data.size();
                    bw.WriteU32(0);
                    bw.WriteU16(0x55C4);
                    bw.WriteU16(0);
                    bw.EndBox(mdhd);

                    const size_t hdlr = bw.BeginBox("hdlr");
                    bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteFourCC("soun");
                    bw.WriteZeros(12);
                    bw.WriteBytes(tname.c_str(), tname.size() + 1);
                    bw.EndBox(hdlr);

                    const size_t minf = bw.BeginBox("minf");
                    {
                        const size_t smhd = bw.BeginBox("smhd");
                        bw.WriteU32(0); // version/flags
                        bw.WriteU16(0); // balance
                        bw.WriteU16(0); // reserved
                        bw.EndBox(smhd);

                        const size_t dinf = bw.BeginBox("dinf");
                        {
                            const size_t dref = bw.BeginBox("dref");
                            bw.WriteU32(0); bw.WriteU32(1);
                            const size_t url = bw.BeginBox("url ");
                            bw.WriteU32(0x00000001);
                            bw.EndBox(url);
                            bw.EndBox(dref);
                        }
                        bw.EndBox(dinf);

                        const size_t stbl = bw.BeginBox("stbl");
                        {
                            const size_t stsd = bw.BeginBox("stsd");
                            bw.WriteU32(0); bw.WriteU32(1);

                            const char* aEntry = (at.codec == AudioCodec::Flac) ? "fLaC" : "mp4a";
                            const size_t aBox = bw.BeginBox(aEntry);
                            bw.WriteZeros(6);
                            bw.WriteU16(1); // data_reference_index
                            bw.WriteZeros(8);
                            bw.WriteU16(at.channels);
                            bw.WriteU16(16); // sample size
                            bw.WriteU16(0);
                            bw.WriteU16(0);
                            bw.WriteU32(at.sampleRate << 16);

                            const auto aCfgBox = (at.codec == AudioCodec::Flac)
                                ? BuildDflaBox(at)
                                : BuildEsdsBox(static_cast<uint16_t>(trackId), at);
                            bw.WriteBytes(aCfgBox.data(), aCfgBox.size());
                            bw.EndBox(aBox);
                            bw.EndBox(stsd);

                            const size_t stts = bw.BeginBox("stts"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stts);
                            const size_t stsc = bw.BeginBox("stsc"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stsc);
                            const size_t stsz = bw.BeginBox("stsz"); bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stsz);
                            const size_t stco = bw.BeginBox("stco"); bw.WriteU32(0); bw.WriteU32(0); bw.EndBox(stco);
                        }
                        bw.EndBox(stbl);
                    }
                    bw.EndBox(minf);
                }
                bw.EndBox(mdia);
            }
            bw.EndBox(atrak);
        }

        // mvex / mehd / trex (video + all audio tracks)
        const size_t mvex = bw.BeginBox("mvex");
        {
            const size_t mehd = bw.BeginBox("mehd");
            bw.WriteU32(0); // version 0
            m_mehdDurationPos = bw.data.size();
            bw.WriteU32(0); // patched on Finalize()
            bw.EndBox(mehd);

            const size_t vtrex = bw.BeginBox("trex");
            bw.WriteU32(0);
            bw.WriteU32(1);
            bw.WriteU32(1);
            bw.WriteU32(m_frameDurationTicks);
            bw.WriteU32(0);
            bw.WriteU32(0x01010000);
            bw.EndBox(vtrex);

            for (size_t k = 0; k < m_audioTracks.size(); ++k) {
                const size_t atrex = bw.BeginBox("trex");
                bw.WriteU32(0);
                bw.WriteU32(static_cast<uint32_t>(2 + k));
                bw.WriteU32(1);
                bw.WriteU32(1024);
                bw.WriteU32(0);
                bw.WriteU32(0x02000000);
                bw.EndBox(atrex);
            }
        }
        bw.EndBox(mvex);
    }
    bw.EndBox(moov);

    m_logicalFileOffset += bw.data.size();
    WriteJob job;
    job.header = std::move(bw.data);
    job.flushDisk = !m_batchWriteMode;
    if (!EnqueueWrite(std::move(job))) {
        return false;
    }
    m_headerWritten.store(true, std::memory_order_release);
    return true;
}

bool MuxerFmp4::FlushFragment() {
    if (!m_headerWritten.load(std::memory_order_relaxed)) {
        return true;
    }
    if (m_writeError.load(std::memory_order_acquire)) {
        m_fragmentSamples.clear();
        m_fragmentDurationTicks = 0;
        for (auto& aq : m_audioFragments) aq.clear();
        return false;
    }

    bool anyAudio = false;
    for (const auto& q : m_audioFragments) {
        if (!q.empty()) { anyAudio = true; break; }
    }
    if (m_fragmentSamples.empty() && !anyAudio) {
        return true;
    }

    const uint64_t moofOffset = m_logicalFileOffset;
    const uint64_t videoFragFirstTime = m_nextDecodeTime;
    bool videoFragHasKey = false;
    bool hasCto = false;
    bool hasVarDur = false;
    for (const auto& s : m_fragmentSamples) {
        if (s.isKeyFrame) videoFragHasKey = true;
        if (s.ctoTicks != 0) hasCto = true;
        if (s.durationTicks != m_frameDurationTicks) hasVarDur = true;
    }

    struct OffsetPatch {
        size_t pos = 0;
        uint32_t relOffset = 0;
    };
    std::vector<OffsetPatch> patches;
    uint64_t runningPayload64 = 0;

    BoxWriter moof;
    const size_t moofBox = moof.BeginBox("moof");
    {
        const size_t mfhd = moof.BeginBox("mfhd");
        moof.WriteU32(0);
        moof.WriteU32(m_nextSequenceNumber++);
        moof.EndBox(mfhd);

        // Video traf (track_ID = 1)
        if (!m_fragmentSamples.empty()) {
            const size_t traf = moof.BeginBox("traf");
            {
                const size_t tfhd = moof.BeginBox("tfhd");
                moof.WriteU32(hasVarDur ? 0x00020000u : 0x00020008u);
                moof.WriteU32(1);
                if (!hasVarDur) moof.WriteU32(m_frameDurationTicks);
                moof.EndBox(tfhd);

                const size_t tfdt = moof.BeginBox("tfdt");
                moof.WriteU32(0x01000000);
                moof.WriteU64(m_nextDecodeTime);
                moof.EndBox(tfdt);

                const size_t trun = moof.BeginBox("trun");
                // Version 1 (0x01000000) when signed negative CTOs are present (B-frames!).
                uint32_t flags = 0x00000601u; // data-offset | sample-size | sample-flags
                if (hasVarDur) flags |= 0x00000100u; // sample-duration
                if (hasCto)    flags |= 0x01000800u; // version 1 | sample-composition-time-offset
                moof.WriteU32(flags);
                moof.WriteU32(static_cast<uint32_t>(m_fragmentSamples.size()));
                patches.push_back({moof.data.size(), static_cast<uint32_t>(runningPayload64)});
                moof.WriteU32(0);

                for (const auto& s : m_fragmentSamples) {
                    if (hasVarDur) moof.WriteU32(s.durationTicks);
                    moof.WriteU32(static_cast<uint32_t>(s.payload.size()));
                    moof.WriteU32(s.isKeyFrame ? 0x02000000u : 0x01010000u);
                    if (hasCto) moof.WriteU32(static_cast<uint32_t>(s.ctoTicks));
                    runningPayload64 += s.payload.size();
                }
                moof.EndBox(trun);
            }
            moof.EndBox(traf);
        }

        // Audio trafs (track_ID = 2 + k)
        for (size_t k = 0; k < m_audioFragments.size(); ++k) {
            const auto& aq = m_audioFragments[k];
            if (aq.empty()) continue;
            bool aVarDur = false;
            for (const auto& s : aq) {
                if (s.durationSamples != 1024) { aVarDur = true; break; }
            }
            const size_t traf = moof.BeginBox("traf");
            {
                const size_t tfhd = moof.BeginBox("tfhd");
                moof.WriteU32(aVarDur ? 0x00020000u : 0x00020008u);
                moof.WriteU32(static_cast<uint32_t>(2 + k));
                if (!aVarDur) moof.WriteU32(1024);
                moof.EndBox(tfhd);

                const size_t tfdt = moof.BeginBox("tfdt");
                moof.WriteU32(0x01000000);
                moof.WriteU64(m_audioNextDecodeTime[k]);
                moof.EndBox(tfdt);

                const size_t trun = moof.BeginBox("trun");
                uint32_t flags = 0x00000201u;
                if (aVarDur) flags |= 0x00000100u;
                moof.WriteU32(flags);
                moof.WriteU32(static_cast<uint32_t>(aq.size()));
                patches.push_back({moof.data.size(), static_cast<uint32_t>(runningPayload64)});
                moof.WriteU32(0);

                for (const auto& s : aq) {
                    if (aVarDur) moof.WriteU32(s.durationSamples);
                    moof.WriteU32(static_cast<uint32_t>(s.payload ? s.payload->size() : 0));
                    runningPayload64 += s.payload ? s.payload->size() : 0;
                }
                moof.EndBox(trun);
            }
            moof.EndBox(traf);
        }
    }
    moof.EndBox(moofBox);

    if (runningPayload64 > 0xFFF00000ULL) {
        m_writeError.store(true, std::memory_order_release);
        m_fragmentSamples.clear();
        m_fragmentDurationTicks = 0;
        for (auto& aq : m_audioFragments) aq.clear();
        return false;
    }

    const uint32_t moofSize = static_cast<uint32_t>(moof.data.size() - moofBox);
    for (const auto& p : patches) {
        moof.PatchU32(p.pos, moofSize + 8u + p.relOffset);
    }

    // Append mdat header right onto moof buffer to submit in one atomic write job.
    moof.WriteU32(8u + static_cast<uint32_t>(runningPayload64));
    moof.WriteFourCC("mdat");

    WriteJob job;
    job.header = std::move(moof.data);
    const uint32_t nextFrag = m_fragmentsFlushed.load(std::memory_order_relaxed) + 1u;
    job.flushDisk = !m_batchWriteMode && ((nextFrag % 8u) == 0u);
    const uint64_t mdatPayloadStart = moofOffset + job.header.size();
    uint64_t cursorOffset = mdatPayloadStart;
    m_moofPositions.push_back(moofOffset);
    m_logicalFileOffset += job.header.size() + runningPayload64;

    if (!m_fragmentSamples.empty()) {
        if (videoFragHasKey) {
            m_videoFragIndex.push_back({moofOffset, videoFragFirstTime});
        }
        m_videoHybridChunks.push_back({cursorOffset, static_cast<uint32_t>(m_fragmentSamples.size())});
        uint64_t fragDur = 0;
        job.videoPayloads.reserve(m_fragmentSamples.size());
        m_videoHybridSamples.reserve(m_videoHybridSamples.size() + m_fragmentSamples.size());
        for (auto& s : m_fragmentSamples) {
            fragDur += s.durationTicks;
            const uint32_t sz = static_cast<uint32_t>(s.payload.size());
            m_videoHybridSamples.push_back({sz, s.durationTicks, s.ctoTicks, s.isKeyFrame});
            cursorOffset += sz;
            job.videoPayloads.push_back(std::move(s.payload));
        }
        m_nextDecodeTime += fragDur;
        m_framesWritten.fetch_add(m_fragmentSamples.size(), std::memory_order_release);
        m_fragmentSamples.clear();
        m_fragmentDurationTicks = 0;
    }

    for (size_t k = 0; k < m_audioFragments.size(); ++k) {
        if (!m_audioFragments[k].empty()) {
            m_audioHybridChunks[k].push_back({cursorOffset, static_cast<uint32_t>(m_audioFragments[k].size())});
            uint64_t durSum = 0;
            m_audioHybridSamples[k].reserve(m_audioHybridSamples[k].size() + m_audioFragments[k].size());
            for (auto& s : m_audioFragments[k]) {
                durSum += s.durationSamples;
                const uint32_t sz = static_cast<uint32_t>(s.payload ? s.payload->size() : 0);
                m_audioHybridSamples[k].push_back({sz, s.durationSamples, 0, true});
                cursorOffset += sz;
                job.audioPayloads.push_back(std::move(s.payload));
            }
            m_audioNextDecodeTime[k] += durSum;
            m_audioPacketsWritten[k] += m_audioFragments[k].size();
            const uint64_t sr = std::max<uint32_t>(1, m_audioTracks[k].sampleRate);
            const uint64_t dur100ns = (m_audioNextDecodeTime[k] * 10000000ULL) / sr;
            if (dur100ns > m_audioMaxDuration100ns) m_audioMaxDuration100ns = dur100ns;
            m_audioFragments[k].clear();
        }
    }

    if (!EnqueueWrite(std::move(job))) {
        return false;
    }
    m_fragmentsFlushed.fetch_add(1, std::memory_order_release);
    return true;
}

bool MuxerFmp4::WritePacket(const EncodedPacket& packet) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file == INVALID_HANDLE_VALUE || packet.Empty()) {
        return false;
    }
    if (m_writeError.load(std::memory_order_acquire)) {
        return false;
    }

    bool isKey = packet.isKeyFrame;
    std::vector<uint8_t> normalized;
    bool ok = false;
    switch (m_codec) {
        case VideoCodec::H264: ok = ProcessH264Packet(packet.Data(), packet.Size(), isKey, normalized); break;
        case VideoCodec::Hevc: ok = ProcessHevcPacket(packet.Data(), packet.Size(), isKey, normalized); break;
        case VideoCodec::Av1:  ok = ProcessAv1Packet(packet.Data(), packet.Size(), isKey, normalized); break;
    }
    if (!ok) return true;

    if (!m_headerWritten.load(std::memory_order_relaxed)) {
        if (!isKey || !m_params.IsComplete(m_codec)) return true;
        m_videoBasePts100ns = packet.pts100ns;
        if (m_codec == VideoCodec::Av1) {
            m_videoBaseDts100ns = packet.pts100ns;
            m_videoFirstPtsTicks = 0;
        } else {
            m_videoBaseDts100ns = packet.dts100ns;
            const int64_t relPts = packet.pts100ns - m_videoBaseDts100ns;
            m_videoFirstPtsTicks = std::max<int64_t>(0, static_cast<int64_t>(std::llround((static_cast<double>(relPts) * m_timescale) / 10000000.0)));
        }

        std::vector<uint8_t> configBox;
        if (m_codec == VideoCodec::H264)      configBox = BuildAvcCBox();
        else if (m_codec == VideoCodec::Hevc) configBox = BuildHvcCBox();
        else                                  configBox = BuildAv1CBox();
        if (!BuildAndWriteHeader(configBox)) return false;
    }

    const uint32_t nominalDurTicks = (packet.duration100ns > 0)
        ? std::max<uint32_t>(1, static_cast<uint32_t>(std::llround((static_cast<double>(packet.duration100ns) * m_timescale) / 10000000.0)))
        : m_frameDurationTicks;
    const int64_t relDtsTicks = (m_codec == VideoCodec::Av1)
        ? static_cast<int64_t>(std::llround((static_cast<double>(packet.pts100ns - m_videoBaseDts100ns) * m_timescale) / 10000000.0))
        : static_cast<int64_t>(std::llround((static_cast<double>(packet.dts100ns - m_videoBaseDts100ns) * m_timescale) / 10000000.0));
    const int64_t relPtsTicks = static_cast<int64_t>(std::llround((static_cast<double>(packet.pts100ns - m_videoBaseDts100ns) * m_timescale) / 10000000.0));
    const int32_t ctoTicks = (m_codec == VideoCodec::Av1) ? 0 : static_cast<int32_t>(relPtsTicks - relDtsTicks);

    // 1-frame PTS/DTS lookbehind (exact OBS/FFmpeg movenc algorithm):
    // Derives the previous frame's EXACT sample duration from (curDts - prevDts) so dropped frames,
    // VRR frame-rate swings, or GPU recoveries NEVER desync video from QPC-locked audio!
    if (m_hasHeldVideo) {
        const int64_t deltaTicks = relDtsTicks - m_heldVideoSample.dtsTicks;
        if (deltaTicks > 0) {
            const int64_t maxSingleGap = static_cast<int64_t>(m_timescale) * 10LL;
            m_heldVideoSample.durationTicks = static_cast<uint32_t>(std::min<int64_t>(deltaTicks, maxSingleGap));
        }
        m_fragmentDurationTicks += m_heldVideoSample.durationTicks;
        m_fragmentSamples.push_back(std::move(m_heldVideoSample));
        m_hasHeldVideo = false;
    }

    // Flush completed fragment cleanly right before a new keyframe (or 10s safety cap).
    if (!m_fragmentSamples.empty() &&
        ((isKey && m_fragmentDurationTicks >= m_fragmentTargetTicks) ||
         (m_fragmentDurationTicks >= m_fragmentTargetTicks * 5))) {
        if (!FlushFragment()) return false;
    }

    PendingSample ps;
    ps.payload = std::move(normalized);
    ps.isKeyFrame = isKey;
    ps.durationTicks = nominalDurTicks;
    ps.ctoTicks = ctoTicks;
    ps.dtsTicks = relDtsTicks;
    ps.ptsTicks = relPtsTicks;
    m_heldVideoSample = std::move(ps);
    m_hasHeldVideo = true;
    return true;
}

bool MuxerFmp4::WriteAudioPacket(const EncodedAudioPacket& packet) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file == INVALID_HANDLE_VALUE || packet.Empty()) return true;
    if (packet.trackIndex >= m_audioFragments.size()) return true;
    if (!m_headerWritten.load(std::memory_order_relaxed)) return true;
    if (m_writeError.load(std::memory_order_acquire)) return false;

    const size_t k = packet.trackIndex;
    if (m_audioFirstPts100ns[k] == INT64_MIN && m_videoBasePts100ns != INT64_MIN) {
        const uint64_t sr = std::max<uint32_t>(1u, m_audioTracks[k].sampleRate);
        const int64_t pktDur100ns = static_cast<int64_t>((static_cast<uint64_t>(packet.durationSamples) * 10000000ULL) / sr);
        // Allow 1 AAC priming pre-roll packet before videoBase on mid-stream Replay cuts so MDCT warms cleanly!
        const int64_t preRollSlack = (m_audioTracks[k].codec == AudioCodec::AacLc && m_videoBasePts100ns > pktDur100ns)
            ? (pktDur100ns + pktDur100ns / 2)
            : (pktDur100ns / 2);
        if (packet.pts100ns + preRollSlack < m_videoBasePts100ns) {
            return true;
        }
        m_audioFirstPts100ns[k] = packet.pts100ns;
        const int64_t rawDelta = packet.pts100ns - m_videoBasePts100ns;
        m_audioStartDelay100ns[k] = std::clamp<int64_t>(rawDelta, -100000000LL, 100000000LL);
    }

    m_audioFragments[k].push_back({packet.data, packet.durationSamples});
    return true;
}

bool MuxerFmp4::WriteMfraAndPatchDurations() {
    if (m_file == INVALID_HANDLE_VALUE || !m_headerWritten.load(std::memory_order_relaxed) || m_writeError.load(std::memory_order_acquire)) {
        return false;
    }

    // Write mfra (tfra for video track + mfro) at end of file for instant seeking.
    BoxWriter mfra;
    const size_t mfraBox = mfra.BeginBox("mfra");
    {
        const size_t tfra = mfra.BeginBox("tfra");
        mfra.WriteU32(0x01000000); // version 1 (64-bit time & moof_offset)
        mfra.WriteU32(1);          // track_ID = 1 (video)
        mfra.WriteU32(0x00000000); // length_size_of_traf/trun/sample = 1 byte each
        mfra.WriteU32(static_cast<uint32_t>(m_videoFragIndex.size()));
        for (const auto& entry : m_videoFragIndex) {
            mfra.WriteU64(entry.timeTicks);
            mfra.WriteU64(entry.moofOffset);
            mfra.WriteU8(1); // traf_number
            mfra.WriteU8(1); // trun_number
            mfra.WriteU8(1); // sample_number
        }
        mfra.EndBox(tfra);

        const size_t mfro = mfra.BeginBox("mfro");
        mfra.WriteU32(0);
        mfra.WriteU32(static_cast<uint32_t>(mfra.data.size() + 4 - mfraBox));
        mfra.EndBox(mfro);
    }
    mfra.EndBox(mfraBox);
    if (!WriteAllRaw(mfra.data.data(), mfra.data.size())) {
        return false;
    }

    // Patch mvhd/tkhd/mdhd/mehd durations in moov so Explorer/QuickTime/Discord show real duration.
    auto patchBe32At = [&](uint64_t pos, uint32_t val) {
        if (pos == 0) return;
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(pos);
        if (!SetFilePointerEx(m_file, li, nullptr, FILE_BEGIN)) return;
        uint8_t be[4] = {
            static_cast<uint8_t>((val >> 24) & 0xFF),
            static_cast<uint8_t>((val >> 16) & 0xFF),
            static_cast<uint8_t>((val >> 8) & 0xFF),
            static_cast<uint8_t>(val & 0xFF)
        };
        DWORD wr = 0;
        WriteFile(m_file, be, 4, &wr, nullptr);
    };

    const uint32_t totalVideoTicks = static_cast<uint32_t>(std::min<uint64_t>(m_nextDecodeTime, 0xFFFFFFFFULL));
    patchBe32At(m_mvhdDurationPos, totalVideoTicks);
    patchBe32At(m_vTkhdDurationPos, totalVideoTicks);
    patchBe32At(m_vMdhdDurationPos, totalVideoTicks);
    patchBe32At(m_vElstDurationPos, totalVideoTicks);
    patchBe32At(m_mehdDurationPos, totalVideoTicks);
    if (m_clliPos > 0 && m_measuredMaxCll > 0) {
        const uint32_t clliVal = (static_cast<uint32_t>(m_measuredMaxCll) << 16) | m_measuredMaxFall;
        patchBe32At(m_clliPos, clliVal);
    }
    for (size_t k = 0; k < m_audioTracks.size(); ++k) {
        const uint32_t aDur = static_cast<uint32_t>(std::min<uint64_t>(m_audioNextDecodeTime[k], 0xFFFFFFFFULL));
        patchBe32At(m_aMdhdDurationPos[k], aDur);
        const uint64_t sr = std::max<uint32_t>(1, m_audioTracks[k].sampleRate);
        const uint32_t prim = (m_audioTracks[k].codec == AudioCodec::AacLc) ? m_audioTracks[k].primingSamples : 0u;
        const uint64_t trimmed = (m_audioNextDecodeTime[k] > prim) ? (m_audioNextDecodeTime[k] - prim) : m_audioNextDecodeTime[k];
        const uint32_t movieDur = static_cast<uint32_t>(std::min<uint64_t>((trimmed * m_timescale) / sr, 0xFFFFFFFFULL));
        patchBe32At(m_aTkhdDurationPos[k], movieDur);
        patchBe32At(m_aElstDurationPos[k], movieDur);
    }

    FlushFileBuffers(m_file);
    return true;
}

// OBS-Class Hybrid MP4 Finalizer:
// Appends a 100% classic flat ISO BMFF 'moov' (stts, ctts v1, stss, stsc, stsz, co64, elst,
// live-measured clli, udta/name, and Nero udta/chpl Highlight Chapters), then converts the
// initial crash-recovery 'moov' and every 'moof' header FourCC into 'free' in-place (< 5 ms,
// ZERO file copying!). Survives BSOD/power-loss as fMP4; finishes cleanly as classic MP4!
bool MuxerFmp4::FinalizeHybridFlatMoov() {
    if (m_file == INVALID_HANDLE_VALUE || !m_headerWritten.load(std::memory_order_relaxed) ||
        m_writeError.load(std::memory_order_acquire) || m_videoHybridSamples.empty() || m_videoHybridChunks.empty()) {
        return false;
    }

    auto writeSampleTables = [](BoxWriter& bw,
                                const std::vector<HybridSampleRec>& samples,
                                const std::vector<HybridChunkRec>& chunks,
                                bool isVideo) {
        // stts (run-length encoded durations — supports both CFR and VRR/VFR!)
        {
            std::vector<std::pair<uint32_t, uint32_t>> runs;
            for (const auto& s : samples) {
                if (!runs.empty() && runs.back().second == s.duration) runs.back().first++;
                else runs.emplace_back(1u, s.duration);
            }
            const size_t stts = bw.BeginBox("stts");
            bw.WriteU32(0);
            bw.WriteU32(static_cast<uint32_t>(runs.size()));
            for (const auto& [cnt, delta] : runs) {
                bw.WriteU32(cnt);
                bw.WriteU32(delta);
            }
            bw.EndBox(stts);
        }

        // ctts (version 1 signed int32 composition offsets for B-frames)
        if (isVideo) {
            bool anyCto = false;
            for (const auto& s : samples) {
                if (s.cto != 0) { anyCto = true; break; }
            }
            if (anyCto) {
                std::vector<std::pair<uint32_t, int32_t>> runs;
                for (const auto& s : samples) {
                    if (!runs.empty() && runs.back().second == s.cto) runs.back().first++;
                    else runs.emplace_back(1u, s.cto);
                }
                const size_t ctts = bw.BeginBox("ctts");
                bw.WriteU32(0x01000000); // version 1 (signed offsets)
                bw.WriteU32(static_cast<uint32_t>(runs.size()));
                for (const auto& [cnt, off] : runs) {
                    bw.WriteU32(cnt);
                    bw.WriteU32(static_cast<uint32_t>(off));
                }
                bw.EndBox(ctts);
            }

            // stss (1-based sync/IDR keyframe indices)
            std::vector<uint32_t> keys;
            for (size_t i = 0; i < samples.size(); ++i) {
                if (samples[i].isKey) keys.push_back(static_cast<uint32_t>(i + 1));
            }
            if (!keys.empty() && keys.size() < samples.size()) {
                const size_t stss = bw.BeginBox("stss");
                bw.WriteU32(0);
                bw.WriteU32(static_cast<uint32_t>(keys.size()));
                for (uint32_t k : keys) bw.WriteU32(k);
                bw.EndBox(stss);
            }
        }

        // stsc (run-length compressed samples per chunk)
        {
            struct StscEntry { uint32_t firstChunk; uint32_t spc; };
            std::vector<StscEntry> entries;
            for (size_t i = 0; i < chunks.size(); ++i) {
                if (entries.empty() || entries.back().spc != chunks[i].sampleCount) {
                    entries.push_back({static_cast<uint32_t>(i + 1), chunks[i].sampleCount});
                }
            }
            const size_t stsc = bw.BeginBox("stsc");
            bw.WriteU32(0);
            bw.WriteU32(static_cast<uint32_t>(entries.size()));
            for (const auto& e : entries) {
                bw.WriteU32(e.firstChunk);
                bw.WriteU32(e.spc);
                bw.WriteU32(1); // sample_description_index
            }
            bw.EndBox(stsc);
        }

        // stsz (per-sample sizes)
        {
            const size_t stsz = bw.BeginBox("stsz");
            bw.WriteU32(0);
            bw.WriteU32(0);
            bw.WriteU32(static_cast<uint32_t>(samples.size()));
            for (const auto& s : samples) bw.WriteU32(s.size);
            bw.EndBox(stsz);
        }

        // co64 (64-bit chunk file offsets inside mdat — >4 GiB safe!)
        {
            const size_t co64 = bw.BeginBox("co64");
            bw.WriteU32(0);
            bw.WriteU32(static_cast<uint32_t>(chunks.size()));
            for (const auto& c : chunks) bw.WriteU64(c.fileOffset);
            bw.EndBox(co64);
        }
    };

    const uint32_t totalVideoTicks = static_cast<uint32_t>(std::min<uint64_t>(m_nextDecodeTime, 0xFFFFFFFFULL));
    const uint16_t effMaxCll = (m_measuredMaxCll > 0)
        ? m_measuredMaxCll
        : static_cast<uint16_t>(std::clamp(static_cast<int>(std::lround(m_maxLumNits)), 1, 10000));
    const uint16_t effMaxFall = (m_measuredMaxFall > 0)
        ? m_measuredMaxFall
        : static_cast<uint16_t>(std::clamp(static_cast<int>(std::lround(m_maxLumNits * 0.4f)), 1, static_cast<int>(effMaxCll)));

    BoxWriter bw;
    const size_t moov = bw.BeginBox("moov");
    {
        const size_t mvhd = bw.BeginBox("mvhd");
        bw.WriteU32(0);
        bw.WriteU32(0); bw.WriteU32(0);
        bw.WriteU32(m_timescale);
        bw.WriteU32(totalVideoTicks);
        bw.WriteU32(0x00010000);
        bw.WriteU16(0x0100);
        bw.WriteU16(0);
        bw.WriteU32(0); bw.WriteU32(0);
        bw.WriteIdentityMatrix();
        bw.WriteZeros(24);
        bw.WriteU32(static_cast<uint32_t>(2 + m_audioTracks.size()));
        bw.EndBox(mvhd);

        // Video trak
        const size_t vtrak = bw.BeginBox("trak");
        {
            const size_t tkhd = bw.BeginBox("tkhd");
            bw.WriteU32(0x00000003);
            bw.WriteU32(0); bw.WriteU32(0);
            bw.WriteU32(1);
            bw.WriteU32(0);
            bw.WriteU32(totalVideoTicks);
            bw.WriteU32(0); bw.WriteU32(0);
            bw.WriteU16(0); bw.WriteU16(0);
            bw.WriteU16(0); bw.WriteU16(0);
            bw.WriteIdentityMatrix();
            bw.WriteU32(m_displayWidth << 16);
            bw.WriteU32(m_displayHeight << 16);
            bw.EndBox(tkhd);

            if (m_videoFirstPtsTicks > 0 && m_codec != VideoCodec::Av1) {
                const size_t edts = bw.BeginBox("edts");
                const size_t elst = bw.BeginBox("elst");
                bw.WriteU32(0);
                bw.WriteU32(1);
                bw.WriteU32(totalVideoTicks);
                bw.WriteU32(static_cast<uint32_t>(m_videoFirstPtsTicks));
                bw.WriteU16(1); bw.WriteU16(0);
                bw.EndBox(elst);
                bw.EndBox(edts);
            }

            const size_t mdia = bw.BeginBox("mdia");
            {
                const size_t mdhd = bw.BeginBox("mdhd");
                bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU32(m_timescale);
                bw.WriteU32(totalVideoTicks);
                bw.WriteU16(0x55C4);
                bw.WriteU16(0);
                bw.EndBox(mdhd);

                const size_t hdlr = bw.BeginBox("hdlr");
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteFourCC("vide");
                bw.WriteZeros(12);
                const char name[] = "VideoHandler";
                bw.WriteBytes(name, sizeof(name));
                bw.EndBox(hdlr);

                const size_t minf = bw.BeginBox("minf");
                {
                    const size_t vmhd = bw.BeginBox("vmhd");
                    bw.WriteU32(0x00000001);
                    bw.WriteU16(0); bw.WriteU16(0); bw.WriteU16(0); bw.WriteU16(0);
                    bw.EndBox(vmhd);

                    const size_t dinf = bw.BeginBox("dinf");
                    {
                        const size_t dref = bw.BeginBox("dref");
                        bw.WriteU32(0); bw.WriteU32(1);
                        const size_t url = bw.BeginBox("url ");
                        bw.WriteU32(0x00000001);
                        bw.EndBox(url);
                        bw.EndBox(dref);
                    }
                    bw.EndBox(dinf);

                    const size_t stbl = bw.BeginBox("stbl");
                    {
                        const size_t stsd = bw.BeginBox("stsd");
                        bw.WriteU32(0); bw.WriteU32(1);
                        const char* sampleEntry =
                            (m_codec == VideoCodec::Av1)  ? "av01" :
                            (m_codec == VideoCodec::Hevc) ? "hvc1" : "avc1";
                        const size_t se = bw.BeginBox(sampleEntry);
                        bw.WriteZeros(6);
                        bw.WriteU16(1);
                        bw.WriteU16(0); bw.WriteU16(0);
                        bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                        bw.WriteU16(static_cast<uint16_t>(m_displayWidth));
                        bw.WriteU16(static_cast<uint16_t>(m_displayHeight));
                        bw.WriteU32(0x00480000);
                        bw.WriteU32(0x00480000);
                        bw.WriteU32(0);
                        bw.WriteU16(1);
                        bw.WriteZeros(32);
                        bw.WriteU16(0x0018);
                        bw.WriteU16(0xFFFF);

                        bw.WriteBytes(m_cachedCodecConfigBox.data(), m_cachedCodecConfigBox.size());

                        const size_t colr = bw.BeginBox("colr");
                        bw.WriteFourCC("nclx");
                        if (m_isHdr10) {
                            bw.WriteU16(9); bw.WriteU16(16); bw.WriteU16(9); bw.WriteU8(0);
                        } else {
                            bw.WriteU16(1); bw.WriteU16(1); bw.WriteU16(1); bw.WriteU8(0);
                        }
                        bw.EndBox(colr);

                        const size_t pasp = bw.BeginBox("pasp");
                        bw.WriteU32(1); bw.WriteU32(1);
                        bw.EndBox(pasp);

                        if (m_codedWidth > 0 && m_codedHeight > 0 &&
                            (m_codedWidth != m_displayWidth || m_codedHeight != m_displayHeight)) {
                            const size_t clap = bw.BeginBox("clap");
                            bw.WriteU32(m_displayWidth); bw.WriteU32(1);
                            bw.WriteU32(m_displayHeight); bw.WriteU32(1);
                            const int32_t hOff = static_cast<int32_t>(m_displayWidth) - static_cast<int32_t>(m_codedWidth);
                            const int32_t vOff = static_cast<int32_t>(m_displayHeight) - static_cast<int32_t>(m_codedHeight);
                            bw.WriteU32(static_cast<uint32_t>(hOff)); bw.WriteU32(2);
                            bw.WriteU32(static_cast<uint32_t>(vOff)); bw.WriteU32(2);
                            bw.EndBox(clap);
                        }

                        if (m_isHdr10) {
                            const size_t mdcv = bw.BeginBox("mdcv");
                            bw.WriteU16(8500);  bw.WriteU16(39850);
                            bw.WriteU16(6550);  bw.WriteU16(2300);
                            bw.WriteU16(35400); bw.WriteU16(14600);
                            bw.WriteU16(15635); bw.WriteU16(16450);
                            bw.WriteU32(static_cast<uint32_t>(std::lround(std::max(1.0f, m_maxLumNits) * 10000.0f)));
                            bw.WriteU32(static_cast<uint32_t>(std::max<long>(1L, std::lround(std::max(0.0001f, m_minLumNits) * 10000.0f))));
                            bw.EndBox(mdcv);

                            const size_t clli = bw.BeginBox("clli");
                            bw.WriteU16(effMaxCll);
                            bw.WriteU16(effMaxFall);
                            bw.EndBox(clli);
                        }
                        bw.EndBox(se);
                        bw.EndBox(stsd);

                        writeSampleTables(bw, m_videoHybridSamples, m_videoHybridChunks, true);
                    }
                    bw.EndBox(stbl);
                }
                bw.EndBox(minf);
            }
            bw.EndBox(mdia);
        }
        bw.EndBox(vtrak);

        // Discrete audio traks
        for (size_t k = 0; k < m_audioTracks.size(); ++k) {
            if (m_audioHybridSamples[k].empty() || m_audioHybridChunks[k].empty()) continue;
            const auto& at = m_audioTracks[k];
            const uint32_t trackId = static_cast<uint32_t>(2 + k);
            const uint32_t aDur = static_cast<uint32_t>(std::min<uint64_t>(m_audioNextDecodeTime[k], 0xFFFFFFFFULL));
            const uint64_t sr = std::max<uint32_t>(1, at.sampleRate);
            const uint32_t basePriming = (at.codec == AudioCodec::AacLc) ? at.primingSamples : 0u;
            const int64_t aDelay100ns = (k < m_audioStartDelay100ns.size()) ? m_audioStartDelay100ns[k] : 0;

            uint32_t emptyMovieTicks = 0;
            uint32_t mediaTrim = basePriming;
            if (aDelay100ns > 20000LL) {
                emptyMovieTicks = static_cast<uint32_t>(std::min<uint64_t>(
                    static_cast<uint64_t>((static_cast<long double>(aDelay100ns) * m_timescale) / 10000000.0L), 0xFFFFFFFFULL));
            } else if (aDelay100ns < -20000LL) {
                const uint64_t leadSamples = static_cast<uint64_t>((static_cast<long double>(-aDelay100ns) * sr) / 10000000.0L);
                const uint32_t clampedLead = static_cast<uint32_t>(std::min<uint64_t>(leadSamples, aDur > 1024 ? (aDur - 1024) : 0));
                const bool midStreamCut = (k < m_audioFirstPts100ns.size() && m_audioFirstPts100ns[k] > 250000LL);
                // On mid-stream cuts, the 1 pre-roll AAC packet itself IS the priming frame (do not double-trim!).
                mediaTrim = midStreamCut ? std::max(basePriming, clampedLead) : (basePriming + clampedLead);
            }
            const uint64_t trimmedMedia = (m_audioNextDecodeTime[k] > mediaTrim) ? (m_audioNextDecodeTime[k] - mediaTrim) : m_audioNextDecodeTime[k];
            const uint32_t trimmedMovieDur = static_cast<uint32_t>(std::min<uint64_t>((trimmedMedia * m_timescale) / sr, 0xFFFFFFFFULL));
            const uint32_t tkhdDur = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(emptyMovieTicks) + trimmedMovieDur, 0xFFFFFFFFULL));

            const size_t atrak = bw.BeginBox("trak");
            {
                const size_t tkhd = bw.BeginBox("tkhd");
                bw.WriteU32(0x00000003);
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU32(trackId);
                bw.WriteU32(0);
                bw.WriteU32(tkhdDur);
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU16(0); bw.WriteU16(0);
                bw.WriteU16(0x0100); bw.WriteU16(0);
                bw.WriteIdentityMatrix();
                bw.WriteU32(0); bw.WriteU32(0);
                bw.EndBox(tkhd);

                if (emptyMovieTicks > 0) {
                    // Audio started slightly after video frame 0: insert ISO BMFF empty edit + exact trimmed duration!
                    const size_t edts = bw.BeginBox("edts");
                    const size_t elst = bw.BeginBox("elst");
                    bw.WriteU32(0);
                    bw.WriteU32(2);
                    bw.WriteU32(emptyMovieTicks);
                    bw.WriteU32(0xFFFFFFFFu); // media_time = -1 (empty edit)
                    bw.WriteU16(1); bw.WriteU16(0);
                    bw.WriteU32(trimmedMovieDur);
                    bw.WriteU32(basePriming);
                    bw.WriteU16(1); bw.WriteU16(0);
                    bw.EndBox(elst);
                    bw.EndBox(edts);
                } else if (mediaTrim > 0) {
                    const size_t edts = bw.BeginBox("edts");
                    const size_t elst = bw.BeginBox("elst");
                    bw.WriteU32(0);
                    bw.WriteU32(1);
                    bw.WriteU32(trimmedMovieDur);
                    bw.WriteU32(mediaTrim);
                    bw.WriteU16(1); bw.WriteU16(0);
                    bw.EndBox(elst);
                    bw.EndBox(edts);
                }

                const std::string tname = at.name.empty() ? ("AudioTrack" + std::to_string(k + 1)) : at.name;
                {
                    const size_t udta = bw.BeginBox("udta");
                    const size_t nm = bw.BeginBox("name");
                    bw.WriteBytes(tname.data(), tname.size());
                    bw.EndBox(nm);
                    bw.EndBox(udta);
                }

                const size_t mdia = bw.BeginBox("mdia");
                {
                    const size_t mdhd = bw.BeginBox("mdhd");
                    bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteU32(at.sampleRate);
                    bw.WriteU32(aDur);
                    bw.WriteU16(0x55C4); bw.WriteU16(0);
                    bw.EndBox(mdhd);

                    const size_t hdlr = bw.BeginBox("hdlr");
                    bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteFourCC("soun");
                    bw.WriteZeros(12);
                    bw.WriteBytes(tname.c_str(), tname.size() + 1);
                    bw.EndBox(hdlr);

                    const size_t minf = bw.BeginBox("minf");
                    {
                        const size_t smhd = bw.BeginBox("smhd");
                        bw.WriteU32(0); bw.WriteU16(0); bw.WriteU16(0);
                        bw.EndBox(smhd);

                        const size_t dinf = bw.BeginBox("dinf");
                        {
                            const size_t dref = bw.BeginBox("dref");
                            bw.WriteU32(0); bw.WriteU32(1);
                            const size_t url = bw.BeginBox("url ");
                            bw.WriteU32(0x00000001);
                            bw.EndBox(url);
                            bw.EndBox(dref);
                        }
                        bw.EndBox(dinf);

                        const size_t stbl = bw.BeginBox("stbl");
                        {
                            const size_t stsd = bw.BeginBox("stsd");
                            bw.WriteU32(0); bw.WriteU32(1);
                            const char* aEntry = (at.codec == AudioCodec::Flac) ? "fLaC" : "mp4a";
                            const size_t aBox = bw.BeginBox(aEntry);
                            bw.WriteZeros(6);
                            bw.WriteU16(1);
                            bw.WriteZeros(8);
                            bw.WriteU16(at.channels);
                            bw.WriteU16(16);
                            bw.WriteU16(0); bw.WriteU16(0);
                            bw.WriteU32(at.sampleRate << 16);
                            const auto aCfgBox = (at.codec == AudioCodec::Flac)
                                ? BuildDflaBox(at)
                                : BuildEsdsBox(static_cast<uint16_t>(trackId), at);
                            bw.WriteBytes(aCfgBox.data(), aCfgBox.size());
                            bw.EndBox(aBox);
                            bw.EndBox(stsd);

                            writeSampleTables(bw, m_audioHybridSamples[k], m_audioHybridChunks[k], false);
                        }
                        bw.EndBox(stbl);
                    }
                    bw.EndBox(minf);
                }
                bw.EndBox(mdia);
            }
            bw.EndBox(atrak);
        }

        // Nero udta/chpl chapter markers for manual Bookmarks & Smart Auto-Highlights!
        if (!m_chapters.empty()) {
            std::vector<ChapterMarker> sorted = m_chapters;
            std::sort(sorted.begin(), sorted.end(), [](const ChapterMarker& a, const ChapterMarker& b) {
                return a.pts100ns < b.pts100ns;
            });
            const size_t count = std::min<size_t>(sorted.size(), 255);
            const size_t udta = bw.BeginBox("udta");
            const size_t chpl = bw.BeginBox("chpl");
            bw.WriteU32(0x01000000); // version 1
            bw.WriteU32(0);          // reserved
            bw.WriteU8(static_cast<uint8_t>(count));
            const int64_t chapBase = (m_videoBasePts100ns != INT64_MIN) ? m_videoBasePts100ns : 0;
            for (size_t i = 0; i < count; ++i) {
                const int64_t relPts = (sorted[i].pts100ns >= chapBase) ? (sorted[i].pts100ns - chapBase) : sorted[i].pts100ns;
                bw.WriteU64(static_cast<uint64_t>(std::max<int64_t>(0, relPts)));
                const std::string& t = sorted[i].title.empty() ? "Highlight" : sorted[i].title;
                const uint8_t tlen = static_cast<uint8_t>(std::min<size_t>(t.size(), 255));
                bw.WriteU8(tlen);
                bw.WriteBytes(t.data(), tlen);
            }
            bw.EndBox(chpl);
            bw.EndBox(udta);
        }
    }
    bw.EndBox(moov);

    LARGE_INTEGER endPos{};
    if (!SetFilePointerEx(m_file, endPos, nullptr, FILE_END)) return false;
    if (!WriteAllRaw(bw.data.data(), bw.data.size())) return false;
    // Flush the complete classic 'moov' BEFORE patching any fMP4 headers (crash-safe order!).
    FlushFileBuffers(m_file);

    // Atomically convert all 'moof' headers first, then initial fMP4 'moov' LAST into 'free' boxes!
    auto patchFourCC = [&](uint64_t boxStart, const char fcc[4]) -> bool {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(boxStart + 4);
        if (!SetFilePointerEx(m_file, li, nullptr, FILE_BEGIN)) return false;
        DWORD wr = 0;
        return WriteFile(m_file, fcc, 4, &wr, nullptr) && wr == 4;
    };

    for (uint64_t moofPos : m_moofPositions) {
        if (!patchFourCC(moofPos, "free")) return false;
    }
    if (!patchFourCC(m_initMoovPos, "free")) return false;

    FlushFileBuffers(m_file);
    m_finalizedClassicMp4 = true;
    return true;
}

bool MuxerFmp4::Finalize() {
    bool ok = true;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_file == INVALID_HANDLE_VALUE) {
            return true;
        }
        if (m_headerWritten.load(std::memory_order_relaxed) && !m_writeError.load(std::memory_order_acquire)) {
            if (m_hasHeldVideo) {
                m_fragmentDurationTicks += m_heldVideoSample.durationTicks;
                m_fragmentSamples.push_back(std::move(m_heldVideoSample));
                m_hasHeldVideo = false;
            }
            ok = FlushFragment();
        }
    }
    StopWriterThread();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file != INVALID_HANDLE_VALUE) {
        if (ok && m_headerWritten.load(std::memory_order_relaxed) && !m_writeError.load(std::memory_order_acquire)) {
            if (!m_hybridFlatMoov || !FinalizeHybridFlatMoov()) {
                WriteMfraAndPatchDurations();
            }
        }
        CloseHandle(m_file);
        m_file = INVALID_HANDLE_VALUE;
    }
    return ok && !m_writeError.load(std::memory_order_acquire);
}

} // namespace zerocap
