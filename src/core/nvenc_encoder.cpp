#include "core/nvenc_encoder.h"

#include <nvEncodeAPI.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

using PFN_NvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

struct NvencLibrary {
    HMODULE mod = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn{};
    uint32_t maxMajor = 0;
    uint32_t maxMinor = 0;
    bool loaded = false;

    bool EnsureLoaded() {
        static std::mutex s_mtx;
        std::lock_guard<std::mutex> lock(s_mtx);
        if (loaded) return true;
        mod = LoadLibraryW(L"nvEncodeAPI64.dll");
        if (!mod) return false;
        auto pMaxVer = reinterpret_cast<PFN_NvEncodeAPIGetMaxSupportedVersion>(
            GetProcAddress(mod, "NvEncodeAPIGetMaxSupportedVersion"));
        auto pCreate = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
            GetProcAddress(mod, "NvEncodeAPICreateInstance"));
        if (!pMaxVer || !pCreate) {
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }
        uint32_t maxVer = 0;
        if (pMaxVer(&maxVer) != NV_ENC_SUCCESS) {
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }
        maxMajor = maxVer >> 4;
        maxMinor = maxVer & 0xF;
        if (maxMajor < NVENCAPI_MAJOR_VERSION) {
            std::fwprintf(stderr, L"[NVENC] Driver too old: detected NVENC API %u.%u, need %u.0+ (NVIDIA Driver 570.00+).\n",
                maxMajor, maxMinor, static_cast<unsigned>(NVENCAPI_MAJOR_VERSION));
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }

        fn = {};
        fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        if (pCreate(&fn) != NV_ENC_SUCCESS) {
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }
        loaded = true;
        return true;
    }
};

NvencLibrary& GetNvencLib() {
    static NvencLibrary s_lib;
    return s_lib;
}

bool SameGuid(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

GUID CodecToGuid(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Av1:  return NV_ENC_CODEC_AV1_GUID;
        case VideoCodec::Hevc: return NV_ENC_CODEC_HEVC_GUID;
        default:               return NV_ENC_CODEC_H264_GUID;
    }
}

GUID PresetToGuid(NvencPreset preset) {
    switch (preset) {
        case NvencPreset::P1: return NV_ENC_PRESET_P1_GUID;
        case NvencPreset::P2: return NV_ENC_PRESET_P2_GUID;
        case NvencPreset::P3: return NV_ENC_PRESET_P3_GUID;
        case NvencPreset::P4: return NV_ENC_PRESET_P4_GUID;
        case NvencPreset::P6: return NV_ENC_PRESET_P6_GUID;
        case NvencPreset::P7: return NV_ENC_PRESET_P7_GUID;
        default:              return NV_ENC_PRESET_P5_GUID;
    }
}

NV_ENC_TUNING_INFO TuningToNv(NvencTuning t) {
    switch (t) {
        case NvencTuning::LowLatency:       return NV_ENC_TUNING_INFO_LOW_LATENCY;
        case NvencTuning::UltraLowLatency:  return NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        case NvencTuning::UltraHighQuality: return NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY;
        default:                            return NV_ENC_TUNING_INFO_HIGH_QUALITY;
    }
}

int QueryCap(NV_ENCODE_API_FUNCTION_LIST& fn, void* session, const GUID& codecGuid, NV_ENC_CAPS cap) {
    NV_ENC_CAPS_PARAM p{};
    p.version = NV_ENC_CAPS_PARAM_VER;
    p.capsToQuery = cap;
    int val = 0;
    if (fn.nvEncGetEncodeCaps(session, codecGuid, &p, &val) != NV_ENC_SUCCESS) {
        return 0;
    }
    return val;
}

NvencCodecCaps QueryCodecCaps(NV_ENCODE_API_FUNCTION_LIST& fn, void* session, const GUID& guid) {
    NvencCodecCaps c;
    c.supported = true;
    c.supports10Bit = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) > 0;
    c.supportsYuv422 = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_YUV422_ENCODE) > 0;
    c.maxBFrames = QueryCap(fn, session, guid, NV_ENC_CAPS_NUM_MAX_BFRAMES);
    c.supportsBFrames = c.maxBFrames > 0;
    c.supportsBRef = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE) > 0;
    c.supportsLookahead = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_LOOKAHEAD) > 0;
    c.maxLookaheadLevel = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_LOOKAHEAD_LEVEL);
    c.supportsTemporalAq = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) > 0;
    c.supportsTemporalFilter = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_TEMPORAL_FILTER) > 0;
    c.supportsUnidirectionalB = QueryCap(fn, session, guid, NV_ENC_CAPS_SUPPORT_UNIDIRECTIONAL_B) > 0;
    c.numEncoderEngines = std::max(1, QueryCap(fn, session, guid, NV_ENC_CAPS_NUM_ENCODER_ENGINES));
    c.maxWidth = static_cast<uint32_t>(std::max(0, QueryCap(fn, session, guid, NV_ENC_CAPS_WIDTH_MAX)));
    c.maxHeight = static_cast<uint32_t>(std::max(0, QueryCap(fn, session, guid, NV_ENC_CAPS_HEIGHT_MAX)));

    // Probe UHQ tuning support directly via nvEncGetEncodePresetConfigEx.
    NV_ENC_PRESET_CONFIG testCfg{};
    testCfg.version = NV_ENC_PRESET_CONFIG_VER;
    testCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    c.supportsUhq = (fn.nvEncGetEncodePresetConfigEx(
        session, guid, NV_ENC_PRESET_P5_GUID, NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY, &testCfg) == NV_ENC_SUCCESS);
    return c;
}

// Builds a Competitive Gaming ROI QP-Delta Map (H.264=16x16 MB, HEVC=32x32 CTB, AV1=64x64 SB):
// Center crosshair focus zone gets -4 QP, HUD corners (killfeed/minimap/vitals) get -3 QP,
// and peripheral motion-blur edges get +2 QP to stay bitrate-neutral while boosting clarity!
std::vector<int8_t> BuildCompetitiveRoiQpMap(VideoCodec codec, uint32_t encWidth, uint32_t encHeight) {
    const uint32_t blk = (codec == VideoCodec::Av1) ? 64u : (codec == VideoCodec::Hevc) ? 32u : 16u;
    const uint32_t cols = (encWidth + blk - 1u) / blk;
    const uint32_t rows = (encHeight + blk - 1u) / blk;
    std::vector<int8_t> map(static_cast<size_t>(cols) * rows, 0);

    const int8_t av1Scale = (codec == VideoCodec::Av1) ? 4 : 1; // AV1 uses 0..255 QP scale (4x H.264/HEVC!)
    for (uint32_t r = 0; r < rows; ++r) {
        const float ny = (static_cast<float>(r) + 0.5f) / static_cast<float>(std::max(1u, rows));
        for (uint32_t c = 0; c < cols; ++c) {
            const float nx = (static_cast<float>(c) + 0.5f) / static_cast<float>(std::max(1u, cols));
            int8_t dq = 0;
            // Center crosshair / combat focus box
            if (nx >= 0.30f && nx <= 0.70f && ny >= 0.28f && ny <= 0.72f) {
                dq = static_cast<int8_t>(-4 * av1Scale);
            }
            // HUD priority corners: top-right killfeed, top/bottom-left minimap, bottom-center HP/ammo
            else if ((nx >= 0.72f && ny <= 0.25f) ||
                     (nx <= 0.24f && (ny <= 0.24f || ny >= 0.72f)) ||
                     (nx >= 0.34f && nx <= 0.66f && ny >= 0.80f)) {
                dq = static_cast<int8_t>(-3 * av1Scale);
            }
            // Peripheral motion edges
            else if (nx < 0.14f || nx > 0.86f || ny < 0.12f || ny > 0.88f) {
                dq = static_cast<int8_t>(2 * av1Scale);
            }
            map[static_cast<size_t>(r) * cols + c] = dq;
        }
    }
    return map;
}

