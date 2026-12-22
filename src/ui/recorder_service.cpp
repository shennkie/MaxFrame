#include "ui/recorder_service.h"

#include "clip_manager/discord_export.h"
#include "clip_manager/trimmer.h"
#include "core/audio_wasapi.h"
#include "core/capture_dda.h"
#include "core/capture_wgc.h"
#include "core/muxer_fmp4.h"
#include "core/nvdec_decoder.h"
#include "core/nvenc_encoder.h"
#include "core/ring_buffer.h"
#include "core/smart_highlights.h"
#include "core/watchdog.h"
#include "ui/game_detector.h"
#include "updater/github_updater.h"

#include <windows.h>
#include <commdlg.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shellapi.h>
#include <avrt.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winrt/base.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <sstream>

using json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

std::string WToU8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring U8ToW(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring UrlEncodeFilename(const std::wstring& w) {
    const std::string u8 = WToU8(w);
    std::wstring out;
    out.reserve(u8.size() * 2);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (unsigned char c : u8) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring full(buf, len);
    const size_t sl = full.find_last_of(L"\\/");
    return (sl != std::wstring::npos) ? full.substr(0, sl) : L".";
}

std::wstring GetKnownFolderDir(REFKNOWNFOLDERID id, const wchar_t* sub) {
    PWSTR raw = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        path = raw;
        CoTaskMemFree(raw);
    }
    if (path.empty()) path = GetExeDir();
    if (sub) {
        path += L"\\";
        path += sub;
        SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    }
    return path;
}

ToneMapMode ParseToneMap(const std::wstring& s) {
    if (s == L"bt2390") return ToneMapMode::Bt2390;
    if (s == L"mobius") return ToneMapMode::Mobius;
    if (s == L"hable") return ToneMapMode::Hable;
    if (s == L"reinhard") return ToneMapMode::Reinhard;
    return ToneMapMode::None;
}

NvencPreset ParsePreset(const std::wstring& s) {
    if (s == L"p1") return NvencPreset::P1;
    if (s == L"p2") return NvencPreset::P2;
    if (s == L"p3") return NvencPreset::P3;
    if (s == L"p4") return NvencPreset::P4;
    if (s == L"p6") return NvencPreset::P6;
    if (s == L"p7") return NvencPreset::P7;
    return NvencPreset::P5;
}

RateControlMode ParseRc(const std::wstring& s) {
    if (s == L"cqp") return RateControlMode::QualityCqp;
    if (s == L"cbr") return RateControlMode::Cbr;
    return RateControlMode::PeakConstrainedVbr;
}

NvencTuning ParseTuning(const std::wstring& s) {
    if (s == L"uhq") return NvencTuning::UltraHighQuality;
    if (s == L"ll") return NvencTuning::LowLatency;
    if (s == L"ull") return NvencTuning::UltraLowLatency;
    return NvencTuning::HighQuality;
}

NvencMultiPass ParseMultiPass(const std::wstring& s) {
    if (s == L"qres") return NvencMultiPass::QuarterRes;
    if (s == L"fullres") return NvencMultiPass::FullRes;
    return NvencMultiPass::Disabled;
}

ScaleFilter ParseScaleFilter(const std::wstring& s) {
    if (s == L"lanczos2") return ScaleFilter::Lanczos2;
    if (s == L"bilinear") return ScaleFilter::Bilinear;
    return ScaleFilter::Auto;
}

HighlightSensitivity ParseHighlightSens(const std::wstring& s) {
    if (s == L"low") return HighlightSensitivity::Low;
    if (s == L"balanced") return HighlightSensitivity::Balanced;
    if (s == L"high") return HighlightSensitivity::High;
    return HighlightSensitivity::Off;
}

double GetTotalSystemRamGb() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        return static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
    }
    return 16.0;
}

uint64_t ComputeRecommendedRamCapMb() {
    const double gb = GetTotalSystemRamGb();
    if (gb >= 24.0) return 4096;
    if (gb >= 14.0) return 2560;
    return 1024;
}

std::wstring ExtractBasename(const std::wstring& fullPath) {
    const size_t sl = fullPath.find_last_of(L"\\/");
    return (sl != std::wstring::npos) ? fullPath.substr(sl + 1) : fullPath;
}

struct WindowProcEntry {
    DWORD pid = 0;
    HWND hwnd = nullptr;
    std::wstring title;
    std::wstring exeName;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return TRUE;
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hwnd, title.data(), len + 1);
    title.resize(static_cast<size_t>(len));

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return TRUE;

    auto* list = reinterpret_cast<std::vector<WindowProcEntry>*>(lp);
    std::wstring exeName;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        wchar_t path[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
            std::wstring full(path, sz);
            const size_t sl = full.find_last_of(L"\\/");
            exeName = (sl != std::wstring::npos) ? full.substr(sl + 1) : full;
        }
        CloseHandle(hProc);
    }

    if (title.size() > 48) title = title.substr(0, 45) + L"...";
    list->push_back({pid, hwnd, title, exeName});
    return list->size() < 48;
}

std::wstring MakeUniquePath(const std::wstring& dir, const std::wstring& stem, const std::wstring& ext) {
    static std::mutex s_uniqueMtx;
    std::lock_guard<std::mutex> lock(s_uniqueMtx);
    auto pathTaken = [](const std::wstring& p) {
        return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES ||
               GetFileAttributesW((p + L".part").c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    std::wstring candidate = dir + L"\\" + stem + ext;
    if (!pathTaken(candidate)) return candidate;
    for (int i = 1; i < 1000; ++i) {
        candidate = dir + L"\\" + stem + L"_" + std::to_wstring(i) + ext;
        if (!pathTaken(candidate)) return candidate;
    }
    return candidate;
}

std::wstring PickFolderDialog(const std::wstring& initial) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        if (!initial.empty()) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
                dlg->SetFolder(item);
                item->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(nullptr))) {
            IShellItem* res = nullptr;
            if (SUCCEEDED(dlg->GetResult(&res)) && res) {
                PWSTR p = nullptr;
                if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    result = p;
                    CoTaskMemFree(p);
                }
                res->Release();
            }
        }
        dlg->Release();
    }
    return result;
}

} // namespace

RecorderService::RecorderService() = default;

RecorderService::~RecorderService() {
    Shutdown();
}

void RecorderService::Initialize(bool syncStartupReg) {
    const std::wstring exeDir = GetExeDir();
    const std::wstring flagPath = exeDir + L"\\portable.flag";
    m_portableMode = (GetFileAttributesW(flagPath.c_str()) != INVALID_FILE_ATTRIBUTES);

    if (m_portableMode) {
        m_appDataDir = exeDir + L"\\Data";
        m_clipsDir = exeDir + L"\\Clips";
        SHCreateDirectoryExW(nullptr, m_appDataDir.c_str(), nullptr);
        SHCreateDirectoryExW(nullptr, m_clipsDir.c_str(), nullptr);
    } else {
        m_appDataDir = GetKnownFolderDir(FOLDERID_LocalAppData, L"MaxFrame");
        m_clipsDir = GetKnownFolderDir(FOLDERID_Videos, L"MaxFrame");
        // Seamless one-time migration if upgrading from legacy ZeroCap non-portable install
        const std::wstring newSettings = m_appDataDir + L"\\settings.json";
        if (GetFileAttributesW(newSettings.c_str()) == INVALID_FILE_ATTRIBUTES) {
            const std::wstring legacySettings = GetKnownFolderDir(FOLDERID_LocalAppData, L"ZeroCap") + L"\\settings.json";
            if (GetFileAttributesW(legacySettings.c_str()) != INVALID_FILE_ATTRIBUTES) {
                CopyFileW(legacySettings.c_str(), newSettings.c_str(), TRUE);
            }
        }
    }
    m_settingsPath = m_appDataDir + L"\\settings.json";

    {
        std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings.maxRamMb = ComputeRecommendedRamCapMb();
    }
    LoadSettings();
    {
        const auto s = GetSettings();
        m_cursorCaptureLive.store(s.captureCursor, std::memory_order_release);
        m_autoHighlightLive.store(s.autoHighlightMode != L"off", std::memory_order_release);
        m_resetOnSaveLive.store(s.resetOnSave, std::memory_order_release);
        if (!s.customClipsDir.empty() && GetFileAttributesW(s.customClipsDir.c_str()) != INVALID_FILE_ATTRIBUTES) {
            m_clipsDir = s.customClipsDir;
        }
        // Re-sync HKCU Run key on every real launch (keeps moved/upgraded portable builds working!).
        if (syncStartupReg && s.startWithWindows) {
            ApplyAutoStartRegistry(true);
        }
        // Clean up any orphaned SSD replay temp segments left by a prior hard crash/power loss.
        RingBuffer::CleanupStaleDiskCache(m_appDataDir + L"\\ReplayCache");
        if (!s.replayDiskDir.empty()) {
            RingBuffer::CleanupStaleDiskCache(s.replayDiskDir);
        }
    }
    StartWorkerPool();
}

void RecorderService::Shutdown() {
    StopSessionBlocking();
    StopWorkerPool();
}

std::wstring RecorderService::ClipsDir() const {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    return m_clipsDir;
}

void RecorderService::StartWorkerPool() {
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (!m_workerThread.joinable()) {
            m_workerStop = false;
            m_workerThread = std::thread(&RecorderService::WorkerLoop, this);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_audioWorkerMutex);
        if (!m_audioWorkerThread.joinable()) {
            m_audioWorkerStop = false;
            m_audioWorkerThread = std::thread(&RecorderService::AudioWorkerLoop, this);
        }
    }
}

void RecorderService::StopWorkerPool() {
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_workerStop = true;
    }
    m_workerCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_audioWorkerMutex);
        m_audioWorkerStop = true;
    }
    m_audioWorkerCv.notify_all();
    if (m_audioWorkerThread.joinable()) {
        m_audioWorkerThread.join();
    }
}

void RecorderService::EnqueueBgTask(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_workerQueue.push_back(std::move(task));
    }
    m_workerCv.notify_one();
}

void RecorderService::RunAudioExtractTask(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(m_audioWorkerMutex);
        m_audioWorkerQueue.push_back(std::move(task));
    }
    m_audioWorkerCv.notify_one();
}

void RecorderService::WorkerLoop() {
    THREAD_POWER_THROTTLING_STATE eco{};
    eco.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    eco.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    eco.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &eco, sizeof(eco));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(m_workerMutex);
            m_workerCv.wait(lock, [&]() { return m_workerStop || !m_workerQueue.empty(); });
            if (m_workerStop && m_workerQueue.empty()) break;
            task = std::move(m_workerQueue.front());
            m_workerQueue.pop_front();
        }
        if (task) task();
    }
    if (comInit) CoUninitialize();
}

void RecorderService::AudioWorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(m_audioWorkerMutex);
            m_audioWorkerCv.wait(lock, [&]() { return m_audioWorkerStop || !m_audioWorkerQueue.empty(); });
            if (m_audioWorkerStop && m_audioWorkerQueue.empty()) break;
            task = std::move(m_audioWorkerQueue.front());
            m_audioWorkerQueue.pop_front();
        }
        if (task) task();
    }
    if (comInit) CoUninitialize();
}

void RecorderService::SetEventCallback(JsonEventCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onJsonEvent = std::move(cb);
}

void RecorderService::SetStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onStatus = std::move(cb);
}

void RecorderService::SetHotkeyConfigCallback(HotkeyConfigCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onHotkeyConfig = std::move(cb);
}

bool RecorderService::HasUiListener() const {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    return static_cast<bool>(m_onJsonEvent);
}

void RecorderService::EmitJson(const std::wstring& jsonStr) {
    JsonEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        cb = m_onJsonEvent;
    }
    if (cb) cb(jsonStr);
}

void RecorderService::NotifyStatus(const std::wstring& toast) {
    StatusCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        cb = m_onStatus;
    }
    if (cb) cb(State(), IsMicMuted(), toast);
}

bool RecorderService::IsValidClipBasename(const std::wstring& name) {
    if (name.empty() || name.size() > 240) return false;
    if (name.find(L"..") != std::wstring::npos ||
        name.find(L'\\') != std::wstring::npos ||
        name.find(L'/') != std::wstring::npos ||
        name.find(L':') != std::wstring::npos) {
        return false;
    }
    return true;
}

bool RecorderService::ValidateClipBasename(const std::wstring& name, std::wstring& outFullPath) const {
    if (!IsValidClipBasename(name)) return false;
    const std::wstring clipsDir = ClipsDir();
    const std::wstring candidate = clipsDir + L"\\" + name;
    DWORD baseNeed = GetFullPathNameW(clipsDir.c_str(), 0, nullptr, nullptr);
    DWORD tgtNeed = GetFullPathNameW(candidate.c_str(), 0, nullptr, nullptr);
    if (baseNeed == 0 || tgtNeed == 0 || baseNeed > 32768 || tgtNeed > 32768) return false;
    std::wstring baseW(baseNeed, L'\0'), tgtW(tgtNeed, L'\0');
    const DWORD baseLen = GetFullPathNameW(clipsDir.c_str(), baseNeed, baseW.data(), nullptr);
    const DWORD tgtLen = GetFullPathNameW(candidate.c_str(), tgtNeed, tgtW.data(), nullptr);
    if (baseLen == 0 || tgtLen == 0) return false;
    baseW.resize(baseLen);
    tgtW.resize(tgtLen);
    if (!baseW.empty() && baseW.back() != L'\\') baseW.push_back(L'\\');
    if (_wcsnicmp(tgtW.c_str(), baseW.c_str(), baseW.size()) != 0) return false;
    outFullPath = std::move(tgtW);
    return true;
}

AppSettings RecorderService::GetSettings() const {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    return m_settings;
}

void RecorderService::LoadSettings() {
    HANDLE f = CreateFileW(m_settingsPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    std::string utf8;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < 262144) {
        utf8.resize(static_cast<size_t>(sz.QuadPart));
        DWORD rd = 0;
        if (!ReadFile(f, utf8.data(), static_cast<DWORD>(utf8.size()), &rd, nullptr)) utf8.clear();
        else utf8.resize(rd);
    }
    CloseHandle(f);
    if (utf8.empty()) return;

    bool migrated = false;
    try {
        const json j = json::parse(utf8);
        if (!j.is_object()) return;
        std::lock_guard<std::mutex> lock(m_settingsMutex);
        auto getS = [&](const char* k, std::wstring& dst) {
            if (j.contains(k) && j[k].is_string()) dst = U8ToW(j[k].get<std::string>());
        };
        auto getB = [&](const char* k, bool& dst) {
            if (j.contains(k) && j[k].is_boolean()) dst = j[k].get<bool>();
        };
        auto getU = [&](const char* k, uint32_t& dst) {
            if (j.contains(k) && j[k].is_number()) dst = static_cast<uint32_t>(std::max<int64_t>(0, j[k].get<int64_t>()));
        };
        auto getD = [&](const char* k, double& dst) {
            if (j.contains(k) && j[k].is_number()) dst = j[k].get<double>();
        };

        const int loadedVersion = j.value("settingsVersion", 0);

        getS("captureMode", m_settings.captureMode);
        getS("captureTarget", m_settings.captureTarget);
        if (m_settings.captureTarget.empty()) m_settings.captureTarget = L"auto_game";
        getU("monitorIndex", m_settings.monitorIndex);
        getU("outputHeight", m_settings.outputHeight);
        getB("captureCursor", m_settings.captureCursor);
        getS("codec", m_settings.codec);
        getS("nvencPreset", m_settings.nvencPreset);
        getS("nvencTuning", m_settings.nvencTuning);
        getS("nvencMultipass", m_settings.nvencMultipass);
        getS("scaleFilter", m_settings.scaleFilter);
        getS("timingMode", m_settings.timingMode);
        getS("rateControl", m_settings.rateControl);
        getU("cqpQp", m_settings.cqpQp);
        getU("fpsNum", m_settings.fpsNum);
        getU("fpsDen", m_settings.fpsDen);
        getU("bitrateKbps", m_settings.bitrateKbps);
        getU("bFrames", m_settings.bFrames);
        getB("spatialAq", m_settings.spatialAq);
        getB("temporalAq", m_settings.temporalAq);
        getU("lookaheadFrames", m_settings.lookaheadFrames);
        getU("lookaheadLevel", m_settings.lookaheadLevel);
        getB("temporalFilter", m_settings.temporalFilter);
        getB("roiCompetitiveMode", m_settings.roiCompetitiveMode);
        getB("tenBitSdr", m_settings.tenBitSdr);
        getB("splitFrameAuto", m_settings.splitFrameAuto);
        getB("hybridMp4", m_settings.hybridMp4);
        getB("instantDiscordProxy", m_settings.instantDiscordProxy);
        getS("autoHighlightMode", m_settings.autoHighlightMode);
        getS("hdrMode", m_settings.hdrMode);
        getS("toneMap", m_settings.toneMap);
        getS("replayStorageMode", m_settings.replayStorageMode);
        if (m_settings.replayStorageMode != L"disk") m_settings.replayStorageMode = L"ram";
        getD("replayWindowSec", m_settings.replayWindowSec);
        m_settings.replayWindowSec = std::clamp(m_settings.replayWindowSec, 15.0, 3600.0);
        if (j.contains("maxRamMb") && j["maxRamMb"].is_number()) {
            m_settings.maxRamMb = static_cast<uint64_t>(std::clamp(j["maxRamMb"].get<double>(), 128.0, 16384.0));
        }
        if (j.contains("maxDiskMb") && j["maxDiskMb"].is_number()) {
            m_settings.maxDiskMb = static_cast<uint64_t>(std::clamp(j["maxDiskMb"].get<double>(), 256.0, 65536.0));
        }
        getS("replayDiskDir", m_settings.replayDiskDir);
        getB("resetOnSave", m_settings.resetOnSave);
        getB("chimesEnabled", m_settings.chimesEnabled);
        getB("hudEnabled", m_settings.hudEnabled);
        getB("autoDetectGames", m_settings.autoDetectGames);
        getB("recordDesktop", m_settings.recordDesktop);
        getB("autoStartReplayOnGame", m_settings.autoStartReplayOnGame);
        getB("startWithWindows", m_settings.startWithWindows);
        getB("autoStartReplayOnLaunch", m_settings.autoStartReplayOnLaunch);
        getS("pttKey", m_settings.pttKey);
        if (m_settings.pttKey.empty()) m_settings.pttKey = L"V";
        getD("maxClipsGb", m_settings.maxClipsGb);
        getS("customClipsDir", m_settings.customClipsDir);
        getB("audioMaster", m_settings.audioMaster);
        getB("audioSystem", m_settings.audioSystem);
        getS("audioSystemId", m_settings.audioSystemId);
        getB("audioMic", m_settings.audioMic);
        getS("audioMicId", m_settings.audioMicId);
        if (j.contains("audioMicIndex") && j["audioMicIndex"].is_number_integer()) {
            m_settings.audioMicIndex = j["audioMicIndex"].get<int>();
        }
        getU("audioBitrateKbps", m_settings.audioBitrateKbps);
        getS("audioCodec", m_settings.audioCodec);
        getS("includeExe", m_settings.includeExe);
        getS("excludeExe", m_settings.excludeExe);
        getS("updateRepo", m_settings.updateRepo);
        if (m_settings.updateRepo.empty() || m_settings.updateRepo == L"zerocap/zerocap") {
            m_settings.updateRepo = L"shennkie/MaxFrame";
        }
        if (j.contains("micDsp") && j["micDsp"].is_object()) {
            const auto& d = j["micDsp"];
            if (d.contains("gainDb") && d["gainDb"].is_number()) m_settings.micDsp.gainDb = d["gainDb"].get<float>();
            if (d.contains("monoDownmix") && d["monoDownmix"].is_boolean()) m_settings.micDsp.monoDownmix = d["monoDownmix"].get<bool>();
            if (d.contains("highPass80Hz") && d["highPass80Hz"].is_boolean()) m_settings.micDsp.highPass80Hz = d["highPass80Hz"].get<bool>();
            if (d.contains("noiseSuppress") && d["noiseSuppress"].is_boolean()) m_settings.micDsp.noiseSuppressEnabled = d["noiseSuppress"].get<bool>();
            if (d.contains("noiseGate") && d["noiseGate"].is_boolean()) m_settings.micDsp.noiseGateEnabled = d["noiseGate"].get<bool>();
            if (d.contains("gateThresholdDb") && d["gateThresholdDb"].is_number()) m_settings.micDsp.gateThresholdDb = d["gateThresholdDb"].get<float>();
            if (d.contains("compressor") && d["compressor"].is_boolean()) m_settings.micDsp.compressorEnabled = d["compressor"].get<bool>();
            if (d.contains("pushToTalk") && d["pushToTalk"].is_boolean()) m_settings.micDsp.pushToTalk = d["pushToTalk"].get<bool>();
        }

        // One-time v0.6.1 Zero-Latency migration from legacy v0.6.0 (settingsVersion <= 4):
        // disables overlay HUD, CUDA Lookahead/AQ, 2-Pass, Split-Frame, Discord Proxy, and switches to DXGI DDA.
        // Any choices made after migration (settingsVersion >= 5) are preserved untouched.
        if (loadedVersion < 5) {
            m_settings.hudEnabled = false;
            m_settings.captureMode = L"dda";
            m_settings.nvencMultipass = L"disabled";
            m_settings.bFrames = 0;
            m_settings.spatialAq = false;
            m_settings.temporalAq = false;
            m_settings.lookaheadFrames = 0;
            m_settings.lookaheadLevel = 0;
            m_settings.splitFrameAuto = false;
            m_settings.instantDiscordProxy = false;
            migrated = true;
        }
        // One-time v0.7.1 migration (settingsVersion <= 5):
        // sets Game-Only Instant Replay default (recordDesktop=false) and autoStartReplayOnGame=true.
        if (loadedVersion < 6) {
            m_settings.recordDesktop = false;
            m_settings.autoStartReplayOnGame = true;
            migrated = true;
        }
        // One-time v0.7.2 migration (settingsVersion <= 6):
        // defaults Record Microphone ON and Start with Windows ON.
        if (loadedVersion < 7) {
            m_settings.audioMic = true;
            m_settings.startWithWindows = true;
            migrated = true;
        }
        // One-time v0.7.5 Free-Quality migration (settingsVersion <= 7):
        // upgrades Pure-ASIC P4 -> P5 and enables 10-bit SDR + Competitive ROI QP-Delta (0% CUDA/3D cost).
        if (loadedVersion < 8) {
            if (m_settings.nvencPreset == L"p4") m_settings.nvencPreset = L"p5";
            m_settings.tenBitSdr = true;
            m_settings.roiCompetitiveMode = true;
            migrated = true;
        }
        m_settings.settingsVersion = 8;
    } catch (...) {}
    if (migrated) {
        SaveSettings();
    }
}

