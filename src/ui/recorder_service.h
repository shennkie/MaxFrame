#pragma once

#include "core/audio_dsp.h"
#include "core/audio_wasapi.h"
#include "core/dxgi_adapter.h"
#include "core/nvenc_encoder.h"
#include "core/video_processor.h"
#include "ui/hotkey_manager.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zerocap {

struct AppSettings {
    // Capture & display (Zero-Latency defaults: DXGI DDA direct scanout — preserves Independent Flip)
    std::wstring captureMode = L"dda";   // "dda" (lowest latency) or "wgc"
    std::wstring captureTarget = L"auto_game"; // "auto_game", "monitor", or "window:<exe>"
    uint32_t monitorIndex = 0;
    uint32_t outputHeight = 0;           // 0 = native, 1440, 1080, 720
    bool captureCursor = true;

    // Pure NVIDIA NVENC Pro settings (Zero-Overhead Pure ASIC defaults — 0% CUDA/3D contention!)
    std::wstring codec = L"auto";        // "auto", "av1", "hevc", "h264"
    std::wstring nvencPreset = L"p5";    // "p1".."p7" (Pure ASIC P5 on RTX 40/50)
    std::wstring nvencTuning = L"hq";    // "hq", "uhq", "ll", "ull"
    std::wstring nvencMultipass = L"disabled"; // "disabled" (1-Pass Pure ASIC), "qres", "fullres"
    std::wstring scaleFilter = L"auto";  // "auto", "lanczos2", "bilinear"
    std::wstring timingMode = L"cfr";    // "cfr", "vrr"
    std::wstring rateControl = L"vbr";   // "vbr", "cqp", "cbr"
    uint32_t cqpQp = 20;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitrateKbps = 0;            // 0 = auto
    uint32_t bFrames = 0;
    bool spatialAq = false;
    bool temporalAq = false;
    uint32_t lookaheadFrames = 0;
    uint32_t lookaheadLevel = 0;         // 0..3 or 15=Auto
    bool temporalFilter = false;         // Blackwell Temporal Filtering
    bool roiCompetitiveMode = true;      // NVENC ROI QP-Delta Map (Crosshair + HUD — 0% GPU cost)
    bool tenBitSdr = true;               // 10-bit BT.709 P010 SDR (zero dark/smoke banding — 0% GPU cost)
    bool splitFrameAuto = false;
    bool hybridMp4 = true;               // OBS-class Hybrid MP4 flat moov finalizer
    bool instantDiscordProxy = false;    // Optional Dual-NVENC 720p30 <10MB Discord proxy ring
    std::wstring autoHighlightMode = L"off"; // "off", "low", "balanced", "high"
    std::wstring hdrMode = L"auto";      // "off", "on", "auto"
    std::wstring toneMap = L"bt2390";    // "none", "bt2390", "mobius", "hable", "reinhard"

    // Replay & recording
    std::wstring replayStorageMode = L"ram"; // "ram" (default, zero SSD wear) or "disk" (optional SSD temp cache)
    double replayWindowSec = 1200.0;     // 20-minute default Instant Replay window (up to 60 min)
    uint64_t maxRamMb = 4096;
    uint64_t maxDiskMb = 8192;           // Default 8 GiB cap when SSD Disk mode is enabled
    std::wstring replayDiskDir;          // Empty = <appDataDir>\ReplayCache
    bool resetOnSave = false;
    bool chimesEnabled = true;
    bool hudEnabled = false;             // OFF by default — never disturbs Direct Flip / MPO!
    bool autoDetectGames = true;
    bool recordDesktop = false;          // Default Game Only — waits for a game before starting Instant Replay
    bool autoStartReplayOnGame = true;
    bool startWithWindows = true;
    bool autoStartReplayOnLaunch = false;
    double maxClipsGb = 0.0;             // 0 = unlimited
    std::wstring customClipsDir;

    // Audio routing (persisted by .exe name & immutable WASAPI Device ID — never ephemeral PIDs!)
    bool audioMaster = true;
    bool audioSystem = true;
    std::wstring audioSystemId;
    bool audioMic = true;
    std::wstring audioMicId;
    int audioMicIndex = -1;
    uint32_t audioBitrateKbps = 192;
    std::wstring audioCodec = L"aac";    // "aac" or "flac"
    std::wstring includeExe;
    std::wstring excludeExe;
    TrackDspConfig micDsp;