const wchar_t* NvStatusToString(NVENCSTATUS st) {
    switch (st) {
        case NV_ENC_SUCCESS: return L"NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return L"NO_ENCODE_DEVICE";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return L"UNSUPPORTED_DEVICE";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return L"INVALID_ENCODERDEVICE";
        case NV_ENC_ERR_INVALID_DEVICE: return L"INVALID_DEVICE";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return L"DEVICE_NOT_EXIST";
        case NV_ENC_ERR_INVALID_PTR: return L"INVALID_PTR";
        case NV_ENC_ERR_INVALID_EVENT: return L"INVALID_EVENT";
        case NV_ENC_ERR_INVALID_PARAM: return L"INVALID_PARAM";
        case NV_ENC_ERR_INVALID_CALL: return L"INVALID_CALL";
        case NV_ENC_ERR_OUT_OF_MEMORY: return L"OUT_OF_MEMORY";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return L"ENCODER_NOT_INITIALIZED";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return L"UNSUPPORTED_PARAM";
        case NV_ENC_ERR_LOCK_BUSY: return L"LOCK_BUSY";
        case NV_ENC_ERR_NEED_MORE_INPUT: return L"NEED_MORE_INPUT";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: return L"INCOMPATIBLE_CLIENT_KEY";
        case NV_ENC_ERR_INVALID_VERSION: return L"INVALID_VERSION";
        case NV_ENC_ERR_MAP_FAILED: return L"MAP_FAILED";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED: return L"RESOURCE_NOT_REGISTERED";
        default: return L"NV_ENC_ERROR";
    }
}

HRESULT NvStatusToHr(NVENCSTATUS st) {
    if (st == NV_ENC_SUCCESS) return S_OK;
    if (st == NV_ENC_ERR_DEVICE_NOT_EXIST) return DXGI_ERROR_DEVICE_REMOVED;
    if (st == NV_ENC_ERR_OUT_OF_MEMORY) return E_OUTOFMEMORY;
    return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x2000u + static_cast<uint32_t>(st));
}

} // namespace

const wchar_t* CodecToString(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Av1:  return L"AV1";
        case VideoCodec::Hevc: return L"HEVC";
        case VideoCodec::H264: return L"H.264";
        default:               return L"Unknown";
    }
}

const wchar_t* PresetToString(NvencPreset preset) {
    switch (preset) {
        case NvencPreset::P1: return L"P1 (Fastest)";
        case NvencPreset::P2: return L"P2";
        case NvencPreset::P3: return L"P3";
        case NvencPreset::P4: return L"P4 (Balanced)";
        case NvencPreset::P5: return L"P5 (Quality)";
        case NvencPreset::P6: return L"P6 (Slower)";
        case NvencPreset::P7: return L"P7 (Best)";
        default:              return L"P5";
    }
}

const wchar_t* TuningToString(NvencTuning tuning) {
    switch (tuning) {
        case NvencTuning::LowLatency:       return L"LowLatency";
        case NvencTuning::UltraLowLatency:  return L"UltraLowLatency";
        case NvencTuning::UltraHighQuality: return L"UHQ";
        default:                            return L"HQ";
    }
}

uint32_t ComputeDefaultBitrateKbps(
    VideoCodec codec,
    uint32_t width,
    uint32_t height,
    uint32_t fpsNum,
    uint32_t fpsDen) {
    double baseline4k60 = 40000.0;
    switch (codec) {
        case VideoCodec::Av1:  baseline4k60 = 32000.0; break;
        case VideoCodec::Hevc: baseline4k60 = 40000.0; break;
        case VideoCodec::H264: baseline4k60 = 60000.0; break;
    }
    const double pixels = static_cast<double>(width) * static_cast<double>(height);
    const double refPixels = 3840.0 * 2160.0;
    const double fps = (fpsDen > 0) ? (static_cast<double>(fpsNum) / fpsDen) : 60.0;
    const double scale = (pixels / refPixels) * (fps / 60.0);
    const double scaled = std::clamp(baseline4k60 * std::pow(scale, 0.85), 4000.0, 140000.0);
    return static_cast<uint32_t>(std::lround(scaled / 500.0) * 500.0);
}

