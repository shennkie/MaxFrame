#include "clip_manager/discord_export.h"
#include "clip_manager/trimmer.h"
#include "core/dxgi_adapter.h"
#include "core/muxer_fmp4.h"
#include "core/nvdec_decoder.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

constexpr uint32_t kAudioRate = 48000;
constexpr uint16_t kAudioChannels = 2;
constexpr size_t kAacFrameSamples = 1024;
constexpr size_t kAacFrameInt16s = kAacFrameSamples * kAudioChannels;

class ExportAacEncoder {
public:
    HRESULT Initialize(uint32_t bitrateKbps, std::vector<uint8_t>& outAsc) {
        outAsc = {0x11, 0x90};
        const uint32_t clamped = std::clamp(bitrateKbps, 48u, 192u);
        const DWORD bytesPerSec = (clamped * 1000u) / 8u;

        MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Audio, MFAudioFormat_AAC};
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                               nullptr, &outInfo, &acts, &count);
        if (FAILED(hr) || !acts || count == 0) {
            if (acts) CoTaskMemFree(acts);
            return FAILED(hr) ? hr : MF_E_NOT_FOUND;
        }
        ComPtr<IMFActivate> chosen;
        chosen.Attach(acts[0]);
        for (UINT32 i = 1; i < count; ++i) acts[i]->Release();
        CoTaskMemFree(acts);

        hr = chosen->ActivateObject(IID_PPV_ARGS(&m_mft));
        if (FAILED(hr) || !m_mft) return FAILED(hr) ? hr : E_FAIL;

        ComPtr<IMFMediaType> outMt;
        MFCreateMediaType(&outMt);
        outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        outMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
        outMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
        outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytesPerSec);
        outMt->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        outMt->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

        hr = m_mft->SetOutputType(0, outMt.Get(), 0);
        if (FAILED(hr)) {
            outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 12000); // 96 kbps fallback (MS AAC MFT floor)
            hr = m_mft->SetOutputType(0, outMt.Get(), 0);
        }
        if (FAILED(hr)) return hr;

        ComPtr<IMFMediaType> inMt;
        MFCreateMediaType(&inMt);
        inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        inMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        inMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        inMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
        inMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
        inMt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kAudioChannels * 2);
        inMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioRate * kAudioChannels * 2);

        hr = m_mft->SetInputType(0, inMt.Get(), 0);
        if (FAILED(hr)) return hr;

        ComPtr<IMFMediaType> curOut;
        if (SUCCEEDED(m_mft->GetOutputCurrentType(0, &curOut)) && curOut) {
            UINT32 sz = 0;
            if (SUCCEEDED(curOut->GetBlobSize(MF_MT_USER_DATA, &sz)) && sz >= 14) {
                std::vector<uint8_t> blob(sz);
                if (SUCCEEDED(curOut->GetBlob(MF_MT_USER_DATA, blob.data(), sz, &sz)) && sz >= 14) {
                    outAsc.assign(blob.begin() + 12, blob.end());
                }
            }
        }

        MFT_OUTPUT_STREAM_INFO si{};
        if (SUCCEEDED(m_mft->GetOutputStreamInfo(0, &si))) {
            m_providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            if (si.cbSize > 0) m_outSize = std::max<DWORD>(si.cbSize, 4096);
        }

        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return S_OK;
    }

    template <typename EmitFn>
    void PushPcm(const int16_t* data, size_t int16Count, EmitFn&& emit) {
        if (!m_mft || !data || int16Count == 0) return;
        m_accum.insert(m_accum.end(), data, data + int16Count);
        size_t off = 0;
        while (off + kAacFrameInt16s <= m_accum.size()) {
            EncodeOne(m_accum.data() + off, emit);
            off += kAacFrameInt16s;
        }
        if (off > 0) m_accum.erase(m_accum.begin(), m_accum.begin() + static_cast<std::ptrdiff_t>(off));
    }

    template <typename EmitFn>
    void Finish(EmitFn&& emit) {
        if (!m_mft) return;
        if (!m_accum.empty()) {
            m_accum.resize(kAacFrameInt16s, 0);
            EncodeOne(m_accum.data(), emit);
            m_accum.clear();
        }
        // Pad 1 extra silent frame so trailing audio isn't clipped by AAC priming buffer.
        std::vector<int16_t> pad(kAacFrameInt16s, 0);
        EncodeOne(pad.data(), emit);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        Drain(emit);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        m_mft.Reset();
    }

