#include "core/watchdog.h"
#include "core/capture_dda.h"
#include "core/capture_wgc.h"
#include "core/muxer_fmp4.h"
#include "core/nvenc_encoder.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace zerocap {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr ULONGLONG kMinFreeDiskBytes = 512ULL * 1024ULL * 1024ULL;

struct ToneNote {
    double freqHz;
    double durationSec;
    double gain;
};

void WriteLe16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void WriteLe32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

std::vector<uint8_t> BuildWavChime(const std::vector<ToneNote>& notes) {
    constexpr uint32_t kRate = 48000;
    constexpr uint16_t kChannels = 2;
    std::vector<int16_t> samples;

    for (const auto& note : notes) {
        const size_t n = static_cast<size_t>(std::llround(note.durationSec * kRate));
        const size_t attack = std::min<size_t>(n / 8, 240);
        const size_t release = std::min<size_t>(n / 3, 1200);
        for (size_t i = 0; i < n; ++i) {
            double env = 1.0;
            if (attack > 0 && i < attack) env = static_cast<double>(i) / static_cast<double>(attack);
            else if (release > 0 && i + release > n) env = static_cast<double>(n - i) / static_cast<double>(release);
            const double t = static_cast<double>(i) / static_cast<double>(kRate);
            const double s = std::sin(2.0 * kPi * note.freqHz * t) * note.gain * env;
            const int16_t pcm = static_cast<int16_t>(std::lround(std::clamp(s, -1.0, 1.0) * 32767.0));
            samples.push_back(pcm);
            samples.push_back(pcm);
        }
    }

    const uint32_t dataBytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    std::vector<uint8_t> wav;
    wav.reserve(44 + dataBytes);
    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    WriteLe32(wav, 36 + dataBytes);
    wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
    wav.insert(wav.end(), {'f', 'm', 't', ' '});
    WriteLe32(wav, 16);
    WriteLe16(wav, 1);
    WriteLe16(wav, kChannels);
    WriteLe32(wav, kRate);
    WriteLe32(wav, kRate * kChannels * 2);
    WriteLe16(wav, kChannels * 2);
    WriteLe16(wav, 16);
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    WriteLe32(wav, dataBytes);
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(samples.data());
    wav.insert(wav.end(), raw, raw + dataBytes);
    return wav;
}

} // namespace

void PlayChime(ChimeType type, bool enabled) {
    if (!enabled) return;

    static const std::vector<uint8_t> kStart = BuildWavChime({{523.25, 0.07, 0.22}, {783.99, 0.12, 0.24}});
    static const std::vector<uint8_t> kStop = BuildWavChime({{783.99, 0.07, 0.20}, {523.25, 0.12, 0.20}});
    static const std::vector<uint8_t> kReplay = BuildWavChime({{659.25, 0.05, 0.24}, {987.77, 0.05, 0.24}, {1318.51, 0.14, 0.26}});
    static const std::vector<uint8_t> kError = BuildWavChime({{220.00, 0.10, 0.28}, {0.0, 0.05, 0.0}, {196.00, 0.16, 0.28}});
    static const std::vector<uint8_t> kBookmark = BuildWavChime({{1046.50, 0.06, 0.22}});

    const std::vector<uint8_t>* wav = &kStart;
    switch (type) {
        case ChimeType::Start:       wav = &kStart; break;
        case ChimeType::Stop:        wav = &kStop; break;
        case ChimeType::ReplaySaved: wav = &kReplay; break;
        case ChimeType::Error:       wav = &kError; break;
        case ChimeType::Bookmark:    wav = &kBookmark; break;
    }

    // Dispatch PlaySoundW off the caller's capture/pacing thread so USB DAC / BT audio wakeups
    // never stall frame submission!
    std::thread([wav]() {
        PlaySoundW(reinterpret_cast<LPCWSTR>(wav->data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }).detach();
}

void StopAllChimes() {
    PlaySoundW(nullptr, nullptr, 0);
}

PipelineWatchdog::~PipelineWatchdog() {
    Stop();
}

void PipelineWatchdog::Start(
    ID3D11Device* device,
    NvencEncoder* encoder,
    CaptureWgc* wgc,
    CaptureDda* dda,
    MuxerFmp4* muxer,
    const std::wstring& outputDir,
    FaultCallback onFault,
    uint32_t maxRecoveries) {
    Stop();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_device = device;
        m_encoder = encoder;
        m_wgc = wgc;
        m_dda = dda;
        m_muxer = muxer;
        m_outputDir = outputDir;
        m_onFault = std::move(onFault);
        m_lastFaultReason.clear();
        m_maxRecoveries = maxRecoveries;
    }

    m_lastActivityTick.store(GetTickCount64(), std::memory_order_release);
    m_recoveryCount.store(0, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    m_recoveryRequested.store(false, std::memory_order_release);
    m_fatalExhausted.store(false, std::memory_order_release);
    m_simulatedFault.store(false, std::memory_order_release);
    m_lastFaultHr.store(S_OK, std::memory_order_release);
    m_running.store(true, std::memory_order_release);

    m_thread = std::thread(&PipelineWatchdog::MonitorLoop, this);
}

void PipelineWatchdog::UpdatePipeline(
    ID3D11Device* device,
    NvencEncoder* encoder,
    CaptureWgc* wgc,
    CaptureDda* dda,
    MuxerFmp4* muxer) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_device = device;
    m_encoder = encoder;
    m_wgc = wgc;
    m_dda = dda;
    m_muxer = muxer;
    m_lastActivityTick.store(GetTickCount64(), std::memory_order_release);
}

void PipelineWatchdog::NotifyFrameActivity() {
    m_lastActivityTick.store(GetTickCount64(), std::memory_order_release);
}

void PipelineWatchdog::Stop() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running.load(std::memory_order_acquire) && !m_thread.joinable()) {
            return;
        }
        m_stopRequested.store(true, std::memory_order_release);
        if (m_thread.joinable() && m_thread.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(m_thread);
        }
    }
    m_cv.notify_all();
    if (toJoin.joinable()) {
        toJoin.join();
    }
    m_running.store(false, std::memory_order_release);
}

