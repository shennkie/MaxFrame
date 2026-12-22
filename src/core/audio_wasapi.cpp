#include "core/audio_wasapi.h"
#include "core/audio_resampler.h"
#include "core/flac_encoder.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <propvarutil.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

constexpr uint32_t kTargetSampleRate = 48000;
constexpr uint16_t kTargetChannels = 2;
constexpr size_t kAacFrameSamples = 1024;
constexpr size_t kAacFrameInt16s = kAacFrameSamples * kTargetChannels;
constexpr size_t kMaxTracks = 6;

// PKEY_Device_FriendlyName without requiring propkey.lib link.
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}},
    14
};

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT & PCM GUIDs.
constexpr GUID kSubTypeIeeeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kSubTypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring GetDeviceFriendlyName(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) {
        return L"(Unknown Audio Device)";
    }
    PROPVARIANT var{};
    PropVariantInit(&var);
    std::wstring name = L"(Unnamed Audio Device)";
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        name = var.pwszVal;
    }
    PropVariantClear(&var);
    return name;
}

std::wstring GetAttrString(IMFAttributes* attrs, const GUID& key) {
    if (!attrs) {
        return {};
    }
    UINT32 len = 0;
    if (FAILED(attrs->GetStringLength(key, &len)) || len == 0) {
        return {};
    }
    std::wstring val(len + 1, L'\0');
    if (SUCCEEDED(attrs->GetString(key, val.data(), len + 1, &len))) {
        val.resize(len);
        return val;
    }
    return {};
}

// Completion handler MUST implement IAgileObject for MTA ActivateAudioInterfaceAsync.
class ActivationCompletionHandler final
    : public IActivateAudioInterfaceCompletionHandler
    , public IAgileObject {
public:
    ActivationCompletionHandler() {
        m_doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~ActivationCompletionHandler() {
        if (m_doneEvent) {
            CloseHandle(m_doneEvent);
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ++m_refCount;
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG ref = --m_refCount;
        if (ref == 0) {
            delete this;
        }
        return ref;
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        if (operation) {
            HRESULT actHr = E_FAIL;
            ComPtr<IUnknown> unk;
            HRESULT hr = operation->GetActivateResult(&actHr, &unk);
            if (SUCCEEDED(hr) && SUCCEEDED(actHr) && unk) {
                m_hr = S_OK;
                m_activated = unk;
            } else {
                m_hr = FAILED(actHr) ? actHr : hr;
            }
        }
        if (m_doneEvent) {
            SetEvent(m_doneEvent);
        }
        return S_OK;
    }

    HRESULT Wait(DWORD timeoutMs, ComPtr<IUnknown>& outObj) const {
        if (!m_doneEvent) {
            return E_FAIL;
        }
        const DWORD w = WaitForSingleObject(m_doneEvent, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        outObj = m_activated;
        return m_hr;
    }

private:
    std::atomic<ULONG> m_refCount{1};
    HANDLE m_doneEvent = nullptr;
    HRESULT m_hr = E_FAIL;
    ComPtr<IUnknown> m_activated;
};

// Lightweight OS-in-box Media Foundation AAC-LC encoder (48 kHz, 16-bit stereo -> raw AAC frames).
class AacEncoderMft {
public:
    HRESULT Initialize(uint32_t targetBitrateBps, std::vector<uint8_t>& outAudioSpecificConfig, uint32_t& outActualBitrateBps) {
        outAudioSpecificConfig = {0x11, 0x90};
        const uint32_t reqBps = std::clamp(targetBitrateBps > 0 ? targetBitrateBps : 192000u, 96000u, 320000u);
        outActualBitrateBps = reqBps;

        MFT_REGISTER_TYPE_INFO outInfo{};
        outInfo.guidMajorType = MFMediaType_Audio;
        outInfo.guidSubtype = MFAudioFormat_AAC;

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_AUDIO_ENCODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            nullptr, &outInfo, &activates, &count);
        if (FAILED(hr) || !activates || count == 0) {
            if (activates) CoTaskMemFree(activates);
            return FAILED(hr) ? hr : MF_E_NOT_FOUND;
        }

        hr = E_FAIL;
        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<IMFActivate> cand;
            cand.Attach(activates[i]);
            if (SUCCEEDED(hr)) continue;
            if (SUCCEEDED(cand->ActivateObject(IID_PPV_ARGS(&m_transform))) && m_transform) {
                hr = S_OK;
            }
        }
        CoTaskMemFree(activates);
        if (FAILED(hr) || !m_transform) return FAILED(hr) ? hr : E_FAIL;

        ComPtr<IMFMediaType> outType;
        hr = MFCreateMediaType(&outType);
        if (FAILED(hr)) return hr;
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kTargetSampleRate);
        outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kTargetChannels);
        outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, reqBps / 8);
        outType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        outType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

        hr = m_transform->SetOutputType(0, outType.Get(), 0);
        if (FAILED(hr)) {
            outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
            outActualBitrateBps = 192000;
            hr = m_transform->SetOutputType(0, outType.Get(), 0);
        }
        if (FAILED(hr)) {
            outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
            outActualBitrateBps = 128000;
            hr = m_transform->SetOutputType(0, outType.Get(), 0);
        }
        if (FAILED(hr)) return hr;

        ComPtr<IMFMediaType> inType;
        hr = MFCreateMediaType(&inType);
        if (FAILED(hr)) return hr;
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kTargetSampleRate);
        inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kTargetChannels);
        inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kTargetChannels * 2);
        inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kTargetSampleRate * kTargetChannels * 2);

        hr = m_transform->SetInputType(0, inType.Get(), 0);
        if (FAILED(hr)) return hr;

        ComPtr<IMFMediaType> curOut;
        if (SUCCEEDED(m_transform->GetOutputCurrentType(0, &curOut)) && curOut) {
            UINT32 blobSize = 0;
            if (SUCCEEDED(curOut->GetBlobSize(MF_MT_USER_DATA, &blobSize)) && blobSize >= 14) {
                std::vector<uint8_t> blob(blobSize);
                if (SUCCEEDED(curOut->GetBlob(MF_MT_USER_DATA, blob.data(), blobSize, &blobSize)) && blobSize >= 14) {
                    outAudioSpecificConfig.assign(blob.begin() + 12, blob.end());
                }
            }
        }

        MFT_OUTPUT_STREAM_INFO sInfo{};
        if (SUCCEEDED(m_transform->GetOutputStreamInfo(0, &sInfo))) {
            m_providesSamples = (sInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            if (sInfo.cbSize > 0) m_outBufSize = std::max<DWORD>(sInfo.cbSize, 4096);
        }

        // Pre-allocate pooled input/output samples (zero per-frame COM alloc on Pro Audio thread!).
        constexpr DWORD kInBytes = static_cast<DWORD>(kAacFrameInt16s * sizeof(int16_t));
        if (SUCCEEDED(MFCreateSample(&m_inSample)) && SUCCEEDED(MFCreateMemoryBuffer(kInBytes, &m_inBuf))) {
            m_inSample->AddBuffer(m_inBuf.Get());
        }
        if (!m_providesSamples) {
            if (SUCCEEDED(MFCreateSample(&m_outSample)) && SUCCEEDED(MFCreateMemoryBuffer(m_outBufSize, &m_outBuf))) {
                m_outSample->AddBuffer(m_outBuf.Get());
            }
        }

        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return S_OK;
    }

    template <typename EmitFn>
    void EncodeFrame1024(const int16_t* pcmStereo1024, uint64_t sampleIndex, EmitFn&& emit) {
        if (!m_transform || !pcmStereo1024 || !m_inSample || !m_inBuf) return;
        constexpr DWORD kBytes = static_cast<DWORD>(kAacFrameInt16s * sizeof(int16_t));
        BYTE* dst = nullptr;
        if (FAILED(m_inBuf->Lock(&dst, nullptr, nullptr)) || !dst) return;
        std::memcpy(dst, pcmStereo1024, kBytes);
        m_inBuf->Unlock();
        m_inBuf->SetCurrentLength(kBytes);

        const LONGLONG pts = static_cast<LONGLONG>((sampleIndex * 10000000ULL) / kTargetSampleRate);
        const LONGLONG dur = static_cast<LONGLONG>((kAacFrameSamples * 10000000ULL) / kTargetSampleRate);
        m_inSample->SetSampleTime(pts);
        m_inSample->SetSampleDuration(dur);

        HRESULT hr = m_transform->ProcessInput(0, m_inSample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            DrainOutputs(emit);
            hr = m_transform->ProcessInput(0, m_inSample.Get(), 0);
        }
        if (SUCCEEDED(hr)) {
            DrainOutputs(emit);
        }
    }

    template <typename EmitFn>
    void Drain(EmitFn&& emit) {
        if (!m_transform) return;
        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        DrainOutputs(emit);
        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }

    void Reset() {
        m_inSample.Reset();
        m_inBuf.Reset();
        m_outSample.Reset();
        m_outBuf.Reset();
        m_transform.Reset();
    }