void RecorderService::SaveSettings() const {
    const std::string utf8 = WToU8(BuildSettingsJson());
    const std::wstring tmp = m_settingsPath + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    const bool ok = WriteFile(f, utf8.data(), static_cast<DWORD>(utf8.size()), &wr, nullptr) && wr == utf8.size();
    if (ok) FlushFileBuffers(f);
    CloseHandle(f);
    if (ok) {
        MoveFileExW(tmp.c_str(), m_settingsPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } else {
        DeleteFileW(tmp.c_str());
    }
}

bool RecorderService::ApplyAutoStartRegistry(bool enable) const {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = true;
    if (enable) {
        wchar_t exe[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            RegCloseKey(hKey);
            return false;
        }
        std::wstring cmd = L"\"" + std::wstring(exe, len) + L"\" --minimized";
        ok = (RegSetValueExW(hKey, L"MaxFrame", 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(cmd.c_str()),
                             static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
        RegDeleteValueW(hKey, L"ZeroCap");
    } else {
        const LSTATUS s1 = RegDeleteValueW(hKey, L"MaxFrame");
        RegDeleteValueW(hKey, L"ZeroCap");
        ok = (s1 == ERROR_SUCCESS || s1 == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hKey);
    return ok;
}

HotkeyConfig RecorderService::GetEffectiveHotkeyConfig() const {
    const AppSettings s = GetSettings();
    HotkeyConfig hc = s.hotkeys;
    uint32_t pttVk = 0;
    if (s.pttKey == L"V") pttVk = 'V';
    else if (s.pttKey == L"CAPS") pttVk = VK_CAPITAL;
    else if (s.pttKey == L"LALT") pttVk = VK_LMENU;
    else if (s.pttKey == L"TILDE") pttVk = VK_OEM_3;
    else if (s.pttKey == L"MOUSE4") pttVk = VK_XBUTTON1;
    else if (s.pttKey == L"MOUSE5") pttVk = VK_XBUTTON2;
    else if (s.pttKey.size() == 1) pttVk = static_cast<uint32_t>(std::towupper(s.pttKey[0]));
    hc.pushToTalk = HotkeyBinding{pttVk, false, false, false, (s.audioMic && s.micDsp.pushToTalk && pttVk != 0)};
    return hc;
}

std::vector<AudioTrackSpec> RecorderService::BuildAudioTrackSpecs(const AppSettings& cfg, bool micMuted) {
    AudioRoutingParams p;
    p.audioMaster = cfg.audioMaster;
    p.audioSystem = cfg.audioSystem;
    p.audioSystemId = cfg.audioSystemId;
    p.audioMic = cfg.audioMic;
    p.micMuted = micMuted;
    p.audioMicId = cfg.audioMicId;
    p.audioMicIndex = cfg.audioMicIndex;
    p.audioBitrateKbps = cfg.audioBitrateKbps;
    p.codec = (cfg.audioCodec == L"flac") ? AudioCodec::Flac : AudioCodec::AacLc;
    p.includeExe = cfg.includeExe;
    p.excludeExe = cfg.excludeExe;
    p.micDsp = cfg.micDsp;
    return BuildAudioTrackSpecsFromRouting(p);
}

void RecorderService::UpdateSettingsFromJson(const std::wstring& jsonW) {
    bool regStart = false;
    bool prevRegStart = false;
    bool deskMode = false;
    bool prevDeskMode = false;
    bool prevPtt = false;
    bool newPtt = false;
    bool structuralChanged = false;
    AppSettings next;
    {
        std::lock_guard<std::mutex> lock(m_settingsMutex);
        const AppSettings prev = m_settings;
        prevRegStart = prev.startWithWindows;
        prevDeskMode = prev.recordDesktop;
        prevPtt = prev.micDsp.pushToTalk;
        try {
            const json j = json::parse(WToU8(jsonW));
            if (j.contains("captureMode") && j["captureMode"].is_string()) m_settings.captureMode = U8ToW(j["captureMode"].get<std::string>());
            if (j.contains("captureTarget") && j["captureTarget"].is_string()) {
                m_settings.captureTarget = U8ToW(j["captureTarget"].get<std::string>());
                if (m_settings.captureTarget.empty()) m_settings.captureTarget = L"auto_game";
            }
            if (j.contains("monitorIndex") && j["monitorIndex"].is_number()) m_settings.monitorIndex = static_cast<uint32_t>(std::max(0, j["monitorIndex"].get<int>()));
            if (j.contains("outputHeight") && j["outputHeight"].is_number()) m_settings.outputHeight = static_cast<uint32_t>(std::max(0, j["outputHeight"].get<int>()));
            if (j.contains("captureCursor") && j["captureCursor"].is_boolean()) m_settings.captureCursor = j["captureCursor"].get<bool>();
            if (j.contains("codec") && j["codec"].is_string()) m_settings.codec = U8ToW(j["codec"].get<std::string>());
            if (j.contains("nvencPreset") && j["nvencPreset"].is_string()) m_settings.nvencPreset = U8ToW(j["nvencPreset"].get<std::string>());
            if (j.contains("nvencTuning") && j["nvencTuning"].is_string()) m_settings.nvencTuning = U8ToW(j["nvencTuning"].get<std::string>());
            if (j.contains("nvencMultipass") && j["nvencMultipass"].is_string()) m_settings.nvencMultipass = U8ToW(j["nvencMultipass"].get<std::string>());
            if (j.contains("scaleFilter") && j["scaleFilter"].is_string()) m_settings.scaleFilter = U8ToW(j["scaleFilter"].get<std::string>());
            if (j.contains("timingMode") && j["timingMode"].is_string()) m_settings.timingMode = U8ToW(j["timingMode"].get<std::string>());
            if (j.contains("rateControl") && j["rateControl"].is_string()) m_settings.rateControl = U8ToW(j["rateControl"].get<std::string>());
            if (j.contains("cqpQp") && j["cqpQp"].is_number()) m_settings.cqpQp = static_cast<uint32_t>(std::clamp(j["cqpQp"].get<int>(), 12, 40));
            if (j.contains("fps") && j["fps"].is_string()) {
                const std::string fps = j["fps"].get<std::string>();
                if (fps == "59.94") { m_settings.fpsNum = 60000; m_settings.fpsDen = 1001; }
                else if (fps == "30") { m_settings.fpsNum = 30; m_settings.fpsDen = 1; }
                else if (fps == "120") { m_settings.fpsNum = 120; m_settings.fpsDen = 1; }
                else if (fps == "144") { m_settings.fpsNum = 144; m_settings.fpsDen = 1; }
                else if (fps == "240") { m_settings.fpsNum = 240; m_settings.fpsDen = 1; }
                else { m_settings.fpsNum = 60; m_settings.fpsDen = 1; }
            }
            if (j.contains("bitrateKbps") && j["bitrateKbps"].is_number()) {
                const int bk = j["bitrateKbps"].get<int>();
                m_settings.bitrateKbps = (bk <= 0) ? 0u : static_cast<uint32_t>(std::clamp(bk, 500, 240000));
            }
            if (j.contains("bFrames") && j["bFrames"].is_number()) m_settings.bFrames = static_cast<uint32_t>(std::clamp(j["bFrames"].get<int>(), 0, 7));
            if (j.contains("spatialAq") && j["spatialAq"].is_boolean()) m_settings.spatialAq = j["spatialAq"].get<bool>();
            if (j.contains("temporalAq") && j["temporalAq"].is_boolean()) m_settings.temporalAq = j["temporalAq"].get<bool>();
            if (j.contains("lookaheadFrames") && j["lookaheadFrames"].is_number()) m_settings.lookaheadFrames = static_cast<uint32_t>(std::clamp(j["lookaheadFrames"].get<int>(), 0, 31));
            if (j.contains("lookaheadLevel") && j["lookaheadLevel"].is_number()) {
                const int lv = j["lookaheadLevel"].get<int>();
                m_settings.lookaheadLevel = (lv == 15) ? 15u : static_cast<uint32_t>(std::clamp(lv, 0, 3));
            }
            if (j.contains("temporalFilter") && j["temporalFilter"].is_boolean()) m_settings.temporalFilter = j["temporalFilter"].get<bool>();
            if (j.contains("roiCompetitiveMode") && j["roiCompetitiveMode"].is_boolean()) m_settings.roiCompetitiveMode = j["roiCompetitiveMode"].get<bool>();
            if (j.contains("tenBitSdr") && j["tenBitSdr"].is_boolean()) m_settings.tenBitSdr = j["tenBitSdr"].get<bool>();
            if (j.contains("splitFrameAuto") && j["splitFrameAuto"].is_boolean()) m_settings.splitFrameAuto = j["splitFrameAuto"].get<bool>();
            if (j.contains("hybridMp4") && j["hybridMp4"].is_boolean()) m_settings.hybridMp4 = j["hybridMp4"].get<bool>();
            if (j.contains("instantDiscordProxy") && j["instantDiscordProxy"].is_boolean()) m_settings.instantDiscordProxy = j["instantDiscordProxy"].get<bool>();
            if (j.contains("autoHighlightMode") && j["autoHighlightMode"].is_string()) m_settings.autoHighlightMode = U8ToW(j["autoHighlightMode"].get<std::string>());
            if (j.contains("hdrMode") && j["hdrMode"].is_string()) m_settings.hdrMode = U8ToW(j["hdrMode"].get<std::string>());
            if (j.contains("toneMap") && j["toneMap"].is_string()) m_settings.toneMap = U8ToW(j["toneMap"].get<std::string>());
            if (j.contains("replayStorageMode") && j["replayStorageMode"].is_string()) {
                const std::wstring rm = U8ToW(j["replayStorageMode"].get<std::string>());
                m_settings.replayStorageMode = (rm == L"disk") ? L"disk" : L"ram";
            }
            if (j.contains("replayWindowSec") && j["replayWindowSec"].is_number()) m_settings.replayWindowSec = std::clamp(j["replayWindowSec"].get<double>(), 15.0, 3600.0);
            if (j.contains("maxRamMb") && j["maxRamMb"].is_number()) m_settings.maxRamMb = static_cast<uint64_t>(std::clamp(j["maxRamMb"].get<double>(), 128.0, 16384.0));
            if (j.contains("maxDiskMb") && j["maxDiskMb"].is_number()) m_settings.maxDiskMb = static_cast<uint64_t>(std::clamp(j["maxDiskMb"].get<double>(), 256.0, 65536.0));
            if (j.contains("replayDiskDir") && j["replayDiskDir"].is_string()) m_settings.replayDiskDir = U8ToW(j["replayDiskDir"].get<std::string>());
            if (j.contains("resetOnSave") && j["resetOnSave"].is_boolean()) m_settings.resetOnSave = j["resetOnSave"].get<bool>();
            if (j.contains("chimesEnabled") && j["chimesEnabled"].is_boolean()) m_settings.chimesEnabled = j["chimesEnabled"].get<bool>();
            if (j.contains("hudEnabled") && j["hudEnabled"].is_boolean()) m_settings.hudEnabled = j["hudEnabled"].get<bool>();
            if (j.contains("autoDetectGames") && j["autoDetectGames"].is_boolean()) m_settings.autoDetectGames = j["autoDetectGames"].get<bool>();
            if (j.contains("recordDesktop") && j["recordDesktop"].is_boolean()) m_settings.recordDesktop = j["recordDesktop"].get<bool>();
            if (j.contains("autoStartReplayOnGame") && j["autoStartReplayOnGame"].is_boolean()) m_settings.autoStartReplayOnGame = j["autoStartReplayOnGame"].get<bool>();
            if (j.contains("startWithWindows") && j["startWithWindows"].is_boolean()) m_settings.startWithWindows = j["startWithWindows"].get<bool>();
            if (j.contains("autoStartReplayOnLaunch") && j["autoStartReplayOnLaunch"].is_boolean()) m_settings.autoStartReplayOnLaunch = j["autoStartReplayOnLaunch"].get<bool>();
            if (j.contains("maxClipsGb") && j["maxClipsGb"].is_number()) m_settings.maxClipsGb = std::max(0.0, j["maxClipsGb"].get<double>());
            if (j.contains("audioMaster") && j["audioMaster"].is_boolean()) m_settings.audioMaster = j["audioMaster"].get<bool>();
            if (j.contains("audioSystem") && j["audioSystem"].is_boolean()) m_settings.audioSystem = j["audioSystem"].get<bool>();
            if (j.contains("audioSystemId") && j["audioSystemId"].is_string()) m_settings.audioSystemId = U8ToW(j["audioSystemId"].get<std::string>());
            if (j.contains("audioMic") && j["audioMic"].is_boolean()) m_settings.audioMic = j["audioMic"].get<bool>();
            if (j.contains("audioMicId") && j["audioMicId"].is_string()) m_settings.audioMicId = U8ToW(j["audioMicId"].get<std::string>());
            if (j.contains("audioMicIndex") && j["audioMicIndex"].is_number_integer()) m_settings.audioMicIndex = j["audioMicIndex"].get<int>();
            if (j.contains("audioBitrateKbps") && j["audioBitrateKbps"].is_number()) m_settings.audioBitrateKbps = static_cast<uint32_t>(std::clamp(j["audioBitrateKbps"].get<int>(), 96, 320));
            if (j.contains("audioCodec") && j["audioCodec"].is_string()) m_settings.audioCodec = U8ToW(j["audioCodec"].get<std::string>());
            if (j.contains("includeExe") && j["includeExe"].is_string()) m_settings.includeExe = U8ToW(j["includeExe"].get<std::string>());
            if (j.contains("excludeExe") && j["excludeExe"].is_string()) m_settings.excludeExe = U8ToW(j["excludeExe"].get<std::string>());
            if (j.contains("pttKey") && j["pttKey"].is_string()) {
                const std::wstring pk = U8ToW(j["pttKey"].get<std::string>());
                if (!pk.empty()) m_settings.pttKey = pk;
            }
            if (j.contains("micDsp") && j["micDsp"].is_object()) {
                const auto& d = j["micDsp"];
                if (d.contains("gainDb") && d["gainDb"].is_number()) m_settings.micDsp.gainDb = d["gainDb"].get<float>();
                if (d.contains("monoDownmix") && d["monoDownmix"].is_boolean()) m_settings.micDsp.monoDownmix = d["monoDownmix"].get<bool>();
                if (d.contains("highPass80Hz") && d["highPass80Hz"].is_boolean()) m_settings.micDsp.highPass80Hz = d["highPass80Hz"].get<bool>();
                if (d.contains("noiseSuppress") && d["noiseSuppress"].is_boolean()) m_settings.micDsp.noiseSuppressEnabled = d["noiseSuppress"].get<bool>();
                if (d.contains("noiseGate") && d["noiseGate"].is_boolean()) m_settings.micDsp.noiseGateEnabled = d["noiseGate"].get<bool>();
                if (d.contains("gateThresholdDb") && d["gateThresholdDb"].is_number()) m_settings.micDsp.gateThresholdDb = d["gateThresholdDb"].get<float>();
                if (d.contains("compressor") && d["compressor"].is_boolean()) m_settings.micDsp.compressorEnabled = d["compressor"].get<bool>();
                if (d.contains("pushToTalk") && d["pushToTalk"].is_boolean()) m_settings.micDsp.pushToTalk = d["pushToTalk"].get<bool>();
            }
            m_settings.settingsVersion = 7;
            next = m_settings;
            regStart = next.startWithWindows;
            deskMode = next.recordDesktop;
            newPtt = next.micDsp.pushToTalk;
            structuralChanged =
                (next.captureMode != prev.captureMode) || (next.monitorIndex != prev.monitorIndex) ||
                (next.outputHeight != prev.outputHeight) || (next.codec != prev.codec) ||
                (next.nvencPreset != prev.nvencPreset) || (next.nvencTuning != prev.nvencTuning) ||
                (next.nvencMultipass != prev.nvencMultipass) || (next.scaleFilter != prev.scaleFilter) ||
                (next.timingMode != prev.timingMode) || (next.rateControl != prev.rateControl) ||
                (next.cqpQp != prev.cqpQp) || (next.fpsNum != prev.fpsNum) || (next.fpsDen != prev.fpsDen) ||
                (next.bitrateKbps != prev.bitrateKbps) || (next.bFrames != prev.bFrames) ||
                (next.spatialAq != prev.spatialAq) || (next.temporalAq != prev.temporalAq) ||
                (next.lookaheadFrames != prev.lookaheadFrames) || (next.lookaheadLevel != prev.lookaheadLevel) ||
                (next.temporalFilter != prev.temporalFilter) || (next.roiCompetitiveMode != prev.roiCompetitiveMode) ||
                (next.tenBitSdr != prev.tenBitSdr) || (next.splitFrameAuto != prev.splitFrameAuto) ||
                (next.hybridMp4 != prev.hybridMp4) || (next.instantDiscordProxy != prev.instantDiscordProxy) ||
                (next.hdrMode != prev.hdrMode) || (next.toneMap != prev.toneMap) ||
                (next.replayStorageMode != prev.replayStorageMode) ||
                (std::abs(next.replayWindowSec - prev.replayWindowSec) > 0.1) ||
                (next.maxRamMb != prev.maxRamMb) || (next.maxDiskMb != prev.maxDiskMb) ||
                (next.replayDiskDir != prev.replayDiskDir) ||
                (next.audioMaster != prev.audioMaster) || (next.audioSystem != prev.audioSystem) ||
                (next.audioSystemId != prev.audioSystemId) ||
                (next.audioMic != prev.audioMic) || (next.audioMicId != prev.audioMicId) ||
                (next.audioBitrateKbps != prev.audioBitrateKbps) || (next.audioCodec != prev.audioCodec) ||
                (next.includeExe != prev.includeExe) || (next.excludeExe != prev.excludeExe);
        } catch (...) {}
    }

    // Live hot-apply toggles (no session restart required)
    m_cursorCaptureLive.store(next.captureCursor, std::memory_order_release);
    m_autoHighlightLive.store(next.autoHighlightMode != L"off", std::memory_order_release);
    m_resetOnSaveLive.store(next.resetOnSave, std::memory_order_release);

    if (regStart != prevRegStart) {
        const bool ok = ApplyAutoStartRegistry(regStart);
        if (ok) {
            EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"},
                {"text", regStart ? "Start with Windows enabled (HKCU Run)" : "Start with Windows disabled"}}.dump()));
        } else {
            EmitJson(L"{\"type\":\"toast\",\"level\":\"error\",\"text\":\"Could not update Windows Startup registry entry\"}");
        }
    }

    // Apply Mic DSP & live mute immediately (if Record Microphone is unchecked, hard-mute right away!).
    {
        TrackDspConfig liveDsp = next.micDsp;
        liveDsp.muted = m_micMuted.load(std::memory_order_acquire) || !next.audioMic;
        if (newPtt != prevPtt) {
            m_pttActive.store(!newPtt, std::memory_order_release);
        }
        std::lock_guard<std::mutex> al(m_audioPtrMutex);
        if (m_liveAudio && m_liveMicTrackIdx >= 0) {
            m_liveAudio->UpdateTrackDsp(static_cast<uint32_t>(m_liveMicTrackIdx), liveDsp);
            if (newPtt != prevPtt) {
                m_liveAudio->SetPttActive(!newPtt);
            }
        }
    }

    // Push updated PTT / hotkey config to Raw Input listener
    {
        HotkeyConfigCallback hcb;
        {
            std::lock_guard<std::mutex> lock(m_cbMutex);
            hcb = m_onHotkeyConfig;
        }
        if (hcb) hcb(GetEffectiveHotkeyConfig());
    }

    SaveSettings();
    EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");

    // Apply desktop capture mode changes to an armed/active Replay session
    if (deskMode != prevDeskMode) {
        bool needEmit = false;
        std::wstring deskToast;
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            if (deskMode && m_replayArmed.load(std::memory_order_acquire)) {
                m_replayArmed.store(false, std::memory_order_release);
                m_replayWanted.store(true, std::memory_order_release);
                m_noGameSinceTick.store(0, std::memory_order_release);
                EnsureSessionRunningLocked();
                m_state.store(ComputeStateLocked(), std::memory_order_release);
                deskToast = L"Desktop capture ON — Instant Replay active";
                needEmit = true;
            } else if (!deskMode && m_replayWanted.load(std::memory_order_acquire) &&
                       !DetectActiveGame().isGame &&
                       (m_trackedGamePid.load(std::memory_order_acquire) == 0 || !IsProcessAlive(m_trackedGamePid.load(std::memory_order_acquire)))) {
                m_replayWanted.store(false, std::memory_order_release);
                m_replayArmed.store(true, std::memory_order_release);
                m_trackedGamePid.store(0, std::memory_order_release);
                m_noGameSinceTick.store(0, std::memory_order_release);
                if (!m_recordWanted.load(std::memory_order_acquire)) {
                    m_disarmToArmedPending.store(true, std::memory_order_release);
                    m_stopFlag.store(true, std::memory_order_release);
                }
                m_state.store(ComputeStateLocked(), std::memory_order_release);
                deskToast = L"Game Only — Replay paused until a game launches";
                needEmit = true;
            }
        }
        if (needEmit) {
            EmitJson(BuildStateJson());
            EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", WToU8(deskToast)}}.dump()));
            NotifyStatus(deskToast);
            return;
        }
    }

    // Auto-restart Instant Replay cleanly when structural settings change (never interrupts active manual Recording!).
    if (structuralChanged && m_sessionActive.load(std::memory_order_acquire)) {
        if (m_replayWanted.load(std::memory_order_acquire) && !m_recordWanted.load(std::memory_order_acquire)) {
            m_restartReplayPending.store(true, std::memory_order_release);
            m_stopFlag.store(true, std::memory_order_release);
            EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Applying settings — restarting Instant Replay...\"}");
        } else {
            EmitJson(L"{\"type\":\"toast\",\"level\":\"warn\",\"text\":\"Saved — stop Recording to apply encoder, audio track, or buffer changes\"}");
        }
    }
    NotifyStatus(L"");
}

