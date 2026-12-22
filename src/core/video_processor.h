#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

namespace zerocap {

enum class ToneMapMode {
    None,
    Bt2390,
    Mobius,
    Hable,
    Reinhard
};

enum class VideoOutputFormat {
    Nv12,
    P010,
    P010Sdr   // 10-bit BT.709 limited-range P010 for zero-banding 10-bit SDR AV1/HEVC
};

enum class ScaleFilter {
    Auto,     // Lanczos2 when downscaling, fast single-tap bilinear at 1:1 native
    Bilinear,
    Lanczos2
};

struct HdrLightLevelStats {
    uint16_t maxCll = 0;
    uint16_t maxFall = 0;
    uint32_t framesMeasured = 0;
    bool valid = false;
};

enum class HdrInputSpace {
    SdrBgra,
    ScRgbFp16,
    Hdr10PqP010,
    SdrNv12,
    SdrBt709P010
};

const wchar_t* ToneMapToString(ToneMapMode mode);

// Normalized source crop rectangle in UV coordinates [0..1].
struct CropRectUv {
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
};

// Pure NVIDIA Single-Pass D3D11 GPU Color/Scale/ToneMap Pipeline:
// - 2px-aligned output (1920x1080 stays exact 1920x1080 — zero 1088px padding bug!)
// - Single-pass HDR scRGB FP16 / HDR10 P010 -> SDR NV12 (BT.709) via BT.2390 / Mobius / Hable / Reinhard
// - Proper UV-scaled HDR10 scRGB FP16 / P010 -> 10-bit P010 (BT.2020 / ST.2084 PQ)
// - Optional normalized crop rect (e.g. 9:16 vertical export)
// - 12-slot NVENC-registered surface pool with explicit release tracking
class VideoProcessor {
public:
    static constexpr size_t kPoolSize = 4;
    static constexpr size_t kMaxPoolSize = 64;

    VideoProcessor() = default;
    ~VideoProcessor() = default;

    VideoProcessor(const VideoProcessor&) = delete;
    VideoProcessor& operator=(const VideoProcessor&) = delete;

    HRESULT Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t fpsNum,
        uint32_t fpsDen);

    HRESULT InitializeEx(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t dstWidth,
        uint32_t dstHeight,
        uint32_t fpsNum,
        uint32_t fpsDen,
        VideoOutputFormat outputFormat);

    void Shutdown();
    void ClearInputViewCaches();

    HRESULT ConvertBgraToNv12(
        ID3D11Texture2D* srcBgra,
        ID3D11Texture2D** outNv12,
        size_t* outPoolIndex);

    HRESULT ConvertTexture(
        ID3D11Texture2D* srcTex,
        UINT srcSubresourceIndex,
        HdrInputSpace inputSpace,
        ToneMapMode toneMap,
        float sdrWhiteNits,
        float maxLuminanceNits,
        ID3D11Texture2D** outSurf,
        size_t* outPoolIndex,
        const CropRectUv* cropUv = nullptr,
        uint32_t validSrcWidth = 0,
        uint32_t validSrcHeight = 0,
        ID3D11Texture2D* srcUvTex = nullptr,
        bool cacheInputView = true,
        uint64_t contentSeq = 0);

    // Reuses the last converted NV12/P010 pool surface via a single GPU CopyResource into a free slot
    // when CFR mode repeats an unchanged frame (ZERO HLSL Compute Shader / ToneMap / Lanczos2 work!).
    HRESULT TryReuseLastConverted(
        uint64_t expectedSeq,
        ID3D11Texture2D** outSurf,
        size_t* outPoolIndex);

    void ReleasePoolSlot(size_t index);

    // Direct pool texture inspection & dynamic sizing for NVENC pre-registration.
    size_t PoolSize() const;
    HRESULT EnsurePoolCapacity(size_t requiredSlots);
    ID3D11Texture2D* GetPoolTexture(size_t index) const;
    DXGI_FORMAT PoolDxgiFormat() const {
        return (m_outputFormat == VideoOutputFormat::Nv12) ? DXGI_FORMAT_NV12 : DXGI_FORMAT_P010;
    }

    void SetScaleFilter(ScaleFilter filter) { m_scaleFilter = filter; }
    ScaleFilter GetScaleFilter() const { return m_scaleFilter; }
    bool IsComputeShaderActive() const { return m_useComputePath; }

    // Zero-stall GPU-reduced true HDR10 MaxCLL / MaxFALL telemetry (read back only on Finalize/test).
    void ResetHdrStats();
    HdrLightLevelStats ReadHdrStats();

    // Helper for CPU readback diagnostics/tests only.
    HRESULT CopyNv12ToCpuBuffer(
        ID3D11Texture2D* nv12Tex,
        std::vector<uint8_t>& outTightNv12);
    HRESULT CopyP010ToCpuBuffer(
        ID3D11Texture2D* p010Tex,
        std::vector<uint16_t>& outTightP010);