private:
    template <typename EmitFn>
    void DrainOutputs(EmitFn&& emit) {
        for (int iter = 0; iter < 32; ++iter) {
            MFT_OUTPUT_DATA_BUFFER outData{};
            outData.dwStreamID = 0;
            if (!m_providesSamples && m_outSample) {
                if (m_outBuf) m_outBuf->SetCurrentLength(0);
                outData.pSample = m_outSample.Get();
            }

            DWORD status = 0;
            const HRESULT hr = m_transform->ProcessOutput(0, 1, &outData, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (outData.pEvents) outData.pEvents->Release();
                break;
            }
            if (SUCCEEDED(hr) && outData.pSample) {
                LONGLONG outPts = -1;
                if (FAILED(outData.pSample->GetSampleTime(&outPts))) outPts = -1;

                ComPtr<IMFMediaBuffer> contig;
                if (SUCCEEDED(outData.pSample->ConvertToContiguousBuffer(&contig)) && contig) {
                    BYTE* p = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(contig->Lock(&p, nullptr, &len))) {
                        if (p && len > 0) {
                            auto bytes = std::make_shared<std::vector<uint8_t>>(p, p + len);
                            contig->Unlock();
                            emit(std::move(bytes), outPts);
                        } else {
                            contig->Unlock(); // Fixed Lock/Unlock leak on len == 0!
                        }
                    }
                }
            }
            if (m_providesSamples && outData.pSample) outData.pSample->Release();
            if (outData.pEvents) outData.pEvents->Release();
            if (FAILED(hr)) break;
        }
    }

    ComPtr<IMFTransform> m_transform;
    ComPtr<IMFSample> m_inSample;
    ComPtr<IMFMediaBuffer> m_inBuf;
    ComPtr<IMFSample> m_outSample;
    ComPtr<IMFMediaBuffer> m_outBuf;
    bool m_providesSamples = false;
    DWORD m_outBufSize = 4096;
};

WAVEFORMATEX MakeWaveFormat(bool isFloat, uint32_t sampleRate, uint16_t channels) {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = isFloat ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    wfx.nChannels = channels;
    wfx.nSamplesPerSec = sampleRate;
    wfx.wBitsPerSample = isFloat ? 32 : 16;
    wfx.nBlockAlign = static_cast<WORD>(channels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = sampleRate * wfx.nBlockAlign;
    return wfx;
}

bool InspectWaveFormat(const WAVEFORMATEX* wfx, AudioSampleFormat& outFmt, uint32_t& outRate, uint32_t& outChannels, uint32_t& outChannelMask) {
    if (!wfx) return false;
    outRate = wfx->nSamplesPerSec;
    outChannels = wfx->nChannels;
    outChannelMask = 0;

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) {
        outFmt = AudioSampleFormat::Float32;
        return true;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16) { outFmt = AudioSampleFormat::Int16; return true; }
        if (wfx->wBitsPerSample == 24) { outFmt = AudioSampleFormat::Int24Packed; return true; }
        if (wfx->wBitsPerSample == 32) { outFmt = AudioSampleFormat::Int32; return true; }
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        outChannelMask = ext->dwChannelMask;
        if (ext->SubFormat == kSubTypeIeeeFloat && wfx->wBitsPerSample == 32) {
            outFmt = AudioSampleFormat::Float32;
            return true;
        }
        if (ext->SubFormat == kSubTypePcm) {
            if (wfx->wBitsPerSample == 16) { outFmt = AudioSampleFormat::Int16; return true; }
            if (wfx->wBitsPerSample == 24) { outFmt = AudioSampleFormat::Int24Packed; return true; }
            if (wfx->wBitsPerSample == 32) { outFmt = AudioSampleFormat::Int32; return true; }
        }
    }
    return false;
}

} // namespace

struct AudioEngine::TrackRuntime {
    uint32_t trackIndex = 0;
    AudioTrackSpec spec;
    std::wstring endpointId;
    AacEncoderMft encoder;
    FlacLosslessEncoder flacEncoder;
    bool useFlac = false;
    TrackDspProcessor dsp;
    std::mutex dspMutex;
    std::mutex encodeMutex;
    std::vector<int16_t> dspScratch;
    std::vector<int16_t> pcmAccum;
    uint64_t nextSampleIndex = 0;
    uint64_t outEmittedSamples = 0;
    std::atomic<uint64_t> packetsEncoded{0};
    std::atomic<double> maxAbsDriftMs{0.0};
    std::atomic<bool> rebindRequested{false};
    std::thread captureThread;
    std::atomic<bool> threadRunning{false};
};