std::wstring RecorderService::MakeTimestampedPath(const std::wstring& prefix) const {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t stamp[64];
    std::swprintf(stamp, 64, L"_%04u%02u%02u_%02u%02u%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return MakeUniquePath(ClipsDir(), prefix + stamp, L".mp4");
}

std::wstring RecorderService::ResolveReplayDiskDir(const AppSettings& s) const {
    if (!s.replayDiskDir.empty()) return s.replayDiskDir;
    return m_appDataDir + L"\\ReplayCache";
}

void RecorderService::EnsureSessionRunningLocked() {
    // If previous session is currently tearing down (m_stopFlag == true), wait cleanly for it
    // to finish before launching the new session so rapid stop->start clicks are NEVER eaten!
    if (m_sessionActive.load(std::memory_order_acquire)) {
        if (!m_stopFlag.load(std::memory_order_acquire)) return;
        if (m_sessionThread.joinable() && m_sessionThread.get_id() != std::this_thread::get_id()) {
            m_sessionThread.join();
        }
    }
    // Safely join previously finished thread (eliminates std::terminate() crash!).
    if (m_sessionThread.joinable()) {
        m_sessionThread.join();
    }
    m_stopFlag.store(false, std::memory_order_release);
    m_sessionActive.store(true, std::memory_order_release);
    m_sessionThread = std::thread(&RecorderService::SessionThreadMain, this);
}

SessionState RecorderService::ComputeStateLocked() const {
    const bool rec = m_recordWanted.load(std::memory_order_acquire);
    const bool rep = m_replayWanted.load(std::memory_order_acquire);
    const bool armed = m_replayArmed.load(std::memory_order_acquire);
    if (rec && rep) return SessionState::BothActive;
    if (rec) return SessionState::Recording;
    if (rep) return SessionState::ReplayActive;
    if (armed) return SessionState::ReplayArmed;
    return SessionState::Idle;
}

void RecorderService::RestartReplaySessionFromBg() {
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    if (m_replayWanted.load(std::memory_order_acquire) || m_recordWanted.load(std::memory_order_acquire)) {
        EnsureSessionRunningLocked();
        m_state.store(ComputeStateLocked(), std::memory_order_release);
        EmitJson(BuildStateJson());
        NotifyStatus(L"Settings Applied");
    }
}

bool RecorderService::ToggleRecord() {
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    const bool newRec = !m_recordWanted.load(std::memory_order_acquire);
    m_recordWanted.store(newRec, std::memory_order_release);
    if (newRec) {
        EnsureSessionRunningLocked();
    } else if (!m_replayWanted.load(std::memory_order_acquire)) {
        if (m_replayArmed.load(std::memory_order_acquire)) {
            m_disarmToArmedPending.store(true, std::memory_order_release);
        }
        m_stopFlag.store(true, std::memory_order_release);
    }
    m_state.store(ComputeStateLocked(), std::memory_order_release);
    EmitJson(BuildStateJson());
    NotifyStatus();
    return true;
}

bool RecorderService::ToggleReplay() {
    std::wstring toast;
    const AppSettings s = GetSettings();
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        const bool isOnOrArmed = m_replayWanted.load(std::memory_order_acquire) ||
                                 m_replayArmed.load(std::memory_order_acquire);
        if (isOnOrArmed) {
            // Remember currently running game PID so autoStartReplayOnGame doesn't fight manual Stop.
            const DWORD curTracked = m_trackedGamePid.load(std::memory_order_acquire);
            if (curTracked != 0) {
                m_userDisarmedGamePid.store(curTracked, std::memory_order_release);
            } else {
                const auto g = DetectActiveGame();
                if (g.isGame) m_userDisarmedGamePid.store(g.pid, std::memory_order_release);
            }
            m_replayWanted.store(false, std::memory_order_release);
            m_replayArmed.store(false, std::memory_order_release);
            m_disarmToArmedPending.store(false, std::memory_order_release);
            m_restartReplayPending.store(false, std::memory_order_release);
            m_noGameSinceTick.store(0, std::memory_order_release);
            if (!m_recordWanted.load(std::memory_order_acquire)) {
                m_stopFlag.store(true, std::memory_order_release);
            }
            toast = L"Instant Replay stopped";
        } else {
            m_userDisarmedGamePid.store(0, std::memory_order_release);
            m_disarmToArmedPending.store(false, std::memory_order_release);
            m_noGameSinceTick.store(0, std::memory_order_release);
            if (s.recordDesktop) {
                m_replayArmed.store(false, std::memory_order_release);
                m_replayWanted.store(true, std::memory_order_release);
                EnsureSessionRunningLocked();
            } else {
                const auto g = DetectActiveGame();
                if (g.isGame) {
                    m_trackedGamePid.store(g.pid, std::memory_order_release);
                    m_replayArmed.store(false, std::memory_order_release);
                    m_replayWanted.store(true, std::memory_order_release);
                    EnsureSessionRunningLocked();
                    toast = L"Game detected (" + g.displayTitle + L") — Instant Replay ON";
                } else {
                    m_trackedGamePid.store(0, std::memory_order_release);
                    m_replayWanted.store(false, std::memory_order_release);
                    m_replayArmed.store(true, std::memory_order_release);
                    toast = L"Replay armed (Game Only) — waiting for a game to launch";
                }
            }
        }
        m_state.store(ComputeStateLocked(), std::memory_order_release);
    }
    if (!toast.empty()) {
        EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", WToU8(toast)}}.dump()));
    }
    EmitJson(BuildStateJson());
    NotifyStatus(toast);
    return true;
}

bool RecorderService::ToggleDesktopCapture() {
    bool newDesk = false;
    {
        std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings.recordDesktop = !m_settings.recordDesktop;
        newDesk = m_settings.recordDesktop;
    }
    SaveSettings();
    EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");

    std::wstring toast = newDesk
        ? L"Desktop capture ON — Instant Replay can record your desktop"
        : L"Game Only mode — Replay waits for a game";
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        if (newDesk && m_replayArmed.load(std::memory_order_acquire)) {
            m_replayArmed.store(false, std::memory_order_release);
            m_replayWanted.store(true, std::memory_order_release);
            m_noGameSinceTick.store(0, std::memory_order_release);
            EnsureSessionRunningLocked();
            toast = L"Desktop capture ON — Instant Replay active";
        } else if (!newDesk && m_replayWanted.load(std::memory_order_acquire)) {
            const DWORD tracked = m_trackedGamePid.load(std::memory_order_acquire);
            const bool gameLive = (tracked != 0 && IsProcessAlive(tracked)) || DetectActiveGame().isGame;
            if (!gameLive) {
                m_replayWanted.store(false, std::memory_order_release);
                m_replayArmed.store(true, std::memory_order_release);
                m_trackedGamePid.store(0, std::memory_order_release);
                m_noGameSinceTick.store(0, std::memory_order_release);
                if (!m_recordWanted.load(std::memory_order_acquire)) {
                    m_disarmToArmedPending.store(true, std::memory_order_release);
                    m_stopFlag.store(true, std::memory_order_release);
                }
                toast = L"Game Only — Replay paused until a game launches";
            }
        }
        m_state.store(ComputeStateLocked(), std::memory_order_release);
    }
    EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", WToU8(toast)}}.dump()));
    EmitJson(BuildStateJson());
    NotifyStatus(toast);
    return newDesk;
}

void RecorderService::OnGamePollTick() {
    const AppSettings s = GetSettings();
    DWORD tracked = m_trackedGamePid.load(std::memory_order_acquire);
    if (tracked != 0 && !IsProcessAlive(tracked)) {
        m_trackedGamePid.store(0, std::memory_order_release);
        tracked = 0;
    }

    const DetectedGame g = DetectActiveGame();
    if (g.isGame) {
        m_noGameSinceTick.store(0, std::memory_order_release);
        const DWORD disarmed = m_userDisarmedGamePid.load(std::memory_order_acquire);
        if (disarmed != 0 && disarmed != g.pid) {
            m_userDisarmedGamePid.store(0, std::memory_order_release);
        }
        bool startedNow = false;
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            if (m_replayWanted.load(std::memory_order_acquire)) {
                m_trackedGamePid.store(g.pid, std::memory_order_release);
            } else {
                const bool armed = m_replayArmed.load(std::memory_order_acquire);
                const bool allowAuto = s.autoStartReplayOnGame &&
                    (g.pid != m_userDisarmedGamePid.load(std::memory_order_acquire));
                if (armed || allowAuto) {
                    m_trackedGamePid.store(g.pid, std::memory_order_release);
                    m_replayArmed.store(false, std::memory_order_release);
                    m_replayWanted.store(true, std::memory_order_release);
                    m_disarmToArmedPending.store(false, std::memory_order_release);
                    EnsureSessionRunningLocked();
                    m_state.store(ComputeStateLocked(), std::memory_order_release);
                    startedNow = true;
                }
            }
        }
        if (startedNow) {
            const std::wstring msg = L"Game detected (" + g.displayTitle + L") — Instant Replay ON";
            EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", WToU8(msg)}}.dump()));
            EmitJson(BuildStateJson());
            NotifyStatus(msg);
        }
        return;
    }

    // No active game window currently visible
    const DWORD disarmed = m_userDisarmedGamePid.load(std::memory_order_acquire);
    if (disarmed != 0 && !IsProcessAlive(disarmed)) {
        m_userDisarmedGamePid.store(0, std::memory_order_release);
    }

    // Keep Replay running while a tracked game process is still alive (e.g., Alt-Tab minimized).
    if (tracked != 0) {
        m_noGameSinceTick.store(0, std::memory_order_release);
        return;
    }

    if (!s.recordDesktop && m_replayWanted.load(std::memory_order_acquire) &&
        !m_restartReplayPending.load(std::memory_order_acquire)) {
        const ULONGLONG now = GetTickCount64();
        ULONGLONG since = m_noGameSinceTick.load(std::memory_order_acquire);
        if (since == 0) {
            m_noGameSinceTick.store(now, std::memory_order_release);
            return;
        }
        if ((now - since) >= 3000ULL) {
            bool paused = false;
            {
                std::lock_guard<std::mutex> lock(m_sessionMutex);
                if (m_replayWanted.load(std::memory_order_acquire) && !m_restartReplayPending.load(std::memory_order_acquire)) {
                    m_replayWanted.store(false, std::memory_order_release);
                    m_replayArmed.store(true, std::memory_order_release);
                    m_noGameSinceTick.store(0, std::memory_order_release);
                    if (!m_recordWanted.load(std::memory_order_acquire)) {
                        m_disarmToArmedPending.store(true, std::memory_order_release);
                        m_stopFlag.store(true, std::memory_order_release);
                    }
                    m_state.store(ComputeStateLocked(), std::memory_order_release);
                    paused = true;
                }
            }
            if (paused) {
                const std::wstring msg = L"Game closed — Replay paused (Game Only)";
                EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", WToU8(msg)}}.dump()));
                EmitJson(BuildStateJson());
                NotifyStatus(msg);
            }
        }
    }
}

bool RecorderService::SaveReplayNow(double lastSeconds) {
    if (!m_replayWanted.load(std::memory_order_acquire)) {
        if (m_replayArmed.load(std::memory_order_acquire)) {
            EmitJson(L"{\"type\":\"toast\",\"level\":\"warn\",\"text\":\"Replay is armed (Game Only) — launch a game or enable Desktop capture\"}");
        }
        return false;
    }
    const uint64_t nowMs = GetTickCount64();
    uint64_t prevMs = m_lastSaveTickMs.load(std::memory_order_acquire);
    if (prevMs != 0 && (nowMs - prevMs) < 1000ULL) {
        return false;
    }
    if (!m_lastSaveTickMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel)) {
        return false;
    }
    m_saveReplayLastSec.store(lastSeconds, std::memory_order_release);
    m_saveReplayFlag.store(true, std::memory_order_release);
    EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Saving replay...\"}");
    NotifyStatus(L"Saving Replay...");
    return true;
}

bool RecorderService::SaveDiscordProxyNow() {
    if (!m_discordProxyActive.load(std::memory_order_acquire)) {
        EmitJson(L"{\"type\":\"toast\",\"level\":\"error\",\"text\":\"Instant Discord Proxy requires Instant Replay on a Dual/Triple-NVENC GPU\"}");
        return false;
    }
    m_saveDiscordProxyFlag.store(true, std::memory_order_release);
    EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Flushing instant <10 MB Discord clip...\"}");
    return true;
}

bool RecorderService::AddBookmarkNow() {
    if (!m_sessionActive.load(std::memory_order_acquire)) return false;
    m_bookmarkFlag.store(true, std::memory_order_release);
    return true;
}

bool RecorderService::ToggleMicMute() {
    bool prev = m_micMuted.load(std::memory_order_acquire);
    while (!m_micMuted.compare_exchange_weak(prev, !prev, std::memory_order_acq_rel)) {}
    const bool muted = !prev;
    {
        std::lock_guard<std::mutex> lock(m_audioPtrMutex);
        if (m_liveAudio) m_liveAudio->SetMicMuted(muted);
    }
    EmitJson(BuildStateJson());
    EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"" + std::wstring(muted ? L"Mic muted" : L"Mic unmuted") + L"\"}");
    NotifyStatus(muted ? L"Mic Muted" : L"Mic Live");
    return muted;
}