private:
    template <typename EmitFn>
    void EncodeOne(const int16_t* frame, EmitFn&& emit) {
        constexpr DWORD kBytes = static_cast<DWORD>(kAacFrameInt16s * sizeof(int16_t));
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(kBytes, &buf))) return;
        BYTE* p = nullptr;
        if (FAILED(buf->Lock(&p, nullptr, nullptr)) || !p) return;
        std::memcpy(p, frame, kBytes);
        buf->Unlock();
        buf->SetCurrentLength(kBytes);

        ComPtr<IMFSample> smp;
        if (FAILED(MFCreateSample(&smp))) return;
        smp->AddBuffer(buf.Get());
        smp->SetSampleTime(static_cast<LONGLONG>((m_inSamples * 10000000ULL) / kAudioRate));
        smp->SetSampleDuration(static_cast<LONGLONG>((kAacFrameSamples * 10000000ULL) / kAudioRate));
        m_inSamples += kAacFrameSamples;

        HRESULT hr = m_mft->ProcessInput(0, smp.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            Drain(emit);
            hr = m_mft->ProcessInput(0, smp.Get(), 0);
        }
        if (SUCCEEDED(hr)) Drain(emit);
    }

    template <typename EmitFn>
    void Drain(EmitFn&& emit) {
        for (int i = 0; i < 32; ++i) {
            MFT_OUTPUT_DATA_BUFFER ob{};
            ComPtr<IMFSample> local;
            if (!m_providesSamples) {
                if (FAILED(MFCreateSample(&local))) break;
                ComPtr<IMFMediaBuffer> b;
                if (FAILED(MFCreateMemoryBuffer(m_outSize, &b))) break;
                local->AddBuffer(b.Get());
                ob.pSample = local.Get();
            }
            DWORD status = 0;
            HRESULT hr = m_mft->ProcessOutput(0, 1, &ob, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (ob.pEvents) ob.pEvents->Release();
                break;
            }
            if (SUCCEEDED(hr) && ob.pSample) {
                ComPtr<IMFMediaBuffer> c;
                if (SUCCEEDED(ob.pSample->ConvertToContiguousBuffer(&c)) && c) {
                    BYTE* p = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(c->Lock(&p, nullptr, &len))) {
                        if (p && len > 0) {
                            auto bytes = std::make_shared<std::vector<uint8_t>>(p, p + len);
                            c->Unlock();
                            emit(std::move(bytes));
                        } else {
                            c->Unlock();
                        }
                    }
                }
            }
            if (m_providesSamples && ob.pSample) ob.pSample->Release();
            if (ob.pEvents) ob.pEvents->Release();
            if (FAILED(hr)) break;
        }
    }

    ComPtr<IMFTransform> m_mft;
    std::vector<int16_t> m_accum;
    uint64_t m_inSamples = 0;
    bool m_providesSamples = false;
    DWORD m_outSize = 4096;
};