class AudioEngine::DeviceNotifyClient final : public IMMNotificationClient {
public:
    explicit DeviceNotifyClient(AudioEngine* owner) : m_owner(owner) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_refs; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = --m_refs;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (role == eConsole) {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_owner) m_owner->OnDefaultDeviceChanged(flow == eCapture);
        }
        return S_OK;
    }
    void Detach() {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_owner = nullptr;
    }
private:
    ~DeviceNotifyClient() = default;
    std::atomic<ULONG> m_refs{1};
    std::mutex m_mtx;
    AudioEngine* m_owner = nullptr;
};

std::vector<DWORD> ResolvePidsByExeName(const std::wstring& exeName) {
    std::vector<DWORD> pids;
    if (exeName.empty()) return pids;
    std::wstring target = exeName;
    std::transform(target.begin(), target.end(), target.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    std::vector<std::pair<DWORD, DWORD>> matches; // (pid, parentPid)
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring cur = pe.szExeFile;
            std::transform(cur.begin(), cur.end(), cur.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (cur == target && pe.th32ProcessID != GetCurrentProcessId()) {
                matches.emplace_back(pe.th32ProcessID, pe.th32ParentProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    // Put root processes FIRST (those whose parent is NOT another matching exe) so Electron/Chromium
    // apps like Discord.exe capture the entire process tree instead of an arbitrary leaf worker!
    auto isMatchPid = [&](DWORD pid) {
        for (const auto& m : matches) if (m.first == pid) return true;
        return false;
    };
    for (const auto& m : matches) {
        if (!isMatchPid(m.second)) pids.push_back(m.first);
    }
    for (const auto& m : matches) {
        if (isMatchPid(m.second)) pids.push_back(m.first);
    }
    return pids;
}

std::vector<AudioEndpointInfo> EnumerateAudioEndpoints(bool captureDevices) {
    std::vector<AudioEndpointInfo> result;

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return result;
    }

    const EDataFlow flow = captureDevices ? eCapture : eRender;
    std::wstring defaultId;
    {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev)) && defDev) {
            LPWSTR rawId = nullptr;
            if (SUCCEEDED(defDev->GetId(&rawId)) && rawId) {
                defaultId = rawId;
                CoTaskMemFree(rawId);
            }
        } else if (captureDevices && SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eCommunications, &defDev)) && defDev) {
            LPWSTR rawId = nullptr;
            if (SUCCEEDED(defDev->GetId(&rawId)) && rawId) {
                defaultId = rawId;
                CoTaskMemFree(rawId);
            }
        }
    }

    ComPtr<IMMDeviceCollection> col;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) {
        return result;
    }

    UINT count = 0;
    col->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, &dev)) || !dev) {
            continue;
        }
        AudioEndpointInfo info;
        info.index = i;
        info.isCapture = captureDevices;
        info.friendlyName = GetDeviceFriendlyName(dev.Get());
        LPWSTR rawId = nullptr;
        if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
            info.id = rawId;
            CoTaskMemFree(rawId);
        }
        info.isDefault = (!defaultId.empty() && info.id == defaultId);
        result.push_back(std::move(info));
    }

    return result;
}

bool ProbeAacEncoder(std::wstring& outName) {
    outName.clear();
    MFT_REGISTER_TYPE_INFO outInfo{};
    outInfo.guidMajorType = MFMediaType_Audio;
    outInfo.guidSubtype = MFAudioFormat_AAC;

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_AUDIO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr,
        &outInfo,
        &activates,
        &count);
    if (FAILED(hr) || !activates || count == 0) {
        if (activates) {
            CoTaskMemFree(activates);
        }
        return false;
    }

    ComPtr<IMFActivate> first;
    first.Attach(activates[0]);
    outName = GetAttrString(first.Get(), MFT_FRIENDLY_NAME_Attribute);
    if (outName.empty()) {
        outName = L"Microsoft AAC Audio Encoder MFT";
    }
    for (UINT32 i = 1; i < count; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    return true;
}

HRESULT AudioEngine::ActivateProcessLoopback(DWORD targetPid, bool includeMode, void** outAudioClient) {
    if (!outAudioClient) {
        return E_INVALIDARG;
    }
    *outAudioClient = nullptr;

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = targetPid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = includeMode
        ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
        : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT activateParams{};
    activateParams.vt = VT_BLOB;
    activateParams.blob.cbSize = sizeof(params);
    activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    ComPtr<ActivationCompletionHandler> handler;
    handler.Attach(new ActivationCompletionHandler());

    ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
    HRESULT hr = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &activateParams,
        handler.Get(),
        &asyncOp);
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IUnknown> unk;
    hr = handler->Wait(3000, unk);
    if (FAILED(hr) || !unk) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    ComPtr<IAudioClient> client;
    hr = unk.As(&client);
    if (FAILED(hr)) {
        return hr;
    }
    *outAudioClient = client.Detach();
    return S_OK;
}

HRESULT AudioEngine::ActivateEndpointClient(bool isCapture, const std::wstring& endpointId, void** outAudioClient) {
    if (!outAudioClient) {
        return E_INVALIDARG;
    }
    *outAudioClient = nullptr;

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IMMDevice> device;
    if (!endpointId.empty()) {
        hr = enumerator->GetDevice(endpointId.c_str(), &device);
    } else {
        const EDataFlow flow = isCapture ? eCapture : eRender;
        // Use eConsole consistently (matching EnumerateAudioEndpoints & DeviceNotifyClient), fallback eCommunications.
        hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &device);
        if (FAILED(hr) && isCapture) {
            hr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device);
        }
    }
    if (FAILED(hr) || !device) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    ComPtr<IAudioClient> client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    *outAudioClient = client.Detach();
    return S_OK;
}

AudioEngine::AudioEngine() = default;

AudioEngine::~AudioEngine() {
    Stop();
}