void RecorderService::SetPttActive(bool active) {
    m_pttActive.store(active, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_audioPtrMutex);
        if (m_liveAudio) m_liveAudio->SetPttActive(active);
    }
    if (HasUiListener()) {
        EmitJson(BuildStateJson());
    }
}

void RecorderService::StopSessionAsync() {
    m_recordWanted.store(false, std::memory_order_release);
    m_replayWanted.store(false, std::memory_order_release);
    m_stopFlag.store(true, std::memory_order_release);
}

void RecorderService::StopSessionBlocking() {
    m_recordWanted.store(false, std::memory_order_release);
    m_replayWanted.store(false, std::memory_order_release);
    m_replayArmed.store(false, std::memory_order_release);
    m_restartReplayPending.store(false, std::memory_order_release);
    m_disarmToArmedPending.store(false, std::memory_order_release);
    m_trackedGamePid.store(0, std::memory_order_release);
    m_noGameSinceTick.store(0, std::memory_order_release);
    m_stopFlag.store(true, std::memory_order_release);
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        if (m_sessionThread.joinable()) toJoin = std::move(m_sessionThread);
    }
    if (toJoin.joinable()) toJoin.join();
    m_state.store(SessionState::Idle, std::memory_order_release);
    m_sessionActive.store(false, std::memory_order_release);
    m_elapsedSec.store(0.0, std::memory_order_release);
    m_bufferRamMb.store(0.0, std::memory_order_release);
    m_bufferDiskMb.store(0.0, std::memory_order_release);
    m_activeReplayDiskMode.store(false, std::memory_order_release);
    m_bufferSec.store(0.0, std::memory_order_release);
    m_liveFps.store(0.0, std::memory_order_release);
    m_micPeakDb.store(-96.0f, std::memory_order_release);
    m_sysPeakDb.store(-96.0f, std::memory_order_release);
}

