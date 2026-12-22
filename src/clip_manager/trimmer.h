#pragma once

#include "core/nvenc_encoder.h"

#include <cstdint>
#include <string>
#include <vector>

namespace zerocap {

struct TrimResult {
    bool ok = false;
    double requestedStartSec = 0.0;
    double requestedEndSec = 0.0;
    double actualStartSec = 0.0;
    double actualEndSec = 0.0;
    uint64_t videoFramesCopied = 0;
    uint64_t videoFramesReencoded = 0;
    bool usedSmartCut = false;
    size_t audioTracksCopied = 0;
    uint64_t bytesWritten = 0;
    double elapsedMs = 0.0;
    std::wstring error;
};

struct DemuxedSample {
    uint64_t fileOffset = 0;
    uint32_t size = 0;
    uint32_t duration = 0;
    uint64_t dts = 0;
    int32_t cto = 0;
    bool isKey = false;
};

struct DemuxedVideoTrack {
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t timescale = 60000;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    bool is10Bit = false;
    bool isHdr10 = false;
    double durationSec = 0.0;
    std::vector<uint8_t> extradataAnnexBOrObu; // Annex-B SPS/PPS/VPS or AV1 SeqHdr OBU
    std::vector<DemuxedSample> samples;
    uint8_t nalLengthSize = 4; // 4 for standard avcC/hvcC
};

// Pure C++20 MP4/fMP4 video demuxer used by Smart-Cut Trimmer and NVDEC Discord Exporter
// (zero OS HEVC extension dependency!).
bool DemuxMp4VideoTrack(const std::wstring& path, DemuxedVideoTrack& outTrack, std::wstring& outError);
bool ConvertLengthPrefixedSampleToAnnexB(
    VideoCodec codec,
    const uint8_t* sampleData,
    size_t sampleSize,
    uint8_t nalLengthSize,
    const std::vector<uint8_t>& extradata,
    bool isKey,
    std::vector<uint8_t>& outAnnexBOrObu);

struct ClipChapter {
    double timeSec = 0.0;
    std::string title;
};

// Reads Nero udta/chpl chapter markers (manual Bookmarks & Smart Auto-Highlights) from an MP4 file.
std::vector<ClipChapter> ReadMp4Chapters(const std::wstring& path);

// Pure C++20 MP4/fMP4 trimmer with:
// - Lossless keyframe-aligned copy + optional GPU Smart-Cut (re-encodes ONLY leading partial GOP
//   via NVDEC -> NVENC, stream-copies the rest losslessly!)
// - trun v1 signed CTOs for B-frame clips, relative A/V offset preservation, mfra+mehd+elst seek index
// - Overflow-safe box parsing, atomic .tmp rename, collision-safe output naming
TrimResult TrimClipLossless(
    const std::wstring& inputPath,
    const std::wstring& outputPath,
    double startSec,
    double endSec,
    bool smartCut = false);

} // namespace zerocap