NvidiaProbeReport ProbeNvidiaEncoders(ID3D11Device* device) {
    NvidiaProbeReport report;
    auto& lib = GetNvencLib();
    if (!lib.EnsureLoaded()) {
        report.error = L"nvEncodeAPI64.dll not found — install NVIDIA Game Ready / Studio drivers.";
        return report;
    }
    report.driverLoaded = true;
    report.apiMaxMajor = lib.maxMajor;
    report.apiMaxMinor = lib.maxMinor;

    if (!device) {
        report.error = L"No NVIDIA D3D11 device provided.";
        return report;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.device = device;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.apiVersion = NVENCAPI_VERSION;

    void* session = nullptr;
    NVENCSTATUS st = lib.fn.nvEncOpenEncodeSessionEx(&openParams, &session);
    if (st != NV_ENC_SUCCESS || !session) {
        wchar_t msg[128];
        std::swprintf(msg, 128, L"nvEncOpenEncodeSessionEx failed (%s, %d)", NvStatusToString(st), static_cast<int>(st));
        report.error = msg;
        return report;
    }

    uint32_t guidCount = 0;
    if (lib.fn.nvEncGetEncodeGUIDCount(session, &guidCount) == NV_ENC_SUCCESS && guidCount > 0) {
        std::vector<GUID> guids(guidCount);
        uint32_t filled = 0;
        if (lib.fn.nvEncGetEncodeGUIDs(session, guids.data(), guidCount, &filled) == NV_ENC_SUCCESS) {
            for (uint32_t i = 0; i < filled; ++i) {
                if (SameGuid(guids[i], NV_ENC_CODEC_AV1_GUID)) {
                    report.av1 = QueryCodecCaps(lib.fn, session, NV_ENC_CODEC_AV1_GUID);
                } else if (SameGuid(guids[i], NV_ENC_CODEC_HEVC_GUID)) {
                    report.hevc = QueryCodecCaps(lib.fn, session, NV_ENC_CODEC_HEVC_GUID);
                } else if (SameGuid(guids[i], NV_ENC_CODEC_H264_GUID)) {
                    report.h264 = QueryCodecCaps(lib.fn, session, NV_ENC_CODEC_H264_GUID);
                }
            }
        }
    }

    lib.fn.nvEncDestroyEncoder(session);

    if (report.av1.supported) report.recommendedCodec = VideoCodec::Av1;
    else if (report.hevc.supported) report.recommendedCodec = VideoCodec::Hevc;
    else report.recommendedCodec = VideoCodec::H264;
    return report;
}

VideoCodec SelectNvidiaCodec(const NvidiaProbeReport& report, const std::wstring& codecOpt) {
    if (codecOpt == L"av1" && report.av1.supported) return VideoCodec::Av1;
    if (codecOpt == L"hevc" && report.hevc.supported) return VideoCodec::Hevc;
    if (codecOpt == L"h264" && report.h264.supported) return VideoCodec::H264;
    return report.recommendedCodec;
}

struct NvencEncoder::Impl {
    static constexpr size_t kOutputRingSize = 64;

    struct RegisteredSurf {
        NV_ENC_REGISTERED_PTR handle = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    struct MappedInputSlot {
        NV_ENC_INPUT_PTR mappedPtr = nullptr;
        size_t poolIndex = static_cast<size_t>(-1);
        int64_t pts100ns = 0;
    };

    struct PendingOutput {
        NV_ENC_OUTPUT_PTR bitstream = nullptr;
        HANDLE event = nullptr;
        size_t bufIndex = 0;
        int64_t fallbackPts = 0;
        int64_t duration = 0;
        bool eos = false;
    };

    struct PendingInput {
        ID3D11Texture2D* tex = nullptr;
        size_t poolIndex = static_cast<size_t>(-1);
        int64_t pts100ns = 0;
        int64_t duration100ns = 0;
        bool forceIdr = false;
    };

    void* session = nullptr;
    NV_ENC_BUFFER_FORMAT bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    ComPtr<ID3D11Device> device;
    VideoProcessor* videoProcessor = nullptr;
    PacketCallback onPacket;

    std::unordered_map<ID3D11Texture2D*, RegisteredSurf> regMap;
    NV_ENC_OUTPUT_PTR outBuffers[kOutputRingSize]{};
    HANDLE outEvents[kOutputRingSize]{};
    bool outEventRegistered[kOutputRingSize]{};
    HANDLE eosEvent = nullptr;
    bool eosEventRegistered = false;
    HANDLE wakeEvent = nullptr;
    bool asyncMode = false;

    // Zero-copy packet buffer recycler (eliminates 60-144/s heap alloc/free churn over long sessions).
    struct PacketPool {
        std::mutex mtx;
        std::vector<std::vector<uint8_t>> freeBufs;
    };
    std::shared_ptr<PacketPool> packetPool = std::make_shared<PacketPool>();

    std::shared_ptr<const std::vector<uint8_t>> AllocatePacketBytes(const uint8_t* src, size_t len) {
        std::vector<uint8_t>* raw = nullptr;
        if (packetPool) {
            std::lock_guard<std::mutex> lock(packetPool->mtx);
            if (!packetPool->freeBufs.empty()) {
                raw = new std::vector<uint8_t>(std::move(packetPool->freeBufs.back()));
                packetPool->freeBufs.pop_back();
            }
        }
        if (!raw) raw = new std::vector<uint8_t>();
        raw->assign(src, src + len);
        std::weak_ptr<PacketPool> weakPool = packetPool;
        return std::shared_ptr<const std::vector<uint8_t>>(raw, [weakPool](const std::vector<uint8_t>* p) {
            auto* mutP = const_cast<std::vector<uint8_t>*>(p);
            if (auto pool = weakPool.lock()) {
                if (mutP->capacity() <= 512ULL * 1024ULL) {
                    std::lock_guard<std::mutex> lock(pool->mtx);
                    if (pool->freeBufs.size() < 24) {
                        mutP->clear();
                        pool->freeBufs.push_back(std::move(*mutP));
                        delete mutP;
                        return;
                    }
                }
            }
            delete mutP;
        });
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<PendingInput> inQueue;
    std::deque<PendingOutput> outQueue;
    std::unordered_map<uint64_t, std::deque<MappedInputSlot>> inFlightByPts;
    size_t poolCapacity = VideoProcessor::kPoolSize;
    size_t outputRingCount = 4;
    size_t outWriteIdx = 0;
    uint32_t dtsReorderFrames = 0;
    bool finishing = false;
    bool abort = false;
    bool running = false;
    std::thread worker;

    // Monotonic DTS tracking anchored to submitted input PTS (strict FIFO with NVENC).
    int64_t frameDur100ns = 166667;
    std::deque<int64_t> submittedPtsQueue;
    int64_t lastDts = INT64_MIN;
    uint32_t nextFrameIdx = 0;
    std::vector<int8_t> roiQpDeltaMap;
    bool roiMapActive = false;

    mutable std::mutex errMutex;
    std::wstring lastErrText;

    void SetErr(NvencEncoder* owner, NVENCSTATUS st, const wchar_t* where) {
        wchar_t msg[256];
        std::swprintf(msg, 256, L"%s failed (%s, %d)", where, NvStatusToString(st), static_cast<int>(st));
        {
            std::lock_guard<std::mutex> lock(errMutex);
            lastErrText = msg;
        }
        owner->m_lastError.store(NvStatusToHr(st), std::memory_order_release);
    }

    void ReleaseInFlightInputForPts(uint64_t ptsKey) {
        auto& fn = GetNvencLib().fn;
        auto it = inFlightByPts.find(ptsKey);
        if (it == inFlightByPts.end() || it->second.empty()) return;
        MappedInputSlot slot = it->second.front();
        it->second.pop_front();
        if (it->second.empty()) inFlightByPts.erase(it);
        if (slot.mappedPtr && session) {
            fn.nvEncUnmapInputResource(session, slot.mappedPtr);
        }
        if (videoProcessor && slot.poolIndex != static_cast<size_t>(-1)) {
            videoProcessor->ReleasePoolSlot(slot.poolIndex);
        }
    }

    void ReleaseAllInFlightInputs() {
        auto& fn = GetNvencLib().fn;
        for (auto& kv : inFlightByPts) {
            for (auto& slot : kv.second) {
                if (slot.mappedPtr && session) {
                    fn.nvEncUnmapInputResource(session, slot.mappedPtr);
                }
                if (videoProcessor && slot.poolIndex != static_cast<size_t>(-1)) {
                    videoProcessor->ReleasePoolSlot(slot.poolIndex);
                }
            }
        }
        inFlightByPts.clear();
    }

    bool LockAndEmit(NvencEncoder* owner, const PendingOutput& po) {
        auto& fn = GetNvencLib().fn;
        NV_ENC_LOCK_BITSTREAM lb{};
        lb.version = NV_ENC_LOCK_BITSTREAM_VER;
        lb.outputBitstream = po.bitstream;
        NVENCSTATUS st = fn.nvEncLockBitstream(session, &lb);
        if (st != NV_ENC_SUCCESS) {
            SetErr(owner, st, L"nvEncLockBitstream");
            ReleaseInFlightInputForPts(static_cast<uint64_t>(po.fallbackPts));
            return false;
        }

        const uint64_t donePtsKey = (lb.outputTimeStamp == 0 && po.fallbackPts > 0)
            ? static_cast<uint64_t>(po.fallbackPts)
            : lb.outputTimeStamp;

        if (lb.bitstreamSizeInBytes > 0 && lb.bitstreamBufferPtr) {
            auto bytes = AllocatePacketBytes(
                static_cast<const uint8_t*>(lb.bitstreamBufferPtr),
                lb.bitstreamSizeInBytes);

            EncodedPacket pkt;
            pkt.data = std::move(bytes);
            pkt.pts100ns = static_cast<int64_t>(donePtsKey);
            pkt.duration100ns = lb.outputDuration > 0 ? static_cast<int64_t>(lb.outputDuration) : po.duration;
            pkt.isKeyFrame = (lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I);

            int64_t inPts = pkt.pts100ns;
            if (!submittedPtsQueue.empty()) {
                inPts = submittedPtsQueue.front();
                submittedPtsQueue.pop_front();
            }

            // AV1-ISOBMFF requires display-order temporal units (CTO == 0).
            // For H.264/HEVC with B-frames, anchor DTS to submitted input PTS minus true DPB reorder delay.
            if (dtsReorderFrames == 0) {
                pkt.dts100ns = pkt.pts100ns;
            } else {
                int64_t dts = inPts - static_cast<int64_t>(dtsReorderFrames) * frameDur100ns;
                if (dts > pkt.pts100ns) dts = pkt.pts100ns;
                if (lastDts != INT64_MIN && dts <= lastDts) dts = lastDts + 1;
                pkt.dts100ns = dts;
                lastDts = dts;
            }

            owner->m_framesEncoded.fetch_add(1, std::memory_order_release);
            if (onPacket) onPacket(std::move(pkt));
        }

        fn.nvEncUnlockBitstream(session, po.bitstream);
        // NVENC API contract (nvEncodeAPI.h): unmap input resource AFTER nvEncLockBitstream/UnlockBitstream completes!
        // Prevents synchronous GPU pipeline stalls inside nvEncUnmapInputResource and protects Lookahead/B-frame surfaces.
        ReleaseInFlightInputForPts(donePtsKey);
        return true;
    }

    void WorkerLoop(NvencEncoder* owner) {
        auto& fn = GetNvencLib().fn;
        bool eosSent = false;

        auto drainReadyAsync = [&](bool waitOne) {
            if (!asyncMode) return;
            bool needWait = waitOne;
            while (true) {
                PendingOutput front{};
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (outQueue.empty()) return;
                    front = outQueue.front();
                }

                DWORD wr = WAIT_FAILED;
                if (needWait) {
                    needWait = false;
                    wr = front.event ? WaitForSingleObject(front.event, 5000) : WAIT_OBJECT_0;
                    if (wr != WAIT_OBJECT_0) {
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            if (!outQueue.empty()) outQueue.pop_front();
                        }
                        ReleaseInFlightInputForPts(static_cast<uint64_t>(front.fallbackPts));
                        SetErr(owner, NV_ENC_ERR_GENERIC, L"WaitForSingleObject(NVENC)");
                        continue;
                    }
                } else {
                    wr = front.event ? WaitForSingleObject(front.event, 0) : WAIT_OBJECT_0;
                    if (wr != WAIT_OBJECT_0) return;
                }

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!outQueue.empty()) outQueue.pop_front();
                }
                LockAndEmit(owner, front);
            }
        };

        while (true) {
            PendingInput item{};
            bool hasItem = false;
            bool doEos = false;
            bool drainNow = false;
            PendingOutput po{};

            {
                std::unique_lock<std::mutex> lock(mutex);
                if (asyncMode && wakeEvent) {
                    // Event-driven zero-polling sleep: wakes immediately on new input, Finish()/abort,
                    // OR the exact microsecond NVENC signals completion of the oldest in-flight output!
                    while (!abort && inQueue.empty() && !finishing) {
                        HANDLE frontEv = !outQueue.empty() ? outQueue.front().event : nullptr;
                        lock.unlock();
                        if (frontEv) {
                            HANDLE hs[2] = { wakeEvent, frontEv };
                            const DWORD wr = WaitForMultipleObjects(2, hs, FALSE, 5000);
                            if (wr == WAIT_OBJECT_0 + 1) {
                                // frontEv is auto-reset and was just consumed; lock & emit front directly!
                                PendingOutput ready{};
                                bool haveReady = false;
                                {
                                    std::lock_guard<std::mutex> ql(mutex);
                                    if (!outQueue.empty() && outQueue.front().event == frontEv) {
                                        ready = outQueue.front();
                                        outQueue.pop_front();
                                        haveReady = true;
                                    }
                                }
                                if (haveReady) {
                                    LockAndEmit(owner, ready);
                                }
                                drainReadyAsync(false);
                            } else if (wr == WAIT_TIMEOUT) {
                                drainReadyAsync(false);
                            }
                        } else {
                            WaitForSingleObject(wakeEvent, INFINITE);
                        }
                        lock.lock();
                    }
                } else {
                    cv.wait(lock, [&]() {
                        return abort ||
                               !inQueue.empty() ||
                               (finishing && inQueue.empty() && (!eosSent || !outQueue.empty()));
                    });
                }

                if (abort) break;

                if (!inQueue.empty()) {
                    item = inQueue.front();
                    inQueue.pop_front();
                    hasItem = true;
                } else if (finishing && inQueue.empty() && !eosSent) {
                    eosSent = true;
                    doEos = true;
                } else if (finishing && inQueue.empty() && eosSent && !outQueue.empty()) {
                    po = outQueue.front();
                    outQueue.pop_front();
                    drainNow = true;
                } else if (finishing && inQueue.empty() && eosSent && outQueue.empty()) {
                    break;
                }
            }

            if (drainNow) {
                if (asyncMode && po.event) {
                    WaitForSingleObject(po.event, 5000);
                }
                LockAndEmit(owner, po);
                continue;
            }

            if (!hasItem && !doEos) {
                if (asyncMode) {
                    drainReadyAsync(false);
                }
                continue;
            }

            if (doEos) {
                NV_ENC_PIC_PARAMS eos{};
                eos.version = NV_ENC_PIC_PARAMS_VER;
                eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
                if (asyncMode && eosEvent) {
                    ResetEvent(eosEvent);
                    eos.completionEvent = eosEvent;
                }
                fn.nvEncEncodePicture(session, &eos);
                // Drain every remaining output buffer in strict FIFO order.
                while (true) {
                    PendingOutput tail{};
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (outQueue.empty()) break;
                        tail = outQueue.front();
                        outQueue.pop_front();
                    }
                    if (asyncMode && tail.event) {
                        const DWORD wr = WaitForSingleObject(tail.event, 5000);
                        if (wr != WAIT_OBJECT_0) {
                            SetErr(owner, NV_ENC_ERR_GENERIC, L"WaitForSingleObject(NVENC EOS)");
                            continue;
                        }
                    }
                    LockAndEmit(owner, tail);
                }
                if (asyncMode && eosEvent) {
                    WaitForSingleObject(eosEvent, 500);
                }
                break;
            }

            if (!hasItem) continue;

            // Ensure the next output ring slot is never overwritten while still in flight.
            if (asyncMode) {
                drainReadyAsync(false);
                while (true) {
                    size_t queuedCount = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        queuedCount = outQueue.size();
                    }
                    if (queuedCount < outputRingCount) break;
                    drainReadyAsync(true);
                }
            }

            // Lookup pre-registered D3D11 surface
            auto it = regMap.find(item.tex);
            if (it == regMap.end()) {
                if (videoProcessor) videoProcessor->ReleasePoolSlot(item.poolIndex);
                continue;
            }

            NV_ENC_MAP_INPUT_RESOURCE mapRes{};
            mapRes.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
            mapRes.registeredResource = it->second.handle;
            NVENCSTATUS st = fn.nvEncMapInputResource(session, &mapRes);
            if (st != NV_ENC_SUCCESS) {
                SetErr(owner, st, L"nvEncMapInputResource");
                if (videoProcessor) videoProcessor->ReleasePoolSlot(item.poolIndex);
                continue;
            }

            const size_t usedBufIdx = outWriteIdx;
            NV_ENC_OUTPUT_PTR outPtr = outBuffers[usedBufIdx];
            HANDLE outEv = asyncMode ? outEvents[usedBufIdx] : nullptr;
            if (outEv) {
                ResetEvent(outEv);
            }

            NV_ENC_PIC_PARAMS pic{};
            pic.version = NV_ENC_PIC_PARAMS_VER;
            pic.inputWidth = it->second.width;
            pic.inputHeight = it->second.height;
            pic.inputPitch = 0;
            pic.frameIdx = nextFrameIdx++;
            pic.inputBuffer = mapRes.mappedResource;
            pic.outputBitstream = outPtr;
            pic.completionEvent = outEv;
            pic.bufferFmt = mapRes.mappedBufferFmt;
            pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
            pic.inputTimeStamp = static_cast<uint64_t>(item.pts100ns);
            pic.inputDuration = static_cast<uint64_t>(item.duration100ns);
            if (roiMapActive && !roiQpDeltaMap.empty()) {
                pic.qpDeltaMap = roiQpDeltaMap.data();
                pic.qpDeltaMapSize = static_cast<uint32_t>(roiQpDeltaMap.size());
            }
            if (item.forceIdr) {
                pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            }

            st = fn.nvEncEncodePicture(session, &pic);

            if (asyncMode) {
                if (st == NV_ENC_SUCCESS || st == NV_ENC_ERR_NEED_MORE_INPUT) {
                    inFlightByPts[static_cast<uint64_t>(item.pts100ns)].push_back(
                        {mapRes.mappedResource, item.poolIndex, item.pts100ns});
                    outWriteIdx = (outWriteIdx + 1) % outputRingCount;
                    PendingOutput queued{};
                    queued.bitstream = outPtr;
                    queued.event = outEv;
                    queued.bufIndex = usedBufIdx;
                    queued.fallbackPts = item.pts100ns;
                    queued.duration = item.duration100ns;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        submittedPtsQueue.push_back(item.pts100ns);
                        outQueue.push_back(queued);
                    }
                    drainReadyAsync(false);
                    // Keep at least 1 pool slot free so VideoProcessor never stalls on E_PENDING.
                    while (true) {
                        size_t inFlightCount = 0;
                        size_t qCount = 0;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            qCount = outQueue.size();
                            for (const auto& kv : inFlightByPts) inFlightCount += kv.second.size();
                        }
                        if (qCount == 0 || inFlightCount + 1 < poolCapacity) break;
                        drainReadyAsync(true);
                    }
                } else {
                    fn.nvEncUnmapInputResource(session, mapRes.mappedResource);
                    if (videoProcessor) videoProcessor->ReleasePoolSlot(item.poolIndex);
                    SetErr(owner, st, L"nvEncEncodePicture");
                }
            } else if (st == NV_ENC_SUCCESS) {
                inFlightByPts[static_cast<uint64_t>(item.pts100ns)].push_back(
                    {mapRes.mappedResource, item.poolIndex, item.pts100ns});
                outWriteIdx = (outWriteIdx + 1) % outputRingCount;
                PendingOutput queued{};
                queued.bitstream = outPtr;
                queued.bufIndex = usedBufIdx;
                queued.fallbackPts = item.pts100ns;
                queued.duration = item.duration100ns;
                std::deque<PendingOutput> readyBatch;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    submittedPtsQueue.push_back(item.pts100ns);
                    outQueue.push_back(queued);
                    readyBatch.swap(outQueue);
                }
                while (!readyBatch.empty()) {
                    LockAndEmit(owner, readyBatch.front());
                    readyBatch.pop_front();
                }
            } else if (st == NV_ENC_ERR_NEED_MORE_INPUT) {
                inFlightByPts[static_cast<uint64_t>(item.pts100ns)].push_back(
                    {mapRes.mappedResource, item.poolIndex, item.pts100ns});
                outWriteIdx = (outWriteIdx + 1) % outputRingCount;
                PendingOutput queued{};
                queued.bitstream = outPtr;
                queued.bufIndex = usedBufIdx;
                queued.fallbackPts = item.pts100ns;
                queued.duration = item.duration100ns;
                std::lock_guard<std::mutex> lock(mutex);
                submittedPtsQueue.push_back(item.pts100ns);
                outQueue.push_back(queued);
            } else {
                fn.nvEncUnmapInputResource(session, mapRes.mappedResource);
                if (videoProcessor) videoProcessor->ReleasePoolSlot(item.poolIndex);
                SetErr(owner, st, L"nvEncEncodePicture");
            }
        }

        // Release any remaining mapped inputs & unsubmitted pool slots cleanly before exiting.
        ReleaseAllInFlightInputs();
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& left : inQueue) {
            if (videoProcessor) videoProcessor->ReleasePoolSlot(left.poolIndex);
        }
        inQueue.clear();
    }
};