void RecorderService::SessionThreadMain() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    DWORD mmCapIdx = 0;
    HANDLE mmCapTask = AvSetMmThreadCharacteristicsW(L"Capture", &mmCapIdx);
    const AppSettings cfg = GetSettings();

    auto cleanupExit = [&](const std::wstring& errToast) {
        const bool wantRestart = m_restartReplayPending.exchange(false, std::memory_order_acq_rel);
        const bool wantArmed = m_disarmToArmedPending.exchange(false, std::memory_order_acq_rel);
        if (!errToast.empty()) {
            PlayChime(ChimeType::Error, GetSettings().chimesEnabled);
            EmitJson(U8ToW(json{{"type", "toast"}, {"level", "error"}, {"text", WToU8(errToast)}}.dump()));
            NotifyStatus(errToast);
        }
        {
            std::lock_guard<std::mutex> l(m_audioPtrMutex);
            m_liveAudio = nullptr;
            m_liveMicTrackIdx = -1;
            m_liveEncoder = nullptr;
        }
        m_sessionActive.store(false, std::memory_order_release);
        m_elapsedSec.store(0.0, std::memory_order_release);
        m_bufferRamMb.store(0.0, std::memory_order_release);
        m_bufferDiskMb.store(0.0, std::memory_order_release);
        m_activeReplayDiskMode.store(false, std::memory_order_release);
        m_bufferSec.store(0.0, std::memory_order_release);
        m_liveFps.store(0.0, std::memory_order_release);
        m_micPeakDb.store(-96.0f, std::memory_order_release);
        m_sysPeakDb.store(-96.0f, std::memory_order_release);
        m_discordProxyActive.store(false, std::memory_order_release);
        m_autoHighlights.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> ml(m_metaMutex);
            m_activeGameTitle.clear();
            m_activeGameDisplay.clear();
            m_activeCaptureTarget.clear();
            m_lockedGameWindow = false;
        }
        if (wantRestart && errToast.empty()) {
            if (mmCapTask) AvRevertMmThreadCharacteristics(mmCapTask);
            winrt::uninit_apartment();
            EnqueueBgTask([this]() { RestartReplaySessionFromBg(); });
            return;
        }
        if (wantArmed && errToast.empty()) {
            m_recordWanted.store(false, std::memory_order_release);
            m_replayWanted.store(false, std::memory_order_release);
            m_replayArmed.store(true, std::memory_order_release);
            m_state.store(SessionState::ReplayArmed, std::memory_order_release);
        } else {
            m_recordWanted.store(false, std::memory_order_release);
            m_replayWanted.store(false, std::memory_order_release);
            m_state.store(ComputeStateLocked(), std::memory_order_release);
        }
        EmitJson(BuildStateJson());
        EmitJson(BuildClipsJson());
        if (mmCapTask) AvRevertMmThreadCharacteristics(mmCapTask);
        winrt::uninit_apartment();
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
    };

    const auto adapters = EnumerateAdapters();
    const auto monitors = EnumerateMonitors(adapters);
    if (adapters.empty() || monitors.empty()) {
        cleanupExit(L"No display found");
        return;
    }

    const size_t monIdx = std::min<size_t>(cfg.monitorIndex, monitors.size() - 1);
    const HMONITOR targetMon = monitors[monIdx].monitor.handle;
    const std::wstring monName = !monitors[monIdx].monitor.friendlyName.empty()
        ? monitors[monIdx].monitor.friendlyName
        : (L"Display " + std::to_wstring(monIdx + 1));
    const int nvIdx = FindPrimaryNvidiaAdapter(adapters, targetMon);
    if (nvIdx < 0) {
        cleanupExit(L"MaxFrame requires an NVIDIA GeForce GPU (RTX 20/30/40/50)");
        return;
    }

    const bool monOwnedByNvidia = IsMonitorOwnedByNvidia(adapters, targetMon);
    bool usingDda = (cfg.captureMode == L"dda") && monOwnedByNvidia;
    HWND lockedHwnd = nullptr;
    ULONGLONG lastLockAttemptTick = 0;
    ULONGLONG lastGamePollTick = GetTickCount64();

    auto resolveTargetGame = [](const std::wstring& targetOpt) -> DetectedGame {
        if (targetOpt.rfind(L"window:", 0) == 0) {
            return FindWindowByExe(targetOpt.substr(7));
        }
        return DetectActiveGame();
    };

    bool isHdr = false;
    float maxLum = 1000.0f, minLum = 0.01f, sdrWhite = 200.0f;
    QueryMonitorHdrState(targetMon, isHdr, maxLum, minLum, sdrWhite);
    const bool useHdrCap = (cfg.hdrMode == L"on") || (cfg.hdrMode == L"auto" && isHdr);
    const ToneMapMode tmMode = ParseToneMap(cfg.toneMap);
    const bool encodeHdr10 = useHdrCap && (tmMode == ToneMapMode::None);
    const uint32_t fpsNum = cfg.fpsNum > 0 ? cfg.fpsNum : 60;
    const uint32_t fpsDen = cfg.fpsDen > 0 ? cfg.fpsDen : 1;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CaptureWgc capWgc;
    CaptureDda capDda;
    VideoProcessor vp;
    NvencEncoder encoder;
    VideoProcessor proxyVp;
    NvencEncoder proxyEnc;
    auto proxyRing = std::make_shared<RingBuffer>();
    bool proxyActive = false;
    uint32_t proxyW = 0, proxyH = 0;
    uint64_t proxyFrameIdx = 0;
    int64_t lastProxyPts = -10000000LL;
    const bool vrrMode = (cfg.timingMode == L"vrr");

    MuxerFmp4 muxer;
    muxer.SetHybridFlatMoov(cfg.hybridMp4);
    auto ring = std::make_shared<RingBuffer>();
    ring->SetHybridFlatMoov(cfg.hybridMp4);
    AudioEngine audio;
    PipelineWatchdog watchdog;
    SmartHighlightDetector highlightDetector;
    highlightDetector.Configure(ParseHighlightSens(cfg.autoHighlightMode));
    m_autoHighlights.store(0, std::memory_order_release);

    std::mutex sinkMutex;
    bool muxerOpen = false;
    bool proxyAudioEnabled = false;
    VideoCodec chosenCodec = VideoCodec::Av1;
    uint32_t srcW = 0, srcH = 0, dstW = 0, dstH = 0;

    auto startVideo = [&](bool isRecovery) -> HRESULT {
        HRESULT hr = CreateD3D11DeviceForAdapter(adapters[nvIdx], device, context);
        if (FAILED(hr)) return hr;
        // Normal GPU priority (0): pure NVENC ASIC causes 0% 3D contention while avoiding -7
        // starvation of our 0.02 ms copy/compute queue under 99-100% GPU-bound games!
        ConfigureBackgroundGpuPriority(device.Get(), 0);

        // Throttle capture copy rates to match recording FPS (eliminates 240-300Hz redundant GPU copies!).
        capWgc.SetTargetFps(fpsNum, fpsDen);
        capDda.SetTargetFps(fpsNum, fpsDen);

        const auto nvProbe = ProbeNvidiaEncoders(device.Get());
        if (!nvProbe.driverLoaded) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        chosenCodec = SelectNvidiaCodec(nvProbe, cfg.codec);
        const auto& chosenCaps = nvProbe.CapsFor(chosenCodec);

        const std::wstring curTarget = GetSettings().captureTarget;
        const bool explicitWindow = (curTarget.rfind(L"window:", 0) == 0);
        // CRITICAL: Respect DXGI DDA when captureMode == "dda" (do NOT override DDA with WGC Window Capture
        // in auto_game mode, because WGC Window Capture breaks Hardware Independent Flip in Apex Legends!).
        const bool wantWgcWindowLock = explicitWindow || (curTarget == L"auto_game" && cfg.captureMode == L"wgc");
        bool lockedNow = false;
        DetectedGame initGame;
        if (cfg.autoDetectGames || explicitWindow || curTarget == L"auto_game") {
            initGame = resolveTargetGame(curTarget);
        }

        if (wantWgcWindowLock && initGame.isGame && initGame.hwnd && IsWindow(initGame.hwnd) && !IsIconic(initGame.hwnd)) {
            hr = capWgc.StartForWindow(device.Get(), context.Get(), initGame.hwnd, useHdrCap, cfg.captureCursor);
            if (SUCCEEDED(hr) && capWgc.WaitForFirstFrame(2000)) {
                usingDda = false;
                lockedHwnd = initGame.hwnd;
                lockedNow = true;
                std::lock_guard<std::mutex> ml(m_metaMutex);
                m_activeGameTitle = initGame.title;
                m_activeGameDisplay = initGame.displayTitle;
                m_activeCaptureTarget = initGame.displayTitle + L" (WGC Window)";
                m_lockedGameWindow = true;
            } else {
                capWgc.Stop();
            }
        }

        if (!lockedNow) {
            // If DDA + auto_game detected a game on an NVIDIA-direct monitor, capture that monitor directly!
            HMONITOR capMon = targetMon;
            if (curTarget == L"auto_game" && initGame.isGame && initGame.hwnd && IsWindow(initGame.hwnd)) {
                HMONITOR gm = MonitorFromWindow(initGame.hwnd, MONITOR_DEFAULTTONEAREST);
                if (gm && IsMonitorOwnedByNvidia(adapters, gm)) {
                    capMon = gm;
                }
            }
            const bool capMonNvOwned = IsMonitorOwnedByNvidia(adapters, capMon);
            usingDda = (cfg.captureMode == L"dda") && capMonNvOwned;

            if (usingDda) {
                hr = capDda.StartForMonitor(device.Get(), context.Get(), capMon, useHdrCap, cfg.captureCursor);
                if (FAILED(hr)) {
                    usingDda = false;
                    hr = capWgc.StartForMonitor(device.Get(), context.Get(), capMon, useHdrCap, cfg.captureCursor);
                }
            } else {
                hr = capWgc.StartForMonitor(device.Get(), context.Get(), capMon, useHdrCap, cfg.captureCursor);
            }
            if (FAILED(hr)) return hr;

            const bool firstOk = usingDda ? capDda.WaitForFirstFrame(3000) : capWgc.WaitForFirstFrame(3000);
            if (!firstOk) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

            lockedHwnd = nullptr;
            std::lock_guard<std::mutex> ml(m_metaMutex);
            m_lockedGameWindow = false;
            const std::wstring modeTag = usingDda ? L"DXGI DDA" : L"WGC Display";
            if (initGame.isGame) {
                m_activeGameTitle = initGame.title;
                m_activeGameDisplay = initGame.displayTitle;
                m_activeCaptureTarget = initGame.displayTitle + L" (" + modeTag + L")";
            } else {
                m_activeGameTitle.clear();
                m_activeGameDisplay.clear();
                m_activeCaptureTarget = monName + L" (" + modeTag + L")";
            }
        }

        const uint32_t curW = usingDda ? capDda.Width() : capWgc.Width();
        const uint32_t curH = usingDda ? capDda.Height() : capWgc.Height();
        if (!isRecovery || dstW == 0 || dstH == 0) {
            srcW = curW;
            srcH = curH;
            if (cfg.outputHeight > 0 && cfg.outputHeight < srcH) {
                dstH = (cfg.outputHeight + 1u) & ~1u;
                dstW = (static_cast<uint32_t>(std::lround(dstH * (static_cast<double>(srcW) / srcH))) + 1u) & ~1u;
            } else {
                dstW = VideoProcessor::AlignDimensionWidth(srcW);
                dstH = VideoProcessor::AlignDimensionHeight(srcH);
            }
        } else {
            // Lock output dstW/dstH during mid-session recovery so display mode switches scale
            // cleanly into the already-open MP4/RingBuffer instead of corrupting SPS/PPS!
            srcW = curW;
            srcH = curH;
        }

        const bool want10BitSdr = cfg.tenBitSdr && !encodeHdr10 && (chosenCodec != VideoCodec::H264) && chosenCaps.supports10Bit;
        const VideoOutputFormat vpFmt = encodeHdr10 ? VideoOutputFormat::P010
                                      : want10BitSdr ? VideoOutputFormat::P010Sdr
                                                     : VideoOutputFormat::Nv12;
        vp.SetScaleFilter(ParseScaleFilter(cfg.scaleFilter));
        hr = vp.InitializeEx(device.Get(), context.Get(), srcW, srcH, dstW, dstH, fpsNum, fpsDen, vpFmt);
        if (FAILED(hr)) return hr;
        // Reserve 1 extra pool slot so zero-copy CaptureDda can stage a direct-converted frame without E_PENDING.
        vp.EnsurePoolCapacity(VideoProcessor::kPoolSize + 1);

        EncoderConfig ec{};
        ec.codec = chosenCodec;
        ec.srcWidth = srcW; ec.srcHeight = srcH;
        ec.encWidth = vp.EncodedWidth(); ec.encHeight = vp.EncodedHeight();
        ec.fpsNum = fpsNum; ec.fpsDen = fpsDen;
        ec.bitrateKbps = cfg.bitrateKbps;
        ec.rateControl = ParseRc(cfg.rateControl);
        ec.cqpQp = cfg.cqpQp;
        ec.preset = ParsePreset(cfg.nvencPreset);
        ec.tuning = ParseTuning(cfg.nvencTuning);
        ec.multiPass = ParseMultiPass(cfg.nvencMultipass);
        ec.multipassQuarter = (ec.multiPass != NvencMultiPass::Disabled);
        ec.bFrames = cfg.bFrames;
        ec.spatialAq = cfg.spatialAq;
        ec.temporalAq = cfg.temporalAq;
        ec.lookaheadFrames = cfg.lookaheadFrames;
        ec.lookaheadLevel = cfg.lookaheadLevel;
        ec.temporalFilter = cfg.temporalFilter;
        ec.roiCompetitiveMode = cfg.roiCompetitiveMode;
        ec.tenBitSdr = want10BitSdr;
        ec.splitFrameAuto = cfg.splitFrameAuto;
        ec.hdr10 = encodeHdr10;
        ec.maxLuminanceNits = maxLum;
        ec.minLuminanceNits = minLum;

        hr = encoder.Initialize(device.Get(), &vp, ec, [&](EncodedPacket&& pkt) {
            watchdog.NotifyFrameActivity();
            AutoHighlightEvent hlEv{};
            {
                std::lock_guard<std::mutex> sl(sinkMutex);
                hlEv = highlightDetector.ObserveVideoPacket(pkt.pts100ns, pkt.Size(), pkt.isKeyFrame);
                if (hlEv.triggered) {
                    if (m_replayWanted.load(std::memory_order_relaxed)) {
                        ring->AddChapter(hlEv.pts100ns, hlEv.reason);
                    }
                    if (muxerOpen) {
                        muxer.AddChapter(hlEv.pts100ns, hlEv.reason);
                    }
                }
                if (m_replayWanted.load(std::memory_order_relaxed)) {
                    EncodedPacket cp = pkt; // O(1) shared_ptr copy!
                    ring->PushVideoPacket(std::move(cp));
                }
                if (muxerOpen) {
                    muxer.WritePacket(pkt);
                }
            }
            if (hlEv.triggered) {
                encoder.RequestForceIdr();
                m_autoHighlights.fetch_add(1, std::memory_order_release);
                EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", hlEv.reason + " stamped"}}.dump()));
            }
        });
        if (SUCCEEDED(hr)) {
            proxyActive = false;
            if (cfg.instantDiscordProxy && m_replayWanted.load(std::memory_order_acquire) &&
                nvProbe.h264.supported && chosenCaps.numEncoderEngines >= 2) {
                proxyH = std::min<uint32_t>(720u, srcH);
                proxyH = std::max<uint32_t>(160u, (proxyH + 1u) & ~1u);
                proxyW = static_cast<uint32_t>(std::lround(proxyH * (static_cast<double>(srcW) / std::max<uint32_t>(1u, srcH))));
                proxyW = std::max<uint32_t>(160u, (proxyW + 15u) & ~15u);
                // Use hardware VideoProcessorBlt (Bilinear) + 1-Pass Pure ASIC H.264 for Discord Proxy
                // (avoids running a 4x4 Lanczos2 compute shader + CUDA Spatial AQ on the 3D engine!).
                proxyVp.SetScaleFilter(ScaleFilter::Bilinear);
                if (SUCCEEDED(proxyVp.InitializeEx(device.Get(), context.Get(), srcW, srcH, proxyW, proxyH, 30, 1, VideoOutputFormat::Nv12))) {
                    EncoderConfig pec{};
                    pec.codec = VideoCodec::H264;
                    pec.srcWidth = srcW; pec.srcHeight = srcH;
                    pec.encWidth = proxyVp.EncodedWidth(); pec.encHeight = proxyVp.EncodedHeight();
                    pec.fpsNum = 30; pec.fpsDen = 1;
                    pec.bitrateKbps = 2300; // 30s @ 2300 kbps + 192 kbps audio ~= 9.3 MB (<10 MB Discord)
                    pec.rateControl = RateControlMode::PeakConstrainedVbr;
                    pec.preset = NvencPreset::P4;
                    pec.tuning = NvencTuning::LowLatency;
                    pec.multiPass = NvencMultiPass::Disabled;
                    pec.multipassQuarter = false;
                    pec.gopSeconds = 2;
                    pec.bFrames = 0;
                    pec.spatialAq = false;
                    pec.temporalAq = false;
                    pec.lookaheadFrames = 0;
                    pec.splitFrameAuto = false;
                    pec.hdr10 = false;
                    if (SUCCEEDED(proxyEnc.Initialize(device.Get(), &proxyVp, pec, [&](EncodedPacket&& pkt) {
                        proxyRing->PushVideoPacket(std::move(pkt));
                    }))) {
                        proxyActive = true;
                    } else {
                        proxyVp.Shutdown();
                    }
                }
            }
            m_discordProxyActive.store(proxyActive, std::memory_order_release);
            // Attach direct-to-shader zero-copy DDA conversion when running without Discord proxy.
            if (usingDda && !proxyActive) {
                capDda.SetDirectConverter(
                    [&](ID3D11Texture2D* ddaTex, uint32_t dw, uint32_t dh, DXGI_FORMAT dfmt, uint64_t dseq,
                        ComPtr<ID3D11Texture2D>& dOutSurf, size_t& dOutSlot) -> HRESULT {
                        if (dw != vp.SourceWidth() || dh != vp.SourceHeight()) {
                            return S_FALSE; // Mid-session mode switch -> fall back to BGRA ring safely
                        }
                        const HdrInputSpace dInSp = (dfmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                            ? HdrInputSpace::ScRgbFp16
                            : HdrInputSpace::SdrBgra;
                        return vp.ConvertTexture(
                            ddaTex, 0, dInSp, tmMode, sdrWhite, maxLum,
                            dOutSurf.GetAddressOf(), &dOutSlot,
                            nullptr, dw, dh, nullptr,
                            /*cacheInputView=*/false, /*contentSeq=*/dseq);
                    },
                    [&](size_t slotToFree) { vp.ReleasePoolSlot(slotToFree); });
            } else {
                capDda.ClearDirectConverter();
            }
            std::lock_guard<std::mutex> ml(m_metaMutex);
            m_activeEncoderSummary = encoder.Summary()
                + (vp.IsComputeShaderActive() ? L" • CS" : L"")
                + (vrrMode ? L" • VRR" : L"")
                + (proxyActive ? L" + DiscordProxy" : L"");
        }
        return hr;
    };

    if (FAILED(startVideo(false))) {
        cleanupExit(L"Failed to initialize capture/NVENC pipeline");
        return;
    }

    // Build WASAPI audio tracks (saved by .exe name & immutable device ID).
    const std::vector<AudioTrackSpec> specs = BuildAudioTrackSpecs(cfg, m_micMuted.load(std::memory_order_acquire));

    LARGE_INTEGER qpcFreq{}, qpcStart{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    std::vector<AudioTrackInfo> aInfos;
    std::vector<AudioTrackConfig> aCfgs;
    int micTrackIdx = -1;
    int sysTrackIdx = -1;
    if (!specs.empty()) {
        if (SUCCEEDED(audio.Initialize(specs, qpcStart.QuadPart, [&](EncodedAudioPacket&& ap) {
            std::lock_guard<std::mutex> sl(sinkMutex);
            if (proxyActive && proxyAudioEnabled && ap.trackIndex == 0) {
                EncodedAudioPacket pcp = ap;
                proxyRing->PushAudioPacket(std::move(pcp));
            }
            if (m_replayWanted.load(std::memory_order_relaxed)) {
                EncodedAudioPacket cp = ap;
                ring->PushAudioPacket(std::move(cp));
            }
            if (muxerOpen) {
                muxer.WriteAudioPacket(ap);
            }
        }, aInfos))) {
            for (const auto& ai : aInfos) {
                if (ai.name == "Microphone") micTrackIdx = static_cast<int>(ai.trackIndex);
                else if (ai.name == "SystemAudio" || sysTrackIdx < 0) {
                    if (ai.name != "MasterMix") sysTrackIdx = static_cast<int>(ai.trackIndex);
                }
                aCfgs.push_back({ai.name, ai.sampleRate, ai.channels, ai.bitrateBps, ai.primingSamples, ai.audioSpecificConfig, ai.codec, ai.flacStreamInfo});
            }
        } else {
            EmitJson(L"{\"type\":\"toast\",\"level\":\"warn\",\"text\":\"Audio init failed — recording video only\"}");
        }
    }

    if (proxyActive) {
        std::vector<AudioTrackConfig> proxyAudioCfgs;
        if (!aCfgs.empty() && aCfgs[0].codec == AudioCodec::AacLc) {
            proxyAudioCfgs.push_back(aCfgs[0]);
            proxyAudioEnabled = true;
        }
        proxyRing->Configure(VideoCodec::H264, proxyW, proxyH, 30, 1, 30.0,
                             24ULL * 1024ULL * 1024ULL, false, proxyAudioCfgs, false, 1000.0f, 0.01f);
        proxyRing->SetHybridFlatMoov(true);
    }

    {
        std::lock_guard<std::mutex> l(m_audioPtrMutex);
        m_liveAudio = &audio;
        m_liveMicTrackIdx = micTrackIdx;
        m_liveEncoder = &encoder;
    }

    m_activeReplayWindowSec.store(cfg.replayWindowSec, std::memory_order_release);
    const bool wantDiskReplay = (cfg.replayStorageMode == L"disk");
    if (wantDiskReplay) {
        const std::wstring diskDir = ResolveReplayDiskDir(cfg);
        ring->SetStorageMode(ReplayStorageMode::Disk, diskDir, cfg.maxDiskMb * 1024ULL * 1024ULL);
    } else {
        ring->SetStorageMode(ReplayStorageMode::Ram);
    }
    ring->Configure(chosenCodec, dstW, dstH, fpsNum, fpsDen, cfg.replayWindowSec,
                    cfg.maxRamMb * 1024ULL * 1024ULL, cfg.resetOnSave, aCfgs, encodeHdr10, maxLum, minLum);
    m_activeReplayDiskMode.store(ring->StorageMode() == ReplayStorageMode::Disk, std::memory_order_release);

    auto makeDynamicPrefix = [&](bool isReplay) -> std::wstring {
        std::wstring gt;
        {
            std::lock_guard<std::mutex> ml(m_metaMutex);
            gt = m_activeGameTitle;
        }
        if (isReplay) return gt.empty() ? L"Replay" : (gt + L"_Replay");
        return gt.empty() ? L"MaxFrame" : gt;
    };

    if (m_recordWanted.load(std::memory_order_acquire)) {
        const std::wstring cDir = ClipsDir();
        SHCreateDirectoryExW(nullptr, cDir.c_str(), nullptr);
        const std::wstring outPath = MakeTimestampedPath(makeDynamicPrefix(false));
        std::lock_guard<std::mutex> sl(sinkMutex);
        muxerOpen = muxer.Open(outPath, chosenCodec, dstW, dstH, fpsNum, fpsDen, 2.0, aCfgs, encodeHdr10, vp.EncodedWidth(), vp.EncodedHeight(), maxLum, minLum);
        if (muxerOpen) {
            std::lock_guard<std::mutex> ml(m_metaMutex);
            m_activeRecordingFile = ExtractBasename(outPath);
        }
    }

    // Re-anchor qpcStart RIGHT BEFORE starting audio and the frame pacing loop so video frame 0
    // and audio sample 0 share the exact same microsecond (eliminates 150-250ms startup A/V skew!).
    QueryPerformanceCounter(&qpcStart);
    if (!aCfgs.empty()) {
        const bool initPttOpen = !cfg.micDsp.pushToTalk;
        m_pttActive.store(initPttOpen, std::memory_order_release);
        audio.SetPttActive(initPttOpen);
        audio.SetSessionStartQpc(qpcStart.QuadPart);
        audio.Start();
    }
    encoder.RequestForceIdr();
    watchdog.Start(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr,
                   muxerOpen ? &muxer : nullptr, ClipsDir(), nullptr, 5);
    PlayChime(ChimeType::Start, cfg.chimesEnabled);
    NotifyStatus(m_recordWanted.load() ? L"Recording Started" : L"Instant Replay Active");

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    const int64_t framePeriodQpc = std::max<int64_t>(1, (qpcFreq.QuadPart * static_cast<int64_t>(fpsDen)) / static_cast<int64_t>(fpsNum));
    uint64_t frameIdx = 0;
    uint64_t droppedCount = 0;
    uint64_t fpsFrames = 0;
    uint64_t lastEncodedSeq = 0;
    int64_t lastEncodedPts = -1;
    ULONGLONG lastUiPush = 0;
    ULONGLONG lastPeakSample = 0;
    ULONGLONG lastFpsTick = GetTickCount64();
    ULONGLONG lastGameSeenTick = GetTickCount64();
    std::wstring lockedExeLower;
    HWND failedLockHwnd = nullptr;
    std::wstring lastObservedTarget = cfg.captureTarget;

    bool lastAppliedCursor = cfg.captureCursor;
    bool lastAppliedReset = cfg.resetOnSave;
    std::wstring lastHighlightMode = cfg.autoHighlightMode;
    while (!m_stopFlag.load(std::memory_order_acquire)) {
        const bool liveCursor = m_cursorCaptureLive.load(std::memory_order_acquire);
        if (liveCursor != lastAppliedCursor) {
            lastAppliedCursor = liveCursor;
            capDda.SetCursorCapture(liveCursor);
            capWgc.SetCursorCapture(liveCursor);
        }
        const bool liveReset = m_resetOnSaveLive.load(std::memory_order_acquire);
        if (liveReset != lastAppliedReset) {
            lastAppliedReset = liveReset;
            ring->SetResetOnSave(liveReset);
        }
        // Handle simultaneous Record toggle while Replay is already running!
        const bool recWant = m_recordWanted.load(std::memory_order_acquire);
        if (recWant && !muxerOpen) {
            const std::wstring cDir = ClipsDir();
            SHCreateDirectoryExW(nullptr, cDir.c_str(), nullptr);
            const std::wstring outPath = MakeTimestampedPath(makeDynamicPrefix(false));
            bool opened = false;
            {
                std::lock_guard<std::mutex> sl(sinkMutex);
                muxer.SetHybridFlatMoov(cfg.hybridMp4);
                opened = muxer.Open(outPath, chosenCodec, dstW, dstH, fpsNum, fpsDen, 2.0, aCfgs, encodeHdr10, vp.EncodedWidth(), vp.EncodedHeight(), maxLum, minLum);
                muxerOpen = opened;
            }
            if (opened) {
                if (encodeHdr10) vp.ResetHdrStats();
                {
                    std::lock_guard<std::mutex> ml(m_metaMutex);
                    m_activeRecordingFile = ExtractBasename(outPath);
                }
                watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr, &muxer);
                encoder.RequestForceIdr();
                PlayChime(ChimeType::Start, cfg.chimesEnabled);
                NotifyStatus(L"Recording Started");
            } else {
                m_recordWanted.store(false, std::memory_order_release);
                PlayChime(ChimeType::Error, cfg.chimesEnabled);
                EmitJson(L"{\"type\":\"toast\",\"level\":\"error\",\"text\":\"Failed to create recording file\"}");
            }
        } else if (!recWant && muxerOpen) {
            {
                std::lock_guard<std::mutex> sl(sinkMutex);
                muxerOpen = false;
            }
            watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr, nullptr);
            if (encodeHdr10) {
                const auto hs = vp.ReadHdrStats();
                if (hs.valid) muxer.UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
            }
            muxer.Finalize();
            {
                std::lock_guard<std::mutex> ml(m_metaMutex);
                m_activeRecordingFile.clear();
            }
            PlayChime(ChimeType::Stop, cfg.chimesEnabled);
            EmitJson(BuildClipsJson());
            NotifyStatus(L"Recording Saved");
        }

        if (watchdog.IsFatalExhausted()) {
            PlayChime(ChimeType::Error, cfg.chimesEnabled);
            NotifyStatus(watchdog.LastFaultReason());
            break;
        }

        if (watchdog.IsRecoveryRequested()) {
            const std::wstring faultReason = watchdog.LastFaultReason();
            PlayChime(ChimeType::Error, cfg.chimesEnabled);
            watchdog.UpdatePipeline(nullptr, nullptr, nullptr, nullptr, nullptr);
            {
                std::lock_guard<std::mutex> l(m_audioPtrMutex);
                m_liveEncoder = nullptr;
            }
            proxyActive = false;
            m_discordProxyActive.store(false, std::memory_order_release);
            proxyEnc.Shutdown();
            proxyVp.Shutdown();
            encoder.Shutdown();
            capWgc.Stop();
            capDda.Stop();
            capDda.ClearDirectConverter();
            vp.Shutdown();
            context.Reset();
            device.Reset();
            Sleep(150);
            if (FAILED(startVideo(true))) {
                if (!watchdog.ClearRecoveryRequest()) break;
                continue;
            }
            {
                std::lock_guard<std::mutex> l(m_audioPtrMutex);
                m_liveEncoder = &encoder;
            }
            watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr, muxerOpen ? &muxer : nullptr);
            watchdog.ClearRecoveryRequest();
            m_recoveries.fetch_add(1, std::memory_order_release);
            if (!faultReason.empty()) {
                EmitJson(U8ToW(json{{"type", "toast"}, {"level", "warn"}, {"text", "Capture recovered: " + WToU8(faultReason)}}.dump()));
            }
        }

        if (m_bookmarkFlag.exchange(false, std::memory_order_acq_rel)) {
            const int64_t pts = (vrrMode && lastEncodedPts >= 0)
                ? lastEncodedPts
                : static_cast<int64_t>((static_cast<long double>(frameIdx) * 10000000.0L * fpsDen) / fpsNum);
            encoder.RequestForceIdr();
            ring->AddChapter(pts, "Highlight");
            if (muxerOpen) muxer.AddChapter(pts, "Highlight");
            PlayChime(ChimeType::Bookmark, cfg.chimesEnabled);
            NotifyStatus(L"Bookmark Added");
            EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Bookmark stamped\"}");
        }

        if (proxyActive && m_saveDiscordProxyFlag.exchange(false, std::memory_order_acq_rel)) {
            const std::wstring clipsDirSnap = ClipsDir();
            SHCreateDirectoryExW(nullptr, clipsDirSnap.c_str(), nullptr);
            const std::wstring outPath = MakeTimestampedPath(makeDynamicPrefix(false) + L"_Discord30s");
            const bool chimesOn = cfg.chimesEnabled;
            const double maxGb = cfg.maxClipsGb;
            EnqueueBgTask([this, proxyRing, outPath, chimesOn, maxGb, clipsDirSnap]() {
                const ULONGLONG t0 = GetTickCount64();
                const std::wstring partPath = outPath + L".part";
                const auto sr = proxyRing->SaveReplay(partPath, 30.0);
                if (sr.ok && MoveFileExW(partPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    const ULONGLONG ms = GetTickCount64() - t0;
                    CopyFileToClipboard(outPath);
                    PlayChime(ChimeType::ReplaySaved, chimesOn);
                    if (maxGb > 0.0) EnforceClipsStorageQuota(clipsDirSnap, maxGb);
                    char msg[192];
                    std::snprintf(msg, sizeof(msg), "Instant Discord 30s ready & copied! (%.2f MB in %llu ms)",
                        static_cast<double>(sr.bytesWritten) / (1024.0 * 1024.0), static_cast<unsigned long long>(ms));
                    EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", msg}}.dump()));
                    NotifyStatus(L"Instant Discord Clip Copied!");
                    EmitJson(BuildClipsJson());
                } else {
                    DeleteFileW(partPath.c_str());
                    const std::wstring errMsg = sr.ok ? L"Failed to finalize Instant Discord clip" : sr.error;
                    PlayChime(ChimeType::Error, chimesOn);
                    EmitJson(U8ToW(json{{"type", "toast"}, {"level", "error"}, {"text", WToU8(errMsg)}}.dump()));
                }
            });
        }

        if (m_replayWanted.load(std::memory_order_acquire) && m_saveReplayFlag.exchange(false, std::memory_order_acq_rel)) {
            const std::wstring clipsDirSnap = ClipsDir();
            SHCreateDirectoryExW(nullptr, clipsDirSnap.c_str(), nullptr);
            if (encodeHdr10) {
                const auto hs = vp.ReadHdrStats();
                if (hs.valid) ring->UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
            }
            const double tailSec = m_saveReplayLastSec.load(std::memory_order_acquire);
            const std::wstring outPath = MakeTimestampedPath(makeDynamicPrefix(true));
            const AppSettings saveSnap = GetSettings();
            const bool chimesOn = saveSnap.chimesEnabled;
            const bool resetAfter = m_resetOnSaveLive.load(std::memory_order_acquire);
            const double maxGb = saveSnap.maxClipsGb;
            // Force a fresh IDR immediately if Clear-on-Save is enabled so the next clip starts cleanly!
            if (resetAfter && tailSec <= 0.0) {
                encoder.RequestForceIdr();
            }
            // Save asynchronously off the capture thread via atomic .part write — zero capture hitch!
            EnqueueBgTask([this, ring, outPath, tailSec, chimesOn, maxGb, clipsDirSnap]() {
                // Brief grace wait if user hit F10 in the very first instant of Replay startup.
                for (int w = 0; w < 16 && ring->VideoPacketCount() == 0; ++w) {
                    Sleep(50);
                }
                const std::wstring partPath = outPath + L".part";
                const auto sr = ring->SaveReplay(partPath, tailSec);
                if (sr.ok && MoveFileExW(partPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    PlayChime(ChimeType::ReplaySaved, chimesOn);
                    if (maxGb > 0.0) EnforceClipsStorageQuota(clipsDirSnap, maxGb);
                    EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"},
                        {"text", "Saved replay (" + std::to_string(sr.framesWritten) + " frames)"}}.dump()));
                    NotifyStatus(L"Replay Saved!");
                    EmitJson(BuildClipsJson());
                } else {
                    DeleteFileW(partPath.c_str());
                    const std::wstring errMsg = sr.ok ? L"Failed to finalize replay file on disk" : sr.error;
                    PlayChime(ChimeType::Error, chimesOn);
                    EmitJson(U8ToW(json{{"type", "toast"}, {"level", "error"}, {"text", WToU8(errMsg)}}.dump()));
                    NotifyStatus(errMsg);
                }
            });
        }

        // High-res waitable timer pacing (minimal 50us spin guard preserves laptop Dynamic Boost headroom!).
        int64_t targetOff = static_cast<int64_t>((static_cast<long double>(frameIdx) * qpcFreq.QuadPart * fpsDen) / fpsNum);
        int64_t targetQpc = qpcStart.QuadPart + targetOff;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        // If capture/GPU stalled >2 frame periods behind wall-clock QPC (e.g., loading screen or recovery),
        // re-anchor frameIdx to wall-clock instead of bursting stale frames (MuxerFmp4 bridges the exact gap!).
        if (!vrrMode && (now.QuadPart - targetQpc) > (framePeriodQpc * 2)) {
            const int64_t elapsedQpc = std::max<int64_t>(0, now.QuadPart - qpcStart.QuadPart);
            const uint64_t wallIdx = static_cast<uint64_t>((static_cast<long double>(elapsedQpc) * fpsNum) / (static_cast<long double>(qpcFreq.QuadPart) * fpsDen));
            if (wallIdx > frameIdx) {
                frameIdx = wallIdx;
                targetOff = static_cast<int64_t>((static_cast<long double>(frameIdx) * qpcFreq.QuadPart * fpsDen) / fpsNum);
                targetQpc = qpcStart.QuadPart + targetOff;
            }
        }
        const int64_t remain = targetQpc - now.QuadPart;
        if (remain > 0) {
            const int64_t wait100ns = (remain * 10000000LL) / qpcFreq.QuadPart - 500;
            if (wait100ns > 1000 && timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait100ns;
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer, 100);
                }
            }
            do {
                _mm_pause();
                QueryPerformanceCounter(&now);
            } while (now.QuadPart < targetQpc && !m_stopFlag.load(std::memory_order_acquire));
        }

        // Zero-copy direct-to-shader DDA fast path (single GPU pass — skips intermediate BGRA/FP16 CopyResource!).
        const int64_t nowPts = std::max<int64_t>(0, static_cast<int64_t>((static_cast<long double>(now.QuadPart - qpcStart.QuadPart) * 10000000.0L) / qpcFreq.QuadPart));
        const int64_t nominalDur = std::max<int64_t>(10000LL, (10000000LL * static_cast<int64_t>(fpsDen)) / static_cast<int64_t>(fpsNum));
        auto computeTiming = [&](uint64_t fSeq, bool& outSubmit, int64_t& outPts, int64_t& outDur) {
            outSubmit = true;
            if (vrrMode) {
                const bool isNew = (lastEncodedPts < 0) || (fSeq != lastEncodedSeq) || ((nowPts - lastEncodedPts) >= 2500000LL);
                if (!isNew) {
                    outSubmit = false;
                } else {
                    outPts = (lastEncodedPts < 0) ? nowPts : std::max<int64_t>(lastEncodedPts + 10000LL, nowPts);
                    outDur = nominalDur;
                }
            } else {
                outPts = static_cast<int64_t>((static_cast<long double>(frameIdx) * 10000000.0L * fpsDen) / fpsNum);
                const int64_t nPts = static_cast<int64_t>((static_cast<long double>(frameIdx + 1) * 10000000.0L * fpsDen) / fpsNum);
                outDur = nPts - outPts;
            }
        };

        CaptureDda::DirectConvertedFrame directFrm{};
        if (usingDda && !proxyActive && capDda.AcquireDirectConverted(directFrm)) {
            bool submitMain = true;
            int64_t pts = 0, dur = 0;
            computeTiming(directFrm.sequence, submitMain, pts, dur);
            if (submitMain) {
                if (FAILED(encoder.SubmitGpuFrame(directFrm.surface.Get(), directFrm.poolIndex, pts, dur))) {
                    ++droppedCount;
                } else {
                    ++fpsFrames;
                    lastEncodedSeq = directFrm.sequence;
                    lastEncodedPts = pts;
                }
            } else {
                vp.ReleasePoolSlot(directFrm.poolIndex);
            }
        } else {
            // Standard texture acquisition (cursor-visible DDA, WGC window/display, Discord proxy, or CFR repeat frame).
            ComPtr<ID3D11Texture2D> capTex;
            uint32_t capW = 0, capH = 0;
            int64_t fQpc = 0;
            uint64_t fSeq = 0;
            const bool gotFrame = usingDda
                ? capDda.AcquireLatestTexture(targetQpc, capTex, capW, capH, fQpc, fSeq)
                : capWgc.AcquireLatestTexture(targetQpc, capTex, capW, capH, fQpc, fSeq);

            // Smart unchanged-frame reuse in CFR mode: skips HLSL Compute Shader / ToneMap / Lanczos2 completely!
            bool reusedFrame = false;
            if (!vrrMode && !proxyActive && lastEncodedSeq != 0 && (!gotFrame || fSeq == lastEncodedSeq)) {
                bool submitMain = true;
                int64_t pts = 0, dur = 0;
                computeTiming(lastEncodedSeq, submitMain, pts, dur);
                if (submitMain) {
                    ComPtr<ID3D11Texture2D> rSurf;
                    size_t rSlot = 0;
                    if (vp.TryReuseLastConverted(lastEncodedSeq, &rSurf, &rSlot) == S_OK) {
                        reusedFrame = true;
                        if (FAILED(encoder.SubmitGpuFrame(rSurf.Get(), rSlot, pts, dur))) {
                            ++droppedCount;
                        } else {
                            ++fpsFrames;
                            lastEncodedPts = pts;
                        }
                    }
                }
            }

            if (!reusedFrame && gotFrame && capTex) {
                // Inspect actual acquired texture format every frame so HDR toggles or SDR DDA fallbacks
                // NEVER pass ScRgbFp16 onto a BGRA8 texture (prevents E_INVALIDARG stall loop!).
                D3D11_TEXTURE2D_DESC capDesc{};
                capTex->GetDesc(&capDesc);
                const bool actualHdrTex = (capDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
                const HdrInputSpace inSp = actualHdrTex ? HdrInputSpace::ScRgbFp16 : HdrInputSpace::SdrBgra;
                bool submitMain = true;
                int64_t pts = 0, dur = 0;
                computeTiming(fSeq, submitMain, pts, dur);

                if (submitMain) {
                    ComPtr<ID3D11Texture2D> surf;
                    size_t slot = 0;
                    if (SUCCEEDED(vp.ConvertTexture(capTex.Get(), 0, inSp, tmMode, sdrWhite, maxLum, &surf, &slot, nullptr, capW, capH, nullptr, true, fSeq))) {
                        if (FAILED(encoder.SubmitGpuFrame(surf.Get(), slot, pts, dur))) {
                            ++droppedCount;
                        } else {
                            ++fpsFrames;
                            lastEncodedSeq = fSeq;
                            lastEncodedPts = pts;
                        }
                    } else {
                        ++droppedCount;
                    }
                }

                // Dual-NVENC Instant Discord Proxy: pace AND stamp with real wall-clock QPC PTS so proxy
                // video NEVER drifts away from WASAPI audio (even at 144Hz, VRR, or after frame stalls!).
                const bool wantProxyFrame = proxyActive && ((nowPts - lastProxyPts) >= 330000LL);
                if (wantProxyFrame) {
                    ComPtr<ID3D11Texture2D> pSurf;
                    size_t pSlot = 0;
                    const ToneMapMode pTm = actualHdrTex ? (tmMode == ToneMapMode::None ? ToneMapMode::Bt2390 : tmMode) : ToneMapMode::None;
                    if (SUCCEEDED(proxyVp.ConvertTexture(capTex.Get(), 0, inSp, pTm, sdrWhite, maxLum, &pSurf, &pSlot, nullptr, capW, capH))) {
                        const int64_t pPts = (lastProxyPts < 0) ? nowPts : std::max<int64_t>(lastProxyPts + 100000LL, nowPts);
                        if (SUCCEEDED(proxyEnc.SubmitGpuFrame(pSurf.Get(), pSlot, pPts, 333333LL))) {
                            ++proxyFrameIdx;
                            lastProxyPts = pPts;
                        }
                    }
                }
            } else if (!reusedFrame) {
                ++droppedCount;
            }
        }

        ++frameIdx;
        const ULONGLONG tick = GetTickCount64();
        if (tick - lastGamePollTick >= 3000) {
            lastGamePollTick = tick;
            const AppSettings liveS = GetSettings();
            if (liveS.autoHighlightMode != lastHighlightMode) {
                lastHighlightMode = liveS.autoHighlightMode;
                std::lock_guard<std::mutex> sl(sinkMutex);
                highlightDetector.Configure(ParseHighlightSens(lastHighlightMode));
            }
            const std::wstring curTarget = liveS.captureTarget;
            if (curTarget != lastObservedTarget) {
                lastObservedTarget = curTarget;
                failedLockHwnd = nullptr;
            }
            const bool explicitWindow = (curTarget.rfind(L"window:", 0) == 0);
            const std::wstring reqWinExe = explicitWindow ? ToLowerW(curTarget.substr(7)) : L"";
            const bool wantWgcWindowLock = explicitWindow || (curTarget == L"auto_game" && cfg.captureMode == L"wgc");
            const bool wantSwitchLockedWindow = lockedHwnd && (
                !IsWindow(lockedHwnd) || capWgc.IsClosed() || curTarget == L"monitor" ||
                (explicitWindow && !lockedExeLower.empty() && reqWinExe != lockedExeLower));
            if (wantSwitchLockedWindow) {
                capWgc.Stop();
                vp.ClearInputViewCaches();
                if (proxyActive) proxyVp.ClearInputViewCaches();
                if (cfg.captureMode == L"dda" && monOwnedByNvidia &&
                    SUCCEEDED(capDda.StartForMonitor(device.Get(), context.Get(), targetMon, useHdrCap, cfg.captureCursor))) {
                    usingDda = true;
                    if (!proxyActive) {
                        capDda.SetDirectConverter(
                            [&](ID3D11Texture2D* ddaTex, uint32_t dw, uint32_t dh, DXGI_FORMAT dfmt, uint64_t dseq,
                                ComPtr<ID3D11Texture2D>& dOutSurf, size_t& dOutSlot) -> HRESULT {
                                if (dw != vp.SourceWidth() || dh != vp.SourceHeight()) return S_FALSE;
                                const HdrInputSpace dInSp = (dfmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                    ? HdrInputSpace::ScRgbFp16 : HdrInputSpace::SdrBgra;
                                return vp.ConvertTexture(ddaTex, 0, dInSp, tmMode, sdrWhite, maxLum,
                                                         dOutSurf.GetAddressOf(), &dOutSlot, nullptr, dw, dh, nullptr, false, dseq);
                            },
                            [&](size_t slotToFree) { vp.ReleasePoolSlot(slotToFree); });
                    }
                } else if (SUCCEEDED(capWgc.StartForMonitor(device.Get(), context.Get(), targetMon, useHdrCap, cfg.captureCursor))) {
                    usingDda = false;
                }
                lockedHwnd = nullptr;
                lockedExeLower.clear();
                watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr, muxerOpen ? &muxer : nullptr);
                {
                    std::lock_guard<std::mutex> ml(m_metaMutex);
                    m_lockedGameWindow = false;
                    m_activeCaptureTarget = monName + (usingDda ? L" (DXGI DDA)" : L" (WGC Display)");
                }
                EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", "Switched capture to " + WToU8(monName)}}.dump()));
                NotifyStatus(L"");
            }
            // Fast O(1) foreground-only check when already running DDA or already window-locked (avoids EnumWindows!).
            if (!lockedHwnd && (liveS.autoDetectGames || wantWgcWindowLock)) {
                const DetectedGame g = explicitWindow ? FindWindowByExe(curTarget.substr(7)) : DetectForegroundGame();
                if (g.isGame) {
                    lastGameSeenTick = tick;
                    // Never repeatedly tear down & restart DXGI DDA/WGC every 15-20s for a window that
                    // already failed WGC lock (eliminates periodic ~20s capture-restart screen flashes!).
                    if (wantWgcWindowLock && g.hwnd && g.hwnd != failedLockHwnd && IsWindow(g.hwnd) && !IsIconic(g.hwnd) &&
                        (lastLockAttemptTick == 0 || (tick - lastLockAttemptTick) >= 15000)) {
                        lastLockAttemptTick = tick;
                        const bool wasDda = usingDda;
                        if (usingDda) { capDda.Stop(); capDda.ClearDirectConverter(); usingDda = false; }
                        capWgc.Stop();
                        vp.ClearInputViewCaches();
                        if (proxyActive) proxyVp.ClearInputViewCaches();
                        if (SUCCEEDED(capWgc.StartForWindow(device.Get(), context.Get(), g.hwnd, useHdrCap, cfg.captureCursor)) &&
                            capWgc.WaitForFirstFrame(1500)) {
                            lockedHwnd = g.hwnd;
                            failedLockHwnd = nullptr;
                            lockedExeLower = ToLowerW(g.exeName);
                            watchdog.UpdatePipeline(device.Get(), &encoder, &capWgc, nullptr, muxerOpen ? &muxer : nullptr);
                            {
                                std::lock_guard<std::mutex> ml(m_metaMutex);
                                m_activeGameTitle = g.title;
                                m_activeGameDisplay = g.displayTitle;
                                m_activeCaptureTarget = g.displayTitle + L" (WGC Window)";
                                m_lockedGameWindow = true;
                            }
                            EmitJson(U8ToW(json{{"type", "toast"}, {"level", "ok"}, {"text", "Locked onto " + WToU8(g.displayTitle) + " (WGC)"}}.dump()));
                            NotifyStatus(L"Locked: " + g.displayTitle);
                        } else {
                            failedLockHwnd = g.hwnd;
                            capWgc.Stop();
                            if (wasDda && monOwnedByNvidia &&
                                SUCCEEDED(capDda.StartForMonitor(device.Get(), context.Get(), targetMon, useHdrCap, cfg.captureCursor))) {
                                usingDda = true;
                                if (!proxyActive) {
                                    capDda.SetDirectConverter(
                                        [&](ID3D11Texture2D* ddaTex, uint32_t dw, uint32_t dh, DXGI_FORMAT dfmt, uint64_t dseq,
                                            ComPtr<ID3D11Texture2D>& dOutSurf, size_t& dOutSlot) -> HRESULT {
                                            if (dw != vp.SourceWidth() || dh != vp.SourceHeight()) return S_FALSE;
                                            const HdrInputSpace dInSp = (dfmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                                ? HdrInputSpace::ScRgbFp16 : HdrInputSpace::SdrBgra;
                                            return vp.ConvertTexture(ddaTex, 0, dInSp, tmMode, sdrWhite, maxLum,
                                                                     dOutSurf.GetAddressOf(), &dOutSlot, nullptr, dw, dh, nullptr, false, dseq);
                                        },
                                        [&](size_t slotToFree) { vp.ReleasePoolSlot(slotToFree); });
                                }
                            } else {
                                capWgc.StartForMonitor(device.Get(), context.Get(), targetMon, useHdrCap, cfg.captureCursor);
                                usingDda = false;
                            }
                            watchdog.UpdatePipeline(device.Get(), &encoder, usingDda ? nullptr : &capWgc, usingDda ? &capDda : nullptr, muxerOpen ? &muxer : nullptr);
                            std::lock_guard<std::mutex> ml(m_metaMutex);
                            m_activeGameTitle = g.title;
                            m_activeGameDisplay = g.displayTitle;
                            m_activeCaptureTarget = g.displayTitle + (usingDda ? L" (DXGI DDA)" : L" (WGC Display)");
                            m_lockedGameWindow = false;
                        }
                    } else {
                        std::lock_guard<std::mutex> ml(m_metaMutex);
                        m_activeGameTitle = g.title;
                        m_activeGameDisplay = g.displayTitle;
                        m_activeCaptureTarget = g.displayTitle + (usingDda ? L" (DXGI DDA)" : L" (WGC Display)");
                    }
                } else if (tick - lastGameSeenTick >= 15000) {
                    // 15-second sticky alt-tab grace so saving a replay right after Alt+Tab keeps the game name!
                    std::lock_guard<std::mutex> ml(m_metaMutex);
                    m_activeGameTitle.clear();
                    m_activeGameDisplay.clear();
                    m_activeCaptureTarget = monName + (usingDda ? L" (DXGI DDA)" : L" (WGC Display)");
                }
            }
        }
        if (tick - lastFpsTick >= 1000) {
            m_liveFps.store((static_cast<double>(fpsFrames) * 1000.0) / static_cast<double>(tick - lastFpsTick), std::memory_order_release);
            fpsFrames = 0;
            lastFpsTick = tick;
        }
        m_droppedFrames.store(droppedCount, std::memory_order_release);
        m_elapsedSec.store((static_cast<double>(frameIdx) * fpsDen) / fpsNum, std::memory_order_release);
        if (m_replayWanted.load(std::memory_order_relaxed)) {
            m_bufferRamMb.store(static_cast<double>(ring->TotalRamBytes()) / (1024.0 * 1024.0), std::memory_order_release);
            m_bufferDiskMb.store(static_cast<double>(ring->TotalDiskBytes()) / (1024.0 * 1024.0), std::memory_order_release);
            m_activeReplayDiskMode.store(ring->StorageMode() == ReplayStorageMode::Disk, std::memory_order_release);
            m_bufferSec.store(ring->BufferedDurationSeconds(), std::memory_order_release);
        }
        if (tick - lastPeakSample >= 500) {
            lastPeakSample = tick;
            const float micDb = micTrackIdx >= 0 ? audio.TrackPeakDb(static_cast<uint32_t>(micTrackIdx)) : -96.0f;
            const float sysDb = sysTrackIdx >= 0 ? audio.TrackPeakDb(static_cast<uint32_t>(sysTrackIdx)) : -96.0f;
            m_micPeakDb.store(micDb, std::memory_order_release);
            m_sysPeakDb.store(sysDb, std::memory_order_release);
            if (m_autoHighlightLive.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> sl(sinkMutex);
                highlightDetector.ObserveAudioPeaks(sysDb, micDb);
            }
        }
        // Push Studio UI telemetry once per second (matches MM:SS buffer clock and halves WebView2 repaints!).
        if (tick - lastUiPush >= 1000) {
            lastUiPush = tick;
            if (HasUiListener()) {
                EmitJson(BuildStateJson());
            }
        }
    }

    if (timer) CloseHandle(timer);
    watchdog.Stop();
    {
        std::lock_guard<std::mutex> l(m_audioPtrMutex);
        m_liveAudio = nullptr;
        m_liveEncoder = nullptr;
    }
    proxyActive = false;
    m_discordProxyActive.store(false, std::memory_order_release);
    proxyEnc.Shutdown();
    proxyVp.Shutdown();
    encoder.Shutdown();
    audio.Stop();
    if (muxerOpen) {
        if (encodeHdr10) {
            const auto hs = vp.ReadHdrStats();
            if (hs.valid) muxer.UpdateHdrLightLevel(hs.maxCll, hs.maxFall);
        }
        muxer.Finalize();
    }
    {
        std::lock_guard<std::mutex> ml(m_metaMutex);
        m_activeRecordingFile.clear();
    }
    capWgc.Stop();
    capDda.Stop();
    capDda.ClearDirectConverter();
    vp.Shutdown();
    const AppSettings endSnap = GetSettings();
    if (endSnap.maxClipsGb > 0.0) EnforceClipsStorageQuota(m_clipsDir, endSnap.maxClipsGb);
    if (!m_restartReplayPending.load(std::memory_order_acquire) &&
        !m_disarmToArmedPending.load(std::memory_order_acquire)) {
        PlayChime(ChimeType::Stop, endSnap.chimesEnabled);
    }
    cleanupExit(L"");
}

