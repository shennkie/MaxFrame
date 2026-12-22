#pragma once

#include "core/nvenc_encoder.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zerocap {

struct NvdecProbeReport {
    bool driverLoaded = false;
    bool h264Supported = false;
    bool hevc8Supported = false;
    bool hevc10Supported = false;
    bool av1_8Supported = false;
    bool av1_10Supported = false;
    bool dav1dFallbackAvailable = false;
};

struct DecodedGpuFrame {
    ID3D11Texture2D* texture = nullptr;   // NV12/P010 OR single-plane Y (R8_UNORM/R16_UNORM)
    ID3D11Texture2D* uvTexture = nullptr; // Non-null for zero-copy single-plane UV (R8G8_UNORM/R16G16_UNORM)
    uint32_t width = 0;                   // Valid content width
    uint32_t height = 0;                // Valid content height
    uint32_t texWidth = 0;              // Coded texture width
    uint32_t texHeight = 0;             // Coded texture height
    bool isP010 = false;
    bool isHdr10 = false;
    int64_t pts100ns = 0;
};

NvdecProbeReport ProbeNvdecCapabilities(ID3D11Device* device);

// Pure NVIDIA Hardware Video Decoder (runtime-loaded nvcuda.dll + nvcuvid.dll)
// outputting zero-copy D3D11 NV12/P010 textures directly on GPU.
// Decodes H.264, HEVC (8/10-bit), and AV1 (8/10-bit) with zero paid OS extensions!
// Falls back automatically to bundled VideoLAN dav1d 1.5.1 for AV1 on RTX 20-series.
class NvdecDecoder {
public:
    using FrameCallback = std::function<void(const DecodedGpuFrame&)>;

    NvdecDecoder();
    ~NvdecDecoder();

    NvdecDecoder(const NvdecDecoder&) = delete;
    NvdecDecoder& operator=(const NvdecDecoder&) = delete;

    // Opens decoder for Annex-B H.264 / HEVC or raw OBU AV1 stream.
    // extradata: optional Annex-B SPS/PPS/VPS or AV1 Sequence Header OBU.
    HRESULT Open(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        VideoCodec codec,
        uint32_t width,
        uint32_t height,
        bool is10Bit,
        bool isHdr10,
        const std::vector<uint8_t>& extradata,
        FrameCallback onFrame);

    // Feeds one encoded packet (Annex-B for H.264/HEVC, raw OBUs for AV1).
    HRESULT DecodePacket(const uint8_t* data, size_t size, int64_t pts100ns);

    // Flushes all buffered/reordered frames.
    HRESULT Flush();

    void Close();

    bool IsUsingDav1d() const { return m_usingDav1d; }
    bool IsOpen() const { return m_open; }
    std::wstring BackendName() const { return m_backendName; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_usingDav1d = false;
    bool m_open = false;
    std::wstring m_backendName;
};

} // namespace zerocap