void PipelineWatchdog::InjectSimulatedDeviceLoss() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_simulatedFault.store(true, std::memory_order_release);
    }
    m_cv.notify_all();
}

bool PipelineWatchdog::ClearRecoveryRequest() {
    const uint32_t next = m_recoveryCount.fetch_add(1, std::memory_order_acq_rel) + 1;
    const ULONGLONG now = GetTickCount64();
    m_lastActivityTick.store(now, std::memory_order_release);
    m_lastRecoveryTick.store(now, std::memory_order_release);
    m_recoveryRequested.store(false, std::memory_order_release);
    // Allow all m_maxRecoveries recoveries to complete cleanly; only exhaust if another fault exceeds the cap!
    if (next > m_maxRecoveries) {
        m_fatalExhausted.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

std::wstring PipelineWatchdog::LastFaultReason() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastFaultReason;
}

void PipelineWatchdog::MonitorLoop() {
    THREAD_POWER_THROTTLING_STATE eco{};
    eco.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    eco.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    eco.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &eco, sizeof(eco));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    ULONGLONG lastDiskCheck = 0;

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(250), [&]() {
                return m_stopRequested.load(std::memory_order_acquire) ||
                       m_simulatedFault.load(std::memory_order_acquire);
            });
            if (m_stopRequested.load(std::memory_order_acquire)) break;
        }

        if (m_recoveryRequested.load(std::memory_order_acquire) ||
            m_fatalExhausted.load(std::memory_order_acquire)) {
            continue;
        }

        bool fault = false;
        bool nonRecoverable = false;
        HRESULT faultHr = S_OK;
        std::wstring reason;

        if (m_simulatedFault.exchange(false, std::memory_order_acq_rel)) {
            fault = true;
            faultHr = DXGI_ERROR_DEVICE_REMOVED;
            reason = L"DXGI_ERROR_DEVICE_REMOVED (simulated GPU driver reset)";
        } else {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_device) {
                const HRESULT removed = m_device->GetDeviceRemovedReason();
                if (removed != S_OK) {
                    fault = true; faultHr = removed;
                    reason = L"NVIDIA GPU device lost (driver reset)";
                }
            }
            if (!fault && m_encoder) {
                const HRESULT encErr = m_encoder->LastError();
                if (FAILED(encErr)) {
                    fault = true; faultHr = encErr;
                    reason = L"NVENC error: " + m_encoder->LastErrorText();
                }
            }
            if (!fault && m_wgc && m_wgc->IsClosed()) {
                fault = true; faultHr = E_ABORT;
                reason = L"WGC capture target closed";
            }
            if (!fault && m_dda && m_dda->IsClosed()) {
                fault = true; faultHr = DXGI_ERROR_ACCESS_LOST;
                reason = L"DDA desktop duplication access lost (display mode/UAC change)";
            }
            if (!fault && m_muxer && m_muxer->HasWriteError()) {
                fault = true; nonRecoverable = true; faultHr = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
                reason = L"Disk write error (check available storage)";
            }
            const ULONGLONG now = GetTickCount64();
            // Reset recovery budget after 60 seconds of healthy fault-free uptime (so benign UAC/alt-tab
            // transitions spread across a 4-hour gaming session never kill Instant Replay!).
            const ULONGLONG lastRec = m_lastRecoveryTick.load(std::memory_order_acquire);
            if (!fault && m_recoveryCount.load(std::memory_order_acquire) > 0 && lastRec > 0 && (now - lastRec) > 60000) {
                m_recoveryCount.store(0, std::memory_order_release);
                m_lastRecoveryTick.store(0, std::memory_order_release);
            }
            const ULONGLONG lastAct = m_lastActivityTick.load(std::memory_order_acquire);
            if (!fault && m_encoder && lastAct > 0 && (now - lastAct) > 4500) {
                fault = true; faultHr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                reason = L"Capture/NVENC stall detected (>4.5s without frame)";
            }
            if (!fault && !m_outputDir.empty() && (now - lastDiskCheck) > 5000) {
                lastDiskCheck = now;
                ULARGE_INTEGER avail{};
                if (GetDiskFreeSpaceExW(m_outputDir.c_str(), &avail, nullptr, nullptr) && avail.QuadPart < kMinFreeDiskBytes) {
                    fault = true; nonRecoverable = true; faultHr = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
                    reason = L"Low disk space (< 512 MB remaining) — stopping safely";
                }
            }
        }

        if (fault) {
            m_lastFaultHr.store(faultHr, std::memory_order_release);
            if (nonRecoverable || m_recoveryCount.load(std::memory_order_acquire) >= m_maxRecoveries) {
                m_fatalExhausted.store(true, std::memory_order_release);
            }
            FaultCallback cb;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lastFaultReason = reason;
                cb = m_onFault;
            }
            m_recoveryRequested.store(true, std::memory_order_release);
            if (cb) cb(reason, faultHr);
        }
    }
}

} // namespace zerocap