// Decodes & mixes first (or MasterMix) audio track from MP4 using built-in OS AAC decoder.
bool DecodeAndEncodeAudioTrack(
    const std::wstring& inputPath,
    double startSec,
    double endSec,
    uint32_t audioBitrateKbps,
    std::vector<uint8_t>& outAsc,
    std::vector<EncodedAudioPacket>& outPackets) {
    outPackets.clear();
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(inputPath.c_str(), nullptr, &reader)) || !reader) {
        return false;
    }
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
        return false;
    }

    ComPtr<IMFMediaType> pcmMt;
    MFCreateMediaType(&pcmMt);
    pcmMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pcmMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    pcmMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    pcmMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    pcmMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
    pcmMt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kAudioChannels * 2);
    pcmMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioRate * kAudioChannels * 2);
    if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, pcmMt.Get()))) {
        return false;
    }

    ExportAacEncoder aacEnc;
    if (FAILED(aacEnc.Initialize(audioBitrateKbps, outAsc))) {
        return false;
    }

    uint64_t outIdx = 0;
    auto emitPkt = [&](AudioPacketBytes&& bytes) {
        EncodedAudioPacket ap;
        ap.trackIndex = 0;
        ap.data = std::move(bytes);
        ap.sampleIndex = outIdx;
        ap.pts100ns = static_cast<int64_t>((outIdx * 10000000ULL) / kAudioRate);
        ap.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
        outIdx += kAacFrameSamples;
        outPackets.push_back(std::move(ap));
    };

    const int64_t start100 = static_cast<int64_t>(std::llround(std::max(0.0, startSec) * 10000000.0));
    const int64_t end100 = (endSec > 0.0) ? static_cast<int64_t>(std::llround(endSec * 10000000.0)) : INT64_MAX;

    if (start100 > 0) {
        PROPVARIANT pv{};
        pv.vt = VT_I8;
        pv.hVal.QuadPart = std::max<int64_t>(0, start100 - 1000000LL); // 100 ms pre-roll for clean AAC sync
        reader->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);
    }

    while (true) {
        DWORD sIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> smp;
        HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &sIdx, &flags, &ts, &smp);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (ts >= end100) break;
        if (!smp) continue;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(smp->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* p = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
            if (p && len >= 4) {
                const size_t totalFrames = len / 4; // stereo 16-bit
                const int64_t bufDur100 = static_cast<int64_t>((static_cast<uint64_t>(totalFrames) * 10000000ULL) / kAudioRate);
                const int64_t bufEnd100 = ts + bufDur100;
                if (bufEnd100 > start100 && ts < end100) {
                    size_t skipFrames = 0;
                    if (ts < start100) {
                        skipFrames = std::min(totalFrames, static_cast<size_t>(((start100 - ts) * kAudioRate) / 10000000LL));
                    }
                    size_t takeFrames = totalFrames - skipFrames;
                    if (bufEnd100 > end100) {
                        const size_t maxFrames = static_cast<size_t>(((end100 - std::max<int64_t>(ts, start100)) * kAudioRate) / 10000000LL);
                        takeFrames = std::min(takeFrames, maxFrames);
                    }
                    if (takeFrames > 0) {
                        const int16_t* pcm = reinterpret_cast<const int16_t*>(p) + skipFrames * 2;
                        aacEnc.PushPcm(pcm, takeFrames * 2, emitPkt);
                    }
                }
            }
            buf->Unlock();
        }
    }

    aacEnc.Finish(emitPkt);
    return !outPackets.empty();
}

} // namespace

DiscordExportPlan ComputeDiscordExportPlan(
    double durationSec,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t srcFpsNum,
    uint32_t srcFpsDen,
    bool hasAudio,
    bool inputIsHdr,
    VideoCodec codec,
    uint64_t targetBytes,
    bool verticalCrop9x16) {
    DiscordExportPlan p;
    p.durationSec = std::max(0.5, durationSec);
    p.srcWidth = srcWidth > 0 ? srcWidth : 1920;
    p.srcHeight = srcHeight > 0 ? srcHeight : 1080;
    p.codec = codec;
    p.inputIsHdr = inputIsHdr;
    p.verticalCrop9x16 = verticalCrop9x16;

    const double srcFps = (srcFpsDen > 0) ? (static_cast<double>(srcFpsNum) / srcFpsDen) : 60.0;
    // Account for ~2.5% fMP4 container overhead
    const double totalBudgetKbps = ((static_cast<double>(targetBytes) * 0.975) * 8.0) / (p.durationSec * 1000.0);

    // Gracefully scale audio down on very long clips so bitrate math never floors out.
    if (!hasAudio) {
        p.audioBitrateKbps = 0;
    } else if (totalBudgetKbps >= 800.0) {
        p.audioBitrateKbps = 128;
    } else if (totalBudgetKbps >= 320.0) {
        p.audioBitrateKbps = 96;
    } else {
        p.audioBitrateKbps = 96; // MS AAC MFT minimum at 48kHz stereo
    }

    const double videoKbps = std::max(80.0, totalBudgetKbps - p.audioBitrateKbps);
    p.videoBitrateKbps = static_cast<uint32_t>(std::floor(videoKbps));

    const double effMul = (codec == VideoCodec::Av1) ? 1.55 : (codec == VideoCodec::Hevc) ? 1.25 : 1.0;
    const double eqKbps = videoKbps * effMul;

    uint32_t maxH = 1080;
    uint32_t maxFps = 60;
    if (eqKbps >= 3200.0)      { maxH = 1080; maxFps = 60; }
    else if (eqKbps >= 1600.0) { maxH = 720;  maxFps = 60; }
    else if (eqKbps >= 900.0)  { maxH = 720;  maxFps = 30; }
    else if (eqKbps >= 450.0)  { maxH = 540;  maxFps = 30; }
    else                       { maxH = 360;  maxFps = 24; }

    if (verticalCrop9x16) {
        const uint32_t outH = std::min<uint32_t>(maxH, p.srcHeight);
        // Align vertical 9:16 width to mod-16 (e.g. 400x720, 608x1080) to eliminate H.264/HEVC macroblock padding waste!
        p.outHeight = std::max(256u, (outH + 7u) & ~7u);
        const uint32_t rawW = static_cast<uint32_t>(std::lround(p.outHeight * 9.0 / 16.0));
        p.outWidth = std::max(160u, ((rawW + 8u) / 16u) * 16u);
    } else {
        const uint32_t outH = std::min<uint32_t>(maxH, p.srcHeight);
        const double aspect = static_cast<double>(p.srcWidth) / std::max(1u, p.srcHeight);
        p.outHeight = std::max(128u, (outH + 1u) & ~1u);
        p.outWidth = std::max(160u, (static_cast<uint32_t>(std::lround(p.outHeight * aspect)) + 1u) & ~1u);
    }

    if (srcFps > 45.0 && maxFps >= 60) { p.fpsNum = 60; p.fpsDen = 1; }
    else if (srcFps > 26.0 && maxFps >= 30) { p.fpsNum = 30; p.fpsDen = 1; }
    else { p.fpsNum = 24; p.fpsDen = 1; }
    return p;
}

