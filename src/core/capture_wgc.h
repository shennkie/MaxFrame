#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <cstdint>
#include <mutex>

namespace zerocap {

class CaptureWgc {
public:
    CaptureWgc() = default;
    ~CaptureWgc();

    CaptureWgc(const CaptureWgc&) = delete;
    CaptureWgc& operator=(const CaptureWgc&) = delete;

    HRESULT StartForMonitor(ID3D11Device* device, ID3D11DeviceContext* context, HMONITOR monitor, bool hdrCapture = false, bool captureCursor = true);
    HRESULT StartForWindow(ID3D11Device* device, ID3D11DeviceContext* context, HWND hwnd, bool hdrCapture = false, bool captureCursor = true);
    void SetTargetFps(uint32_t fpsNum, uint32_t fpsDen);
    void SetCursorCapture(bool enabled);
    void Stop();

    uint32_t Width() const { return m_width.load(std::memory_order_acquire); }
    uint32_t Height() const { return m_height.load(std::memory_order_acquire); }
    uint64_t FramesCaptured() const { return m_framesCaptured.load(std::memory_order_acquire); }
    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }
    bool IsClosed() const { return m_closed.load(std::memory_order_acquire); }
    bool HasFrame() const { return m_hasFrame.load(std::memory_order_acquire); }
    bool IsHdrCapture() const { return m_hdrCapture; }
    DXGI_FORMAT CaptureFormat() const { return m_captureFormat; }

    // Zero-copy access to the best GPU slot texture for direct shader input (no extra pacedTex copy).
    bool AcquireFrameForPacing(
        ID3D11Texture2D* destTexture,
        uint32_t destWidth,
        uint32_t destHeight,
        int64_t targetQpc,
        int64_t& outQpcTimestamp,
        uint64_t& outFrameSeq);

    // Locks ring and returns AddRef'd pointer to the best captured texture (caller releases ComPtr).
    bool AcquireLatestTexture(
        int64_t targetQpc,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTexture,
        uint32_t& outWidth,
        uint32_t& outHeight,
        int64_t& outQpcTimestamp,
        uint64_t& outFrameSeq);

    bool WaitForFirstFrame(uint32_t timeoutMs);

private:
    static constexpr size_t kRingSize = 3;

    struct FrameSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        uint32_t width = 0;
        uint32_t height = 0;
        int64_t qpcTimestamp = 0;
        uint64_t sequence = 0;
        bool valid = false;
    };

    HRESULT StartWithItem(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item,
        bool hdrCapture,
        bool captureCursor);

    void OnFrameArrived(
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const& sender,
        winrt::Windows::Foundation::IInspectable const& args);

    void EnsureSlotTextureLocked(FrameSlot& slot, uint32_t width, uint32_t height);
    const FrameSlot* SelectBestSlotLocked(int64_t targetQpc) const;
    int64_t SystemRelativeTimeToQpc(int64_t srt100ns);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;

    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice m_winrtDevice{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem m_item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool m_framePool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession m_session{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker m_frameArrivedRevoker;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker m_closedRevoker;

    winrt::Windows::Graphics::SizeInt32 m_lastPoolSize{};

    std::mutex m_mutex;
    FrameSlot m_ring[kRingSize]{};
    size_t m_writeIndex = 0;
    uint64_t m_nextSequence = 1;

    int64_t m_qpcFreq = 10000000;
    int64_t m_baseQpc = 0;
    int64_t m_baseSrt100ns = -1;
    int64_t m_lastCopiedQpc = 0;
    std::atomic<uint32_t> m_targetFpsNum{0};
    std::atomic<uint32_t> m_targetFpsDen{1};
    std::atomic<int64_t> m_minCopyIntervalQpc{0};

    std::atomic<uint32_t> m_width{0};
    std::atomic<uint32_t> m_height{0};
    std::atomic<uint64_t> m_framesCaptured{0};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_hasFrame{false};
    std::atomic<bool> m_closed{false};
    bool m_hdrCapture = false;
    DXGI_FORMAT m_captureFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
};

} // namespace zerocap
