#include "clip_manager/trimmer.h"
#include "core/dxgi_adapter.h"
#include "core/muxer_fmp4.h"
#include "core/nvdec_decoder.h"
#include "core/nvenc_encoder.h"
#include "core/video_processor.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t ReadBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
}

bool FourCCEquals(const uint8_t* p, const char cc[4]) {
    return p[0] == static_cast<uint8_t>(cc[0]) &&
           p[1] == static_cast<uint8_t>(cc[1]) &&
           p[2] == static_cast<uint8_t>(cc[2]) &&
           p[3] == static_cast<uint8_t>(cc[3]);
}

class BoxWriter {
public:
    std::vector<uint8_t> data;

    void WriteU8(uint8_t v) { data.push_back(v); }
    void WriteU16(uint16_t v) {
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
        data.insert(data.end(), cc, cc + 4);
    }
    void WriteBytes(const void* ptr, size_t n) {
        if (n == 0) return;
        const uint8_t* p = static_cast<const uint8_t*>(ptr);
        data.insert(data.end(), p, p + n);
    }
    void WriteZeros(size_t n) { data.insert(data.end(), n, 0); }
    size_t BeginBox(const char cc[4]) {
        const size_t off = data.size();
        WriteU32(0);
        WriteFourCC(cc);
        return off;
    }
    void EndBox(size_t off) {
        PatchU32(off, static_cast<uint32_t>(data.size() - off));
    }
    void PatchU32(size_t off, uint32_t v) {
        data[off + 0] = static_cast<uint8_t>((v >> 24) & 0xFF);
        data[off + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
        data[off + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
        data[off + 3] = static_cast<uint8_t>(v & 0xFF);
    }
    void WriteIdentityMatrix() {
        WriteU32(0x00010000); WriteU32(0); WriteU32(0);
        WriteU32(0); WriteU32(0x00010000); WriteU32(0);
        WriteU32(0); WriteU32(0); WriteU32(0x40000000);
    }
};

struct SampleEntry {
    uint64_t dts = 0;
    uint32_t duration = 0;
    uint64_t fileOffset = 0;
    uint32_t size = 0;
    uint32_t flags = 0;
    int32_t cto = 0;
    bool isKey = false;
};

struct TrackInfo {
    uint32_t trackId = 0;
    char handler[4] = {};
    std::string handlerName;
    uint32_t timescale = 60000;
    uint32_t widthFixed = 0;
    uint32_t heightFixed = 0;
    uint16_t volume = 0;
    uint32_t elstMediaTime = 0;
    std::string udtaName;
    std::vector<uint8_t> rawStsdBox; // Full 'stsd' box including header

    // Defaults from mvex/trex
    uint32_t defaultDuration = 0;
    uint32_t defaultSize = 0;
    uint32_t defaultFlags = 0;

    // Non-fragmented MP4 tables (fallback)
    std::vector<std::pair<uint32_t, uint32_t>> stts; // (count, delta)
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> stsc;
    std::vector<uint32_t> stsz;
    uint32_t stszConst = 0;
    uint32_t stszCount = 0;
    std::vector<uint64_t> chunkOffsets;
    std::vector<uint32_t> stss; // 1-based sync sample indices
    std::vector<std::pair<uint32_t, int32_t>> ctts;

    std::vector<SampleEntry> samples;

    bool IsVideo() const { return std::memcmp(handler, "vide", 4) == 0; }
    bool IsAudio() const { return std::memcmp(handler, "soun", 4) == 0; }
};

struct BoxSpan {
    char type[4]{};
    uint64_t boxStart = 0;
    uint64_t headerSize = 8;
    uint64_t boxSize = 0;
};

bool ReadAt(HANDLE file, uint64_t offset, void* buf, size_t bytes) {
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN)) {
        return false;
    }
    uint8_t* dst = static_cast<uint8_t*>(buf);
    size_t rem = bytes;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 0x40000000));
        DWORD read = 0;
        if (!ReadFile(file, dst, chunk, &read, nullptr) || read == 0) {
            return false;
        }
        dst += read;
        rem -= read;
    }
    return true;
}

bool WriteAll(HANDLE file, const void* buf, size_t bytes, uint64_t& totalWritten) {
    const uint8_t* src = static_cast<const uint8_t*>(buf);
    size_t rem = bytes;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 0x40000000));
        DWORD written = 0;
        if (!WriteFile(file, src, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        src += written;
        rem -= written;
        totalWritten += written;
    }
    return true;
}

bool ReadBoxHeader(HANDLE file, uint64_t offset, uint64_t fileSize, BoxSpan& out) {
    if (offset + 8 > fileSize) return false;
    uint8_t hdr[16]{};
    if (!ReadAt(file, offset, hdr, 8)) return false;
    uint64_t sz = ReadBE32(hdr);
    std::memcpy(out.type, hdr + 4, 4);
    out.boxStart = offset;
    out.headerSize = 8;
    if (sz == 1) {
        if (offset + 16 > fileSize || !ReadAt(file, offset + 8, hdr + 8, 8)) return false;
        sz = ReadBE64(hdr + 8);
        out.headerSize = 16;
    } else if (sz == 0) {
        sz = fileSize - offset;
    }
    if (sz < out.headerSize || sz > fileSize - offset) return false;
    out.boxSize = sz;
    return true;
}