    // Raw Input customizable hotkeys
    HotkeyConfig hotkeys;
    std::wstring pttKey = L"V";          // "V", "CAPS", "LALT", "TILDE", "MOUSE4", "MOUSE5"

    int settingsVersion = 8;
    std::wstring updateRepo = L"shennkie/MaxFrame";
};

enum class SessionState {
    Idle,
    ReplayArmed,
    Recording,
    ReplayActive,
    BothActive
};

class RecorderService {
public:
    using JsonEventCallback = std::function<void(const std::wstring& json)>;
    using StatusCallback = std::function<void(SessionState state, bool micMuted, const std::wstring& toast)>;
    using HotkeyConfigCallback = std::function<void(const HotkeyConfig& cfg)>;

    RecorderService();
    ~RecorderService();

    RecorderService(const RecorderService&) = delete;
    RecorderService& operator=(const RecorderService&) = delete;

    void Initialize(bool syncStartupReg = true);
    void Shutdown();

    void SetEventCallback(JsonEventCallback cb);
    void SetStatusCallback(StatusCallback cb);
    void SetHotkeyConfigCallback(HotkeyConfigCallback cb);

    std::wstring ClipsDir() const;
    bool IsPortableMode() const { return m_portableMode; }
    AppSettings GetSettings() const;
    void UpdateSettingsFromJson(const std::wstring& json);

    SessionState State() const { return m_state.load(std::memory_order_acquire); }
    bool IsMicMuted() const { return m_micMuted.load(std::memory_order_acquire); }
    double BufferedDurationSec() const { return m_bufferSec.load(std::memory_order_acquire); }
    double ActiveReplayWindowSec() const { return m_activeReplayWindowSec.load(std::memory_order_acquire); }
    std::wstring ActiveTargetShortName() const;
    static bool IsValidClipBasename(const std::wstring& name);
    bool ToggleRecord();
    bool ToggleReplay();
    bool ToggleDesktopCapture();
    void OnGamePollTick();
    HotkeyConfig GetEffectiveHotkeyConfig() const;
    static std::vector<AudioTrackSpec> BuildAudioTrackSpecs(const AppSettings& cfg, bool micMuted);
    bool SaveReplayNow(double lastSeconds = 0.0);
    bool SaveDiscordProxyNow();
    bool AddBookmarkNow();
    bool ToggleMicMute();
    void SetPttActive(bool active);
    void StopSessionAsync();
    void StopSessionBlocking();

    std::wstring BuildStateJson() const;
    std::wstring BuildSettingsJson() const;
    std::wstring BuildProbeJson() const;
    std::wstring BuildClipsJson() const;
    std::wstring BuildProcessesJson() const;

    void HandleUiCommand(const std::wstring& json);
    void OpenClipsFolder() const;
    bool CopyFileToClipboard(const std::wstring& filePath) const;

    void TriggerTrimAsync(const std::wstring& filename, double startSec, double endSec, bool smartCut);
    void TriggerDiscordExportAsync(
        const std::wstring& filename,
        const std::wstring& codec,
        const std::wstring& toneMap,
        double targetSizeMb,
        bool verticalCrop9x16,
        double startSec,
        double endSec);
    void CancelActiveExport();
    void TriggerUpdateCheckAsync();

    // Extracts a sliding window of verified 48 kHz IEEE Float32 stereo PCM (RIFF/WAVE) from Track 1 audio
    // of a saved clip using MF SourceReader (audio-only — skips decoding 200MB+ video streams!).
    bool ExtractClipAudioWav(
        const std::wstring& clipName,
        double startSec,
        double durationSec,
        std::vector<uint8_t>& outWav,
        double& outActualStartSec,
        double& outDurationSec) const;

    void RunAsyncTask(std::function<void()> task) { EnqueueBgTask(std::move(task)); }
    void RunAudioExtractTask(std::function<void()> task);

private:
    bool ValidateClipBasename(const std::wstring& name, std::wstring& outFullPath) const;
    void LoadSettings();
    void SaveSettings() const;
    bool ApplyAutoStartRegistry(bool enable) const;
    SessionState ComputeStateLocked() const;
    void RestartReplaySessionFromBg();
    bool HasUiListener() const;
    void EmitJson(const std::wstring& json);
    void NotifyStatus(const std::wstring& toast = L"");
    std::wstring MakeTimestampedPath(const std::wstring& prefix) const;
    std::wstring ResolveReplayDiskDir(const AppSettings& s) const;
    void EnsureSessionRunningLocked();
    void SessionThreadMain();
    void EnqueueBgTask(std::function<void()> task);
    void WorkerLoop();
    void AudioWorkerLoop();
    void StartWorkerPool();
    void StopWorkerPool();

