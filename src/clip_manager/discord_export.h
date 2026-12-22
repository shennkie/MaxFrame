#pragma once

#include "core/nvenc_encoder.h"
#include "core/video_processor.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace zerocap {

constexpr uint64_t kDiscordHardLimitBytes = 10433331ULL; // 9.95 MB (strictly < 10 MiB)

struct DiscordExportPlan {
    double durationSec = 0.0;
    uint32_t srcWidth = 0;
    uint32_t srcHeight = 0;
    uint32_t outWidth = 1280;
    uint32_t outHeight = 720;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t videoBitrateKbps = 2000;
    uint32_t audioBitrateKbps = 128;
    VideoCodec codec = VideoCodec::H264;
    bool inputIsHdr = false;
    bool verticalCrop9x16 = false;
};

struct DiscordFeasibility {
    bool canFit = true;
    double maxFitSeconds = 0.0;
    uint32_t estVideoKbps = 0;
    uint32_t estAudioKbps = 0;
    std::wstring reason;
};

struct DiscordExportOptions {
    std::wstring inputPath;
    std::wstring outputPath;
    std::wstring codecOpt = L"auto"; // auto -> H.264 High (universal Discord inline!), av1, hevc, h264
    ToneMapMode toneMap = ToneMapMode::Bt2390;
    double targetSizeMb = 9.95;      // 8, 10 (9.95), 25, 50, 100, or custom
    bool verticalCrop9x16 = false;
    double startSec = 0.0;
    double endSec = -1.0;            // <= 0 means full duration
    std::function<void(int percent)> onProgress;
    std::function<void(int percent, uint32_t pass, uint32_t maxPasses)> onProgressEx;
    std::atomic<bool>* cancelFlag = nullptr;
};

struct DiscordExportResult {
    bool ok = false;
    DiscordExportPlan plan;
    uint64_t outputBytes = 0;
    uint64_t framesEncoded = 0;
    uint64_t audioPacketsEncoded = 0;
    uint32_t passesUsed = 0;
    std::wstring encoderName;
    std::wstring decoderName;
    std::wstring error;
};

DiscordExportPlan ComputeDiscordExportPlan(
    double durationSec,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t srcFpsNum,
    uint32_t srcFpsDen,
    bool hasAudio,
    bool inputIsHdr,
    VideoCodec codec,
    uint64_t targetBytes = 9800000ULL,
    bool verticalCrop9x16 = false);

DiscordFeasibility EvaluateDiscordExportFeasibility(
    double durationSec,
    bool hasAudio,
    double targetSizeMb = 9.95);

// 100% Native NVIDIA GPU Transcoder (DemuxMp4 -> NVDEC -> Single-Pass HLSL -> NVENC -> Hybrid fMP4).
// Zero OS HEVC Store Extension dependency, zero external FFmpeg, exact DAR, universal Discord playback.
DiscordExportResult ExportForDiscord(const DiscordExportOptions& options);

} // namespace zerocap