    uint32_t SourceWidth() const { return m_srcWidth; }
    uint32_t SourceHeight() const { return m_srcHeight; }
    uint32_t DestWidth() const { return m_dstWidth; }
    uint32_t DestHeight() const { return m_dstHeight; }
    uint32_t EncodedWidth() const { return m_encWidth; }
    uint32_t EncodedHeight() const { return m_encHeight; }
    VideoOutputFormat OutputFormat() const { return m_outputFormat; }

    // NVENC natively supports 2-pixel aligned dimensions (1920x1080 exact, zero 1088px bar).
    static uint32_t AlignDimensionWidth(uint32_t w);
    static uint32_t AlignDimensionHeight(uint32_t h);

private:
    struct PoolSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> vpOutView;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> yRtv;  // R8_UNORM (NV12) or R16_UNORM (P010)
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> uvRtv; // R8G8_UNORM (NV12) or R16G16_UNORM (P010)
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> yUav;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uvUav;
        uint64_t contentSeq = 0;
    };

    struct CachedVpInput {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        UINT slice = 0;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> view;
        uint64_t lastUsed = 0;
    };
    struct CachedSrvEntry {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        uint64_t lastUsed = 0;
    };
    static constexpr size_t kViewCacheSize = 4;

    HRESULT EnsureHlslResources();
    HRESULT EnsureSingleSliceCopy(ID3D11Texture2D* srcTex, UINT subresourceIndex, ID3D11Texture2D** outTex);
    HRESULT RunVideoProcessorBlit(ID3D11Texture2D* bgraOrNv12Tex, UINT arraySlice, size_t slotIndex, const CropRectUv* cropUv, uint32_t validW, uint32_t validH);
    HRESULT EnsureVideoProcessor();
    HRESULT CreatePoolSlotLocked(PoolSlot& slot);
    HRESULT GetOrCreateSrv(ID3D11Texture2D* tex, DXGI_FORMAT fmt, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& outSrv);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_videoDevice;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> m_videoContext;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_enumerator;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> m_processor;

    CachedVpInput m_vpInputCache[kViewCacheSize]{};
    CachedSrvEntry m_srvCache[kViewCacheSize * 2]{};
    uint64_t m_viewCacheTick = 0;
    size_t m_lastConvertedSlot = static_cast<size_t>(-1);

    std::mutex m_hlslMutex;
    bool m_hlslReady = false;
    bool m_useComputePath = false;
    ScaleFilter m_scaleFilter = ScaleFilter::Auto;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vsFullscreen;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psNv12Y;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psNv12Uv;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psP010Y;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psP010Uv;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psP010SdrY;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psP010SdrUv;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csNv12;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csP010Hdr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csP010Sdr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csFinalizeHdrStats;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbParams;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_hdrStatsBuf;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hdrStatsUav;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_hdrStatsStaging;
    uint32_t m_hdrStatsFrames = 0;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearSampler;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rsNoCull;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_singleSliceCopy;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_stagingNv12;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_stagingP010;

    mutable std::mutex m_poolMutex;
    std::vector<PoolSlot> m_pool;
    std::queue<size_t> m_freeSlots;
    D3D11_TEXTURE2D_DESC m_poolTexDesc{};
    D3D11_RENDER_TARGET_VIEW_DESC m_yRtvDesc{};
    D3D11_RENDER_TARGET_VIEW_DESC m_uvRtvDesc{};
    D3D11_UNORDERED_ACCESS_VIEW_DESC m_yUavDesc{};
    D3D11_UNORDERED_ACCESS_VIEW_DESC m_uvUavDesc{};

    uint32_t m_srcWidth = 0;
    uint32_t m_srcHeight = 0;
    uint32_t m_dstWidth = 0;
    uint32_t m_dstHeight = 0;
    uint32_t m_encWidth = 0;
    uint32_t m_encHeight = 0;
    uint32_t m_fpsNum = 60;
    uint32_t m_fpsDen = 1;
    VideoOutputFormat m_outputFormat = VideoOutputFormat::Nv12;
};

struct ToneMapTestResult {
    bool passed = false;
    std::wstring summary;
    float bt2390_200 = 0.0f;
    float bt2390_1000 = 0.0f;
    float mobius200 = 0.0f;
    float mobius1000 = 0.0f;
    float hable200 = 0.0f;
    float hable1000 = 0.0f;
    float reinhard200 = 0.0f;
    float reinhard1000 = 0.0f;
    bool downscaleFullFrameOk = false;
    bool wideGamutPreserved = false;
    bool computePathUsed = false;
    uint16_t measuredMaxCll = 0;
    uint16_t measuredMaxFall = 0;
};

bool RunHdrToneMapSelfTest(
    const std::wstring& outDir,
    ToneMapTestResult& outResult);

} // namespace zerocap