std::wstring RecorderService::ActiveTargetShortName() const {
    std::lock_guard<std::mutex> l(m_metaMutex);
    return m_activeGameDisplay;
}

std::wstring RecorderService::BuildStateJson() const {
    const SessionState st = State();
    const AppSettings curSettings = GetSettings();
    const char* stStr = (st == SessionState::BothActive) ? "both"
                      : (st == SessionState::Recording) ? "recording"
                      : (st == SessionState::ReplayActive) ? "replay"
                      : (st == SessionState::ReplayArmed) ? "armed" : "idle";
    json j;
    j["type"] = "state";
    j["state"] = stStr;
    j["recordDesktop"] = curSettings.recordDesktop;
    j["elapsedSec"] = m_elapsedSec.load(std::memory_order_acquire);
    j["bufferRamMb"] = m_bufferRamMb.load(std::memory_order_acquire);
    j["bufferDiskMb"] = m_bufferDiskMb.load(std::memory_order_acquire);
    j["bufferStorageMode"] = (st == SessionState::ReplayActive || st == SessionState::BothActive)
        ? (m_activeReplayDiskMode.load(std::memory_order_acquire) ? "disk" : "ram")
        : (GetSettings().replayStorageMode == L"disk" ? "disk" : "ram");
    j["bufferSec"] = m_bufferSec.load(std::memory_order_acquire);
    j["replayWindowSec"] = (st == SessionState::ReplayActive || st == SessionState::BothActive)
        ? m_activeReplayWindowSec.load(std::memory_order_acquire)
        : GetSettings().replayWindowSec;
    j["liveFps"] = m_liveFps.load(std::memory_order_acquire);
    j["droppedFrames"] = m_droppedFrames.load(std::memory_order_acquire);
    j["recoveries"] = m_recoveries.load(std::memory_order_acquire);
    j["micMuted"] = m_micMuted.load(std::memory_order_acquire);
    j["pttEnabled"] = (curSettings.audioMic && curSettings.micDsp.pushToTalk);
    j["pttActive"] = m_pttActive.load(std::memory_order_acquire);
    j["pttKey"] = WToU8(curSettings.pttKey);
    j["micPeakDb"] = m_micPeakDb.load(std::memory_order_acquire);
    j["sysPeakDb"] = m_sysPeakDb.load(std::memory_order_acquire);
    j["discordProxyActive"] = m_discordProxyActive.load(std::memory_order_acquire);
    j["autoHighlights"] = m_autoHighlights.load(std::memory_order_acquire);
    j["portable"] = m_portableMode;
    j["version"] = WToU8(kZeroCapVersion);
    {
        std::lock_guard<std::mutex> l(m_metaMutex);
        j["activeEncoder"] = WToU8(m_activeEncoderSummary);
        if (st != SessionState::Idle && st != SessionState::ReplayArmed) {
            j["captureTargetLabel"] = WToU8(m_activeCaptureTarget);
            j["activeGame"] = WToU8(m_activeGameDisplay);
            j["windowLocked"] = m_lockedGameWindow;
        }
    }
    if (st == SessionState::Idle || st == SessionState::ReplayArmed) {
        const std::wstring curTarget = curSettings.captureTarget;
        const DetectedGame g = (curTarget.rfind(L"window:", 0) == 0)
            ? FindWindowByExe(curTarget.substr(7))
            : DetectActiveGame();
        if (g.isGame) {
            j["activeGame"] = WToU8(g.displayTitle);
            j["captureTargetLabel"] = "Ready: " + WToU8(g.displayTitle) + " (EAC-Safe)";
            j["windowLocked"] = false;
        } else {
            j["activeGame"] = "";
            j["captureTargetLabel"] = (st == SessionState::ReplayArmed)
                ? "Game Only • Waiting for Game"
                : (curTarget == L"monitor") ? "Display Only" : "Auto-Lock Game (Waiting)";
            j["windowLocked"] = false;
        }
    }
    return U8ToW(j.dump());
}

