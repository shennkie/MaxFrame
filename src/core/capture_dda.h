#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace zerocap {

// Pure NVIDIA low-latency DXGI Desktop Duplication (DDA) capture backend.
// Uses IDXGIOutput5::DuplicateOutput1 for native HDR10 scRGB FP16 & SDR BGRA capture,
// true DWM LastPresentTime QPC timestamps, and hardware cursor compositing on GPU.
class CaptureDda {
public:
    CaptureDda() = default;
    ~CaptureDda();

    CaptureDda(const CaptureDda&) = delete;
    CaptureDda& operator=(const CaptureDda&) = delete;

    HRESULT StartForMonitor(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        HMONITOR monitor,
        bool hdrCapture = false,
        bool captureCursor = true);
    void SetTargetFps(uint32_t fpsNum, uint32_t fpsDen);
    void SetCursorCapture(bool enabled) { m_captureCursor.store(enabled, std::memory_order_release); }
    void Stop();

    uint32_t Width() const { return m_width.load(std::memory_order_acquire); }
    uint32_t Height() const { return m_height.load(std::memory_order_acquire); }
    uint64_t FramesCaptured() const { return m_framesCaptured.load(std::memory_order_acquire); }
    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }
    bool IsClosed() const { return m_closed.load(std::memory_order_acquire); }
    bool HasFrame() const { return m_hasFrame.load(std::memory_order_acquire); }
    bool IsHdrCapture() const { return m_hdrCapture.load(std::memory_order_acquire); }
    DXGI_FORMAT CaptureFormat() const { return m_captureFormat.load(std::memory_order_acquire); }

    bool WaitForFirstFrame(uint32_t timeoutMs);

    bool AcquireFrameForPacing(
        ID3D11Texture2D* destTexture,
        uint32_t destWidth,
        uint32_t destHeight,
        int64_t targetQpc,
        int64_t& outQpcTimestamp,
        uint64_t& outFrameSeq);

    struct DirectConvertedFrame {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> surface;
        size_t poolIndex = 0;
        int64_t qpcTimestamp = 0;
        uint64_t sequence = 0;
        bool valid = false;
    };
    using DirectConvertCallback = std::function<HRESULT(
        ID3D11Texture2D* srcTex,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT fmt,
        uint64_t seq,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outSurf,
        size_t& outPoolIndex)>;
    using DirectReleaseCallback = std::function<void(size_t poolIndex)>;

    void SetDirectConverter(DirectConvertCallback convertCb, DirectReleaseCallback releaseCb);
    void ClearDirectConverter();
    bool AcquireDirectConverted(DirectConvertedFrame& outFrame);
    uint64_t DirectConvertedCount() const { return m_directConvertedCount.load(std::memory_order_acquire); }

    bool AcquireLatestTexture(
        int64_t targetQpc,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTexture,
        uint32_t& outWidth,
        uint32_t& outHeight,
        int64_t& outQpcTimestamp,
        uint64_t& outFrameSeq);

private:
    static constexpr size_t kRingSize = 4;

    struct FrameSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        int64_t qpcTimestamp = 0;
        uint64_t sequence = 0;
        bool valid = false;
    };

    void CaptureLoop();
    bool TryReduplicateInPlace();
    void EnsureSlotTextureLocked(FrameSlot& slot, uint32_t width, uint32_t height, DXGI_FORMAT fmt);
    HRESULT InitCursorPipeline();
    void UpdateCursorShape(const DXGI_OUTDUPL_FRAME_INFO& frameInfo);
    void CompositeCursorOntoSlot(FrameSlot& slot, uint32_t texW, uint32_t texH);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_duplication;
    HMONITOR m_monitor = nullptr;
    bool m_wantHdrCapture = false;

    // Hardware cursor state & GPU compositing resources
    std::vector<uint8_t> m_cursorShapeBuf;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO m_cursorShapeInfo{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cursorTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cursorSrv;
    POINT m_cursorPos{};
    bool m_cursorVisible = false;
    bool m_cursorReady = false;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_cursorVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_cursorPs;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_cursorBlend;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_cursorSampler;

    // Last desktop copy texture so pointer-only updates don't re-copy from DWM.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_lastDesktopTex;
    uint32_t m_lastDesktopW = 0;
    uint32_t m_lastDesktopH = 0;
    DXGI_FORMAT m_lastDesktopFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool m_lastDesktopFresh = false;

    std::mutex m_mutex;
    DirectConvertCallback m_directConvertCb;
    DirectReleaseCallback m_directReleaseCb;
    DirectConvertedFrame m_directReady{};
    std::atomic<uint64_t> m_directConvertedCount{0};
    FrameSlot m_ring[kRingSize]{};
    size_t m_writeIndex = 0;
    uint64_t m_nextSequence = 1;

    std::thread m_thread;
    std::atomic<uint32_t> m_width{0};
    std::atomic<uint32_t> m_height{0};
    std::atomic<uint64_t> m_framesCaptured{0};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_hasFrame{false};
    std::atomic<bool> m_closed{false};
    std::atomic<bool> m_hdrCapture{false};
    std::atomic<bool> m_captureCursor{true};
    std::atomic<int64_t> m_minCopyIntervalQpc{0};
    int64_t m_qpcFreq = 10000000;
    std::atomic<DXGI_FORMAT> m_captureFormat{DXGI_FORMAT_B8G8R8A8_UNORM};
};

} // namespace zerocap