NvencEncoder::NvencEncoder() : m_impl(std::make_unique<Impl>()) {}

NvencEncoder::~NvencEncoder() {
    Shutdown();
}

std::wstring NvencEncoder::LastErrorText() const {
    if (!m_impl) return {};
    std::lock_guard<std::mutex> lock(m_impl->errMutex);
    return m_impl->lastErrText;
}

HRESULT NvencEncoder::Initialize(
    ID3D11Device* device,
    VideoProcessor* videoProcessor,
    const EncoderConfig& config,
    PacketCallback onPacket) {
    Shutdown();

    if (!device || !videoProcessor || !onPacket) {
        return E_INVALIDARG;
    }

    auto& lib = GetNvencLib();
    if (!lib.EnsureLoaded()) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    const bool wantTenBit = (config.hdr10 || (config.tenBitSdr && config.codec != VideoCodec::H264)) &&
                            (videoProcessor->PoolDxgiFormat() == DXGI_FORMAT_P010);
    m_config = config;
    m_impl->device = device;
    m_impl->videoProcessor = videoProcessor;
    m_impl->onPacket = std::move(onPacket);
    m_impl->bufferFormat = wantTenBit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
    m_framesSubmitted.store(0, std::memory_order_release);
    m_framesEncoded.store(0, std::memory_order_release);
    m_lastError.store(S_OK, std::memory_order_release);
    m_forceIdr.store(false, std::memory_order_release);
    m_splitFrameActive = false;
    m_uhqActive = false;
    m_temporalFilterActive = false;
    m_roiActive = false;
    m_tenBitActive = false;
    m_actualBFrames = 0;
    m_impl->nextFrameIdx = 0;
    m_impl->roiQpDeltaMap.clear();
    m_impl->roiMapActive = false;

    m_effectiveBitrateKbps = (config.bitrateKbps > 0)
        ? config.bitrateKbps
        : ComputeDefaultBitrateKbps(config.codec, config.encWidth, config.encHeight, config.fpsNum, config.fpsDen);

    const double fps = (config.fpsDen > 0) ? (static_cast<double>(config.fpsNum) / config.fpsDen) : 60.0;
    m_impl->frameDur100ns = static_cast<int64_t>(std::llround((10000000.0 * config.fpsDen) / std::max(1u, config.fpsNum)));
    m_impl->submittedPtsQueue.clear();
    m_impl->lastDts = INT64_MIN;

    // 1. Open NVENC session bound to D3D11 device
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.device = device;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.apiVersion = NVENCAPI_VERSION;

    NVENCSTATUS st = lib.fn.nvEncOpenEncodeSessionEx(&openParams, &m_impl->session);
    if (st != NV_ENC_SUCCESS || !m_impl->session) {
        m_impl->SetErr(this, st, L"nvEncOpenEncodeSessionEx");
        Shutdown();
        return NvStatusToHr(st);
    }

    const GUID codecGuid = CodecToGuid(config.codec);
    const GUID presetGuid = PresetToGuid(config.preset);
    NV_ENC_TUNING_INFO tuning = TuningToNv(config.tuning);
    // NVENC UHQ tuning requires VBR/CBR rate-control; step down safely to HQ for ConstQP.
    if (config.rateControl == RateControlMode::QualityCqp && tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY) {
        tuning = NV_ENC_TUNING_INFO_HIGH_QUALITY;
    }
    const NvencCodecCaps caps = QueryCodecCaps(lib.fn, m_impl->session, codecGuid);

    // 2. Fetch preset defaults from driver
    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    st = lib.fn.nvEncGetEncodePresetConfigEx(m_impl->session, codecGuid, presetGuid, tuning, &presetCfg);
    if (st != NV_ENC_SUCCESS && tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY) {
        tuning = NV_ENC_TUNING_INFO_HIGH_QUALITY;
        st = lib.fn.nvEncGetEncodePresetConfigEx(m_impl->session, codecGuid, presetGuid, tuning, &presetCfg);
    }
    if (st != NV_ENC_SUCCESS) {
        m_impl->SetErr(this, st, L"nvEncGetEncodePresetConfigEx");
        Shutdown();
        return NvStatusToHr(st);
    }

    NV_ENC_CONFIG encCfg = presetCfg.presetCfg;
    encCfg.version = NV_ENC_CONFIG_VER;

    const uint32_t gopFrames = std::max(15u, static_cast<uint32_t>(std::lround(fps * std::max(1u, config.gopSeconds))));
    encCfg.gopLength = gopFrames;

    // Blackwell Temporal Filtering requires frameIntervalP >= 5 (at least 4 B-frames).
    uint32_t reqB = config.bFrames;
    const bool wantTf = config.temporalFilter && caps.supportsTemporalFilter && caps.maxBFrames >= 4;
    if (wantTf && reqB < 4) {
        reqB = 4;
    }
    const uint32_t desiredB = (reqB > 0 && caps.supportsBFrames)
        ? std::min<uint32_t>(reqB, static_cast<uint32_t>(caps.maxBFrames))
        : 0;
    encCfg.frameIntervalP = static_cast<int32_t>(desiredB + 1);
    m_actualBFrames = desiredB;

    const uint32_t maxLookahead = (desiredB < 31u) ? (31u - desiredB) : 0u;
    auto resolveLookaheadLevel = [&]() -> NV_ENC_LOOKAHEAD_LEVEL {
        if (caps.maxLookaheadLevel <= 0) return NV_ENC_LOOKAHEAD_LEVEL_0;
        if (config.lookaheadLevel == 15) return NV_ENC_LOOKAHEAD_LEVEL_AUTOSELECT;
        const uint32_t clamped = std::min<uint32_t>(config.lookaheadLevel, static_cast<uint32_t>(caps.maxLookaheadLevel));
        return static_cast<NV_ENC_LOOKAHEAD_LEVEL>(clamped);
    };

    // 3. Configure Rate Control (VBR-HQ / CQP / CBR) + AQ + Lookahead (up to 31-B + Level) + Multipass + ROI QP Map
    const uint32_t avgBps = m_effectiveBitrateKbps * 1000u;
    NV_ENC_MULTI_PASS mpMode = NV_ENC_MULTI_PASS_DISABLED;
    if (config.multiPass == NvencMultiPass::FullRes) {
        mpMode = NV_ENC_TWO_PASS_FULL_RESOLUTION;
    } else if (config.multiPass == NvencMultiPass::QuarterRes || config.multipassQuarter) {
        mpMode = (tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY || config.preset >= NvencPreset::P6)
            ? NV_ENC_TWO_PASS_FULL_RESOLUTION
            : NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
    } else if (tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY) {
        mpMode = NV_ENC_TWO_PASS_FULL_RESOLUTION;
    }

    if (config.rateControl == RateControlMode::QualityCqp) {
        const uint32_t qp = std::clamp(config.cqpQp, 12u, 40u);
        const uint32_t codecQp = (config.codec == VideoCodec::Av1) ? std::clamp(qp * 4u, 32u, 220u) : qp;
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        encCfg.rcParams.constQP = {codecQp, codecQp, codecQp};
        encCfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        encCfg.rcParams.enableLookahead = 0;
        encCfg.rcParams.enableAQ = 0;
        encCfg.rcParams.enableTemporalAQ = 0;
    } else if (config.rateControl == RateControlMode::Cbr) {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        encCfg.rcParams.averageBitRate = avgBps;
        encCfg.rcParams.maxBitRate = avgBps;
        encCfg.rcParams.vbvBufferSize = avgBps;
        encCfg.rcParams.vbvInitialDelay = avgBps;
        encCfg.rcParams.multiPass = mpMode;
        encCfg.rcParams.enableAQ = config.spatialAq ? 1 : 0;
        encCfg.rcParams.enableTemporalAQ = (config.temporalAq && caps.supportsTemporalAq) ? 1 : 0;
        encCfg.rcParams.enableLookahead = (config.lookaheadFrames > 0 && caps.supportsLookahead && maxLookahead > 0) ? 1 : 0;
        encCfg.rcParams.lookaheadDepth = encCfg.rcParams.enableLookahead ? static_cast<uint16_t>(std::min(config.lookaheadFrames, maxLookahead)) : 0;
        if (encCfg.rcParams.enableLookahead && caps.maxLookaheadLevel > 0) {
            encCfg.rcParams.lookaheadLevel = resolveLookaheadLevel();
        }
    } else {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        encCfg.rcParams.averageBitRate = avgBps;
        encCfg.rcParams.maxBitRate = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(avgBps) * 3 / 2, 240000000ULL));
        encCfg.rcParams.vbvBufferSize = encCfg.rcParams.maxBitRate * 2;
        encCfg.rcParams.vbvInitialDelay = encCfg.rcParams.maxBitRate;
        encCfg.rcParams.multiPass = mpMode;
        encCfg.rcParams.enableAQ = config.spatialAq ? 1 : 0;
        encCfg.rcParams.enableTemporalAQ = (config.temporalAq && caps.supportsTemporalAq) ? 1 : 0;
        encCfg.rcParams.enableLookahead = (config.lookaheadFrames > 0 && caps.supportsLookahead && maxLookahead > 0) ? 1 : 0;
        encCfg.rcParams.lookaheadDepth = encCfg.rcParams.enableLookahead ? static_cast<uint16_t>(std::min(config.lookaheadFrames, maxLookahead)) : 0;
        if (encCfg.rcParams.enableLookahead && caps.maxLookaheadLevel > 0) {
            encCfg.rcParams.lookaheadLevel = resolveLookaheadLevel();
        }
    }

    // Competitive Gaming ROI QP-Delta Map (Crosshair + HUD priority!)
    if (config.roiCompetitiveMode) {
        m_impl->roiQpDeltaMap = BuildCompetitiveRoiQpMap(config.codec, config.encWidth, config.encHeight);
        encCfg.rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
        m_impl->roiMapActive = true;
    } else {
        encCfg.rcParams.qpMapMode = NV_ENC_QP_MAP_DISABLED;
        m_impl->roiMapActive = false;
    }

    // 4. Codec-specific profiles, repeat headers, VUI / HDR10 / 10-bit SDR & Blackwell Temporal Filtering
    const NV_ENC_BFRAME_REF_MODE bRefMode = (desiredB >= 2 && caps.supportsBRef)
        ? NV_ENC_BFRAME_REF_MODE_MIDDLE
        : NV_ENC_BFRAME_REF_MODE_DISABLED;
    const NV_ENC_TEMPORAL_FILTER_LEVEL tfVal = (wantTf && encCfg.frameIntervalP >= 5)
        ? NV_ENC_TEMPORAL_FILTER_LEVEL_4
        : NV_ENC_TEMPORAL_FILTER_LEVEL_0;

    if (config.codec == VideoCodec::H264) {
        encCfg.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        auto& h = encCfg.encodeCodecConfig.h264Config;
        h.idrPeriod = gopFrames;
        h.repeatSPSPPS = 1;
        h.outputAUD = 0;
        h.chromaFormatIDC = 1;
        h.inputBitDepth = NV_ENC_BIT_DEPTH_8;
        h.outputBitDepth = NV_ENC_BIT_DEPTH_8;
        h.useBFramesAsRef = bRefMode;
        h.tfLevel = tfVal;
        h.h264VUIParameters.videoSignalTypePresentFlag = 1;
        h.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        h.h264VUIParameters.videoFullRangeFlag = 0;
        h.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        h.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        h.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        if (desiredB == 0) h.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
    } else if (config.codec == VideoCodec::Hevc) {
        const bool is10 = wantTenBit && caps.supports10Bit;
        m_tenBitActive = is10;
        encCfg.profileGUID = is10 ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
        auto& h = encCfg.encodeCodecConfig.hevcConfig;
        h.idrPeriod = gopFrames;
        h.repeatSPSPPS = 1;
        h.outputAUD = 0;
        h.chromaFormatIDC = 1;
        h.inputBitDepth = is10 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        h.outputBitDepth = is10 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        h.useBFramesAsRef = (desiredB >= 2 && caps.supportsBRef) ? NV_ENC_BFRAME_REF_MODE_MIDDLE : NV_ENC_BFRAME_REF_MODE_DISABLED;
        h.tfLevel = tfVal;
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        h.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        h.hevcVUIParameters.videoFullRangeFlag = 0;
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        if (config.hdr10 && is10) {
            h.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            h.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084;
            h.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
            h.outputMasteringDisplay = 0;
            h.outputMaxCll = 0;
        } else {
            h.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            h.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            h.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }
    } else {
        const bool is10 = wantTenBit && caps.supports10Bit;
        m_tenBitActive = is10;
        encCfg.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
        auto& a = encCfg.encodeCodecConfig.av1Config;
        a.idrPeriod = gopFrames;
        a.repeatSeqHdr = 1;
        a.chromaFormatIDC = 1;
        a.inputBitDepth = is10 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        a.outputBitDepth = is10 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        a.useBFramesAsRef = (desiredB >= 2 && caps.supportsBRef) ? NV_ENC_BFRAME_REF_MODE_MIDDLE : NV_ENC_BFRAME_REF_MODE_DISABLED;
        a.tfLevel = tfVal;
        a.colorRange = 0;
        a.chromaSamplePosition = 1; // horizontally collocated (left) — matches Compute Shader Type-0 siting!
        if (config.hdr10 && is10) {
            a.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            a.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084;
            a.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            a.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            a.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            a.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }
    }

    const bool asyncCap = QueryCap(lib.fn, m_impl->session, codecGuid, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) > 0;
    if (!asyncCap) {
        encCfg.rcParams.enableLookahead = 0;
        encCfg.rcParams.lookaheadDepth = 0;
    }

    NV_ENC_INITIALIZE_PARAMS init{};
    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = codecGuid;
    init.presetGUID = presetGuid;
    init.encodeWidth = config.encWidth;
    init.encodeHeight = config.encHeight;
    init.darWidth = config.encWidth;
    init.darHeight = config.encHeight;
    init.frameRateNum = config.fpsNum;
    init.frameRateDen = config.fpsDen;
    init.enablePTD = 1;
    init.enableEncodeAsync = asyncCap ? 1u : 0u;
    init.tuningInfo = tuning;
    init.encodeConfig = &encCfg;

    const bool highLoad = (static_cast<uint64_t>(config.encWidth) * config.encHeight * fps) >= (2560ULL * 1440ULL * 119ULL);
    int splitWays = 1;
    if (config.splitFrameAuto && config.codec != VideoCodec::H264 && caps.numEncoderEngines > 1 && highLoad) {
        if (caps.numEncoderEngines >= 3) {
            init.splitEncodeMode = NV_ENC_SPLIT_THREE_FORCED_MODE;
            splitWays = 3;
        } else {
            init.splitEncodeMode = NV_ENC_SPLIT_AUTO_FORCED_MODE;
            splitWays = 2;
        }
        m_splitFrameActive = true;
    } else {
        // Explicit DISABLE prevents driver auto-enabling split-frame when user turned it off!
        init.splitEncodeMode = NV_ENC_SPLIT_DISABLE_MODE;
    }

    st = lib.fn.nvEncInitializeEncoder(m_impl->session, &init);
    // Graceful retry 1: step down UHQ / TemporalFilter / ROI / Split3 -> HQ if driver rejects combination
    if (st != NV_ENC_SUCCESS) {
        if (init.tuningInfo == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY) {
            init.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
            if (encCfg.rcParams.multiPass == NV_ENC_TWO_PASS_FULL_RESOLUTION) {
                encCfg.rcParams.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
            }
        }
        if (config.codec == VideoCodec::Av1) encCfg.encodeCodecConfig.av1Config.tfLevel = NV_ENC_TEMPORAL_FILTER_LEVEL_0;
        else if (config.codec == VideoCodec::Hevc) encCfg.encodeCodecConfig.hevcConfig.tfLevel = NV_ENC_TEMPORAL_FILTER_LEVEL_0;
        else encCfg.encodeCodecConfig.h264Config.tfLevel = NV_ENC_TEMPORAL_FILTER_LEVEL_0;
        if (encCfg.rcParams.qpMapMode != NV_ENC_QP_MAP_DISABLED) {
            encCfg.rcParams.qpMapMode = NV_ENC_QP_MAP_DISABLED;
            m_impl->roiMapActive = false;
        }
        if (init.splitEncodeMode == NV_ENC_SPLIT_THREE_FORCED_MODE) {
            init.splitEncodeMode = NV_ENC_SPLIT_AUTO_FORCED_MODE;
            splitWays = 2;
        }
        st = lib.fn.nvEncInitializeEncoder(m_impl->session, &init);
    }
    // Graceful retry 2: disable lookahead/B-ref/split
    if (st != NV_ENC_SUCCESS) {
        init.splitEncodeMode = NV_ENC_SPLIT_DISABLE_MODE;
        m_splitFrameActive = false;
        splitWays = 1;
        encCfg.rcParams.enableLookahead = 0;
        encCfg.rcParams.lookaheadDepth = 0;
        encCfg.rcParams.lookaheadLevel = NV_ENC_LOOKAHEAD_LEVEL_0;
        if (config.codec == VideoCodec::Av1) encCfg.encodeCodecConfig.av1Config.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
        else if (config.codec == VideoCodec::Hevc) encCfg.encodeCodecConfig.hevcConfig.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
        else encCfg.encodeCodecConfig.h264Config.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
        st = lib.fn.nvEncInitializeEncoder(m_impl->session, &init);
    }
    if (st != NV_ENC_SUCCESS) {
        // Final retry with P-only no-AQ minimal config
        encCfg.frameIntervalP = 1;
        m_actualBFrames = 0;
        encCfg.rcParams.enableAQ = 0;
        encCfg.rcParams.enableTemporalAQ = 0;
        encCfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        st = lib.fn.nvEncInitializeEncoder(m_impl->session, &init);
    }
    if (st != NV_ENC_SUCCESS) {
        m_impl->SetErr(this, st, L"nvEncInitializeEncoder");
        Shutdown();
        return NvStatusToHr(st);
    }
    m_impl->asyncMode = (init.enableEncodeAsync != 0);
    m_impl->outWriteIdx = 0;
    m_uhqActive = (init.tuningInfo == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY);
    m_roiActive = m_impl->roiMapActive;
    m_temporalFilterActive = (config.codec == VideoCodec::Av1)
        ? (encCfg.encodeCodecConfig.av1Config.tfLevel != NV_ENC_TEMPORAL_FILTER_LEVEL_0)
        : (config.codec == VideoCodec::Hevc)
            ? (encCfg.encodeCodecConfig.hevcConfig.tfLevel != NV_ENC_TEMPORAL_FILTER_LEVEL_0)
            : (encCfg.encodeCodecConfig.h264Config.tfLevel != NV_ENC_TEMPORAL_FILTER_LEVEL_0);

    // 5. Ensure VideoProcessor pool can hold Lookahead + B-frames + async pipeline without stalling,
    // then pre-register all VideoProcessor D3D11 textures (zero-copy!).
    const size_t activeLa = encCfg.rcParams.enableLookahead ? encCfg.rcParams.lookaheadDepth : 0u;
    const size_t tfMargin = m_temporalFilterActive ? 6u : 0u;
    const size_t neededSlots = std::clamp<size_t>(activeLa + m_actualBFrames + tfMargin + 4u, VideoProcessor::kPoolSize, VideoProcessor::kMaxPoolSize);
    HRESULT poolHr = videoProcessor->EnsurePoolCapacity(neededSlots);
    if (FAILED(poolHr)) {
        Shutdown();
        return poolHr;
    }
    const size_t actualPoolSize = videoProcessor->PoolSize();
    m_impl->poolCapacity = actualPoolSize;
    m_impl->outputRingCount = std::clamp<size_t>(neededSlots, 4u, Impl::kOutputRingSize);
    m_impl->inFlightByPts.clear();

    for (size_t i = 0; i < actualPoolSize; ++i) {
        ID3D11Texture2D* tex = videoProcessor->GetPoolTexture(i);
        if (!tex) continue;
        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width = config.encWidth;
        reg.height = config.encHeight;
        reg.pitch = 0;
        reg.resourceToRegister = tex;
        reg.bufferFormat = m_impl->bufferFormat;
        reg.bufferUsage = NV_ENC_INPUT_IMAGE;
        st = lib.fn.nvEncRegisterResource(m_impl->session, &reg);
        if (st != NV_ENC_SUCCESS) {
            m_impl->SetErr(this, st, L"nvEncRegisterResource");
            Shutdown();
            return NvStatusToHr(st);
        }
        m_impl->regMap[tex] = {reg.registeredResource, config.encWidth, config.encHeight};
    }

    // 6. Create dynamically sized output bitstream ring (avoids pinning 64x ~8MB = ~538 MB RAM on RTX 50-series!)
    for (size_t i = 0; i < m_impl->outputRingCount; ++i) {
        NV_ENC_CREATE_BITSTREAM_BUFFER cb{};
        cb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        st = lib.fn.nvEncCreateBitstreamBuffer(m_impl->session, &cb);
        if (st != NV_ENC_SUCCESS) {
            m_impl->SetErr(this, st, L"nvEncCreateBitstreamBuffer");
            Shutdown();
            return NvStatusToHr(st);
        }
        m_impl->outBuffers[i] = cb.bitstreamBuffer;

        if (m_impl->asyncMode) {
            HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!h) {
                Shutdown();
                return E_OUTOFMEMORY;
            }
            NV_ENC_EVENT_PARAMS ev{};
            ev.version = NV_ENC_EVENT_PARAMS_VER;
            ev.completionEvent = h;
            st = lib.fn.nvEncRegisterAsyncEvent(m_impl->session, &ev);
            if (st != NV_ENC_SUCCESS) {
                CloseHandle(h);
                m_impl->SetErr(this, st, L"nvEncRegisterAsyncEvent");
                Shutdown();
                return NvStatusToHr(st);
            }
            m_impl->outEvents[i] = h;
            m_impl->outEventRegistered[i] = true;
        }
    }
    if (m_impl->asyncMode) {
        HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!h) {
            Shutdown();
            return E_OUTOFMEMORY;
        }
        NV_ENC_EVENT_PARAMS ev{};
        ev.version = NV_ENC_EVENT_PARAMS_VER;
        ev.completionEvent = h;
        st = lib.fn.nvEncRegisterAsyncEvent(m_impl->session, &ev);
        if (st != NV_ENC_SUCCESS) {
            CloseHandle(h);
            m_impl->SetErr(this, st, L"nvEncRegisterAsyncEvent");
            Shutdown();
            return NvStatusToHr(st);
        }
        m_impl->eosEvent = h;
        m_impl->eosEventRegistered = true;
        m_impl->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    // AV1-ISOBMFF stores temporal units in display order (DTS == PTS, CTO == 0).
    // For H.264/HEVC, dtsReorderFrames is the true DPB reorder delay (never lookaheadDepth!).
    if (config.codec == VideoCodec::Av1 || m_actualBFrames == 0) {
        m_impl->dtsReorderFrames = 0;
    } else {
        const bool bRefActive = (config.codec == VideoCodec::Hevc)
            ? (encCfg.encodeCodecConfig.hevcConfig.useBFramesAsRef != NV_ENC_BFRAME_REF_MODE_DISABLED)
            : (encCfg.encodeCodecConfig.h264Config.useBFramesAsRef != NV_ENC_BFRAME_REF_MODE_DISABLED);
        m_impl->dtsReorderFrames = bRefActive ? 2u : 1u;
    }
    m_impl->submittedPtsQueue.clear();
    m_impl->outQueue.clear();
    m_impl->lastDts = INT64_MIN;

    wchar_t sum[256];
    const wchar_t* bitTag = (config.hdr10 && m_tenBitActive) ? L" 10-bit HDR10" : (m_tenBitActive ? L" 10-bit SDR" : L"");
    const wchar_t* splitTag = !m_splitFrameActive ? L"" : (splitWays >= 3 ? L" Split3" : L" Split2");
    const wchar_t* passTag = (encCfg.rcParams.multiPass == NV_ENC_MULTI_PASS_DISABLED) ? L" 1P" : L" 2P";
    std::swprintf(sum, 256, L"NVENC %s %s%s%s%s B=%u%s%s%s%s",
        CodecToString(config.codec),
        PresetToString(config.preset),
        m_uhqActive ? L" UHQ" : L"",
        passTag,
        bitTag,
        m_actualBFrames,
        encCfg.rcParams.enableLookahead ? L" LA" : L"",
        m_temporalFilterActive ? L" TF" : L"",
        m_roiActive ? L" ROI" : L"",
        splitTag);
    m_summary = sum;

    m_impl->finishing = false;
    m_impl->abort = false;
    m_impl->running = true;
    m_impl->worker = std::thread(&Impl::WorkerLoop, m_impl.get(), this);
    return S_OK;
}