template <typename Fn>
void WalkChildBoxes(const uint8_t* data, size_t start, size_t end, Fn&& fn) {
    size_t pos = start;
    while (pos + 8 <= end) {
        uint64_t sz = ReadBE32(data + pos);
        const uint8_t* typePtr = data + pos + 4;
        size_t hdr = 8;
        if (sz == 1) {
            if (pos + 16 > end) break;
            sz = ReadBE64(data + pos + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - pos;
        }
        if (sz < hdr || sz > end - pos) break;
        fn(typePtr, pos, pos + hdr, pos + static_cast<size_t>(sz));
        pos += static_cast<size_t>(sz);
    }
}

void ParseStbl(const uint8_t* d, size_t s, size_t e, TrackInfo& tr) {
    WalkChildBoxes(d, s, e, [&](const uint8_t* type, size_t boxS, size_t payS, size_t boxE) {
        const size_t len = boxE - payS;
        if (FourCCEquals(type, "stsd")) {
            tr.rawStsdBox.assign(d + boxS, d + boxE);
        } else if (FourCCEquals(type, "stts") && len >= 8) {
            const uint32_t cnt = ReadBE32(d + payS + 4);
            size_t p = payS + 8;
            for (uint32_t i = 0; i < cnt && p + 8 <= boxE; ++i, p += 8) {
                tr.stts.emplace_back(ReadBE32(d + p), ReadBE32(d + p + 4));
            }
        } else if (FourCCEquals(type, "ctts") && len >= 8) {
            const uint32_t cnt = ReadBE32(d + payS + 4);
            size_t p = payS + 8;
            for (uint32_t i = 0; i < cnt && p + 8 <= boxE; ++i, p += 8) {
                tr.ctts.emplace_back(ReadBE32(d + p), static_cast<int32_t>(ReadBE32(d + p + 4)));
            }
        } else if (FourCCEquals(type, "stsc") && len >= 8) {
            const uint32_t cnt = ReadBE32(d + payS + 4);
            size_t p = payS + 8;
            for (uint32_t i = 0; i < cnt && p + 12 <= boxE; ++i, p += 12) {
                tr.stsc.emplace_back(ReadBE32(d + p), ReadBE32(d + p + 4), ReadBE32(d + p + 8));
            }
        } else if (FourCCEquals(type, "stsz") && len >= 12) {
            tr.stszConst = ReadBE32(d + payS + 4);
            const uint32_t declared = ReadBE32(d + payS + 8);
            if (tr.stszConst == 0) {
                const uint32_t maxEntries = static_cast<uint32_t>((boxE - (payS + 12)) / 4);
                tr.stszCount = std::min(declared, maxEntries);
                size_t p = payS + 12;
                tr.stsz.reserve(tr.stszCount);
                for (uint32_t i = 0; i < tr.stszCount && p + 4 <= boxE; ++i, p += 4) {
                    tr.stsz.push_back(ReadBE32(d + p));
                }
            } else {
                tr.stszCount = std::min<uint32_t>(declared, 5000000u);
            }
        } else if (FourCCEquals(type, "stco") && len >= 8) {
            const uint32_t cnt = std::min(ReadBE32(d + payS + 4), static_cast<uint32_t>((boxE - (payS + 8)) / 4));
            size_t p = payS + 8;
            tr.chunkOffsets.reserve(cnt);
            for (uint32_t i = 0; i < cnt && p + 4 <= boxE; ++i, p += 4) {
                tr.chunkOffsets.push_back(ReadBE32(d + p));
            }
        } else if (FourCCEquals(type, "co64") && len >= 8) {
            const uint32_t cnt = std::min(ReadBE32(d + payS + 4), static_cast<uint32_t>((boxE - (payS + 8)) / 8));
            size_t p = payS + 8;
            tr.chunkOffsets.reserve(cnt);
            for (uint32_t i = 0; i < cnt && p + 8 <= boxE; ++i, p += 8) {
                tr.chunkOffsets.push_back(ReadBE64(d + p));
            }
        } else if (FourCCEquals(type, "stss") && len >= 8) {
            const uint32_t cnt = std::min(ReadBE32(d + payS + 4), static_cast<uint32_t>((boxE - (payS + 8)) / 4));
            size_t p = payS + 8;
            tr.stss.reserve(cnt);
            for (uint32_t i = 0; i < cnt && p + 4 <= boxE; ++i, p += 4) {
                tr.stss.push_back(ReadBE32(d + p));
            }
        }
    });
}

void ParseTrak(const uint8_t* d, size_t s, size_t e, TrackInfo& tr) {
    WalkChildBoxes(d, s, e, [&](const uint8_t* type, size_t, size_t payS, size_t boxE) {
        const size_t len = boxE - payS;
        if (FourCCEquals(type, "tkhd") && len >= 84) {
            const uint8_t ver = d[payS];
            if (ver == 1 && len >= 96) {
                tr.trackId = ReadBE32(d + payS + 20);
                tr.volume = ReadBE16(d + payS + 48);
                tr.widthFixed = ReadBE32(d + payS + 88);
                tr.heightFixed = ReadBE32(d + payS + 92);
            } else {
                tr.trackId = ReadBE32(d + payS + 12);
                tr.volume = ReadBE16(d + payS + 36);
                tr.widthFixed = ReadBE32(d + payS + 76);
                tr.heightFixed = ReadBE32(d + payS + 80);
            }
        } else if (FourCCEquals(type, "edts")) {
            WalkChildBoxes(d, payS, boxE, [&](const uint8_t* et, size_t, size_t ep, size_t ee) {
                const size_t elen = ee - ep;
                if (FourCCEquals(et, "elst") && elen >= 20) {
                    const uint8_t ver = d[ep];
                    const uint32_t cnt = ReadBE32(d + ep + 4);
                    const size_t entrySize = (ver == 1) ? 20 : 12;
                    for (uint32_t ei = 0; ei < cnt; ++ei) {
                        const size_t off = ep + 8 + static_cast<size_t>(ei) * entrySize;
                        if (off + entrySize > ee) break;
                        const int64_t mt = (ver == 1)
                            ? static_cast<int64_t>(ReadBE64(d + off + 8))
                            : static_cast<int64_t>(static_cast<int32_t>(ReadBE32(d + off + 4)));
                        if (mt >= 0) {
                            tr.elstMediaTime = static_cast<uint32_t>(std::min<int64_t>(mt, 0xFFFFFFFFLL));
                            break;
                        }
                    }
                }
            });
        } else if (FourCCEquals(type, "udta")) {
            WalkChildBoxes(d, payS, boxE, [&](const uint8_t* ut, size_t, size_t up, size_t ue) {
                if (FourCCEquals(ut, "name") && ue > up) {
                    tr.udtaName.assign(reinterpret_cast<const char*>(d + up), ue - up);
                }
            });
        } else if (FourCCEquals(type, "mdia")) {
            WalkChildBoxes(d, payS, boxE, [&](const uint8_t* mt, size_t, size_t mp, size_t me) {
                const size_t mlen = me - mp;
                if (FourCCEquals(mt, "mdhd") && mlen >= 24) {
                    const uint8_t ver = d[mp];
                    tr.timescale = (ver == 1 && mlen >= 32) ? ReadBE32(d + mp + 20) : ReadBE32(d + mp + 12);
                } else if (FourCCEquals(mt, "hdlr") && mlen >= 24) {
                    std::memcpy(tr.handler, d + mp + 8, 4);
                    const size_t nameStart = mp + 24;
                    if (nameStart < me) {
                        size_t nameEnd = nameStart;
                        while (nameEnd < me && d[nameEnd] != 0) ++nameEnd;
                        tr.handlerName.assign(reinterpret_cast<const char*>(d + nameStart), nameEnd - nameStart);
                    }
                } else if (FourCCEquals(mt, "minf")) {
                    WalkChildBoxes(d, mp, me, [&](const uint8_t* nt, size_t, size_t np, size_t ne) {
                        if (FourCCEquals(nt, "stbl")) {
                            ParseStbl(d, np, ne, tr);
                        }
                    });
                }
            });
        }
    });
}

void ParseMoov(const std::vector<uint8_t>& moov, std::vector<TrackInfo>& tracks) {
    WalkChildBoxes(moov.data(), 0, moov.size(), [&](const uint8_t* type, size_t, size_t payS, size_t boxE) {
        if (FourCCEquals(type, "trak")) {
            TrackInfo tr;
            ParseTrak(moov.data(), payS, boxE, tr);
            if (tr.trackId > 0 && (tr.IsVideo() || tr.IsAudio()) && !tr.rawStsdBox.empty()) {
                tracks.push_back(std::move(tr));
            }
        } else if (FourCCEquals(type, "mvex")) {
            WalkChildBoxes(moov.data(), payS, boxE, [&](const uint8_t* mt, size_t, size_t mp, size_t me) {
                if (FourCCEquals(mt, "trex") && (me - mp) >= 24) {
                    const uint32_t tid = ReadBE32(moov.data() + mp + 4);
                    for (auto& tr : tracks) {
                        if (tr.trackId == tid) {
                            tr.defaultDuration = ReadBE32(moov.data() + mp + 12);
                            tr.defaultSize = ReadBE32(moov.data() + mp + 16);
                            tr.defaultFlags = ReadBE32(moov.data() + mp + 20);
                        }
                    }
                }
            });
        }
    });
}

void ParseMoof(const std::vector<uint8_t>& moof, uint64_t moofFileStart, std::map<uint32_t, TrackInfo*>& byId,
               std::map<uint32_t, uint64_t>& fallbackDts) {
    WalkChildBoxes(moof.data(), 0, moof.size(), [&](const uint8_t* type, size_t, size_t payS, size_t boxE) {
        if (!FourCCEquals(type, "traf")) return;

        uint32_t trackId = 0;
        uint64_t baseOffset = moofFileStart;
        bool hasTfdt = false;
        uint64_t tfdtTime = 0;
        uint32_t defDur = 0;
        uint32_t defSize = 0;
        uint32_t defFlags = 0;
        bool hasDefDur = false, hasDefSize = false, hasDefFlags = false;
        bool defaultBaseIsMoof = false;
        bool explicitBaseOffset = false;

        // First pass: tfhd & tfdt
        WalkChildBoxes(moof.data(), payS, boxE, [&](const uint8_t* ct, size_t, size_t cp, size_t ce) {
            const size_t len = ce - cp;
            if (FourCCEquals(ct, "tfhd") && len >= 8) {
                const uint32_t flags = (static_cast<uint32_t>(moof[cp + 1]) << 16) |
                                       (static_cast<uint32_t>(moof[cp + 2]) << 8) | moof[cp + 3];
                trackId = ReadBE32(moof.data() + cp + 4);
                size_t p = cp + 8;
                if (flags & 0x000001) { if (p + 8 <= ce) { baseOffset = ReadBE64(moof.data() + p); explicitBaseOffset = true; p += 8; } }
                if (flags & 0x000002) { p += 4; }
                if (flags & 0x000008) { if (p + 4 <= ce) { defDur = ReadBE32(moof.data() + p); hasDefDur = true; p += 4; } }
                if (flags & 0x000010) { if (p + 4 <= ce) { defSize = ReadBE32(moof.data() + p); hasDefSize = true; p += 4; } }
                if (flags & 0x000020) { if (p + 4 <= ce) { defFlags = ReadBE32(moof.data() + p); hasDefFlags = true; p += 4; } }
                defaultBaseIsMoof = (flags & 0x020000) != 0;
                if (defaultBaseIsMoof && !explicitBaseOffset) {
                    baseOffset = moofFileStart;
                }
            } else if (FourCCEquals(ct, "tfdt") && len >= 8) {
                const uint8_t ver = moof[cp];
                tfdtTime = (ver == 1 && len >= 12) ? ReadBE64(moof.data() + cp + 4) : ReadBE32(moof.data() + cp + 4);
                hasTfdt = true;
            }
        });

        auto it = byId.find(trackId);
        if (it == byId.end()) return;
        TrackInfo* tr = it->second;
        if (!hasDefDur) defDur = tr->defaultDuration;
        if (!hasDefSize) defSize = tr->defaultSize;
        if (!hasDefFlags) defFlags = tr->defaultFlags;

        uint64_t curDts = hasTfdt ? tfdtTime : fallbackDts[trackId];
        uint64_t curOff = baseOffset;

        // Second pass: trun
        WalkChildBoxes(moof.data(), payS, boxE, [&](const uint8_t* ct, size_t, size_t cp, size_t ce) {
            const size_t len = ce - cp;
            if (!FourCCEquals(ct, "trun") || len < 8) return;
            const uint8_t ver = moof[cp];
            const uint32_t flags = (static_cast<uint32_t>(moof[cp + 1]) << 16) |
                                   (static_cast<uint32_t>(moof[cp + 2]) << 8) | moof[cp + 3];
            const uint32_t count = ReadBE32(moof.data() + cp + 4);
            size_t p = cp + 8;

            if (flags & 0x000001) {
                if (p + 4 > ce) return;
                const int32_t dataOffset = static_cast<int32_t>(ReadBE32(moof.data() + p));
                curOff = static_cast<uint64_t>(static_cast<int64_t>(baseOffset) + dataOffset);
                p += 4;
            }
            uint32_t firstFlags = defFlags;
            bool hasFirstFlags = false;
            if (flags & 0x000004) {
                if (p + 4 > ce) return;
                firstFlags = ReadBE32(moof.data() + p);
                hasFirstFlags = true;
                p += 4;
            }

            for (uint32_t i = 0; i < count; ++i) {
                uint32_t dur = defDur;
                uint32_t sz = defSize;
                uint32_t sflags = (i == 0 && hasFirstFlags) ? firstFlags : defFlags;
                int32_t cto = 0;

                if (flags & 0x000100) { if (p + 4 > ce) break; dur = ReadBE32(moof.data() + p); p += 4; }
                if (flags & 0x000200) { if (p + 4 > ce) break; sz = ReadBE32(moof.data() + p); p += 4; }
                if (flags & 0x000400) { if (p + 4 > ce) break; sflags = ReadBE32(moof.data() + p); p += 4; }
                if (flags & 0x000800) {
                    if (p + 4 > ce) break;
                    cto = (ver == 0) ? static_cast<int32_t>(ReadBE32(moof.data() + p)) : static_cast<int32_t>(ReadBE32(moof.data() + p));
                    p += 4;
                }

                SampleEntry se;
                se.dts = curDts;
                se.duration = dur;
                se.fileOffset = curOff;
                se.size = sz;
                se.flags = sflags;
                se.cto = cto;
                se.isKey = tr->IsAudio() ? true : ((sflags & 0x00010000u) == 0);
                tr->samples.push_back(se);

                curDts += dur;
                curOff += sz;
            }
        });

        fallbackDts[trackId] = curDts;
    });
}

void ExpandNonFragmentedSamples(TrackInfo& tr) {
    if (tr.stszCount == 0 || tr.chunkOffsets.empty() || tr.stsc.empty()) return;

    // Expand durations from stts.
    std::vector<uint32_t> durations;
    durations.reserve(tr.stszCount);
    for (const auto& [cnt, delta] : tr.stts) {
        for (uint32_t i = 0; i < cnt && durations.size() < tr.stszCount; ++i) {
            durations.push_back(delta);
        }
    }
    while (durations.size() < tr.stszCount) {
        durations.push_back(durations.empty() ? 1000 : durations.back());
    }

    // Expand CTS offsets from ctts.
    std::vector<int32_t> ctos;
    if (!tr.ctts.empty()) {
        ctos.reserve(tr.stszCount);
        for (const auto& [cnt, off] : tr.ctts) {
            for (uint32_t i = 0; i < cnt && ctos.size() < tr.stszCount; ++i) {
                ctos.push_back(off);
            }
        }
    }

    const bool hasSyncTable = !tr.stss.empty();
    size_t syncIdx = 0;
    uint32_t sampleIdx = 0;
    uint64_t curDts = 0;

    for (size_t chunkIdx = 0; chunkIdx < tr.chunkOffsets.size() && sampleIdx < tr.stszCount; ++chunkIdx) {
        const uint32_t oneBasedChunk = static_cast<uint32_t>(chunkIdx + 1);
        uint32_t samplesPerChunk = 1;
        for (size_t r = 0; r < tr.stsc.size(); ++r) {
            const uint32_t firstChunk = std::get<0>(tr.stsc[r]);
            if (firstChunk <= oneBasedChunk) {
                samplesPerChunk = std::get<1>(tr.stsc[r]);
            } else {
                break;
            }
        }

        uint64_t fileOff = tr.chunkOffsets[chunkIdx];
        for (uint32_t s = 0; s < samplesPerChunk && sampleIdx < tr.stszCount; ++s, ++sampleIdx) {
            const uint32_t sz = (tr.stszConst > 0) ? tr.stszConst : (sampleIdx < tr.stsz.size() ? tr.stsz[sampleIdx] : 0);
            bool isKey = true;
            if (tr.IsVideo() && hasSyncTable) {
                while (syncIdx < tr.stss.size() && tr.stss[syncIdx] < (sampleIdx + 1)) ++syncIdx;
                isKey = (syncIdx < tr.stss.size() && tr.stss[syncIdx] == (sampleIdx + 1));
            }

            SampleEntry se;
            se.dts = curDts;
            se.duration = durations[sampleIdx];
            se.fileOffset = fileOff;
            se.size = sz;
            se.flags = isKey ? 0x02000000u : 0x01010000u;
            se.cto = (sampleIdx < ctos.size()) ? ctos[sampleIdx] : 0;
            se.isKey = isKey;
            tr.samples.push_back(se);

            curDts += se.duration;
            fileOff += sz;
        }
    }
}

struct InitSegmentPatchPos {
    uint64_t mvhdDurPos = 0;
    uint64_t mehdDurPos = 0;
    std::vector<uint64_t> tkhdDurPos;
    std::vector<uint64_t> mdhdDurPos;
    std::vector<uint64_t> elstDurPos;
};

InitSegmentPatchPos WriteInitSegment(
    HANDLE outFile,
    const std::vector<TrackInfo*>& activeTracks,
    const std::vector<uint32_t>& trackElstMediaTime,
    uint64_t& bytesWritten) {
    InitSegmentPatchPos patch{};
    patch.tkhdDurPos.assign(activeTracks.size(), 0);
    patch.mdhdDurPos.assign(activeTracks.size(), 0);
    patch.elstDurPos.assign(activeTracks.size(), 0);

    BoxWriter bw;
    const size_t ftyp = bw.BeginBox("ftyp");
    bw.WriteFourCC("isom");
    bw.WriteU32(512);
    bw.WriteFourCC("isom");
    bw.WriteFourCC("iso5");
    bw.WriteFourCC("iso6");
    bw.WriteFourCC("mp41");
    bw.EndBox(ftyp);

    const uint32_t movieTimescale = activeTracks.empty() ? 60000 : activeTracks[0]->timescale;
    const size_t moov = bw.BeginBox("moov");
    {
        const size_t mvhd = bw.BeginBox("mvhd");
        bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
        bw.WriteU32(movieTimescale);
        patch.mvhdDurPos = bw.data.size();
        bw.WriteU32(0);
        bw.WriteU32(0x00010000);
        bw.WriteU16(0x0100);
        bw.WriteU16(0);
        bw.WriteU32(0); bw.WriteU32(0);
        bw.WriteIdentityMatrix();
        bw.WriteZeros(24);
        bw.WriteU32(static_cast<uint32_t>(activeTracks.size() + 1));
        bw.EndBox(mvhd);

        for (size_t i = 0; i < activeTracks.size(); ++i) {
            const TrackInfo& tr = *activeTracks[i];
            const uint32_t newTrackId = static_cast<uint32_t>(i + 1);
            const size_t trak = bw.BeginBox("trak");
            {
                const size_t tkhd = bw.BeginBox("tkhd");
                bw.WriteU32(0x00000003);
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU32(newTrackId);
                bw.WriteU32(0);
                patch.tkhdDurPos[i] = bw.data.size();
                bw.WriteU32(0);
                bw.WriteU32(0); bw.WriteU32(0);
                bw.WriteU16(0); bw.WriteU16(0);
                bw.WriteU16(tr.IsAudio() ? 0x0100 : 0);
                bw.WriteU16(0);
                bw.WriteIdentityMatrix();
                bw.WriteU32(tr.IsVideo() ? tr.widthFixed : 0);
                bw.WriteU32(tr.IsVideo() ? tr.heightFixed : 0);
                bw.EndBox(tkhd);

                const uint32_t elstMt = (i < trackElstMediaTime.size()) ? trackElstMediaTime[i] : 0u;
                if (elstMt > 0) {
                    const size_t edts = bw.BeginBox("edts");
                    const size_t elst = bw.BeginBox("elst");
                    bw.WriteU32(0);
                    bw.WriteU32(1);
                    patch.elstDurPos[i] = bw.data.size();
                    bw.WriteU32(0);
                    bw.WriteU32(elstMt);
                    bw.WriteU16(1); bw.WriteU16(0);
                    bw.EndBox(elst);
                    bw.EndBox(edts);
                }

                if (tr.IsAudio() && (!tr.udtaName.empty() || !tr.handlerName.empty())) {
                    const std::string& nm = !tr.udtaName.empty() ? tr.udtaName : tr.handlerName;
                    const size_t udta = bw.BeginBox("udta");
                    const size_t nb = bw.BeginBox("name");
                    bw.WriteBytes(nm.data(), nm.size());
                    bw.EndBox(nb);
                    bw.EndBox(udta);
                }

                const size_t mdia = bw.BeginBox("mdia");
                {
                    const size_t mdhd = bw.BeginBox("mdhd");
                    bw.WriteU32(0); bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteU32(tr.timescale);
                    patch.mdhdDurPos[i] = bw.data.size();
                    bw.WriteU32(0);
                    bw.WriteU16(0x55C4);
                    bw.WriteU16(0);
                    bw.EndBox(mdhd);

                    const size_t hdlr = bw.BeginBox("hdlr");
                    bw.WriteU32(0); bw.WriteU32(0);
                    bw.WriteBytes(tr.handler, 4);
                    bw.WriteZeros(12);
                    const std::string name = tr.handlerName.empty() ? (tr.IsVideo() ? "VideoHandler" : "AudioHandler") : tr.handlerName;
                    bw.WriteBytes(name.c_str(), name.size() + 1);
                    bw.EndBox(hdlr);

                    const size_t minf = bw.BeginBox("minf");
                    {
                        if (tr.IsVideo()) {
                            const size_t vmhd = bw.BeginBox("vmhd");
                            bw.WriteU32(0x00000001);
                            bw.WriteU16(0); bw.WriteU16(0); bw.WriteU16(0); bw.WriteU16(0);
                            bw.EndBox(vmhd);
                        } else {
                            const size_t smhd = bw.BeginBox("smhd");
                            bw.WriteU32(0); bw.WriteU16(0); bw.WriteU16(0);
                            bw.EndBox(smhd);
                        }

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
                            // Preserve exact original stsd (avcC/hvcC/av1C/esds/dfLa/colr/pasp/mdcv/clli) bit-for-bit!
                            bw.WriteBytes(tr.rawStsdBox.data(), tr.rawStsdBox.size());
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
            bw.EndBox(trak);
        }

        const size_t mvex = bw.BeginBox("mvex");
        {
            const size_t mehd = bw.BeginBox("mehd");
            bw.WriteU32(0);
            patch.mehdDurPos = bw.data.size();
            bw.WriteU32(0);
            bw.EndBox(mehd);

            for (size_t i = 0; i < activeTracks.size(); ++i) {
                const TrackInfo& tr = *activeTracks[i];
                const size_t trex = bw.BeginBox("trex");
                bw.WriteU32(0);
                bw.WriteU32(static_cast<uint32_t>(i + 1));
                bw.WriteU32(1);
                bw.WriteU32(tr.defaultDuration > 0 ? tr.defaultDuration : (tr.IsAudio() ? 1024 : 1000));
                bw.WriteU32(0);
                bw.WriteU32(tr.IsAudio() ? 0x02000000u : 0x01010000u);
                bw.EndBox(trex);
            }
        }
        bw.EndBox(mvex);
    }
    bw.EndBox(moov);

    WriteAll(outFile, bw.data.data(), bw.data.size(), bytesWritten);
    return patch;
}

} // namespace

bool DemuxMp4VideoTrack(const std::wstring& path, DemuxedVideoTrack& outTrack, std::wstring& outError) {
    outTrack = DemuxedVideoTrack{};
    HANDLE inFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (inFile == INVALID_HANDLE_VALUE) {
        outError = L"Failed to open input clip";
        return false;
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(inFile, &li) || li.QuadPart <= 0) {
        CloseHandle(inFile);
        outError = L"Input clip is empty";
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(li.QuadPart);
    std::vector<TrackInfo> tracks;
    std::map<uint32_t, TrackInfo*> byId;
    std::map<uint32_t, uint64_t> fallbackDts;

    uint64_t pos = 0;
    BoxSpan bh{};
    while (pos < fileSize && ReadBoxHeader(inFile, pos, fileSize, bh)) {
        if (std::memcmp(bh.type, "moov", 4) == 0) {
            std::vector<uint8_t> moov(static_cast<size_t>(bh.boxSize - bh.headerSize));
            if (ReadAt(inFile, bh.boxStart + bh.headerSize, moov.data(), moov.size())) {
                ParseMoov(moov, tracks);
                byId.clear();
                for (auto& tr : tracks) byId[tr.trackId] = &tr;
            }
        } else if (std::memcmp(bh.type, "moof", 4) == 0) {
            std::vector<uint8_t> moof(static_cast<size_t>(bh.boxSize - bh.headerSize));
            if (ReadAt(inFile, bh.boxStart + bh.headerSize, moof.data(), moof.size())) {
                ParseMoof(moof, bh.boxStart, byId, fallbackDts);
            }
        }
        pos += bh.boxSize;
    }
    CloseHandle(inFile);

    TrackInfo* vt = nullptr;
    for (auto& tr : tracks) {
        if (!tr.IsVideo()) continue;
        if (tr.samples.empty() && !tr.chunkOffsets.empty()) ExpandNonFragmentedSamples(tr);
        if (!tr.samples.empty()) { vt = &tr; break; }
    }
    if (!vt || vt->samples.empty() || vt->timescale == 0) {
        outError = L"No playable video track found in input MP4";
        return false;
    }

    outTrack.width = vt->widthFixed >> 16;
    outTrack.height = vt->heightFixed >> 16;
    outTrack.timescale = vt->timescale;
    outTrack.nalLengthSize = 4;

    // Inspect rawStsdBox for codec, extradata, 10-bit, HDR10
    if (vt->rawStsdBox.size() > 16) {
        const uint8_t* d = vt->rawStsdBox.data();
        const size_t end = vt->rawStsdBox.size();
        WalkChildBoxes(d, 16, end, [&](const uint8_t* seType, size_t, size_t sePay, size_t seEnd) {
            if (FourCCEquals(seType, "avc1") || FourCCEquals(seType, "avc3")) outTrack.codec = VideoCodec::H264;
            else if (FourCCEquals(seType, "hvc1") || FourCCEquals(seType, "hev1")) outTrack.codec = VideoCodec::Hevc;
            else if (FourCCEquals(seType, "av01")) outTrack.codec = VideoCodec::Av1;
            else return;

            if (sePay + 78 <= seEnd) {
                if (outTrack.width == 0) outTrack.width = ReadBE16(d + sePay + 24);
                if (outTrack.height == 0) outTrack.height = ReadBE16(d + sePay + 26);
                WalkChildBoxes(d, sePay + 78, seEnd, [&](const uint8_t* cType, size_t, size_t cPay, size_t cEnd) {
                    const size_t clen = cEnd - cPay;
                    if (FourCCEquals(cType, "avcC") && clen >= 7) {
                        outTrack.nalLengthSize = static_cast<uint8_t>((d[cPay + 4] & 0x03) + 1);
                        size_t p = cPay + 5;
                        const uint8_t numSps = d[p++] & 0x1F;
                        for (uint8_t i = 0; i < numSps && p + 2 <= cEnd; ++i) {
                            const uint16_t nLen = ReadBE16(d + p); p += 2;
                            if (p + nLen > cEnd) break;
                            outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), {0, 0, 0, 1});
                            outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), d + p, d + p + nLen);
                            p += nLen;
                        }
                        if (p < cEnd) {
                            const uint8_t numPps = d[p++];
                            for (uint8_t i = 0; i < numPps && p + 2 <= cEnd; ++i) {
                                const uint16_t nLen = ReadBE16(d + p); p += 2;
                                if (p + nLen > cEnd) break;
                                outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), {0, 0, 0, 1});
                                outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), d + p, d + p + nLen);
                                p += nLen;
                            }
                        }
                    } else if (FourCCEquals(cType, "hvcC") && clen >= 23) {
                        outTrack.nalLengthSize = static_cast<uint8_t>((d[cPay + 21] & 0x03) + 1);
                        outTrack.is10Bit = ((d[cPay + 17] & 0x07) >= 2);
                        const uint8_t numArr = d[cPay + 22];
                        size_t p = cPay + 23;
                        for (uint8_t a = 0; a < numArr && p + 3 <= cEnd; ++a) {
                            ++p;
                            const uint16_t cnt = ReadBE16(d + p); p += 2;
                            for (uint16_t n = 0; n < cnt && p + 2 <= cEnd; ++n) {
                                const uint16_t nLen = ReadBE16(d + p); p += 2;
                                if (p + nLen > cEnd) break;
                                outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), {0, 0, 0, 1});
                                outTrack.extradataAnnexBOrObu.insert(outTrack.extradataAnnexBOrObu.end(), d + p, d + p + nLen);
                                p += nLen;
                            }
                        }
                    } else if (FourCCEquals(cType, "av1C") && clen >= 4) {
                        outTrack.is10Bit = ((d[cPay + 2] & 0x40) != 0);
                        if (clen > 4) {
                            outTrack.extradataAnnexBOrObu.assign(d + cPay + 4, d + cEnd);
                        }
                    } else if (FourCCEquals(cType, "colr") && clen >= 10 && FourCCEquals(d + cPay, "nclx")) {
                        const uint16_t trc = ReadBE16(d + cPay + 6);
                        if (trc == 16) outTrack.isHdr10 = true; // ST.2084 PQ
                    }
                });
            }
        });
    }

    const uint64_t totalTicks = (vt->samples.back().dts + vt->samples.back().duration) - vt->samples.front().dts;
    outTrack.durationSec = static_cast<double>(totalTicks) / vt->timescale;
    const double avgFps = (outTrack.durationSec > 0.0) ? (vt->samples.size() / outTrack.durationSec) : 60.0;
    if (avgFps > 59.0 && avgFps < 59.98) { outTrack.fpsNum = 60000; outTrack.fpsDen = 1001; }
    else if (avgFps > 29.5 && avgFps < 29.99) { outTrack.fpsNum = 30000; outTrack.fpsDen = 1001; }
    else { outTrack.fpsNum = std::max(1u, static_cast<uint32_t>(std::lround(avgFps))); outTrack.fpsDen = 1; }

    outTrack.samples.reserve(vt->samples.size());
    for (const auto& s : vt->samples) {
        outTrack.samples.push_back({s.fileOffset, s.size, s.duration, s.dts, s.cto, s.isKey});
    }
    return true;
}