HRESULT AudioEngine::Initialize(
    const std::vector<AudioTrackSpec>& specs,
    int64_t sessionStartQpc,
    AudioPacketCallback onPacket,
    std::vector<AudioTrackInfo>& outTrackInfos) {
    Stop();
    outTrackInfos.clear();

    if (specs.empty()) {
        return S_OK;
    }
    if (specs.size() > kMaxTracks) {
        std::fwprintf(stderr, L"Warning: capping audio tracks to %zu.\n", kMaxTracks);
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    m_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    m_sessionStartQpc = sessionStartQpc;
    m_onPacket = std::move(onPacket);
    {
        std::lock_guard<std::mutex> lock(m_tracksMutex);
        m_tracks.clear();
        m_masterMixIndex = -1;
        m_sourceTrackIndices.clear();
    }
    m_masterLimiter.Reset();
    m_discontinuities.store(0, std::memory_order_release);

    const auto micEndpoints = EnumerateAudioEndpoints(true);
    const size_t trackCount = std::min(specs.size(), kMaxTracks);

    for (size_t i = 0; i < trackCount; ++i) {
        auto rt = std::make_unique<TrackRuntime>();
        rt->trackIndex = static_cast<uint32_t>(i);
        rt->spec = specs[i];
        rt->dsp.Reset(kTargetSampleRate);
        rt->dsp.SetConfig(rt->spec.dsp);

        if (rt->spec.mode == AudioTrackMode::Microphone) {
            if (!rt->spec.micDeviceId.empty()) {
                rt->endpointId = rt->spec.micDeviceId;
            } else if (rt->spec.micEndpointIndex >= 0 && static_cast<size_t>(rt->spec.micEndpointIndex) < micEndpoints.size()) {
                rt->endpointId = micEndpoints[rt->spec.micEndpointIndex].id;
            }
        } else if (rt->spec.mode == AudioTrackMode::SystemLoopback) {
            rt->endpointId = rt->spec.systemDeviceId;
        }

        std::vector<uint8_t> asc;
        std::vector<uint8_t> flacSi;
        uint32_t actualBps = rt->spec.aacBitrateBps;
        rt->useFlac = (rt->spec.codec == AudioCodec::Flac);
        if (rt->useFlac) {
            rt->flacEncoder.Reset();
            flacSi = FlacLosslessEncoder::BuildStreamInfo();
            actualBps = kTargetSampleRate * kTargetChannels * 16; // nominal lossless PCM rate
        } else {
            HRESULT hr = rt->encoder.Initialize(rt->spec.aacBitrateBps, asc, actualBps);
            if (FAILED(hr)) {
                std::lock_guard<std::mutex> lock(m_tracksMutex);
                m_tracks.clear();
                return hr;
            }
        }

        if (rt->spec.mode == AudioTrackMode::MasterMix) {
            m_masterMixIndex = static_cast<int>(i);
        } else {
            m_sourceTrackIndices.push_back(static_cast<uint32_t>(i));
        }

        AudioTrackInfo info;
        info.trackIndex = static_cast<uint32_t>(i);
        info.name = WideToUtf8(rt->spec.name);
        info.sampleRate = kTargetSampleRate;
        info.channels = kTargetChannels;
        info.bitrateBps = actualBps;
        info.primingSamples = rt->useFlac ? 0u : 1024u;
        info.codec = rt->spec.codec;
        info.audioSpecificConfig = std::move(asc);
        info.flacStreamInfo = std::move(flacSi);
        outTrackInfos.push_back(std::move(info));

        std::lock_guard<std::mutex> lock(m_tracksMutex);
        m_tracks.push_back(std::move(rt));
    }

    m_mixQueues.clear();
    m_mixQueues.resize(m_sourceTrackIndices.size());
    m_mixSkipFrames.assign(m_sourceTrackIndices.size(), 0);

    // Register IMMNotificationClient for live default device hot-swap.
    IMMDeviceEnumerator* rawEnum = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&rawEnum))) && rawEnum) {
        auto* client = new DeviceNotifyClient(this);
        if (SUCCEEDED(rawEnum->RegisterEndpointNotificationCallback(client))) {
            m_enumerator = rawEnum;
            m_notifyClient = client;
        } else {
            client->Release();
            rawEnum->Release();
        }
    }

    return S_OK;
}

void AudioEngine::OnDefaultDeviceChanged(bool isCapture) {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    for (auto& rt : m_tracks) {
        if (isCapture && rt->spec.mode == AudioTrackMode::Microphone && rt->endpointId.empty()) {
            rt->rebindRequested.store(true, std::memory_order_release);
        } else if (!isCapture && rt->spec.mode == AudioTrackMode::SystemLoopback && rt->endpointId.empty()) {
            rt->rebindRequested.store(true, std::memory_order_release);
        }
    }
}

void AudioEngine::UpdateTrackDsp(uint32_t trackIndex, const TrackDspConfig& cfg) {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    if (trackIndex < m_tracks.size()) {
        std::lock_guard<std::mutex> dlock(m_tracks[trackIndex]->dspMutex);
        m_tracks[trackIndex]->dsp.SetConfig(cfg);
    }
}

void AudioEngine::SetMicMuted(bool muted) {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    for (auto& rt : m_tracks) {
        if (rt->spec.mode == AudioTrackMode::Microphone) {
            std::lock_guard<std::mutex> dlock(rt->dspMutex);
            auto c = rt->dsp.GetConfig();
            c.muted = muted;
            rt->dsp.SetConfig(c);
        }
    }
}

void AudioEngine::SetPttActive(bool active) {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    for (auto& rt : m_tracks) {
        if (rt->spec.mode == AudioTrackMode::Microphone) {
            rt->dsp.SetPttActive(active);
        }
    }
}

bool AudioEngine::IsMicMuted() const {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    for (const auto& rt : m_tracks) {
        if (rt->spec.mode == AudioTrackMode::Microphone) {
            std::lock_guard<std::mutex> dlock(rt->dspMutex);
            return rt->dsp.GetConfig().muted;
        }
    }
    return false;
}

HRESULT AudioEngine::Start() {
    if (m_tracks.empty() || m_running.load(std::memory_order_acquire)) {
        return S_OK;
    }

    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent) return HRESULT_FROM_WIN32(GetLastError());

    m_running.store(true, std::memory_order_release);

    std::lock_guard<std::mutex> lock(m_tracksMutex);
    for (auto& rt : m_tracks) {
        if (rt->spec.mode == AudioTrackMode::MasterMix) continue;
        rt->threadRunning.store(true, std::memory_order_release);
        rt->captureThread = std::thread(&AudioEngine::CaptureThreadFunc, this, rt.get());
    }

    return S_OK;
}

void AudioEngine::Stop() {
    m_running.store(false, std::memory_order_release);
    if (m_stopEvent) SetEvent(m_stopEvent);

    if (m_enumerator && m_notifyClient) {
        auto* en = static_cast<IMMDeviceEnumerator*>(m_enumerator);
        auto* cl = static_cast<DeviceNotifyClient*>(m_notifyClient);
        cl->Detach();
        en->UnregisterEndpointNotificationCallback(cl);
        cl->Release();
        en->Release();
        m_enumerator = nullptr;
        m_notifyClient = nullptr;
    }

    for (auto& rt : m_tracks) {
        if (rt->captureThread.joinable()) rt->captureThread.join();
    }

    if (m_masterMixIndex >= 0) {
        std::lock_guard<std::mutex> lock(m_mixMutex);
        DrainMasterMixLocked(true);
    }

    {
        std::lock_guard<std::mutex> lock(m_tracksMutex);
        for (auto& rt : m_tracks) {
            FlushTrackEncoder(rt.get());
            rt->encoder.Reset();
        }
        m_tracks.clear();
        m_sourceTrackIndices.clear();
        m_mixQueues.clear();
        m_mixSkipFrames.clear();
        m_masterMixIndex = -1;
    }

    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
}