HRESULT NvencEncoder::SubmitGpuFrame(
    ID3D11Texture2D* tex,
    size_t poolIndex,
    int64_t pts100ns,
    int64_t duration100ns) {
    if (!tex || !m_impl || !m_impl->session) {
        if (m_impl && m_impl->videoProcessor) m_impl->videoProcessor->ReleasePoolSlot(poolIndex);
        return E_INVALIDARG;
    }

    const bool forceIdr = m_forceIdr.exchange(false, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (!m_impl->running || m_impl->finishing || m_impl->abort) {
            if (m_impl->videoProcessor) m_impl->videoProcessor->ReleasePoolSlot(poolIndex);
            return E_ABORT;
        }
        // Bound input queue to prevent runaway memory if GPU stalls.
        if (m_impl->inQueue.size() >= m_impl->poolCapacity) {
            if (m_impl->videoProcessor) m_impl->videoProcessor->ReleasePoolSlot(poolIndex);
            return E_PENDING;
        }
        m_impl->inQueue.push_back({tex, poolIndex, pts100ns, duration100ns, forceIdr});
    }
    m_framesSubmitted.fetch_add(1, std::memory_order_release);
    if (m_impl->wakeEvent) SetEvent(m_impl->wakeEvent);
    m_impl->cv.notify_one();
    return S_OK;
}