std::wstring RecorderService::BuildSettingsJson() const {
    const AppSettings s = GetSettings();
    std::string fps = "60";
    if (s.fpsDen > 1) fps = "59.94";
    else if (s.fpsNum == 30) fps = "30";
    else if (s.fpsNum == 120) fps = "120";
    else if (s.fpsNum == 144) fps = "144";
    else if (s.fpsNum == 240) fps = "240";

    json j;
    j["captureMode"] = WToU8(s.captureMode);
    j["captureTarget"] = WToU8(s.captureTarget);
    j["monitorIndex"] = s.monitorIndex;
    j["outputHeight"] = s.outputHeight;
    j["captureCursor"] = s.captureCursor;
    j["codec"] = WToU8(s.codec);
    j["nvencPreset"] = WToU8(s.nvencPreset);
    j["nvencTuning"] = WToU8(s.nvencTuning);
    j["nvencMultipass"] = WToU8(s.nvencMultipass);
    j["scaleFilter"] = WToU8(s.scaleFilter);
    j["timingMode"] = WToU8(s.timingMode);
    j["rateControl"] = WToU8(s.rateControl);
    j["cqpQp"] = s.cqpQp;
    j["fps"] = fps;
    j["fpsNum"] = s.fpsNum;
    j["fpsDen"] = s.fpsDen;
    j["bitrateKbps"] = s.bitrateKbps;
    j["bFrames"] = s.bFrames;
    j["spatialAq"] = s.spatialAq;
    j["temporalAq"] = s.temporalAq;
    j["lookaheadFrames"] = s.lookaheadFrames;
    j["lookaheadLevel"] = s.lookaheadLevel;
    j["temporalFilter"] = s.temporalFilter;
    j["roiCompetitiveMode"] = s.roiCompetitiveMode;
    j["tenBitSdr"] = s.tenBitSdr;
    j["splitFrameAuto"] = s.splitFrameAuto;
    j["hybridMp4"] = s.hybridMp4;
    j["instantDiscordProxy"] = s.instantDiscordProxy;
    j["autoHighlightMode"] = WToU8(s.autoHighlightMode);
    j["hdrMode"] = WToU8(s.hdrMode);
    j["toneMap"] = WToU8(s.toneMap);
    j["replayStorageMode"] = WToU8(s.replayStorageMode);
    j["replayWindowSec"] = s.replayWindowSec;
    j["maxRamMb"] = s.maxRamMb;
    j["maxDiskMb"] = s.maxDiskMb;
    j["replayDiskDir"] = WToU8(s.replayDiskDir);
    j["effectiveReplayDiskDir"] = WToU8(ResolveReplayDiskDir(s));
    j["resetOnSave"] = s.resetOnSave;
    j["chimesEnabled"] = s.chimesEnabled;
    j["hudEnabled"] = s.hudEnabled;
    j["autoDetectGames"] = s.autoDetectGames;
    j["recordDesktop"] = s.recordDesktop;
    j["autoStartReplayOnGame"] = s.autoStartReplayOnGame;
    j["startWithWindows"] = s.startWithWindows;
    j["autoStartReplayOnLaunch"] = s.autoStartReplayOnLaunch;
    j["pttKey"] = WToU8(s.pttKey);
    j["maxClipsGb"] = s.maxClipsGb;
    j["customClipsDir"] = WToU8(s.customClipsDir);
    j["audioMaster"] = s.audioMaster;
    j["audioSystem"] = s.audioSystem;
    j["audioSystemId"] = WToU8(s.audioSystemId);
    j["audioMic"] = s.audioMic;
    j["audioMicId"] = WToU8(s.audioMicId);
    j["audioMicIndex"] = s.audioMicIndex;
    j["audioBitrateKbps"] = s.audioBitrateKbps;
    j["audioCodec"] = WToU8(s.audioCodec);
    j["includeExe"] = WToU8(s.includeExe);
    j["excludeExe"] = WToU8(s.excludeExe);
    j["micDsp"] = {
        {"gainDb", s.micDsp.gainDb},
        {"monoDownmix", s.micDsp.monoDownmix},
        {"highPass80Hz", s.micDsp.highPass80Hz},
        {"noiseSuppress", s.micDsp.noiseSuppressEnabled},
        {"noiseGate", s.micDsp.noiseGateEnabled},
        {"gateThresholdDb", s.micDsp.gateThresholdDb},
        {"compressor", s.micDsp.compressorEnabled},
        {"pushToTalk", s.micDsp.pushToTalk}
    };
    j["updateRepo"] = WToU8(s.updateRepo);
    j["clipsDir"] = WToU8(ClipsDir());
    j["settingsVersion"] = s.settingsVersion;
    return U8ToW(j.dump());
}

std::wstring RecorderService::BuildProbeJson() const {
    const auto adapters = EnumerateAdapters();
    const auto monitors = EnumerateMonitors(adapters);
    const int nvIdx = FindPrimaryNvidiaAdapter(adapters);
    const auto mics = EnumerateAudioEndpoints(true);
    const auto renderDevs = EnumerateAudioEndpoints(false);

    json j;
    j["type"] = "probe";
    j["nvidiaFound"] = (nvIdx >= 0);
    j["gpus"] = json::array();
    for (const auto& a : adapters) {
        j["gpus"].push_back({
            {"name", WToU8(a.description)},
            {"vendor", WToU8(VendorToString(a.vendor))},
            {"vramMb", a.dedicatedVideoMemory / (1024ULL * 1024ULL)},
            {"isNvidia", a.vendorId == 0x10DE}
        });
    }
    j["monitors"] = json::array();
    for (size_t i = 0; i < monitors.size(); ++i) {
        const auto& m = monitors[i].monitor;
        const double hz = (m.refreshDen > 0) ? (static_cast<double>(m.refreshNum) / m.refreshDen) : 60.0;
        j["monitors"].push_back({
            {"index", i},
            {"name", WToU8(m.friendlyName.empty() ? m.deviceName : m.friendlyName)},
            {"width", m.width},
            {"height", m.height},
            {"hz", hz},
            {"hdr", m.isHdr},
            {"maxNits", static_cast<int>(m.maxLuminanceNits)},
            {"sdrWhite", static_cast<int>(m.sdrWhiteNits)},
            {"nvidiaOwned", m.ownedByNvidia}
        });
    }

    j["encoders"] = json::array();
    j["nvencAv1"] = false;
    j["nvencHevc"] = false;
    j["nvencH264"] = false;
    j["nvdecHevc"] = false;
    j["nvdecAv1"] = false;
    if (nvIdx >= 0) {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        if (SUCCEEDED(CreateD3D11DeviceForAdapter(adapters[nvIdx], dev, ctx))) {
            const auto rep = ProbeNvidiaEncoders(dev.Get());
            j["nvencApi"] = std::to_string(rep.apiMaxMajor) + "." + std::to_string(rep.apiMaxMinor);
            j["nvencAv1"] = rep.av1.supported;
            j["nvencHevc"] = rep.hevc.supported;
            j["nvencH264"] = rep.h264.supported;
            j["dualNvenc"] = (rep.av1.numEncoderEngines > 1 || rep.hevc.numEncoderEngines > 1);
            auto pushEnc = [&](const char* codec, const NvencCodecCaps& c) {
                if (!c.supported) return;
                j["encoders"].push_back({
                    {"codec", codec},
                    {"vendor", "NVIDIA"},
                    {"name", std::string("NVENC ") + codec + (c.supports10Bit ? " 10-bit" : "")},
                    {"bFrames", c.maxBFrames},
                    {"lookahead", c.supportsLookahead},
                    {"maxLookaheadLevel", c.maxLookaheadLevel},
                    {"uhq", c.supportsUhq},
                    {"temporalFilter", c.supportsTemporalFilter},
                    {"yuv422", c.supportsYuv422},
                    {"engines", c.numEncoderEngines}
                });
            };
            pushEnc("AV1", rep.av1);
            pushEnc("HEVC", rep.hevc);
            pushEnc("H.264", rep.h264);

            const auto dec = ProbeNvdecCapabilities(dev.Get());
            j["nvdecHevc"] = dec.hevc8Supported;
            j["nvdecAv1"] = dec.av1_8Supported || dec.dav1dFallbackAvailable;
        }
    }

    std::wstring bcPath;
    j["nvidiaBroadcastSdk"] = ProbeNvidiaBroadcastAudioSdk(bcPath);
    j["totalRamGb"] = GetTotalSystemRamGb();
    j["mics"] = json::array();
    for (const auto& m : mics) {
        j["mics"].push_back({
            {"index", m.index},
            {"id", WToU8(m.id)},
            {"name", WToU8(m.friendlyName)},
            {"isDefault", m.isDefault}
        });
    }
    j["renderDevices"] = json::array();
    for (const auto& r : renderDevs) {
        j["renderDevices"].push_back({
            {"index", r.index},
            {"id", WToU8(r.id)},
            {"name", WToU8(r.friendlyName)},
            {"isDefault", r.isDefault}
        });
    }
    return U8ToW(j.dump());
}

std::wstring RecorderService::BuildClipsJson() const {
    std::wstring activeFile;
    {
        std::lock_guard<std::mutex> ml(m_metaMutex);
        activeFile = m_activeRecordingFile;
    }
    struct ClipRow { std::wstring name; uint64_t size; ULONGLONG mtime; };
    std::vector<ClipRow> rows;
    WIN32_FIND_DATAW fd{};
    const std::wstring clipsDirSnap = ClipsDir();
    HANDLE hFind = FindFirstFileW((clipsDirSnap + L"\\*.mp4").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!activeFile.empty() && _wcsicmp(fd.cFileName, activeFile.c_str()) == 0) continue;
            ULARGE_INTEGER sz{}, mt{};
            sz.LowPart = fd.nFileSizeLow; sz.HighPart = fd.nFileSizeHigh;
            mt.LowPart = fd.ftLastWriteTime.dwLowDateTime; mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            rows.push_back({fd.cFileName, sz.QuadPart, mt.QuadPart});
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    std::sort(rows.begin(), rows.end(), [](const ClipRow& a, const ClipRow& b) { return a.mtime > b.mtime; });

    json j;
    j["type"] = "clips";
    j["dir"] = WToU8(clipsDirSnap);
    j["items"] = json::array();
    for (const auto& r : rows) {
        j["items"].push_back({
            {"name", WToU8(r.name)},
            {"url", "https://clips.zerocap.local/" + WToU8(UrlEncodeFilename(r.name)) + "?v=" + std::to_string(r.mtime)},
            {"sizeBytes", r.size}
        });
    }
    return U8ToW(j.dump());
}

std::wstring RecorderService::BuildProcessesJson() const {
    std::vector<WindowProcEntry> list;
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&list));
    json j;
    j["type"] = "processes";
    j["items"] = json::array();
    for (const auto& e : list) {
        if (e.exeName.empty()) continue;
        j["items"].push_back({
            {"pid", e.pid},
            {"exe", WToU8(e.exeName)},
            {"title", WToU8(e.title)}
        });
    }
    return U8ToW(j.dump());
}

void RecorderService::OpenClipsFolder() const {
    const std::wstring dir = ClipsDir();
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOW);
}

