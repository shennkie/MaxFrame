#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace zerocap {

class CaptureWgc;
class CaptureDda;
class NvencEncoder;
class MuxerFmp4;

enum class ChimeType {
    Start,
    Stop,
    ReplaySaved,
    Error,
    Bookmark
};

void PlayChime(ChimeType type, bool enabled = true);
void StopAllChimes();

// Hardened health monitor detecting:
// - GPU driver resets (DXGI_ERROR_DEVICE_REMOVED / RESET / HUNG)
// - Native NVENC faults & capture/encoder heartbeat stalls (> 4s)
// - Closed WGC windows or lost DDA sessions
// - Muxer disk write errors & low free disk space (< 512 MB)
// Strictly enforces maxRecoveries to prevent infinite recovery loops.
class PipelineWatchdog {
public:
    using FaultCallback = std::function<void(const std::wstring& reason, HRESULT hr)>;

    PipelineWatchdog() = default;
    ~PipelineWatchdog();

    PipelineWatchdog(const PipelineWatchdog&) = delete;
    PipelineWatchdog& operator=(const PipelineWatchdog&) = delete;

    void Start(
        ID3D11Device* device,
        NvencEncoder* encoder,
        CaptureWgc* wgc,
        CaptureDda* dda = nullptr,
        MuxerFmp4* muxer = nullptr,
        const std::wstring& outputDir = L"",
        FaultCallback onFault = nullptr,
        uint32_t maxRecoveries = 5);

    void UpdatePipeline(
        ID3D11Device* device,
        NvencEncoder* encoder,
        CaptureWgc* wgc,
        CaptureDda* dda = nullptr,
        MuxerFmp4* muxer = nullptr);

    void NotifyFrameActivity();
    void Stop();

    void InjectSimulatedDeviceLoss();

    bool IsRecoveryRequested() const { return m_recoveryRequested.load(std::memory_order_acquire); }
    bool IsFatalExhausted() const { return m_fatalExhausted.load(std::memory_order_acquire); }
    bool ClearRecoveryRequest();
    HRESULT LastFaultHr() const { return m_lastFaultHr.load(std::memory_order_acquire); }
    std::wstring LastFaultReason() const;
    uint32_t RecoveryCount() const { return m_recoveryCount.load(std::memory_order_acquire); }
    uint32_t MaxRecoveries() const { return m_maxRecoveries; }

private:
    void MonitorLoop();

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    NvencEncoder* m_encoder = nullptr;
    CaptureWgc* m_wgc = nullptr;
    CaptureDda* m_dda = nullptr;
    MuxerFmp4* m_muxer = nullptr;
    std::wstring m_outputDir;
    FaultCallback m_onFault;
    std::wstring m_lastFaultReason;

    uint32_t m_maxRecoveries = 5;
    std::atomic<uint64_t> m_lastActivityTick{0};
    std::atomic<uint64_t> m_lastRecoveryTick{0};
    std::atomic<uint32_t> m_recoveryCount{0};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_recoveryRequested{false};
    std::atomic<bool> m_fatalExhausted{false};
    std::atomic<bool> m_simulatedFault{false};
    std::atomic<HRESULT> m_lastFaultHr{S_OK};

    std::thread m_thread;
};

} // namespace zerocap