    bool m_portableMode = false;
    std::wstring m_clipsDir;
    std::wstring m_settingsPath;
    std::wstring m_appDataDir;

    mutable std::mutex m_settingsMutex;
    AppSettings m_settings;

    mutable std::mutex m_cbMutex;
    JsonEventCallback m_onJsonEvent;
    StatusCallback m_onStatus;
    HotkeyConfigCallback m_onHotkeyConfig;

    std::mutex m_sessionMutex;
    std::thread m_sessionThread;
    std::atomic<bool> m_sessionActive{false};
    std::atomic<bool> m_recordWanted{false};
    std::atomic<bool> m_replayWanted{false};
    std::atomic<bool> m_replayArmed{false};
    std::atomic<bool> m_restartReplayPending{false};
    std::atomic<bool> m_disarmToArmedPending{false};
    std::atomic<bool> m_cursorCaptureLive{true};
    std::atomic<bool> m_autoHighlightLive{false};
    std::atomic<bool> m_resetOnSaveLive{false};
    std::atomic<DWORD> m_trackedGamePid{0};
    std::atomic<DWORD> m_userDisarmedGamePid{0};
    std::atomic<ULONGLONG> m_noGameSinceTick{0};
    std::atomic<bool> m_stopFlag{false};
    std::atomic<bool> m_saveReplayFlag{false};
    std::atomic<bool> m_saveDiscordProxyFlag{false};
    std::atomic<bool> m_discordProxyActive{false};
    std::atomic<double> m_saveReplayLastSec{0.0};
    std::atomic<uint64_t> m_lastSaveTickMs{0};
    std::atomic<double> m_activeReplayWindowSec{1200.0};
    std::atomic<bool> m_bookmarkFlag{false};
    std::atomic<bool> m_micMuted{false};
    std::atomic<bool> m_pttActive{true};
    std::atomic<bool> m_exportCancelFlag{false};
    std::atomic<SessionState> m_state{SessionState::Idle};

    // Live telemetry
    std::atomic<double> m_elapsedSec{0.0};
    std::atomic<double> m_bufferRamMb{0.0};
    std::atomic<double> m_bufferDiskMb{0.0};
    std::atomic<bool> m_activeReplayDiskMode{false};
    std::atomic<double> m_bufferSec{0.0};
    std::atomic<double> m_liveFps{0.0};
    std::atomic<uint64_t> m_droppedFrames{0};
    std::atomic<uint32_t> m_recoveries{0};
    std::atomic<uint32_t> m_autoHighlights{0};
    std::atomic<float> m_micPeakDb{-96.0f};
    std::atomic<float> m_sysPeakDb{-96.0f};
    mutable std::mutex m_metaMutex;
    std::wstring m_activeEncoderSummary;
    std::wstring m_activeGameTitle;
    std::wstring m_activeGameDisplay;
    std::wstring m_activeCaptureTarget;
    bool m_lockedGameWindow = false;
    std::wstring m_activeRecordingFile;

    // Single bounded worker thread for trims/exports/saves + dedicated cancelable audio extraction worker
    // so slow-mo playback NEVER stalls behind 30-second Discord exports or Replay saves!
    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::deque<std::function<void()>> m_workerQueue;
    bool m_workerStop = false;
    std::thread m_workerThread;

    std::mutex m_audioWorkerMutex;
    std::condition_variable m_audioWorkerCv;
    std::deque<std::function<void()>> m_audioWorkerQueue;
    bool m_audioWorkerStop = false;
    std::thread m_audioWorkerThread;

    // Active AudioEngine pointer for live mute/PTT/DSP control
    std::mutex m_audioPtrMutex;
    class AudioEngine* m_liveAudio = nullptr;
    int m_liveMicTrackIdx = -1;
    class NvencEncoder* m_liveEncoder = nullptr;
};

} // namespace zerocap