bool RecorderService::CopyFileToClipboard(const std::wstring& filePath) const {
    const size_t bytes = sizeof(DROPFILES) + (filePath.size() + 2) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GHND, bytes);
    if (!hMem) return false;
    auto* df = static_cast<DROPFILES*>(GlobalLock(hMem));
    if (!df) { GlobalFree(hMem); return false; }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    std::memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), filePath.c_str(), filePath.size() * sizeof(wchar_t));
    GlobalUnlock(hMem);

    bool opened = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(nullptr)) { opened = true; break; }
        Sleep(15);
    }
    if (!opened) { GlobalFree(hMem); return false; }
    EmptyClipboard();
    if (!SetClipboardData(CF_HDROP, hMem)) {
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

void RecorderService::TriggerTrimAsync(const std::wstring& filename, double startSec, double endSec, bool smartCut) {
    std::wstring inPath;
    if (!ValidateClipBasename(filename, inPath)) {
        EmitJson(L"{\"type\":\"toast\",\"level\":\"error\",\"text\":\"Invalid clip filename\"}");
        return;
    }
    EnqueueBgTask([this, filename, inPath, startSec, endSec, smartCut]() {
        const size_t dot = filename.find_last_of(L'.');
        const std::wstring stem = (dot != std::wstring::npos) ? filename.substr(0, dot) : filename;
        const std::wstring outPath = MakeUniquePath(ClipsDir(), stem + (smartCut ? L"_smarttrim" : L"_trim"), L".mp4");
        const std::wstring partPath = outPath + L".part";
        const auto res = TrimClipLossless(inPath, partPath, startSec, endSec, smartCut);
        if (res.ok && MoveFileExW(partPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            json t = {{"type", "toast"}, {"level", "ok"},
                      {"text", (res.usedSmartCut ? "Smart-Cut trimmed in " : "Lossless trimmed in ") +
                               std::to_string(static_cast<int>(std::lround(res.elapsedMs))) + " ms"}};
            EmitJson(U8ToW(t.dump()));
            EmitJson(BuildClipsJson());
        } else {
            DeleteFileW(partPath.c_str());
            const std::string errTxt = res.ok ? "Failed to finalize trimmed clip" : ("Trim failed: " + WToU8(res.error));
            json t = {{"type", "toast"}, {"level", "error"}, {"text", errTxt}};
            EmitJson(U8ToW(t.dump()));
        }
    });
}

void RecorderService::TriggerDiscordExportAsync(
    const std::wstring& filename,
    const std::wstring& codec,
    const std::wstring& toneMap,
    double targetSizeMb,
    bool verticalCrop9x16,
    double startSec,
    double endSec) {
    std::wstring inPath;
    if (!ValidateClipBasename(filename, inPath)) {
        EmitJson(L"{\"type\":\"toast\",\"level\":\"error\",\"text\":\"Invalid clip filename\"}");
        return;
    }
    m_exportCancelFlag.store(false, std::memory_order_release);
    EnqueueBgTask([this, filename, inPath, codec, toneMap, targetSizeMb, verticalCrop9x16, startSec, endSec]() {
        const size_t dot = filename.find_last_of(L'.');
        const std::wstring stem = (dot != std::wstring::npos) ? filename.substr(0, dot) : filename;
        const std::wstring suffix = verticalCrop9x16 ? L"_vertical" : L"_discord";
        const std::wstring outPath = MakeUniquePath(ClipsDir(), stem + suffix, L".mp4");
        const std::wstring partPath = outPath + L".part";

        DiscordExportOptions opt;
        opt.inputPath = inPath;
        opt.outputPath = partPath;
        opt.codecOpt = codec.empty() ? L"auto" : codec;
        opt.toneMap = (toneMap.empty() || toneMap == L"none") ? ToneMapMode::Bt2390 : ParseToneMap(toneMap);
        opt.targetSizeMb = (targetSizeMb > 0.0) ? targetSizeMb : 9.95;
        opt.verticalCrop9x16 = verticalCrop9x16;
        opt.startSec = startSec;
        opt.endSec = endSec;
        opt.cancelFlag = &m_exportCancelFlag;
        opt.onProgressEx = [this](int pct, uint32_t pass, uint32_t maxPasses) {
            EmitJson(L"{\"type\":\"exportProgress\",\"percent\":" + std::to_wstring(pct) +
                     L",\"pass\":" + std::to_wstring(pass) +
                     L",\"maxPasses\":" + std::to_wstring(maxPasses) + L"}");
        };

        const auto res = ExportForDiscord(opt);
        EmitJson(L"{\"type\":\"exportProgress\",\"percent\":-1}");
        if (res.ok && MoveFileExW(partPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "Export ready (%.2f MB, %s)",
                static_cast<double>(res.outputBytes) / (1024.0 * 1024.0), WToU8(CodecToString(res.plan.codec)).c_str());
            json t = {{"type", "toast"}, {"level", "ok"}, {"text", msg}};
            EmitJson(U8ToW(t.dump()));
            EmitJson(BuildClipsJson());
        } else {
            DeleteFileW(partPath.c_str());
            const std::string errTxt = res.ok ? "Failed to finalize exported clip" : WToU8(res.error);
            json t = {{"type", "toast"}, {"level", "error"}, {"text", errTxt}};
            EmitJson(U8ToW(t.dump()));
        }
    });
}

bool RecorderService::ExtractClipAudioWav(
    const std::wstring& clipName,
    double startSec,
    double durationSec,
    std::vector<uint8_t>& outWav,
    double& outActualStartSec,
    double& outDurationSec) const {
    outWav.clear();
    outActualStartSec = std::max(0.0, startSec);
    outDurationSec = 0.0;

    std::wstring fullPath;
    if (!ValidateClipBasename(clipName, fullPath)) return false;

    const double clampedStart = std::max(0.0, startSec);
    const double clampedDur = std::clamp(durationSec > 0.0 ? durationSec : 45.0, 2.0, 60.0);

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
    attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(fullPath.c_str(), attrs.Get(), &reader)) || !reader) {
        return false;
    }

    // Audio-only decode: completely skips 200MB+ video decoding!
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
        return false;
    }

    // Request IEEE Float32 first (zero Int16 quantization loss!), fallback to 16-bit PCM.
    constexpr uint32_t kOutRate = 48000;
    constexpr uint16_t kOutCh = 2;
    constexpr uint16_t kOutBits = 32;
    constexpr uint32_t kOutBlockAlign = kOutCh * (kOutBits / 8); // 8 bytes per stereo float frame

    auto configureFormat = [&](const GUID& subtype, uint32_t bits) -> HRESULT {
        ComPtr<IMFMediaType> mt;
        if (FAILED(MFCreateMediaType(&mt))) return E_FAIL;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        mt->SetGUID(MF_MT_SUBTYPE, subtype);
        mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutRate);
        mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutCh);
        mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        return reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, mt.Get());
    };

    if (FAILED(configureFormat(MFAudioFormat_Float, 32))) {
        if (FAILED(configureFormat(MFAudioFormat_PCM, 16))) {
            return false;
        }
    }

    uint32_t curRate = kOutRate;
    uint32_t curCh = kOutCh;
    uint32_t curBits = 32;
    bool curIsFloat = true;

    auto refreshActualMediaType = [&]() -> bool {
        ComPtr<IMFMediaType> cur;
        if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &cur)) || !cur) {
            return false;
        }
        GUID sub{};
        if (FAILED(cur->GetGUID(MF_MT_SUBTYPE, &sub))) return false;
        UINT32 r = 0, c = 0, b = 0;
        if (FAILED(cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r)) ||
            FAILED(cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c)) ||
            FAILED(cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &b))) {
            return false;
        }
        if (r == 0 || c == 0 || (b != 16 && b != 32)) return false;
        curIsFloat = (sub == MFAudioFormat_Float && b == 32);
        if (!curIsFloat && !(sub == MFAudioFormat_PCM && b == 16)) return false;
        curRate = r;
        curCh = c;
        curBits = b;
        return true;
    };
    if (!refreshActualMediaType()) return false;

    const int64_t targetStart100ns = static_cast<int64_t>(clampedStart * 10000000.0);
    const int64_t targetEnd100ns = targetStart100ns + static_cast<int64_t>(clampedDur * 10000000.0);
    if (clampedStart > 0.02) {
        PROPVARIANT var{};
        var.vt = VT_I8;
        var.hVal.QuadPart = std::max<int64_t>(0, targetStart100ns - 1000000LL); // 100ms preroll for AAC priming
        HRESULT hrSeek = reader->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
        if (FAILED(hrSeek) && clampedStart > 60.0) {
            PROPVARIANT var2{};
            var2.vt = VT_I8;
            var2.hVal.QuadPart = targetStart100ns;
            hrSeek = reader->SetCurrentPosition(GUID_NULL, var2);
            PropVariantClear(&var2);
            if (FAILED(hrSeek)) return false;
        }
    }

    uint32_t outRate = curRate; // Preserve exact verified sample rate in WAV header!
    const size_t maxOutFrames = static_cast<size_t>(std::ceil(clampedDur * outRate));
    std::vector<uint8_t> wav;
    wav.reserve(std::min<size_t>(maxOutFrames * kOutBlockAlign + 44, 20ULL * 1024ULL * 1024ULL));
    wav.resize(44, 0); // Reserve RIFF/WAVE header (IEEE Float32 stereo)

    bool gotStart = false;
    int64_t expectedNextTs = targetStart100ns;
    size_t writtenFrames = 0;

    while (writtenFrames < maxOutFrames) {
        DWORD streamFlags = 0;
        LONGLONG sampleTs = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
            0, nullptr, &streamFlags, &sampleTs, &sample);
        if (FAILED(hr) || (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (streamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (!refreshActualMediaType()) break;
            if (!gotStart && writtenFrames == 0) outRate = curRate;
        }
        if (!sample) continue;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* ptr = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&ptr, nullptr, &len))) continue;
        // Always unlock even if len == 0 (prevents IMFMediaBuffer Lock leak!).
        const uint32_t inFrameBytes = curCh * (curBits / 8);
        const size_t sampleFrames = (ptr && inFrameBytes > 0) ? (len / inFrameBytes) : 0;
        const int64_t sampleDur100ns = (sampleFrames > 0)
            ? static_cast<int64_t>((static_cast<uint64_t>(sampleFrames) * 10000000ULL) / curRate)
            : 0;
        const int64_t sampleEnd100ns = sampleTs + sampleDur100ns;

        if (sampleFrames > 0 && sampleEnd100ns > targetStart100ns && sampleTs < targetEnd100ns) {
            size_t skipFrames = 0;
            if (!gotStart && sampleTs < targetStart100ns) {
                const int64_t skip100ns = targetStart100ns - sampleTs;
                skipFrames = std::min<size_t>(sampleFrames, static_cast<size_t>((static_cast<uint64_t>(skip100ns) * curRate) / 10000000ULL));
            } else if (gotStart && sampleTs > expectedNextTs + 20000LL) {
                // Pad silence for forward timestamp gaps (>2 ms) so WAV timeline stays locked to preview.currentTime!
                const int64_t gap100ns = std::min<int64_t>(sampleTs - expectedNextTs, 50000000LL);
                const size_t padFrames = std::min<size_t>(
                    maxOutFrames - writtenFrames,
                    static_cast<size_t>((static_cast<uint64_t>(gap100ns) * outRate) / 10000000ULL));
                if (padFrames > 0) {
                    wav.resize(wav.size() + padFrames * kOutBlockAlign, 0);
                    writtenFrames += padFrames;
                    expectedNextTs += static_cast<int64_t>((static_cast<uint64_t>(padFrames) * 10000000ULL) / outRate);
                }
            }
            size_t takeFrames = sampleFrames - skipFrames;
            const size_t remFrames = maxOutFrames - writtenFrames;
            if (takeFrames > remFrames) takeFrames = remFrames;
            if (takeFrames > 0) {
                if (!gotStart) {
                    const int64_t actualTs = sampleTs + static_cast<int64_t>((static_cast<uint64_t>(skipFrames) * 10000000ULL) / curRate);
                    outActualStartSec = std::max(0.0, static_cast<double>(actualTs) / 10000000.0);
                    expectedNextTs = actualTs;
                    gotStart = true;
                }
                const size_t oldSize = wav.size();
                wav.resize(oldSize + takeFrames * kOutBlockAlign);
                float* dst = reinterpret_cast<float*>(wav.data() + oldSize);
                if (curIsFloat) {
                    const float* srcF = reinterpret_cast<const float*>(ptr) + skipFrames * curCh;
                    if (curCh == 2) {
                        std::memcpy(dst, srcF, takeFrames * kOutBlockAlign);
                    } else if (curCh == 1) {
                        for (size_t i = 0; i < takeFrames; ++i) { dst[i * 2] = dst[i * 2 + 1] = srcF[i]; }
                    } else {
                        for (size_t i = 0; i < takeFrames; ++i) { dst[i * 2] = srcF[i * curCh]; dst[i * 2 + 1] = srcF[i * curCh + 1]; }
                    }
                } else {
                    constexpr float kInv = 1.0f / 32768.0f;
                    const int16_t* srcI = reinterpret_cast<const int16_t*>(ptr) + skipFrames * curCh;
                    if (curCh == 1) {
                        for (size_t i = 0; i < takeFrames; ++i) { const float v = srcI[i] * kInv; dst[i * 2] = dst[i * 2 + 1] = v; }
                    } else {
                        for (size_t i = 0; i < takeFrames; ++i) { dst[i * 2] = srcI[i * curCh] * kInv; dst[i * 2 + 1] = srcI[i * curCh + 1] * kInv; }
                    }
                }
                writtenFrames += takeFrames;
                expectedNextTs += static_cast<int64_t>((static_cast<uint64_t>(takeFrames) * 10000000ULL) / outRate);
            }
        }
        buf->Unlock();
        if (sampleEnd100ns >= targetEnd100ns) break;
    }

    const uint32_t dataBytes = static_cast<uint32_t>(wav.size() - 44);
    if (dataBytes == 0) return false;

    const uint32_t riffSize = 36u + dataBytes;
    const uint32_t fmtSize = 16u;
    const uint16_t audioFmt = 3u; // WAVE_FORMAT_IEEE_FLOAT (32-bit float stereo!)
    const uint32_t byteRate = outRate * kOutBlockAlign;
    const uint16_t blockAlign16 = static_cast<uint16_t>(kOutBlockAlign);

    std::memcpy(wav.data() + 0,  "RIFF", 4);
    std::memcpy(wav.data() + 4,  &riffSize, 4);
    std::memcpy(wav.data() + 8,  "WAVEfmt ", 8);
    std::memcpy(wav.data() + 16, &fmtSize, 4);
    std::memcpy(wav.data() + 20, &audioFmt, 2);
    std::memcpy(wav.data() + 22, &kOutCh, 2);
    std::memcpy(wav.data() + 24, &outRate, 4);
    std::memcpy(wav.data() + 28, &byteRate, 4);
    std::memcpy(wav.data() + 32, &blockAlign16, 2);
    std::memcpy(wav.data() + 34, &kOutBits, 2);
    std::memcpy(wav.data() + 36, "data", 4);
    std::memcpy(wav.data() + 40, &dataBytes, 4);

    outDurationSec = static_cast<double>(writtenFrames) / static_cast<double>(outRate);
    outWav = std::move(wav);
    return true;
}

void RecorderService::CancelActiveExport() {
    m_exportCancelFlag.store(true, std::memory_order_release);
}

void RecorderService::TriggerUpdateCheckAsync() {
    const std::wstring repoFull = GetSettings().updateRepo;
    EnqueueBgTask([this, repoFull]() {
        const size_t sl = repoFull.find(L'/');
        if (sl == std::wstring::npos) {
            EmitJson(L"{\"type\":\"update\",\"ok\":false,\"error\":\"Invalid repo format\"}");
            return;
        }
        const auto res = CheckForGitHubUpdate(repoFull.substr(0, sl), repoFull.substr(sl + 1), kZeroCapVersion);
        json j;
        j["type"] = "update";
        j["ok"] = res.ok;
        j["available"] = res.updateAvailable;
        j["current"] = WToU8(res.currentVersion);
        j["latest"] = WToU8(res.latestVersion);
        j["url"] = WToU8(res.releaseUrl);
        j["notes"] = WToU8(res.releaseNotes);
        j["error"] = WToU8(res.error);
        EmitJson(U8ToW(j.dump()));
    });
}

void RecorderService::HandleUiCommand(const std::wstring& jsonW) {
    json j;
    try {
        j = json::parse(WToU8(jsonW));
    } catch (...) {
        return;
    }
    if (!j.is_object() || !j.contains("cmd") || !j["cmd"].is_string()) return;
    const std::string cmd = j["cmd"].get<std::string>();

    if (cmd == "ping") {
        EmitJson(L"{\"type\":\"pong\",\"version\":\"" + std::wstring(kZeroCapVersion) + L"\"}");
    } else if (cmd == "init") {
        EmitJson(BuildStateJson());
        EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");
        EnqueueBgTask([this]() {
            EmitJson(BuildProbeJson());
            EmitJson(BuildProcessesJson());
            EmitJson(BuildClipsJson());
        });
    } else if (cmd == "toggleRecord") {
        ToggleRecord();
    } else if (cmd == "toggleReplay") {
        ToggleReplay();
    } else if (cmd == "toggleDesktopCapture") {
        ToggleDesktopCapture();
    } else if (cmd == "saveReplay") {
        SaveReplayNow(j.value("lastSec", 0.0));
    } else if (cmd == "saveDiscordProxy") {
        SaveDiscordProxyNow();
    } else if (cmd == "getChapters") {
        std::wstring full;
        if (j.contains("name") && j["name"].is_string()) {
            const std::string clipNameU8 = j["name"].get<std::string>();
            if (ValidateClipBasename(U8ToW(clipNameU8), full)) {
                EnqueueBgTask([this, clipNameU8, full]() {
                    const auto chs = ReadMp4Chapters(full);
                    json ev;
                    ev["type"] = "chapters";
                    ev["name"] = clipNameU8;
                    ev["items"] = json::array();
                    for (const auto& c : chs) {
                        ev["items"].push_back({{"timeSec", c.timeSec}, {"title", c.title}});
                    }
                    EmitJson(U8ToW(ev.dump()));
                });
            }
        }
    } else if (cmd == "bookmark") {
        AddBookmarkNow();
    } else if (cmd == "toggleMicMute") {
        ToggleMicMute();
    } else if (cmd == "saveSettings") {
        UpdateSettingsFromJson(jsonW);
    } else if (cmd == "pickFolder") {
        const std::wstring picked = PickFolderDialog(ClipsDir());
        if (!picked.empty()) {
            {
                std::lock_guard<std::mutex> lock(m_settingsMutex);
                m_clipsDir = picked;
                m_settings.customClipsDir = picked;
            }
            SaveSettings();
            EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");
            EmitJson(BuildClipsJson());
        }
    } else if (cmd == "pickReplayDiskFolder") {
        const std::wstring curDir = ResolveReplayDiskDir(GetSettings());
        const std::wstring picked = PickFolderDialog(curDir);
        if (!picked.empty()) {
            {
                std::lock_guard<std::mutex> lock(m_settingsMutex);
                m_settings.replayDiskDir = picked;
            }
            SaveSettings();
            EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");
            EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"SSD replay cache folder updated (takes effect on next Replay start)\"}");
        }
    } else if (cmd == "resetReplayDiskFolder") {
        {
            std::lock_guard<std::mutex> lock(m_settingsMutex);
            m_settings.replayDiskDir.clear();
        }
        SaveSettings();
        EmitJson(L"{\"type\":\"settings\",\"data\":" + BuildSettingsJson() + L"}");
        EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Reset SSD replay cache folder to default\"}");
    } else if (cmd == "refreshClips") {
        EmitJson(BuildClipsJson());
    } else if (cmd == "refreshProcesses") {
        EmitJson(BuildProcessesJson());
    } else if (cmd == "openFolder") {
        OpenClipsFolder();
    } else if (cmd == "copyClip") {
        std::wstring full;
        if (j.contains("name") && j["name"].is_string() && ValidateClipBasename(U8ToW(j["name"].get<std::string>()), full)) {
            if (CopyFileToClipboard(full)) EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Copied clip to clipboard\"}");
        }
    } else if (cmd == "deleteClip") {
        std::wstring full;
        if (j.contains("name") && j["name"].is_string()) {
            const std::wstring clipName = U8ToW(j["name"].get<std::string>());
            if (ValidateClipBasename(clipName, full)) {
                EnqueueBgTask([this, clipName, full]() {
                    bool deleted = false;
                    DWORD lastErr = 0;
                    for (int attempt = 0; attempt < 12; ++attempt) {
                        if (DeleteFileW(full.c_str())) {
                            deleted = true;
                            break;
                        }
                        lastErr = GetLastError();
                        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED) break;
                        Sleep(50);
                    }
                    if (deleted) {
                        json ev = {{"type", "clipDeleted"}, {"name", WToU8(clipName)}};
                        EmitJson(U8ToW(ev.dump()));
                        EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Deleted clip\"}");
                        EmitJson(BuildClipsJson());
                    } else {
                        json t = {{"type", "toast"}, {"level", "error"},
                            {"text", "Could not delete clip (Win32 error " + std::to_string(lastErr) + ")"}};
                        EmitJson(U8ToW(t.dump()));
                        EmitJson(BuildClipsJson());
                    }
                });
            }
        }
    } else if (cmd == "renameClip") {
        std::wstring oldFull, newFull;
        if (j.contains("name") && j["name"].is_string() && j.contains("newName") && j["newName"].is_string()) {
            const std::wstring oldName = U8ToW(j["name"].get<std::string>());
            std::wstring nn = U8ToW(j["newName"].get<std::string>());
            const bool wasSelected = j.value("wasSelected", false);
            if (nn.size() < 4 || _wcsicmp(nn.c_str() + nn.size() - 4, L".mp4") != 0) nn += L".mp4";
            if (oldName == nn) {
                if (wasSelected) {
                    json ev = {{"type", "clipRenamed"}, {"oldName", WToU8(oldName)}, {"newName", WToU8(nn)}, {"wasSelected", true}};
                    EmitJson(U8ToW(ev.dump()));
                }
            } else if (ValidateClipBasename(oldName, oldFull) && ValidateClipBasename(nn, newFull)) {
                EnqueueBgTask([this, oldName, nn, oldFull, newFull, wasSelected]() {
                    bool moved = false;
                    DWORD lastErr = 0;
                    for (int attempt = 0; attempt < 12; ++attempt) {
                        if (MoveFileW(oldFull.c_str(), newFull.c_str())) {
                            moved = true;
                            break;
                        }
                        lastErr = GetLastError();
                        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED) break;
                        Sleep(50);
                    }
                    if (moved) {
                        json ev = {{"type", "clipRenamed"}, {"oldName", WToU8(oldName)}, {"newName", WToU8(nn)}, {"wasSelected", wasSelected}};
                        EmitJson(U8ToW(ev.dump()));
                        EmitJson(L"{\"type\":\"toast\",\"level\":\"ok\",\"text\":\"Renamed clip\"}");
                        EmitJson(BuildClipsJson());
                    } else {
                        json t = {{"type", "toast"}, {"level", "error"},
                            {"text", "Rename failed (Win32 error " + std::to_string(lastErr) + ")"}};
                        EmitJson(U8ToW(t.dump()));
                        EmitJson(BuildClipsJson());
                    }
                });
            }
        }
    } else if (cmd == "trimClip") {
        TriggerTrimAsync(
            U8ToW(j.value("name", std::string())),
            j.value("startSec", 0.0),
            j.value("endSec", 0.0),
            j.value("smartCut", true));
    } else if (cmd == "discordExport") {
        TriggerDiscordExportAsync(
            U8ToW(j.value("name", std::string())),
            U8ToW(j.value("codec", std::string("auto"))),
            U8ToW(j.value("toneMap", std::string("bt2390"))),
            j.value("targetMb", 9.95),
            j.value("vertical", false),
            j.value("startSec", 0.0),
            j.value("endSec", -1.0));
    } else if (cmd == "cancelExport") {
        CancelActiveExport();
    } else if (cmd == "checkUpdate") {
        TriggerUpdateCheckAsync();
    } else if (cmd == "openUrl") {
        if (j.contains("url") && j["url"].is_string()) {
            const std::wstring url = U8ToW(j["url"].get<std::string>());
            if (url.rfind(L"https://", 0) == 0) {
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOW);
            }
        }
    }
}

} // namespace zerocap