void AudioEngine::CaptureThreadFunc(TrackRuntime* track) {
    const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));

    DWORD mmTaskIdx = 0;
    HANDLE mmTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmTaskIdx);

    FractionalResampler resampler(kTargetSampleRate);
    ClockDriftController drift;
    drift.Reset(m_sessionStartQpc, m_qpcFreq, kTargetSampleRate);

    HANDLE sampleReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::vector<int16_t> outPcm;
    outPcm.reserve(4800 * 2);
    std::vector<float> zeroScratch(4800 * 8, 0.0f);
    int16_t prevOutL = 0, prevOutR = 0;
    bool needFadeIn = false;
    constexpr size_t kFadeFrames = 144; // 3 ms @ 48 kHz raised-cosine click guard
    auto applySilenceFadeOut = [&](size_t padFrames) {
        if (padFrames == 0 || (prevOutL == 0 && prevOutR == 0)) return;
        const size_t n = std::min(padFrames, kFadeFrames);
        const size_t base = outPcm.size() - padFrames * 2;
        for (size_t i = 0; i < n; ++i) {
            const float g = 0.5f * (1.0f + std::cos(3.14159265f * static_cast<float>(i + 1) / static_cast<float>(n)));
            outPcm[base + i * 2]     = static_cast<int16_t>(std::lround(static_cast<float>(prevOutL) * g));
            outPcm[base + i * 2 + 1] = static_cast<int16_t>(std::lround(static_cast<float>(prevOutR) * g));
        }
        prevOutL = prevOutR = 0;
        needFadeIn = true;
    };
    auto applyResumeFadeIn = [&](size_t startFrame, size_t totalFrames) {
        if (!needFadeIn || startFrame >= totalFrames) return;
        const size_t n = std::min(totalFrames - startFrame, kFadeFrames);
        for (size_t i = 0; i < n; ++i) {
            const float g = 0.5f * (1.0f - std::cos(3.14159265f * static_cast<float>(i) / static_cast<float>(n)));
            outPcm[(startFrame + i) * 2]     = static_cast<int16_t>(std::lround(static_cast<float>(outPcm[(startFrame + i) * 2]) * g));
            outPcm[(startFrame + i) * 2 + 1] = static_cast<int16_t>(std::lround(static_cast<float>(outPcm[(startFrame + i) * 2 + 1]) * g));
        }
        needFadeIn = false;
    };

    while (m_running.load(std::memory_order_acquire)) {
        track->rebindRequested.store(false, std::memory_order_release);
        ComPtr<IAudioClient> client;
        bool isProcessLoopback = false;
        bool isLoopback = false;

        DWORD targetPid = track->spec.targetPid;
        if (targetPid == 0 && !track->spec.targetExeName.empty()) {
            const auto pids = ResolvePidsByExeName(track->spec.targetExeName);
            if (!pids.empty()) targetPid = pids[0];
        }

        HRESULT hr = E_FAIL;
        if (track->spec.mode == AudioTrackMode::ProcessInclude) {
            if (targetPid > 0) {
                hr = ActivateProcessLoopback(targetPid, true, reinterpret_cast<void**>(client.GetAddressOf()));
                isProcessLoopback = SUCCEEDED(hr);
                isLoopback = true;
            }
        } else if (track->spec.mode == AudioTrackMode::ProcessExclude) {
            if (targetPid > 0) {
                hr = ActivateProcessLoopback(targetPid, false, reinterpret_cast<void**>(client.GetAddressOf()));
                isProcessLoopback = SUCCEEDED(hr);
                isLoopback = true;
            }
        } else if (track->spec.mode == AudioTrackMode::SystemLoopback) {
            // Endpoint-specific WASAPI Loopback (avoids global ProcessLoopback sweeping virtual mic
            // render endpoints like "SteelSeries Sonar - Microphone" into System Audio!).
            hr = ActivateEndpointClient(false, track->endpointId, reinterpret_cast<void**>(client.GetAddressOf()));
            if (FAILED(hr) && !track->endpointId.empty()) {
                hr = ActivateEndpointClient(false, L"", reinterpret_cast<void**>(client.GetAddressOf()));
            }
            isProcessLoopback = false;
            isLoopback = true;
        } else {
            hr = ActivateEndpointClient(true, track->endpointId, reinterpret_cast<void**>(client.GetAddressOf()));
            isLoopback = false;
        }

        if (FAILED(hr) || !client) {
            // Emit silence during reconnect/waiting for target .exe so timeline stays locked!
            LARGE_INTEGER nowQpc{};
            QueryPerformanceCounter(&nowQpc);
            const size_t pad = drift.ComputeSilencePaddingFrames(nowQpc.QuadPart - (m_qpcFreq * 20) / 1000, 24000);
            if (pad > 0) {
                outPcm.clear();
                resampler.AppendSilence(pad, outPcm);
                applySilenceFadeOut(pad);
                drift.RecordOutputFrames(pad);
                OnRawPcmChunk(track->trackIndex, outPcm.data(), pad);
            }
            if (WaitForSingleObject(m_stopEvent, 150) == WAIT_OBJECT_0) break;
            continue;
        }

        AudioSampleFormat sampleFmt = AudioSampleFormat::Float32;
        uint32_t inRate = kTargetSampleRate;
        uint32_t inChannels = kTargetChannels;
        uint32_t inChannelMask = 0;
        const REFERENCE_TIME hnsBufferDur = 500000; // 50 ms
        bool initialized = false;
        bool usePolling = false;

        if (isProcessLoopback) {
            WAVEFORMATEX wfxFloat = MakeWaveFormat(true, kTargetSampleRate, kTargetChannels);
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                hnsBufferDur, 0, &wfxFloat, nullptr);
                if (SUCCEEDED(hr)) {
                    sampleFmt = AudioSampleFormat::Float32; inRate = kTargetSampleRate; inChannels = kTargetChannels; initialized = true;
                } else {
                    hr = client->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                        hnsBufferDur, 0, &wfxFloat, nullptr);
                    if (SUCCEEDED(hr)) {
                        sampleFmt = AudioSampleFormat::Float32; inRate = kTargetSampleRate; inChannels = kTargetChannels; initialized = true;
                    } else {
                        WAVEFORMATEX wfxPcm = MakeWaveFormat(false, kTargetSampleRate, kTargetChannels);
                        hr = client->Initialize(
                            AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            hnsBufferDur, 0, &wfxPcm, nullptr);
                        if (SUCCEEDED(hr)) {
                            sampleFmt = AudioSampleFormat::Int16; inRate = kTargetSampleRate; inChannels = kTargetChannels; initialized = true;
                        }
                    }
                }
        } else {
            const DWORD eventFlags = (isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0) | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
            const DWORD pollFlags = (isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0);
            if (!isLoopback) {
                WAVEFORMATEX wfxFloat = MakeWaveFormat(true, kTargetSampleRate, kTargetChannels);
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                    eventFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    hnsBufferDur, 0, &wfxFloat, nullptr);
                if (SUCCEEDED(hr)) {
                    sampleFmt = AudioSampleFormat::Float32; inRate = kTargetSampleRate; inChannels = kTargetChannels; initialized = true;
                }
            }
            if (!initialized) {
                WAVEFORMATEX* mixFmt = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt) {
                    if (InspectWaveFormat(mixFmt, sampleFmt, inRate, inChannels, inChannelMask)) {
                        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, eventFlags, hnsBufferDur, 0, mixFmt, nullptr);
                        if (SUCCEEDED(hr)) {
                            initialized = true;
                        } else if (isLoopback) {
                            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, pollFlags, hnsBufferDur, 0, mixFmt, nullptr);
                            if (SUCCEEDED(hr)) { initialized = true; usePolling = true; }
                        }
                    }
                    CoTaskMemFree(mixFmt);
                }
            }
        }

        if (!initialized) {
            if (WaitForSingleObject(m_stopEvent, 200) == WAIT_OBJECT_0) break;
            continue;
        }

        if (!usePolling) {
            hr = client->SetEventHandle(sampleReadyEvent);
            if (FAILED(hr)) usePolling = true;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        hr = client->GetService(IID_PPV_ARGS(&captureClient));
        if (FAILED(hr) || !captureClient) {
            if (WaitForSingleObject(m_stopEvent, 200) == WAIT_OBJECT_0) break;
            continue;
        }

        resampler.Reset(inRate, kTargetSampleRate);
        hr = client->Start();
        if (FAILED(hr)) {
            if (WaitForSingleObject(m_stopEvent, 200) == WAIT_OBJECT_0) break;
            continue;
        }

        HANDLE waitHandles[2] = {m_stopEvent, sampleReadyEvent};
        bool deviceLost = false;

        auto isFatalAudioHr = [](HRESULT h) {
            return h == AUDCLNT_E_DEVICE_INVALIDATED ||
                   h == AUDCLNT_E_SERVICE_NOT_RUNNING ||
                   h == AUDCLNT_E_RESOURCES_INVALIDATED;
        };

        while (m_running.load(std::memory_order_acquire) && !deviceLost &&
               !track->rebindRequested.load(std::memory_order_acquire)) {
            DWORD waitRes = WAIT_OBJECT_0 + 1;
            if (usePolling) {
                if (WaitForSingleObject(m_stopEvent, 10) == WAIT_OBJECT_0) break;
            } else {
                waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 20);
                if (waitRes == WAIT_OBJECT_0) break;
            }

            UINT32 packetFrames = 0;
            hr = captureClient->GetNextPacketSize(&packetFrames);
            if (isFatalAudioHr(hr)) { deviceLost = true; break; }

            if (packetFrames == 0 && (waitRes == WAIT_TIMEOUT || usePolling)) {
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                const int64_t marginQpc = (m_qpcFreq * 60) / 1000; // 60 ms margin prevents spurious silence clicks under driver jitter
                const size_t pad = drift.ComputeSilencePaddingFrames(nowQpc.QuadPart - marginQpc, 24000);
                if (pad > 0) {
                    outPcm.clear();
                    resampler.AppendSilence(pad, outPcm);
                    applySilenceFadeOut(pad);
                    drift.RecordOutputFrames(pad);
                    OnRawPcmChunk(track->trackIndex, outPcm.data(), pad);
                }
                continue;
            }

            while (SUCCEEDED(hr) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 framesRead = 0;
                DWORD flags = 0;
                UINT64 qpcPos100ns = 0;
                hr = captureClient->GetBuffer(&data, &framesRead, &flags, nullptr, &qpcPos100ns);
                if (isFatalAudioHr(hr)) { deviceLost = true; break; }
                if (FAILED(hr)) break;

                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                    m_discontinuities.fetch_add(1, std::memory_order_release);
                    needFadeIn = true;
                }

                LARGE_INTEGER fallbackQpc{};
                QueryPerformanceCounter(&fallbackQpc);
                const int64_t packetDurQpc = (static_cast<int64_t>(framesRead) * m_qpcFreq) / inRate;
                int64_t packetStartQpc = fallbackQpc.QuadPart - packetDurQpc;
                const bool tsValid = (qpcPos100ns > 0) && ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0);
                if (tsValid) {
                    // pu64QPCPosition is in 100ns units; convert cleanly to QPC ticks.
                    const int64_t posTicks = static_cast<int64_t>((static_cast<long double>(qpcPos100ns) * m_qpcFreq) / 10000000.0L);
                    if (std::llabs(fallbackQpc.QuadPart - posTicks) < m_qpcFreq * 2) {
                        packetStartQpc = posTicks;
                    }
                }
                const int64_t packetEndQpc = packetStartQpc + packetDurQpc;

                if (framesRead > 0) {
                    outPcm.clear();
                    const size_t pad = drift.ComputeSilencePaddingFrames(packetStartQpc);
                    if (pad > 0) {
                        resampler.AppendSilence(pad, outPcm);
                        applySilenceFadeOut(pad);
                        drift.RecordOutputFrames(pad);
                    }

                    const size_t estOutFrames = static_cast<size_t>(
                        std::llround((static_cast<double>(framesRead) * kTargetSampleRate) / inRate));
                    const double ratio = drift.UpdateAndGetCorrection(packetEndQpc, estOutFrames);

                    const double absDrift = std::fabs(drift.SmoothedDriftMs());
                    double prevMax = track->maxAbsDriftMs.load(std::memory_order_relaxed);
                    if (absDrift > prevMax) track->maxAbsDriftMs.store(absDrift, std::memory_order_relaxed);

                    const bool isSilentBuf = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data);
                    if (isSilentBuf) {
                        const size_t needed = static_cast<size_t>(framesRead) * inChannels;
                        if (needed > zeroScratch.size()) zeroScratch.resize(needed, 0.0f);
                        resampler.Process(zeroScratch.data(), framesRead, inChannels, AudioSampleFormat::Float32, inRate, ratio, outPcm, inChannelMask);
                        if (outPcm.size() / 2 > pad) {
                            applySilenceFadeOut((outPcm.size() / 2) - pad);
                        }
                    } else {
                        resampler.Process(data, framesRead, inChannels, sampleFmt, inRate, ratio, outPcm, inChannelMask);
                    }

                    size_t totalEmittedFrames = outPcm.size() / 2;
                    if (totalEmittedFrames > pad) {
                        const size_t audioOnly = totalEmittedFrames - pad;
                        const size_t dropAhead = drift.ComputeAheadDropFrames(packetStartQpc, audioOnly);
                        if (dropAhead > 0 && dropAhead <= audioOnly) {
                            outPcm.erase(outPcm.begin() + static_cast<std::ptrdiff_t>(pad * 2),
                                         outPcm.begin() + static_cast<std::ptrdiff_t>((pad + dropAhead) * 2));
                            totalEmittedFrames -= dropAhead;
                            needFadeIn = true;
                        }
                        if (!isSilentBuf && totalEmittedFrames > pad) {
                            applyResumeFadeIn(pad, totalEmittedFrames);
                            prevOutL = outPcm[(totalEmittedFrames - 1) * 2];
                            prevOutR = outPcm[(totalEmittedFrames - 1) * 2 + 1];
                        }
                        drift.RecordOutputFrames(totalEmittedFrames - pad);
                    }
                    if (totalEmittedFrames > 0) {
                        OnRawPcmChunk(track->trackIndex, outPcm.data(), totalEmittedFrames);
                    }
                }

                captureClient->ReleaseBuffer(framesRead);
                hr = captureClient->GetNextPacketSize(&packetFrames);
                if (isFatalAudioHr(hr)) { deviceLost = true; break; }
            }
        }

        client->Stop();

        if ((deviceLost || track->rebindRequested.load(std::memory_order_acquire)) && m_running.load(std::memory_order_acquire)) {
            if (WaitForSingleObject(m_stopEvent, 120) == WAIT_OBJECT_0) break;
        }
    }

    if (sampleReadyEvent) CloseHandle(sampleReadyEvent);
    if (mmTask) AvRevertMmThreadCharacteristics(mmTask);
    if (comInit) CoUninitialize();
    track->threadRunning.store(false, std::memory_order_release);
}