void NvencEncoder::Finish() {
    if (!m_impl || !m_impl->session) return;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (!m_impl->running) return;
        m_impl->finishing = true;
    }
    if (m_impl->wakeEvent) SetEvent(m_impl->wakeEvent);
    m_impl->cv.notify_all();
    if (m_impl->worker.joinable()) {
        m_impl->worker.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->running = false;
    }
}

void NvencEncoder::Shutdown() {
    if (!m_impl) return;
    Finish();

    auto& lib = GetNvencLib();
    if (m_impl->session && lib.loaded) {
        m_impl->ReleaseAllInFlightInputs();
        for (auto& kv : m_impl->regMap) {
            if (kv.second.handle) lib.fn.nvEncUnregisterResource(m_impl->session, kv.second.handle);
        }
        m_impl->regMap.clear();
        for (size_t i = 0; i < Impl::kOutputRingSize; ++i) {
            if (m_impl->outEventRegistered[i] && m_impl->outEvents[i]) {
                NV_ENC_EVENT_PARAMS ev{};
                ev.version = NV_ENC_EVENT_PARAMS_VER;
                ev.completionEvent = m_impl->outEvents[i];
                lib.fn.nvEncUnregisterAsyncEvent(m_impl->session, &ev);
                m_impl->outEventRegistered[i] = false;
            }
            if (m_impl->outBuffers[i]) {
                lib.fn.nvEncDestroyBitstreamBuffer(m_impl->session, m_impl->outBuffers[i]);
                m_impl->outBuffers[i] = nullptr;
            }
        }
        if (m_impl->eosEventRegistered && m_impl->eosEvent) {
            NV_ENC_EVENT_PARAMS ev{};
            ev.version = NV_ENC_EVENT_PARAMS_VER;
            ev.completionEvent = m_impl->eosEvent;
            lib.fn.nvEncUnregisterAsyncEvent(m_impl->session, &ev);
            m_impl->eosEventRegistered = false;
        }
        lib.fn.nvEncDestroyEncoder(m_impl->session);
        m_impl->session = nullptr;
    }
    for (size_t i = 0; i < Impl::kOutputRingSize; ++i) {
        if (m_impl->outEvents[i]) {
            CloseHandle(m_impl->outEvents[i]);
            m_impl->outEvents[i] = nullptr;
        }
        m_impl->outEventRegistered[i] = false;
    }
    if (m_impl->eosEvent) {
        CloseHandle(m_impl->eosEvent);
        m_impl->eosEvent = nullptr;
    }
    if (m_impl->wakeEvent) {
        CloseHandle(m_impl->wakeEvent);
        m_impl->wakeEvent = nullptr;
    }
    m_impl->eosEventRegistered = false;
    m_impl->asyncMode = false;
    m_impl->outputRingCount = 4;
    m_impl->outWriteIdx = 0;
    m_impl->outQueue.clear();
    m_impl->device.Reset();
    m_impl->videoProcessor = nullptr;
}

} // namespace zerocap