bool ConvertLengthPrefixedSampleToAnnexB(
    VideoCodec codec,
    const uint8_t* sampleData,
    size_t sampleSize,
    uint8_t nalLengthSize,
    const std::vector<uint8_t>& extradata,
    bool isKey,
    std::vector<uint8_t>& outAnnexBOrObu) {
    outAnnexBOrObu.clear();
    if (!sampleData || sampleSize == 0) return false;
    if (codec == VideoCodec::Av1) {
        if (isKey && !extradata.empty()) {
            outAnnexBOrObu.insert(outAnnexBOrObu.end(), extradata.begin(), extradata.end());
        }
        outAnnexBOrObu.insert(outAnnexBOrObu.end(), sampleData, sampleData + sampleSize);
        return true;
    }

    if (isKey && !extradata.empty()) {
        outAnnexBOrObu.insert(outAnnexBOrObu.end(), extradata.begin(), extradata.end());
    }
    const uint8_t lenSz = std::clamp<uint8_t>(nalLengthSize, 1, 4);
    size_t pos = 0;
    while (pos + lenSz <= sampleSize) {
        uint32_t nalLen = 0;
        for (uint8_t b = 0; b < lenSz; ++b) {
            nalLen = (nalLen << 8) | sampleData[pos + b];
        }
        pos += lenSz;
        if (nalLen == 0 || nalLen > sampleSize - pos) break;
        outAnnexBOrObu.insert(outAnnexBOrObu.end(), {0, 0, 0, 1});
        outAnnexBOrObu.insert(outAnnexBOrObu.end(), sampleData + pos, sampleData + pos + nalLen);
        pos += nalLen;
    }
    return !outAnnexBOrObu.empty();
}