void AudioEngine::OnRawPcmChunk(uint32_t sourceTrackIdx, const int16_t* stereoInterleaved, size_t frames) {
    if (!stereoInterleaved || frames == 0 || sourceTrackIdx >= m_tracks.size()) return;

    // Apply per-track real-time DSP in a reused per-track scratch buffer (zero per-chunk heap alloc!).
    TrackRuntime* rt = m_tracks[sourceTrackIdx].get();
    rt->dspScratch.assign(stereoInterleaved, stereoInterleaved + frames * 2);
    {
        std::lock_guard<std::mutex> dlock(rt->dspMutex);
        rt->dsp.ProcessStereoInPlace(rt->dspScratch.data(), frames);
    }

    EncodePcmToTrack(rt, rt->dspScratch.data(), frames);

    if (m_masterMixIndex >= 0) {
        std::lock_guard<std::mutex> lock(m_mixMutex);
        for (size_t s = 0; s < m_sourceTrackIndices.size(); ++s) {
            if (m_sourceTrackIndices[s] == sourceTrackIdx) {
                size_t skip = (s < m_mixSkipFrames.size()) ? std::min(m_mixSkipFrames[s], frames) : 0;
                if (skip > 0) {
                    m_mixSkipFrames[s] -= skip;
                }
                if (skip < frames) {
                    m_mixQueues[s].insert(m_mixQueues[s].end(),
                        rt->dspScratch.begin() + static_cast<std::ptrdiff_t>(skip * 2),
                        rt->dspScratch.end());
                }
                break;
            }
        }
        // Serialized under m_mixMutex -> guarantees chronological MasterMix encoding!
        DrainMasterMixLocked(false);
    }
}