namespace {

std::wstring FormatMmSsW(double sec) {
    const int tot = std::max(0, static_cast<int>(std::floor(sec)));
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%02d:%02d", tot / 60, tot % 60);
    return buf;
}

} // namespace

DiscordFeasibility EvaluateDiscordExportFeasibility(
    double durationSec,
    bool hasAudio,
    double targetSizeMb) {
    DiscordFeasibility f;
    const double dur = std::max(0.5, durationSec);
    const double targetMb = std::clamp(targetSizeMb > 0.0 ? targetSizeMb : 9.95, 1.0, 500.0);
    const double hardBytes = targetMb * 1024.0 * 1024.0;
    const double usableBits = hardBytes * 0.94 * 0.975 * 8.0; // 6% safety margin + 2.5% MP4 overhead
    const double totalKbps = usableBits / (dur * 1000.0);
    const uint32_t audioKbps = !hasAudio ? 0u : (totalKbps >= 800.0 ? 128u : 96u);
    constexpr double kMinUsableVideoKbps = 110.0;
    const double videoKbps = totalKbps - static_cast<double>(audioKbps);

    f.estAudioKbps = audioKbps;
    f.estVideoKbps = (videoKbps > 0.0) ? static_cast<uint32_t>(std::floor(videoKbps)) : 0u;
    f.maxFitSeconds = usableBits / ((static_cast<double>(hasAudio ? 96u : 0u) + kMinUsableVideoKbps) * 1000.0);

    if (videoKbps < kMinUsableVideoKbps) {
        f.canFit = false;
        wchar_t msg[320]{};
        std::swprintf(msg, 320,
            L"Clip (%s) is too long to fit under %.2f MB (max ~%s%s). Trim a 15-90s highlight with Trim Range enabled, or choose a larger size.",
            FormatMmSsW(dur).c_str(), targetMb, FormatMmSsW(f.maxFitSeconds).c_str(),
            hasAudio ? L" with audio" : L"");
        f.reason = msg;
    } else {
        f.canFit = true;
    }
    return f;
}

