#pragma once

#include "core/audio_dsp.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zerocap {

enum class AudioCodec {
    AacLc,
    Flac
};

enum class AudioTrackMode {
    MasterMix,
    SystemLoopback,
    ProcessInclude,
    ProcessExclude,
    Microphone
};

struct AudioEndpointInfo {
    uint32_t index = 0;
    std::wstring id;
    std::wstring friendlyName;
    bool isCapture = false;
    bool isDefault = false;
};

struct AudioTrackSpec {
    AudioTrackMode mode = AudioTrackMode::SystemLoopback;
    std::wstring name;
    DWORD targetPid = 0;
    std::wstring targetExeName; // Dynamic PID resolution by executable name (e.g. "Discord.exe")
    std::wstring micDeviceId;   // Immutable WASAPI endpoint ID (preferred over index)
    int micEndpointIndex = -1;  // Fallback index (-1 = system default eConsole capture)
    uint32_t aacBitrateBps = 192000;
    AudioCodec codec = AudioCodec::AacLc;
    TrackDspConfig dsp;
    std::wstring systemDeviceId; // Optional pinned WASAPI render endpoint ID for SystemLoopback
};

using AudioPacketBytes = std::shared_ptr<const std::vector<uint8_t>>;

struct EncodedAudioPacket {
    uint32_t trackIndex = 0;
    AudioPacketBytes data;
    int64_t pts100ns = 0;
    uint64_t sampleIndex = 0;
    uint32_t durationSamples = 1024;

    bool Empty() const { return !data || data->empty(); }
    size_t Size() const { return data ? data->size() : 0; }
    const uint8_t* Data() const { return data ? data->data() : nullptr; }
};

struct AudioTrackInfo {
    uint32_t trackIndex = 0;
    std::string name;
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint32_t bitrateBps = 192000;
    uint32_t primingSamples = 1024;
    AudioCodec codec = AudioCodec::AacLc;
    std::vector<uint8_t> audioSpecificConfig;
    std::vector<uint8_t> flacStreamInfo;
};

struct AudioRoutingParams {
    bool audioMaster = true;
    bool audioSystem = true;
    bool audioMic = false;
    bool micMuted = false;
    std::wstring audioMicId;
    int audioMicIndex = -1;
    std::wstring audioSystemId;
    uint32_t audioBitrateKbps = 192;
    AudioCodec codec = AudioCodec::AacLc;
    std::wstring includeExe;
    std::wstring excludeExe;
    TrackDspConfig micDsp;
};

std::vector<AudioEndpointInfo> EnumerateAudioEndpoints(bool captureDevices);
bool ProbeAacEncoder(std::wstring& outName);
std::vector<DWORD> ResolvePidsByExeName(const std::wstring& exeName);
std::vector<AudioTrackSpec> BuildAudioTrackSpecsFromRouting(const AudioRoutingParams& p);

// Pure C++20 zero-cable multi-track WASAPI audio engine (up to 6 discrete 48 kHz AAC-LC tracks):
// - WASAPI Process Loopback (INCLUDE / EXCLUDE process trees by PID or .exe name)
// - 24-bit & 32-bit int PCM USB/XLR interface support + 7.1/5.1/4.0 channel-mask downmix
// - IMMNotificationClient live default playback/capture device hot-swap
// - Real-time per-track DSP (gain, mute, mono XLR downmix, 80 Hz HPF, noise suppress, gate, compressor, PTT)
// - Serialized MasterMix with soft-knee brickwall limiter & zero race conditions
// - QPC hardware-timestamped PI clock-drift correction + pooled AAC MFT encoding
class AudioEngine {
public:
    using AudioPacketCallback = std::function<void(EncodedAudioPacket&&)>;

    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    HRESULT Initialize(
        const std::vector<AudioTrackSpec>& specs,
        int64_t sessionStartQpc,
        AudioPacketCallback onPacket,
        std::vector<AudioTrackInfo>& outTrackInfos);

    void SetSessionStartQpc(int64_t sessionStartQpc) { m_sessionStartQpc = sessionStartQpc; }
    HRESULT Start();
    void Stop();

    void UpdateTrackDsp(uint32_t trackIndex, const TrackDspConfig& cfg);
    void SetMicMuted(bool muted);
    void SetPttActive(bool active);
    bool IsMicMuted() const;

    uint64_t TrackPacketsEncoded(uint32_t trackIndex) const;
    double TrackMaxAbsDriftMs(uint32_t trackIndex) const;
    float TrackPeakDb(uint32_t trackIndex) const;
    uint64_t DiscontinuityCount() const { return m_discontinuities.load(std::memory_order_acquire); }
    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }

private:
    struct TrackRuntime;
    class DeviceNotifyClient;

    void CaptureThreadFunc(TrackRuntime* track);
    void OnRawPcmChunk(uint32_t sourceTrackIdx, const int16_t* stereoInterleaved, size_t frames);
    void DrainMasterMixLocked(bool forceFlush);
    void EncodePcmToTrack(TrackRuntime* track, const int16_t* stereoInterleaved, size_t frames);
    void FlushTrackEncoder(TrackRuntime* track);
    void OnDefaultDeviceChanged(bool isCapture);

    static HRESULT ActivateProcessLoopback(
        DWORD targetPid,
        bool includeMode,
        void** outAudioClient);
    static HRESULT ActivateEndpointClient(
        bool isCapture,
        const std::wstring& endpointId,
        void** outAudioClient);

    mutable std::mutex m_tracksMutex;
    std::vector<std::unique_ptr<TrackRuntime>> m_tracks;
    int m_masterMixIndex = -1;
    std::vector<uint32_t> m_sourceTrackIndices;

    std::mutex m_mixMutex;
    std::vector<std::deque<int16_t>> m_mixQueues;
    std::vector<size_t> m_mixSkipFrames;
    std::vector<int16_t> m_mixScratch;
    MasterMixLimiter m_masterLimiter;

    AudioPacketCallback m_onPacket;
    int64_t m_sessionStartQpc = 0;
    int64_t m_qpcFreq = 10000000;
    HANDLE m_stopEvent = nullptr;
    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_discontinuities{0};

    void* m_enumerator = nullptr; // IMMDeviceEnumerator*
    void* m_notifyClient = nullptr; // DeviceNotifyClient*
};

} // namespace zerocap