void AudioEngine::DrainMasterMixLocked(bool forceFlush) {
    if (m_masterMixIndex < 0 || m_sourceTrackIndices.empty()) return;

    size_t minSamples = static_cast<size_t>(-1);
    size_t maxSamples = 0;
    for (const auto& q : m_mixQueues) {
        const size_t n = q.size() / 2;
        minSamples = std::min(minSamples, n);
        maxSamples = std::max(maxSamples, n);
    }

    size_t emitFrames = 0;
    if (forceFlush) emitFrames = maxSamples;
    else if (minSamples >= kAacFrameSamples) emitFrames = (minSamples / kAacFrameSamples) * kAacFrameSamples;
    else if (maxSamples > 4800) emitFrames = kAacFrameSamples;
    if (emitFrames == 0) return;

    m_mixScratch.assign(emitFrames * 2, 0);
    for (size_t f = 0; f < emitFrames; ++f) {
        int32_t sumL = 0, sumR = 0;
        for (size_t s = 0; s < m_mixQueues.size(); ++s) {
            auto& q = m_mixQueues[s];
            if (q.size() >= 2) {
                sumL += q.front(); q.pop_front();
                sumR += q.front(); q.pop_front();
            } else if (!forceFlush && s < m_mixSkipFrames.size()) {
                // Record skipped frames so a temporarily stalled/reconnecting track discards
                // stale silence on resume instead of permanently lagging inside MasterMix!
                ++m_mixSkipFrames[s];
            }
        }
        m_masterLimiter.ProcessStereo(sumL, sumR, m_mixScratch[f * 2 + 0], m_mixScratch[f * 2 + 1]);
    }

    EncodePcmToTrack(m_tracks[m_masterMixIndex].get(), m_mixScratch.data(), emitFrames);
}

void AudioEngine::EncodePcmToTrack(TrackRuntime* track, const int16_t* stereoInterleaved, size_t frames) {
    std::lock_guard<std::mutex> lock(track->encodeMutex);
    track->pcmAccum.insert(track->pcmAccum.end(), stereoInterleaved, stereoInterleaved + frames * 2);

    size_t offset = 0;
    while (offset + kAacFrameInt16s <= track->pcmAccum.size()) {
        const uint64_t sampleIdx = track->nextSampleIndex;
        if (track->useFlac) {
            auto flacBytes = track->flacEncoder.EncodeFrame1024(track->pcmAccum.data() + offset);
            if (m_onPacket && flacBytes && !flacBytes->empty()) {
                EncodedAudioPacket pkt;
                pkt.trackIndex = track->trackIndex;
                pkt.data = std::move(flacBytes);
                pkt.sampleIndex = track->outEmittedSamples;
                pkt.pts100ns = static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                track->outEmittedSamples += kAacFrameSamples;
                track->packetsEncoded.fetch_add(1, std::memory_order_release);
                m_onPacket(std::move(pkt));
            }
        } else {
            track->encoder.EncodeFrame1024(track->pcmAccum.data() + offset, sampleIdx, [&](AudioPacketBytes&& aac, LONGLONG outPts100ns) {
                if (m_onPacket) {
                    EncodedAudioPacket pkt;
                    pkt.trackIndex = track->trackIndex;
                    pkt.data = std::move(aac);
                    pkt.sampleIndex = track->outEmittedSamples;
                    pkt.pts100ns = (outPts100ns >= 0) ? outPts100ns
                        : static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                    pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                    track->outEmittedSamples += kAacFrameSamples;
                    track->packetsEncoded.fetch_add(1, std::memory_order_release);
                    m_onPacket(std::move(pkt));
                }
            });
        }
        track->nextSampleIndex += kAacFrameSamples;
        offset += kAacFrameInt16s;
    }

    if (offset > 0) {
        track->pcmAccum.erase(track->pcmAccum.begin(), track->pcmAccum.begin() + static_cast<std::ptrdiff_t>(offset));
    }
}