DiscordExportResult ExportForDiscord(const DiscordExportOptions& options) {
    DiscordExportResult res;

    // 1. Demux video track using pure C++20 MP4 parser (bypasses OS HEVC Store Extension completely!).
    DemuxedVideoTrack dvt;
    std::wstring err;
    if (!DemuxMp4VideoTrack(options.inputPath, dvt, err)) {
        res.error = err;
        return res;
    }

    const double startSec = std::max(0.0, options.startSec);
    const double endSec = (options.endSec > startSec) ? std::min(options.endSec, dvt.durationSec) : dvt.durationSec;
    const double clipDur = std::max(0.5, endSec - startSec);

    const double targetMb = std::clamp(options.targetSizeMb > 0.0 ? options.targetSizeMb : 9.95, 1.0, 500.0);
    const uint64_t hardLimitBytes = static_cast<uint64_t>(targetMb * 1024.0 * 1024.0);
    const uint64_t planTargetBytes = static_cast<uint64_t>(static_cast<double>(hardLimitBytes) * 0.94);

    // 1b. Upfront fast rejection if even video-only cannot physically fit under targetMb!
    {
        const auto vidOnlyCheck = EvaluateDiscordExportFeasibility(clipDur, false, targetMb);
        if (!vidOnlyCheck.canFit) {
            res.error = vidOnlyCheck.reason;
            return res;
        }
    }

    // 2. Pre-encode audio once and perform exact upfront feasibility check BEFORE spinning up NVDEC/NVENC!
    std::vector<uint8_t> audioAsc;
    std::vector<EncodedAudioPacket> audioPkts;
    const uint32_t probeAudioBps = (((static_cast<double>(planTargetBytes) * 0.975) * 8.0) / (clipDur * 1000.0) >= 800.0) ? 128 : 96;
    const bool hasAudio = DecodeAndEncodeAudioTrack(options.inputPath, startSec, endSec, probeAudioBps, audioAsc, audioPkts);

    uint64_t actualAudioBytes = 0;
    for (const auto& ap : audioPkts) {
        if (ap.data) actualAudioBytes += ap.data->size();
    }

    {
        const auto fullCheck = EvaluateDiscordExportFeasibility(clipDur, hasAudio, targetMb);
        const uint64_t containerOverhead = static_cast<uint64_t>(static_cast<double>(hardLimitBytes) * 0.025) + 65536ULL;
        const uint64_t minVideoBytes = static_cast<uint64_t>((100.0 * 1000.0 / 8.0) * clipDur);
        if (!fullCheck.canFit || (actualAudioBytes + containerOverhead + minVideoBytes > hardLimitBytes)) {
            res.error = !fullCheck.reason.empty()
                ? fullCheck.reason
                : (L"Clip (" + FormatMmSsW(clipDur) + L") exceeds the " + std::to_wstring(static_cast<int>(std::lround(targetMb))) +
                   L" MB budget even at minimum bitrate. Trim a 15-90s highlight with Trim Range enabled, or pick a larger target size.");
            return res;
        }
    }

    // 3. Bind strictly to NVIDIA GPU.
    const auto adapters = EnumerateAdapters();
    const int nvIdx = FindPrimaryNvidiaAdapter(adapters);
    if (nvIdx < 0) {
        res.error = L"No NVIDIA GPU adapter (0x10DE) found for hardware export.";
        return res;
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(CreateD3D11DeviceForAdapter(adapters[nvIdx], device, context))) {
        res.error = L"Failed to create NVIDIA D3D11 device.";
        return res;
    }

    const auto nvProbe = ProbeNvidiaEncoders(device.Get());
    if (!nvProbe.driverLoaded) {
        res.error = nvProbe.error;
        return res;
    }

    // Default Discord export codec to H.264 High Profile for 100% universal inline playback!
    VideoCodec chosenCodec = VideoCodec::H264;
    if (options.codecOpt == L"av1" && nvProbe.av1.supported) chosenCodec = VideoCodec::Av1;
    else if (options.codecOpt == L"hevc" && nvProbe.hevc.supported) chosenCodec = VideoCodec::Hevc;
    else if (options.codecOpt == L"h264" || options.codecOpt == L"auto" || options.codecOpt.empty()) chosenCodec = VideoCodec::H264;

    DiscordExportPlan plan = ComputeDiscordExportPlan(
        clipDur, dvt.width, dvt.height, dvt.fpsNum, dvt.fpsDen,
        hasAudio, dvt.isHdr10, chosenCodec, planTargetBytes, options.verticalCrop9x16);
    res.plan = plan;
    res.encoderName = L"NVENC " + std::wstring(CodecToString(chosenCodec));

    CropRectUv cropUv;
    const CropRectUv* cropPtr = nullptr;
    if (options.verticalCrop9x16 && dvt.width > 0 && dvt.height > 0) {
        const double targetAspect = 9.0 / 16.0;
        const double srcAspect = static_cast<double>(dvt.width) / static_cast<double>(dvt.height);
        if (srcAspect > targetAspect) {
            const float keepW = static_cast<float>(targetAspect / srcAspect);
            cropUv.u0 = (1.0f - keepW) * 0.5f;
            cropUv.u1 = cropUv.u0 + keepW;
            cropPtr = &cropUv;
        }
    }

    // 4. Open input file handle for raw compressed sample reading.
    HANDLE inFile = CreateFileW(options.inputPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (inFile == INVALID_HANDLE_VALUE) {
        res.error = L"Failed to open input clip for demuxing.";
        return res;
    }

    const uint64_t baseDts = dvt.samples.front().dts;
    // Anchor presentation timestamps to the true minimum PTS (dts + cto) of the leading GOP
    // so B-frame reorder offsets (e.g. +2000 ticks) NEVER create +2 ghost duplicate frames at t=0!
    int64_t minLeadPtsTicks = INT64_MAX;
    const size_t scanN = std::min<size_t>(dvt.samples.size(), 16);
    for (size_t i = 0; i < scanN; ++i) {
        const int64_t relPts = static_cast<int64_t>(dvt.samples[i].dts - baseDts) + static_cast<int64_t>(dvt.samples[i].cto);
        if (relPts < minLeadPtsTicks) minLeadPtsTicks = relPts;
    }
    if (minLeadPtsTicks == INT64_MAX) minLeadPtsTicks = 0;

    const double targetFps = static_cast<double>(plan.fpsNum) / std::max(1u, plan.fpsDen);
    const int64_t frameDur100 = static_cast<int64_t>(std::llround(10000000.0 / targetFps));
    const std::wstring tmpOut = options.outputPath + L".tmp";

    // Locate starting keyframe <= startSec so NVDEC decodes cleanly from start of GOP.
    size_t decodeStartIdx = 0;
    const uint64_t reqStartTicks = baseDts + static_cast<uint64_t>(std::llround(startSec * dvt.timescale));
    for (size_t i = 0; i < dvt.samples.size(); ++i) {
        if (dvt.samples[i].isKey && dvt.samples[i].dts <= reqStartTicks) decodeStartIdx = i;
        if (dvt.samples[i].dts > reqStartTicks) break;
    }

    uint32_t currentVideoKbps = plan.videoBitrateKbps;
    bool fitOk = false;

    for (uint32_t pass = 1; pass <= 3; ++pass) {
        if (options.cancelFlag && options.cancelFlag->load(std::memory_order_acquire)) {
            res.error = L"Export cancelled";
            break;
        }
        res.passesUsed = pass;
        res.plan.videoBitrateKbps = currentVideoKbps;

        VideoProcessor vp;
        if (FAILED(vp.InitializeEx(device.Get(), context.Get(), dvt.width, dvt.height,
                                   plan.outWidth, plan.outHeight, plan.fpsNum, plan.fpsDen,
                                   VideoOutputFormat::Nv12))) {
            res.error = L"Failed to initialize GPU scaling/tone-map pipeline.";
            break;
        }

        std::vector<AudioTrackConfig> aCfgs;
        if (hasAudio) {
            aCfgs.push_back({"Audio", kAudioRate, kAudioChannels, plan.audioBitrateKbps * 1000u, 1024, audioAsc});
        }

        MuxerFmp4 mux;
        mux.SetBatchWriteMode(true);
        if (!mux.Open(tmpOut, chosenCodec, plan.outWidth, plan.outHeight, plan.fpsNum, plan.fpsDen, 2.0, aCfgs, false)) {
            vp.Shutdown();
            res.error = L"Failed to open temporary export output file.";
            break;
        }

        EncoderConfig ec;
        ec.codec = chosenCodec;
        ec.srcWidth = plan.outWidth; ec.srcHeight = plan.outHeight;
        ec.encWidth = vp.EncodedWidth(); ec.encHeight = vp.EncodedHeight();
        ec.fpsNum = plan.fpsNum; ec.fpsDen = plan.fpsDen;
        ec.bitrateKbps = currentVideoKbps;
        ec.rateControl = RateControlMode::PeakConstrainedVbr;
        ec.preset = NvencPreset::P5;
        ec.gopSeconds = 2;
        ec.bFrames = 2;
        ec.hdr10 = false;

        NvencEncoder enc;
        if (FAILED(enc.Initialize(device.Get(), &vp, ec, [&](EncodedPacket&& pkt) { mux.WritePacket(pkt); }))) {
            mux.Finalize();
            DeleteFileW(tmpOut.c_str());
            vp.Shutdown();
            res.error = L"NVENC init failed: " + enc.LastErrorText();
            break;
        }

        // Write pre-encoded audio once header is written, interleaved as frames finish.
        size_t nextAudioIdx = 0;
        uint64_t outFrameIdx = 0;
        bool aborted = false;

        auto flushAudioUpTo = [&](int64_t videoPts100) {
            if (!mux.HeaderWritten()) return;
            while (nextAudioIdx < audioPkts.size() && audioPkts[nextAudioIdx].pts100ns <= videoPts100) {
                mux.WriteAudioPacket(audioPkts[nextAudioIdx++]);
            }
        };

        auto submitFrameToNvenc = [&](const DecodedGpuFrame& gf, int64_t outPts100) {
            ComPtr<ID3D11Texture2D> nv12;
            size_t slot = 0;
            const HdrInputSpace inSp = gf.isP010
                ? (gf.isHdr10 ? HdrInputSpace::Hdr10PqP010 : HdrInputSpace::SdrBt709P010)
                : HdrInputSpace::SdrNv12;
            const ToneMapMode tm = gf.isHdr10 ? options.toneMap : ToneMapMode::None;
            const ULONGLONG waitStart = GetTickCount64();
            HRESULT hr = E_PENDING;
            while ((hr = vp.ConvertTexture(gf.texture, 0, inSp, tm, 200.0f, 1000.0f, &nv12, &slot,
                                           cropPtr, gf.width, gf.height, gf.uvTexture)) == E_PENDING) {
                if (FAILED(enc.LastError()) || (GetTickCount64() - waitStart) > 5000) {
                    aborted = true;
                    return;
                }
                Sleep(2);
            }
            if (SUCCEEDED(hr) && nv12) {
                enc.SubmitGpuFrame(nv12.Get(), slot, outPts100, frameDur100);
                flushAudioUpTo(outPts100);
            }
        };

        NvdecDecoder dec;
        const HRESULT decHr = dec.Open(
            device.Get(), context.Get(), dvt.codec, dvt.width, dvt.height, dvt.is10Bit, dvt.isHdr10,
            dvt.extradataAnnexBOrObu,
            [&](const DecodedGpuFrame& gf) {
                if (aborted || (options.cancelFlag && options.cancelFlag->load(std::memory_order_acquire))) return;
                const double relSec = static_cast<double>(gf.pts100ns) / 10000000.0 - startSec;
                if (relSec < -0.02 || relSec > clipDur + 0.05) return;

                // Exact CFR pacing WITH VFR frame duplication (never speeds up variable-FPS clips!).
                const double targetNextSec = static_cast<double>(outFrameIdx) / targetFps;
                if (relSec + (0.45 / targetFps) < targetNextSec) {
                    return; // drop excess high-FPS frame
                }
                const uint64_t emitUntil = static_cast<uint64_t>(std::max<double>(static_cast<double>(outFrameIdx + 1), std::floor(relSec * targetFps) + 1.0));
                const uint64_t cappedUntil = std::min<uint64_t>(emitUntil, outFrameIdx + static_cast<uint64_t>(std::max(10.0, targetFps * 10.0))); // supports multi-second VRR load stalls!
                while (outFrameIdx < cappedUntil && !aborted) {
                    submitFrameToNvenc(gf, static_cast<int64_t>(outFrameIdx) * frameDur100);
                    ++outFrameIdx;
                }
            });

        if (FAILED(decHr)) {
            enc.Shutdown();
            mux.Finalize();
            DeleteFileW(tmpOut.c_str());
            vp.Shutdown();
            res.error = L"Hardware decoder failed to open input codec.";
            break;
        }
        res.decoderName = dec.BackendName();

        std::vector<uint8_t> raw, ab;
        const uint64_t endTicks = baseDts + static_cast<uint64_t>(std::llround(endSec * dvt.timescale));
        size_t decodeEndIdx = decodeStartIdx;
        while (decodeEndIdx < dvt.samples.size() && dvt.samples[decodeEndIdx].dts <= endTicks + dvt.timescale) {
            ++decodeEndIdx;
        }
        const size_t totalRangeSamples = std::max<size_t>(1, decodeEndIdx - decodeStartIdx);
        for (size_t i = decodeStartIdx; i < decodeEndIdx && !aborted; ++i) {
            if (options.cancelFlag && options.cancelFlag->load(std::memory_order_acquire)) {
                aborted = true;
                res.error = L"Export cancelled";
                break;
            }
            const auto& ds = dvt.samples[i];
            raw.resize(ds.size);
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(ds.fileOffset);
            DWORD rd = 0;
            if (!SetFilePointerEx(inFile, li, nullptr, FILE_BEGIN) || !ReadFile(inFile, raw.data(), ds.size, &rd, nullptr) || rd != ds.size) {
                continue;
            }
            if (ConvertLengthPrefixedSampleToAnnexB(dvt.codec, raw.data(), raw.size(), dvt.nalLengthSize,
                                                    dvt.extradataAnnexBOrObu, ds.isKey, ab)) {
                const int64_t relPtsTicks = (static_cast<int64_t>(ds.dts - baseDts) + static_cast<int64_t>(ds.cto)) - minLeadPtsTicks;
                const int64_t pts100 = static_cast<int64_t>((static_cast<double>(relPtsTicks) * 10000000.0) / dvt.timescale);
                dec.DecodePacket(ab.data(), ab.size(), pts100);
            }
            if ((options.onProgress || options.onProgressEx) && (i % 15 == 0)) {
                const double frac = static_cast<double>(i - decodeStartIdx) / static_cast<double>(totalRangeSamples);
                const int pct = std::clamp(static_cast<int>(frac * 95.0), 0, 95);
                if (options.onProgressEx) options.onProgressEx(pct, pass, 3u);
                else if (options.onProgress) options.onProgress(pct);
            }
        }
        if (!aborted) dec.Flush();
        dec.Close();
        enc.Finish();
        enc.Shutdown();

        // Drain any trailing audio packets
        while (mux.HeaderWritten() && nextAudioIdx < audioPkts.size()) {
            mux.WriteAudioPacket(audioPkts[nextAudioIdx++]);
        }

        const bool muxOk = mux.Finalize() && !mux.HasWriteError();
        res.framesEncoded = mux.FramesWritten();
        res.audioPacketsEncoded = hasAudio ? mux.AudioPacketsWritten(0) : 0;
        vp.Shutdown();

        if (aborted || !muxOk || res.framesEncoded == 0) {
            DeleteFileW(tmpOut.c_str());
            if (res.error.empty()) res.error = L"Transcode failed during NVDEC/NVENC pass.";
            break;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        uint64_t outBytes = 0;
        if (GetFileAttributesExW(tmpOut.c_str(), GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER u{};
            u.LowPart = fad.nFileSizeLow; u.HighPart = fad.nFileSizeHigh;
            outBytes = u.QuadPart;
        }
        res.outputBytes = outBytes;

        if (outBytes <= hardLimitBytes) {
            fitOk = true;
            break;
        }

        // Corrective bitrate scaling using true video-only remaining budget (never loops at a fixed floor!).
        const uint64_t overheadEst = static_cast<uint64_t>(static_cast<double>(hardLimitBytes) * 0.025) + 32768ULL;
        const uint64_t remVideoBudget = (hardLimitBytes > actualAudioBytes + overheadEst)
            ? (hardLimitBytes - actualAudioBytes - overheadEst) : 0ULL;
        const uint64_t videoOutBytes = (outBytes > actualAudioBytes) ? (outBytes - actualAudioBytes) : outBytes;
        if (remVideoBudget == 0 || videoOutBytes == 0) {
            res.error = L"Clip audio + container overhead exceeds target size limit; trim a shorter highlight or raise the target size.";
            break;
        }
        const double ratio = static_cast<double>(remVideoBudget) / static_cast<double>(videoOutBytes);
        const uint32_t nextVideoKbps = static_cast<uint32_t>(std::floor(static_cast<double>(currentVideoKbps) * std::min(0.92, ratio * 0.90)));
        if (nextVideoKbps < 80u || nextVideoKbps >= currentVideoKbps) {
            res.error = L"Clip cannot fit cleanly under the target size without unacceptable bitrate; trim to a shorter highlight or pick a larger size.";
            break;
        }
        currentVideoKbps = nextVideoKbps;
    }

    CloseHandle(inFile);

    if (fitOk) {
        if (!MoveFileExW(tmpOut.c_str(), options.outputPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmpOut.c_str());
            res.error = L"Failed to move finished export file.";
            return res;
        }
        if (options.onProgressEx) options.onProgressEx(100, res.passesUsed, 3u);
        else if (options.onProgress) options.onProgress(100);
        res.ok = true;
    } else {
        DeleteFileW(tmpOut.c_str());
        if (res.error.empty()) {
            res.error = L"Could not fit clip under target size limit after 3 passes.";
        }
    }
    return res;
}

} // namespace zerocap