TrimResult TrimClipLossless(
    const std::wstring& inputPath,
    const std::wstring& outputPath,
    double startSec,
    double endSec,
    bool smartCut) {
    const auto t0 = std::chrono::steady_clock::now();
    TrimResult res;
    res.requestedStartSec = std::max(0.0, startSec);
    res.requestedEndSec = endSec;

    HANDLE inFile = CreateFileW(inputPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (inFile == INVALID_HANDLE_VALUE) {
        res.error = L"Failed to open input clip";
        return res;
    }

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(inFile, &liSize) || liSize.QuadPart <= 0) {
        CloseHandle(inFile);
        res.error = L"Input clip is empty";
        return res;
    }
    const uint64_t fileSize = static_cast<uint64_t>(liSize.QuadPart);

    std::vector<TrackInfo> tracks;
    std::map<uint32_t, TrackInfo*> byId;
    std::map<uint32_t, uint64_t> fallbackDts;
    bool hasMoof = false;

    uint64_t offset = 0;
    BoxSpan box;
    constexpr uint64_t kMaxMetaBoxBytes = 128ULL * 1024ULL * 1024ULL;
    while (ReadBoxHeader(inFile, offset, fileSize, box)) {
        const uint64_t payloadSize = box.boxSize - box.headerSize;
        if (std::memcmp(box.type, "moov", 4) == 0 && payloadSize <= kMaxMetaBoxBytes) {
            std::vector<uint8_t> moov(static_cast<size_t>(payloadSize));
            if (ReadAt(inFile, offset + box.headerSize, moov.data(), moov.size())) {
                ParseMoov(moov, tracks);
                byId.clear();
                for (auto& tr : tracks) {
                    byId[tr.trackId] = &tr;
                }
            }
        } else if (std::memcmp(box.type, "moof", 4) == 0 && !byId.empty() && payloadSize <= kMaxMetaBoxBytes) {
            hasMoof = true;
            std::vector<uint8_t> moof(static_cast<size_t>(payloadSize));
            if (ReadAt(inFile, offset + box.headerSize, moof.data(), moof.size())) {
                ParseMoof(moof, offset, byId, fallbackDts);
            }
        }
        offset += box.boxSize;
    }

    if (!hasMoof) {
        for (auto& tr : tracks) {
            ExpandNonFragmentedSamples(tr);
        }
    }

    TrackInfo* videoTrack = nullptr;
    for (auto& tr : tracks) {
        if (tr.IsVideo()) {
            videoTrack = &tr;
            break;
        }
    }
    if (!videoTrack || videoTrack->samples.empty() || videoTrack->timescale == 0) {
        CloseHandle(inFile);
        res.error = L"No playable video samples found in input";
        return res;
    }

    // Snap start backward to the nearest IDR/sync keyframe <= requestedStartSec.
    const uint64_t baseDts = videoTrack->samples.front().dts;
    const uint64_t reqStartTicks = baseDts + static_cast<uint64_t>(std::llround(res.requestedStartSec * videoTrack->timescale));
    size_t vStartIdx = 0;
    for (size_t i = 0; i < videoTrack->samples.size(); ++i) {
        const auto& s = videoTrack->samples[i];
        if (s.dts <= reqStartTicks && s.isKey) vStartIdx = i;
        if (s.dts > reqStartTicks) break;
    }

    const uint64_t keyStartTicks = videoTrack->samples[vStartIdx].dts;
    const double keyStartSec = static_cast<double>(keyStartTicks - baseDts) / videoTrack->timescale;

    const double lastVideoEndSec = static_cast<double>(
        (videoTrack->samples.back().dts + videoTrack->samples.back().duration) - baseDts) / videoTrack->timescale;
    const double effEndSec = (endSec > 0.0) ? std::min(endSec, lastVideoEndSec) : lastVideoEndSec;
    if (endSec > 0.0 && effEndSec <= res.requestedStartSec) {
        CloseHandle(inFile);
        res.error = L"Invalid trim range: end must be greater than start";
        return res;
    }
    const uint64_t effEndTicks = baseDts + static_cast<uint64_t>(std::llround(effEndSec * videoTrack->timescale));

    // Optional Smart-Cut: find next IDR after requestedStartSec if gap > 0.05s.
    size_t smartCopyStartIdx = vStartIdx;
    bool doSmartCut = false;
    if (smartCut && (res.requestedStartSec - keyStartSec) > 0.05) {
        for (size_t i = vStartIdx + 1; i < videoTrack->samples.size(); ++i) {
            if (videoTrack->samples[i].isKey && videoTrack->samples[i].dts > reqStartTicks) {
                smartCopyStartIdx = i;
                doSmartCut = true;
                break;
            }
        }
    }

    const uint64_t actualStartTicks = doSmartCut ? reqStartTicks : keyStartTicks;
    const double actualStartSec = static_cast<double>(actualStartTicks - baseDts) / videoTrack->timescale;

    size_t vEndIdx = vStartIdx;
    while (vEndIdx < videoTrack->samples.size() && videoTrack->samples[vEndIdx].dts < effEndTicks) {
        ++vEndIdx;
    }
    if (vEndIdx <= vStartIdx) {
        CloseHandle(inFile);
        res.error = L"Trim range contains zero video frames";
        return res;
    }
    const double actualEndSec = static_cast<double>(
        (videoTrack->samples[vEndIdx - 1].dts + videoTrack->samples[vEndIdx - 1].duration) - baseDts) / videoTrack->timescale;

    // Collect active tracks (video first, then every audio track with samples in window).
    std::vector<TrackInfo*> activeTracks;
    std::vector<std::pair<size_t, size_t>> trackRanges;
    activeTracks.push_back(videoTrack);
    trackRanges.emplace_back(doSmartCut ? std::min(smartCopyStartIdx, vEndIdx) : vStartIdx, vEndIdx);

    for (auto& tr : tracks) {
        if (!tr.IsAudio() || tr.samples.empty() || tr.timescale == 0) continue;
        const uint64_t aBase = tr.samples.front().dts;
        size_t aStart = 0;
        while (aStart < tr.samples.size() &&
               (static_cast<double>(tr.samples[aStart].dts - aBase) / tr.timescale) < (actualStartSec - 0.005)) {
            ++aStart;
        }
        size_t aEnd = aStart;
        while (aEnd < tr.samples.size() &&
               (static_cast<double>(tr.samples[aEnd].dts - aBase) / tr.timescale) < (actualEndSec + 0.005)) {
            ++aEnd;
        }
        if (aEnd > aStart) {
            activeTracks.push_back(&tr);
            trackRanges.emplace_back(aStart, aEnd);
        }
    }

    // Run Smart-Cut leading partial GOP re-encode BEFORE WriteInitSegment so we can switch
    // sample entry avc1->avc3 / hvc1->hev1 and splice original SPS/PPS cleanly before Fragment #2.
    auto annexBToLenPrefixed = [](VideoCodec codec, const uint8_t* p, size_t n, std::vector<uint8_t>& out) {
        out.clear();
        if (!p || n == 0) return;
        if (codec == VideoCodec::Av1) {
            // Strip forbidden OBU_TEMPORAL_DELIMITER (type 2) & OBU_PADDING (type 15) per AV1-ISOBMFF spec!
            size_t pos = 0;
            while (pos < n) {
                const uint8_t hdr = p[pos++];
                const uint8_t obuType = (hdr >> 3) & 0x0Fu;
                const bool hasExt = (hdr & 0x04u) != 0;
                const bool hasSize = (hdr & 0x02u) != 0;
                uint8_t extByte = 0;
                if (hasExt) { if (pos >= n) break; extByte = p[pos++]; }
                uint64_t paySz = 0;
                if (hasSize) {
                    uint32_t shift = 0;
                    bool okSz = false;
                    while (pos < n && shift < 56) {
                        const uint8_t b = p[pos++];
                        paySz |= static_cast<uint64_t>(b & 0x7Fu) << shift;
                        if ((b & 0x80u) == 0) { okSz = true; break; }
                        shift += 7;
                    }
                    if (!okSz || pos + paySz > n) break;
                } else {
                    paySz = n - pos;
                }
                const uint8_t* payPtr = p + pos;
                pos += static_cast<size_t>(paySz);
                if (obuType == 2 || obuType == 15) continue;
                out.push_back(static_cast<uint8_t>(hdr | 0x02u));
                if (hasExt) out.push_back(extByte);
                uint64_t v = paySz;
                do {
                    uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
                    v >>= 7;
                    if (v != 0) b |= 0x80u;
                    out.push_back(b);
                } while (v != 0);
                out.insert(out.end(), payPtr, payPtr + paySz);
            }
            return;
        }
        size_t i = 0;
        while (i + 3 < n) {
            size_t sc = 0;
            if (i + 4 <= n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) sc = 4;
            else if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) sc = 3;
            if (!sc) { ++i; continue; }
            const size_t ns = i + sc;
            size_t j = ns;
            while (j + 3 <= n && !(p[j] == 0 && p[j + 1] == 0 && (p[j + 2] == 1 || (j + 4 <= n && p[j + 2] == 0 && p[j + 3] == 1)))) ++j;
            if (j + 3 > n) j = n;
            const uint32_t nlen = static_cast<uint32_t>(j - ns);
            if (nlen > 0) {
                out.push_back(static_cast<uint8_t>((nlen >> 24) & 0xFF));
                out.push_back(static_cast<uint8_t>((nlen >> 16) & 0xFF));
                out.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFF));
                out.push_back(static_cast<uint8_t>(nlen & 0xFF));
                out.insert(out.end(), p + ns, p + j);
            }
            i = j;
        }
    };

    std::vector<std::vector<uint8_t>> normLead;
    std::vector<bool> normLeadKey;
    std::vector<uint8_t> origParamPrefix;
    uint32_t smartLeadDurTicks = 1000;
    uint64_t smartFramesReencoded = 0;

    if (doSmartCut) {
        DemuxedVideoTrack dvt;
        std::wstring dErr;
        if (DemuxMp4VideoTrack(inputPath, dvt, dErr)) {
            smartLeadDurTicks = static_cast<uint32_t>(std::llround((static_cast<double>(videoTrack->timescale) * dvt.fpsDen) / std::max(1u, dvt.fpsNum)));
            const int64_t actualStart100ns = static_cast<int64_t>(std::llround(actualStartSec * 10000000.0));
            const int64_t actualEnd100ns = static_cast<int64_t>(std::llround(actualEndSec * 10000000.0));
            const auto& nkSample = dvt.samples[smartCopyStartIdx];
            const int64_t rawNextKey100ns = static_cast<int64_t>((static_cast<double>(static_cast<int64_t>(nkSample.dts - baseDts) + static_cast<int64_t>(nkSample.cto)) * 10000000.0) / dvt.timescale);
            const int64_t nextKey100ns = std::min(rawNextKey100ns, actualEnd100ns);

            const auto adapters = EnumerateAdapters();
            const int nvIdx = FindPrimaryNvidiaAdapter(adapters);
            if (nvIdx >= 0) {
                ComPtr<ID3D11Device> dev;
                ComPtr<ID3D11DeviceContext> ctx;
                if (SUCCEEDED(CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx))) {
                    const VideoOutputFormat smartOutFmt = dvt.isHdr10 ? VideoOutputFormat::P010
                        : (dvt.is10Bit ? VideoOutputFormat::P010Sdr : VideoOutputFormat::Nv12);
                    VideoProcessor vp;
                    if (SUCCEEDED(vp.InitializeEx(dev.Get(), ctx.Get(), dvt.width, dvt.height, dvt.width, dvt.height,
                                                  dvt.fpsNum, dvt.fpsDen, smartOutFmt))) {
                        std::vector<EncodedPacket> leadPkts;
                        EncoderConfig ec;
                        ec.codec = dvt.codec;
                        ec.srcWidth = dvt.width; ec.srcHeight = dvt.height;
                        ec.encWidth = vp.EncodedWidth(); ec.encHeight = vp.EncodedHeight();
                        ec.fpsNum = dvt.fpsNum; ec.fpsDen = dvt.fpsDen;
                        ec.rateControl = RateControlMode::QualityCqp;
                        ec.cqpQp = 18;
                        ec.bFrames = 0;
                        ec.lookaheadFrames = 0;
                        ec.hdr10 = dvt.isHdr10;
                        ec.tenBitSdr = (dvt.is10Bit && !dvt.isHdr10);

                        NvencEncoder enc;
                        if (SUCCEEDED(enc.Initialize(dev.Get(), &vp, ec, [&](EncodedPacket&& p) { leadPkts.push_back(std::move(p)); }))) {
                            NvdecDecoder dec;
                            int64_t leadIdx = 0;
                            if (SUCCEEDED(dec.Open(dev.Get(), ctx.Get(), dvt.codec, dvt.width, dvt.height, dvt.is10Bit, dvt.isHdr10,
                                                   dvt.extradataAnnexBOrObu, [&](const DecodedGpuFrame& gf) {
                                if (gf.pts100ns < actualStart100ns - 1000 || gf.pts100ns >= nextKey100ns - 1000) return;
                                ComPtr<ID3D11Texture2D> surf;
                                size_t slot = 0;
                                const HdrInputSpace inSp = gf.isP010
                                    ? (gf.isHdr10 ? HdrInputSpace::Hdr10PqP010 : HdrInputSpace::SdrBt709P010)
                                    : HdrInputSpace::SdrNv12;
                                const ULONGLONG waitStart = GetTickCount64();
                                HRESULT cvHr = E_PENDING;
                                while ((cvHr = vp.ConvertTexture(gf.texture, 0, inSp, ToneMapMode::None, 200.0f, 1000.0f, &surf, &slot, nullptr, gf.width, gf.height, gf.uvTexture)) == E_PENDING) {
                                    if (FAILED(enc.LastError()) || (GetTickCount64() - waitStart) > 5000) break;
                                    Sleep(2);
                                }
                                if (SUCCEEDED(cvHr) && surf) {
                                    const int64_t dur = static_cast<int64_t>((10000000ULL * dvt.fpsDen) / std::max(1u, dvt.fpsNum));
                                    enc.SubmitGpuFrame(surf.Get(), slot, leadIdx * dur, dur);
                                    ++leadIdx;
                                }
                            }))) {
                                std::vector<uint8_t> raw, ab;
                                for (size_t i = vStartIdx; i < smartCopyStartIdx; ++i) {
                                    const auto& ds = dvt.samples[i];
                                    raw.resize(ds.size);
                                    if (!ReadAt(inFile, ds.fileOffset, raw.data(), ds.size)) break;
                                    if (ConvertLengthPrefixedSampleToAnnexB(dvt.codec, raw.data(), raw.size(), dvt.nalLengthSize,
                                                                            dvt.extradataAnnexBOrObu, ds.isKey, ab)) {
                                        const int64_t pts100 = static_cast<int64_t>((static_cast<double>(static_cast<int64_t>(ds.dts - baseDts) + static_cast<int64_t>(ds.cto)) * 10000000.0) / dvt.timescale);
                                        dec.DecodePacket(ab.data(), ab.size(), pts100);
                                    }
                                }
                                dec.Flush();
                                dec.Close();
                            }
                            enc.Finish();
                            enc.Shutdown();

                            if (!leadPkts.empty()) {
                                normLead.reserve(leadPkts.size());
                                normLeadKey.reserve(leadPkts.size());
                                for (const auto& lp : leadPkts) {
                                    std::vector<uint8_t> sampleOut;
                                    annexBToLenPrefixed(dvt.codec, lp.Data(), lp.Size(), sampleOut);
                                    if (!sampleOut.empty()) {
                                        normLead.push_back(std::move(sampleOut));
                                        normLeadKey.push_back(lp.isKeyFrame);
                                    }
                                }
                                if (!normLead.empty()) {
                                    annexBToLenPrefixed(dvt.codec, dvt.extradataAnnexBOrObu.data(), dvt.extradataAnnexBOrObu.size(), origParamPrefix);
                                    res.usedSmartCut = true;
                                }
                            }
                        }
                        vp.Shutdown();
                    }
                }
            }
        }
        // If Smart-Cut couldn't run, fall back seamlessly to lossless keyframe-aligned start.
        if (!res.usedSmartCut) {
            trackRanges[0].first = vStartIdx;
        }
    }

    // Write via .tmp file + atomic MoveFileExW so failed/cancelled trims never corrupt outputPath.
    const std::wstring tmpPath = outputPath + L".tmp";
    HANDLE outFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (outFile == INVALID_HANDLE_VALUE) {
        CloseHandle(inFile);
        res.error = L"Failed to create temporary output file";
        return res;
    }

    // When Smart-Cut spliced two encoding parameter sets, switch avc1->avc3 / hvc1->hev1
    // so ISO BMFF explicitly permits in-band SPS/PPS updates at the Fragment #2 boundary.
    std::vector<uint8_t> savedStsd;
    if (res.usedSmartCut && videoTrack->rawStsdBox.size() >= 24) {
        savedStsd = videoTrack->rawStsdBox;
        uint8_t* fcc = videoTrack->rawStsdBox.data() + 20;
        if (std::memcmp(fcc, "avc1", 4) == 0) std::memcpy(fcc, "avc3", 4);
        else if (std::memcmp(fcc, "hvc1", 4) == 0) std::memcpy(fcc, "hev1", 4);
    }

    // Compute accurate per-track elst mediaTime offsets (B-frame first CTO for video, AAC priming for audio).
    std::vector<uint32_t> trackElstMediaTime(activeTracks.size(), 0);
    if (!res.usedSmartCut && trackRanges[0].first < videoTrack->samples.size()) {
        const int32_t firstCto = videoTrack->samples[trackRanges[0].first].cto;
        if (firstCto > 0) trackElstMediaTime[0] = static_cast<uint32_t>(firstCto);
        else if (videoTrack->elstMediaTime > 0) trackElstMediaTime[0] = videoTrack->elstMediaTime;
    }
    for (size_t t = 1; t < activeTracks.size(); ++t) {
        trackElstMediaTime[t] = activeTracks[t]->elstMediaTime;
    }

    uint64_t totalWritten = 0;
    bool ioOk = true;
    const InitSegmentPatchPos patchPosMap = WriteInitSegment(outFile, activeTracks, trackElstMediaTime, totalWritten);
    if (!savedStsd.empty()) {
        videoTrack->rawStsdBox = std::move(savedStsd);
    }

    uint32_t seqNum = 1;
    std::vector<uint64_t> outDecodeTime(activeTracks.size(), 0);
    std::vector<std::pair<uint64_t, uint64_t>> videoFragIndex;
    std::vector<size_t> nextIdx(activeTracks.size(), 0);
    for (size_t t = 0; t < activeTracks.size(); ++t) {
        nextIdx[t] = trackRanges[t].first;
    }

    if (res.usedSmartCut && !normLead.empty()) {
        // Emit re-encoded leading GOP as Fragment #1
        videoFragIndex.emplace_back(totalWritten, outDecodeTime[0]);
        BoxWriter moof;
        const size_t mBox = moof.BeginBox("moof");
        const size_t mfhd = moof.BeginBox("mfhd");
        moof.WriteU32(0); moof.WriteU32(seqNum++);
        moof.EndBox(mfhd);
        const size_t traf = moof.BeginBox("traf");
        const size_t tfhd = moof.BeginBox("tfhd");
        moof.WriteU32(0x00020008); moof.WriteU32(1);
        moof.WriteU32(smartLeadDurTicks);
        moof.EndBox(tfhd);
        const size_t tfdt = moof.BeginBox("tfdt");
        moof.WriteU32(0x01000000); moof.WriteU64(0);
        moof.EndBox(tfdt);
        const size_t trun = moof.BeginBox("trun");
        moof.WriteU32(0x00000601);
        moof.WriteU32(static_cast<uint32_t>(normLead.size()));
        const size_t patchPos = moof.data.size();
        moof.WriteU32(0);
        uint32_t payload = 0;
        for (size_t idx = 0; idx < normLead.size(); ++idx) {
            const uint32_t sz = static_cast<uint32_t>(normLead[idx].size());
            moof.WriteU32(sz);
            moof.WriteU32(normLeadKey[idx] ? 0x02000000u : 0x01010000u);
            payload += sz;
        }
        moof.EndBox(trun);
        moof.EndBox(traf);
        moof.EndBox(mBox);
        moof.PatchU32(patchPos, static_cast<uint32_t>(moof.data.size() - mBox) + 8u);
        ioOk = ioOk && WriteAll(outFile, moof.data.data(), moof.data.size(), totalWritten);
        BoxWriter mdatHdr;
        mdatHdr.WriteU32(8u + payload); mdatHdr.WriteFourCC("mdat");
        ioOk = ioOk && WriteAll(outFile, mdatHdr.data.data(), mdatHdr.data.size(), totalWritten);
        for (const auto& s : normLead) {
            ioOk = ioOk && WriteAll(outFile, s.data(), s.size(), totalWritten);
        }
        outDecodeTime[0] += static_cast<uint64_t>(normLead.size()) * smartLeadDurTicks;
        smartFramesReencoded = normLead.size();

        // If Smart-Cut trimmed inside a single GOP (no trailing video copy loop), flush matching audio fragment now!
        if (nextIdx[0] >= trackRanges[0].second && activeTracks.size() > 1) {
            bool hasAnyAudio = false;
            for (size_t t = 1; t < activeTracks.size(); ++t) {
                if (nextIdx[t] < trackRanges[t].second) hasAnyAudio = true;
            }
            if (hasAnyAudio && ioOk) {
                struct APatch { size_t pos; uint32_t rel; };
                std::vector<APatch> aPatches;
                uint64_t aPayload = 0;
                BoxWriter amoof;
                const size_t amBox = amoof.BeginBox("moof");
                const size_t amfhd = amoof.BeginBox("mfhd");
                amoof.WriteU32(0); amoof.WriteU32(seqNum++);
                amoof.EndBox(amfhd);
                for (size_t t = 1; t < activeTracks.size(); ++t) {
                    const size_t s0 = nextIdx[t], s1 = trackRanges[t].second;
                    if (s1 <= s0) continue;
                    const size_t atraf = amoof.BeginBox("traf");
                    const size_t atfhd = amoof.BeginBox("tfhd");
                    amoof.WriteU32(0x020000); amoof.WriteU32(activeTracks[t]->trackId);
                    amoof.EndBox(atfhd);
                    const size_t atfdt = amoof.BeginBox("tfdt");
                    amoof.WriteU32(0x01000000); amoof.WriteU64(outDecodeTime[t]);
                    amoof.EndBox(atfdt);
                    const size_t atrun = amoof.BeginBox("trun");
                    amoof.WriteU32(0x000301);
                    amoof.WriteU32(static_cast<uint32_t>(s1 - s0));
                    aPatches.push_back({amoof.data.size(), static_cast<uint32_t>(aPayload)});
                    amoof.WriteU32(0);
                    for (size_t i = s0; i < s1; ++i) {
                        const auto& se = activeTracks[t]->samples[i];
                        amoof.WriteU32(se.duration);
                        amoof.WriteU32(se.size);
                        aPayload += se.size;
                        outDecodeTime[t] += se.duration;
                    }
                    amoof.EndBox(atrun);
                    amoof.EndBox(atraf);
                }
                amoof.EndBox(amBox);
                const uint32_t amSize = static_cast<uint32_t>(amoof.data.size() - amBox);
                for (const auto& ap : aPatches) amoof.PatchU32(ap.pos, amSize + 8u + ap.rel);
                ioOk = ioOk && WriteAll(outFile, amoof.data.data(), amoof.data.size(), totalWritten);
                BoxWriter amdat;
                amdat.WriteU32(8u + static_cast<uint32_t>(aPayload)); amdat.WriteFourCC("mdat");
                ioOk = ioOk && WriteAll(outFile, amdat.data.data(), amdat.data.size(), totalWritten);
                std::vector<uint8_t> abuf;
                for (size_t t = 1; t < activeTracks.size() && ioOk; ++t) {
                    const size_t s0 = nextIdx[t], s1 = trackRanges[t].second;
                    for (size_t i = s0; i < s1 && ioOk; ++i) {
                        const auto& se = activeTracks[t]->samples[i];
                        abuf.resize(se.size);
                        if (!ReadAt(inFile, se.fileOffset, abuf.data(), se.size)) { ioOk = false; break; }
                        ioOk = WriteAll(outFile, abuf.data(), se.size, totalWritten);
                    }
                    nextIdx[t] = s1;
                }
            }
        }
    }

    std::vector<uint8_t> copyBuf;
    const double fragTargetSec = 2.0;

    while (ioOk && nextIdx[0] < trackRanges[0].second) {
        const size_t vFragStart = nextIdx[0];
        size_t vFragEnd = vFragStart + 1;
        const uint64_t fragStartDts = videoTrack->samples[vFragStart].dts;
        while (vFragEnd < trackRanges[0].second) {
            const double span = static_cast<double>(videoTrack->samples[vFragEnd].dts - fragStartDts) / videoTrack->timescale;
            if (span >= fragTargetSec && videoTrack->samples[vFragEnd].isKey) break;
            ++vFragEnd;
        }
        const double fragEndSec = static_cast<double>(
            (videoTrack->samples[vFragEnd - 1].dts + videoTrack->samples[vFragEnd - 1].duration) - baseDts) / videoTrack->timescale;

        std::vector<std::pair<size_t, size_t>> fragRanges(activeTracks.size());
        fragRanges[0] = {vFragStart, vFragEnd};
        nextIdx[0] = vFragEnd;

        for (size_t t = 1; t < activeTracks.size(); ++t) {
            const TrackInfo& atr = *activeTracks[t];
            const uint64_t aBase = atr.samples.front().dts;
            const size_t aStart = nextIdx[t];
            size_t aEnd = aStart;
            const bool isLast = (vFragEnd >= trackRanges[0].second);
            while (aEnd < trackRanges[t].second &&
                   (isLast || (static_cast<double>(atr.samples[aEnd].dts - aBase) / atr.timescale) < fragEndSec)) {
                ++aEnd;
            }
            fragRanges[t] = {aStart, aEnd};
            nextIdx[t] = aEnd;
        }

        struct Patch { size_t pos; uint32_t rel; };
        std::vector<Patch> patches;
        uint64_t runningPayload64 = 0;

        if (vFragEnd > vFragStart) {
            videoFragIndex.emplace_back(totalWritten, outDecodeTime[0]);
        }

        BoxWriter moof;
        const size_t moofBox = moof.BeginBox("moof");
        {
            const size_t mfhd = moof.BeginBox("mfhd");
            moof.WriteU32(0);
            moof.WriteU32(seqNum++);
            moof.EndBox(mfhd);

            for (size_t t = 0; t < activeTracks.size(); ++t) {
                const auto [rS, rE] = fragRanges[t];
                if (rE <= rS) continue;
                const TrackInfo& tr = *activeTracks[t];

                bool hasCto = false;
                for (size_t k = rS; k < rE; ++k) {
                    if (tr.samples[k].cto != 0) { hasCto = true; break; }
                }

                const size_t traf = moof.BeginBox("traf");
                {
                    const size_t tfhd = moof.BeginBox("tfhd");
                    moof.WriteU32(0x00020000);
                    moof.WriteU32(static_cast<uint32_t>(t + 1));
                    moof.EndBox(tfhd);

                    const size_t tfdt = moof.BeginBox("tfdt");
                    moof.WriteU32(0x01000000);
                    moof.WriteU64(outDecodeTime[t]);
                    moof.EndBox(tfdt);

                    // Version 1 (0x01000000) when signed negative CTOs are present (B-frames!).
                    uint32_t trunFlags = 0x00000701u;
                    if (hasCto) trunFlags |= 0x01000800u;

                    const size_t trun = moof.BeginBox("trun");
                    moof.WriteU32(trunFlags);
                    moof.WriteU32(static_cast<uint32_t>(rE - rS));
                    patches.push_back({moof.data.size(), static_cast<uint32_t>(runningPayload64)});
                    moof.WriteU32(0);

                    uint64_t durSum = 0;
                    for (size_t k = rS; k < rE; ++k) {
                        const auto& se = tr.samples[k];
                        const bool prependOrigParams = (t == 0 && res.usedSmartCut && vFragStart == smartCopyStartIdx && k == rS && !origParamPrefix.empty());
                        const uint32_t outSz = se.size + (prependOrigParams ? static_cast<uint32_t>(origParamPrefix.size()) : 0u);
                        moof.WriteU32(se.duration);
                        moof.WriteU32(outSz);
                        moof.WriteU32(se.flags);
                        if (hasCto) moof.WriteU32(static_cast<uint32_t>(se.cto));
                        runningPayload64 += outSz;
                        durSum += se.duration;
                    }
                    moof.EndBox(trun);
                    outDecodeTime[t] += durSum;
                }
                moof.EndBox(traf);
            }
        }
        moof.EndBox(moofBox);

        if (runningPayload64 > 0xFFF00000ULL) {
            ioOk = false;
            res.error = L"Fragment payload exceeds 4 GiB MP4 box limit";
            break;
        }

        const uint32_t moofSize = static_cast<uint32_t>(moof.data.size() - moofBox);
        for (const auto& p : patches) {
            moof.PatchU32(p.pos, moofSize + 8u + p.rel);
        }

        ioOk = WriteAll(outFile, moof.data.data(), moof.data.size(), totalWritten);
        BoxWriter mdatHdr;
        mdatHdr.WriteU32(8u + static_cast<uint32_t>(runningPayload64));
        mdatHdr.WriteFourCC("mdat");
        ioOk = ioOk && WriteAll(outFile, mdatHdr.data.data(), mdatHdr.data.size(), totalWritten);

        for (size_t t = 0; ioOk && t < activeTracks.size(); ++t) {
            const auto [rS, rE] = fragRanges[t];
            const TrackInfo& tr = *activeTracks[t];
            for (size_t k = rS; ioOk && k < rE; ++k) {
                const auto& se = tr.samples[k];
                if (se.size == 0) continue;
                copyBuf.resize(se.size);
                if (!ReadAt(inFile, se.fileOffset, copyBuf.data(), se.size)) {
                    ioOk = false;
                    res.error = L"Read error copying compressed packet payload";
                    break;
                }
                const bool prependOrigParams = (t == 0 && res.usedSmartCut && vFragStart == smartCopyStartIdx && k == rS && !origParamPrefix.empty());
                if (prependOrigParams) {
                    ioOk = WriteAll(outFile, origParamPrefix.data(), origParamPrefix.size(), totalWritten);
                    if (!ioOk) break;
                }
                ioOk = WriteAll(outFile, copyBuf.data(), se.size, totalWritten);
            }
        }
    }

    if (ioOk) {
        // Append mfra (tfra + mfro) seek index for instant O(1) scrubbing in every player & NLE!
        BoxWriter mfra;
        const size_t mfraBox = mfra.BeginBox("mfra");
        {
            const size_t tfra = mfra.BeginBox("tfra");
            mfra.WriteU32(0x01000000); // version 1 (64-bit time & moof_offset)
            mfra.WriteU32(1);          // track_ID = 1 (video)
            mfra.WriteU32(0x00000000); // 1-byte traf/trun/sample indices
            mfra.WriteU32(static_cast<uint32_t>(videoFragIndex.size()));
            for (const auto& [moofOff, timeTicks] : videoFragIndex) {
                mfra.WriteU64(timeTicks);
                mfra.WriteU64(moofOff);
                mfra.WriteU8(1);
                mfra.WriteU8(1);
                mfra.WriteU8(1);
            }
            mfra.EndBox(tfra);

            const size_t mfro = mfra.BeginBox("mfro");
            mfra.WriteU32(0);
            mfra.WriteU32(static_cast<uint32_t>(mfra.data.size() + 4 - mfraBox));
            mfra.EndBox(mfro);
        }
        mfra.EndBox(mfraBox);
        ioOk = WriteAll(outFile, mfra.data.data(), mfra.data.size(), totalWritten);
    }

    if (ioOk) {
        // Patch mvhd/mehd/tkhd/mdhd/elst durations in-place so Explorer/Discord/NLEs report exact duration!
        auto patchBe32 = [&](uint64_t pos, uint32_t val) {
            if (pos == 0) return;
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(pos);
            if (!SetFilePointerEx(outFile, li, nullptr, FILE_BEGIN)) return;
            uint8_t be[4] = {
                static_cast<uint8_t>((val >> 24) & 0xFF),
                static_cast<uint8_t>((val >> 16) & 0xFF),
                static_cast<uint8_t>((val >> 8) & 0xFF),
                static_cast<uint8_t>(val & 0xFF)
            };
            DWORD wr = 0;
            WriteFile(outFile, be, 4, &wr, nullptr);
        };

        const uint32_t movieTimescale = activeTracks[0]->timescale;
        const uint32_t vDur = static_cast<uint32_t>(std::min<uint64_t>(outDecodeTime[0], 0xFFFFFFFFULL));
        patchBe32(patchPosMap.mvhdDurPos, vDur);
        patchBe32(patchPosMap.mehdDurPos, vDur);
        for (size_t t = 0; t < activeTracks.size(); ++t) {
            const uint32_t mdDur = static_cast<uint32_t>(std::min<uint64_t>(outDecodeTime[t], 0xFFFFFFFFULL));
            const uint64_t tScale = std::max<uint32_t>(1, activeTracks[t]->timescale);
            const uint32_t tkDur = (t == 0)
                ? vDur
                : static_cast<uint32_t>(std::min<uint64_t>((outDecodeTime[t] * movieTimescale) / tScale, 0xFFFFFFFFULL));
            patchBe32(patchPosMap.tkhdDurPos[t], tkDur);
            patchBe32(patchPosMap.mdhdDurPos[t], mdDur);
            patchBe32(patchPosMap.elstDurPos[t], tkDur);
        }
        FlushFileBuffers(outFile);
    }
    CloseHandle(outFile);
    CloseHandle(inFile);

    if (!ioOk) {
        DeleteFileW(tmpPath.c_str());
        if (res.error.empty()) res.error = L"Disk write error during trim";
        return res;
    }
    if (!MoveFileExW(tmpPath.c_str(), outputPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        res.error = L"Failed to finalize trimmed file (is the file currently open in a player?)";
        return res;
    }

    const auto t1 = std::chrono::steady_clock::now();
    res.ok = true;
    res.actualStartSec = res.usedSmartCut ? actualStartSec : keyStartSec;
    res.actualEndSec = actualEndSec;
    res.videoFramesCopied = (trackRanges[0].second >= trackRanges[0].first) ? (trackRanges[0].second - trackRanges[0].first) : 0;
    res.videoFramesReencoded = smartFramesReencoded;
    res.audioTracksCopied = activeTracks.size() - 1;
    res.bytesWritten = totalWritten;
    res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

std::vector<ClipChapter> ReadMp4Chapters(const std::wstring& path) {
    std::vector<ClipChapter> out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(f, &li) || li.QuadPart <= 0) {
        CloseHandle(f);
        return out;
    }
    const uint64_t fileSize = static_cast<uint64_t>(li.QuadPart);
    uint64_t pos = 0;
    BoxSpan bh{};
    while (pos < fileSize && ReadBoxHeader(f, pos, fileSize, bh)) {
        if (std::memcmp(bh.type, "moov", 4) == 0 && bh.boxSize > bh.headerSize && bh.boxSize < 64ULL * 1024ULL * 1024ULL) {
            std::vector<uint8_t> moov(static_cast<size_t>(bh.boxSize - bh.headerSize));
            if (ReadAt(f, bh.boxStart + bh.headerSize, moov.data(), moov.size())) {
                WalkChildBoxes(moov.data(), 0, moov.size(), [&](const uint8_t* t, size_t, size_t p, size_t e) {
                    if (!FourCCEquals(t, "udta")) return;
                    WalkChildBoxes(moov.data(), p, e, [&](const uint8_t* ct, size_t, size_t cp, size_t ce) {
                        if (!FourCCEquals(ct, "chpl") || (ce - cp) < 9) return;
                        const uint8_t count = moov[cp + 8];
                        size_t off = cp + 9;
                        for (uint8_t i = 0; i < count && off + 9 <= ce; ++i) {
                            const uint64_t ts100 = ReadBE64(moov.data() + off);
                            off += 8;
                            const uint8_t tlen = moov[off++];
                            if (off + tlen > ce) break;
                            std::string title(reinterpret_cast<const char*>(moov.data() + off), tlen);
                            off += tlen;
                            out.push_back({static_cast<double>(ts100) / 10000000.0, std::move(title)});
                        }
                    });
                });
            }
        }
        pos += bh.boxSize;
    }
    CloseHandle(f);
    return out;
}

} // namespace zerocap