void AudioEngine::FlushTrackEncoder(TrackRuntime* track) {
    std::lock_guard<std::mutex> lock(track->encodeMutex);
    if (!track->pcmAccum.empty()) {
        track->pcmAccum.resize(kAacFrameInt16s, 0);
        if (track->useFlac) {
            auto flacBytes = track->flacEncoder.EncodeFrame1024(track->pcmAccum.data());
            if (m_onPacket && flacBytes && !flacBytes->empty()) {
                EncodedAudioPacket pkt;
                pkt.trackIndex = track->trackIndex;
                pkt.data = std::move(flacBytes);
                pkt.sampleIndex = track->outEmittedSamples;
                pkt.pts100ns = static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                track->outEmittedSamples += kAacFrameSamples;
                track->packetsEncoded.fetch_add(1, std::memory_order_release);
                m_onPacket(std::move(pkt));
            }
        } else {
            track->encoder.EncodeFrame1024(track->pcmAccum.data(), track->nextSampleIndex, [&](AudioPacketBytes&& aac, LONGLONG outPts100ns) {
                if (m_onPacket) {
                    EncodedAudioPacket pkt;
                    pkt.trackIndex = track->trackIndex;
                    pkt.data = std::move(aac);
                    pkt.sampleIndex = track->outEmittedSamples;
                    pkt.pts100ns = (outPts100ns >= 0) ? outPts100ns
                        : static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                    pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                    track->outEmittedSamples += kAacFrameSamples;
                    track->packetsEncoded.fetch_add(1, std::memory_order_release);
                    m_onPacket(std::move(pkt));
                }
            });
        }
        track->nextSampleIndex += kAacFrameSamples;
        track->pcmAccum.clear();
    }

    if (!track->useFlac) {
        // Push one silent AAC priming flush frame before DRAIN so final 21.3 ms of real audio isn't clipped!
        static const std::vector<int16_t> kZeroFlush(kAacFrameInt16s, 0);
        track->encoder.EncodeFrame1024(kZeroFlush.data(), track->nextSampleIndex, [&](AudioPacketBytes&& aac, LONGLONG outPts100ns) {
            if (m_onPacket) {
                EncodedAudioPacket pkt;
                pkt.trackIndex = track->trackIndex;
                pkt.data = std::move(aac);
                pkt.sampleIndex = track->outEmittedSamples;
                pkt.pts100ns = (outPts100ns >= 0) ? outPts100ns
                    : static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                track->outEmittedSamples += kAacFrameSamples;
                track->packetsEncoded.fetch_add(1, std::memory_order_release);
                m_onPacket(std::move(pkt));
            }
        });
        track->nextSampleIndex += kAacFrameSamples;

        track->encoder.Drain([&](AudioPacketBytes&& aac, LONGLONG outPts100ns) {
            if (m_onPacket) {
                EncodedAudioPacket pkt;
                pkt.trackIndex = track->trackIndex;
                pkt.data = std::move(aac);
                pkt.sampleIndex = track->outEmittedSamples;
                pkt.pts100ns = (outPts100ns >= 0) ? outPts100ns
                    : static_cast<int64_t>((pkt.sampleIndex * 10000000ULL) / kTargetSampleRate);
                pkt.durationSamples = static_cast<uint32_t>(kAacFrameSamples);
                track->outEmittedSamples += kAacFrameSamples;
                track->packetsEncoded.fetch_add(1, std::memory_order_release);
                m_onPacket(std::move(pkt));
            }
        });
    }
}

uint64_t AudioEngine::TrackPacketsEncoded(uint32_t trackIndex) const {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    if (trackIndex >= m_tracks.size()) return 0;
    return m_tracks[trackIndex]->packetsEncoded.load(std::memory_order_acquire);
}

double AudioEngine::TrackMaxAbsDriftMs(uint32_t trackIndex) const {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    if (trackIndex >= m_tracks.size()) return 0.0;
    return m_tracks[trackIndex]->maxAbsDriftMs.load(std::memory_order_acquire);
}

float AudioEngine::TrackPeakDb(uint32_t trackIndex) const {
    std::lock_guard<std::mutex> lock(m_tracksMutex);
    if (trackIndex >= m_tracks.size()) return -96.0f;
    return m_tracks[trackIndex]->dsp.ConsumePeakDb();
}

std::vector<AudioTrackSpec> BuildAudioTrackSpecsFromRouting(const AudioRoutingParams& p) {
    const uint32_t bps = std::clamp<uint32_t>(p.audioBitrateKbps, 96u, 320u) * 1000u;
    const bool hasAppFilter = !p.includeExe.empty() || !p.excludeExe.empty();

    std::vector<AudioTrackSpec> sources;
    if (p.audioSystem && !hasAppFilter) {
        AudioTrackSpec sysSpec{AudioTrackMode::SystemLoopback, L"SystemAudio", 0, L"", L"", -1, bps, p.codec, {}};
        sysSpec.systemDeviceId = p.audioSystemId;
        sources.push_back(std::move(sysSpec));
    }
    if (!p.includeExe.empty()) {
        sources.push_back({AudioTrackMode::ProcessInclude, L"Game_" + p.includeExe, 0, p.includeExe, L"", -1, bps, p.codec, {}});
    }
    if (!p.excludeExe.empty()) {
        sources.push_back({AudioTrackMode::ProcessExclude, L"Excl_" + p.excludeExe, 0, p.excludeExe, L"", -1, bps, p.codec, {}});
    }
    if (p.audioMic) {
        TrackDspConfig md = p.micDsp;
        md.muted = p.micMuted;
        sources.push_back({AudioTrackMode::Microphone, L"Microphone", 0, L"", p.audioMicId, p.audioMicIndex, bps, p.codec, md});
    }
    if (sources.empty()) {
        return {};
    }

    std::vector<AudioTrackSpec> specs;
    specs.reserve(sources.size() + (p.audioMaster ? 1 : 0));
    if (p.audioMaster) {
        specs.push_back({AudioTrackMode::MasterMix, L"MasterMix", 0, L"", L"", -1, bps, p.codec, {}});
    }
    for (auto& s : sources) specs.push_back(std::move(s));
    return specs;
}

} // namespace zerocap
