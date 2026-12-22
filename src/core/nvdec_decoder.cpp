#include "core/nvdec_decoder.h"

#include <mferror.h>
#include <dynlink_cuda.h>
#include <dynlink_nvcuvid.h>
#ifdef ZEROCAP_HAS_DAV1D
#include <dav1d/dav1d.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

// Dynamic CUDA driver + CUVID function tables (loaded at runtime from System32).
using PFN_cuInit = CUresult(CUDAAPI*)(unsigned int);
using PFN_cuD3D11GetDevice = CUresult(CUDAAPI*)(CUdevice*, IDXGIAdapter*);
using PFN_cuCtxCreate = CUresult(CUDAAPI*)(CUcontext*, unsigned int, CUdevice);
using PFN_cuCtxDestroy = CUresult(CUDAAPI*)(CUcontext);
using PFN_cuCtxPushCurrent = CUresult(CUDAAPI*)(CUcontext);
using PFN_cuCtxPopCurrent = CUresult(CUDAAPI*)(CUcontext*);
using PFN_cuMemcpy2D = CUresult(CUDAAPI*)(const CUDA_MEMCPY2D*);
using PFN_cuGraphicsD3D11RegisterResource = CUresult(CUDAAPI*)(CUgraphicsResource*, ID3D11Resource*, unsigned int);
using PFN_cuGraphicsUnregisterResource = CUresult(CUDAAPI*)(CUgraphicsResource);
using PFN_cuGraphicsMapResources = CUresult(CUDAAPI*)(unsigned int, CUgraphicsResource*, CUstream);
using PFN_cuGraphicsUnmapResources = CUresult(CUDAAPI*)(unsigned int, CUgraphicsResource*, CUstream);
using PFN_cuGraphicsSubResourceGetMappedArray = CUresult(CUDAAPI*)(CUarray*, CUgraphicsResource, unsigned int, unsigned int);

using PFN_cuvidGetDecoderCaps = CUresult(CUDAAPI*)(CUVIDDECODECAPS*);
using PFN_cuvidCreateVideoParser = CUresult(CUDAAPI*)(CUvideoparser*, CUVIDPARSERPARAMS*);
using PFN_cuvidDestroyVideoParser = CUresult(CUDAAPI*)(CUvideoparser);
using PFN_cuvidParseVideoData = CUresult(CUDAAPI*)(CUvideoparser, CUVIDSOURCEDATAPACKET*);
using PFN_cuvidCreateDecoder = CUresult(CUDAAPI*)(CUvideodecoder*, CUVIDDECODECREATEINFO*);
using PFN_cuvidDestroyDecoder = CUresult(CUDAAPI*)(CUvideodecoder);
using PFN_cuvidDecodePicture = CUresult(CUDAAPI*)(CUvideodecoder, CUVIDPICPARAMS*);
using PFN_cuvidMapVideoFrame64 = CUresult(CUDAAPI*)(CUvideodecoder, int, unsigned long long*, unsigned int*, CUVIDPROCPARAMS*);
using PFN_cuvidUnmapVideoFrame64 = CUresult(CUDAAPI*)(CUvideodecoder, unsigned long long);

struct CudaCuvidLib {
    HMODULE cudaMod = nullptr;
    HMODULE cuvidMod = nullptr;
    bool loaded = false;

    PFN_cuInit cuInit = nullptr;
    PFN_cuD3D11GetDevice cuD3D11GetDevice = nullptr;
    PFN_cuCtxCreate cuCtxCreate = nullptr;
    PFN_cuCtxDestroy cuCtxDestroy = nullptr;
    PFN_cuCtxPushCurrent cuCtxPushCurrent = nullptr;
    PFN_cuCtxPopCurrent cuCtxPopCurrent = nullptr;
    PFN_cuMemcpy2D cuMemcpy2D = nullptr;
    PFN_cuGraphicsD3D11RegisterResource cuGraphicsD3D11RegisterResource = nullptr;
    PFN_cuGraphicsUnregisterResource cuGraphicsUnregisterResource = nullptr;
    PFN_cuGraphicsMapResources cuGraphicsMapResources = nullptr;
    PFN_cuGraphicsUnmapResources cuGraphicsUnmapResources = nullptr;
    PFN_cuGraphicsSubResourceGetMappedArray cuGraphicsSubResourceGetMappedArray = nullptr;

    PFN_cuvidGetDecoderCaps cuvidGetDecoderCaps = nullptr;
    PFN_cuvidCreateVideoParser cuvidCreateVideoParser = nullptr;
    PFN_cuvidDestroyVideoParser cuvidDestroyVideoParser = nullptr;
    PFN_cuvidParseVideoData cuvidParseVideoData = nullptr;
    PFN_cuvidCreateDecoder cuvidCreateDecoder = nullptr;
    PFN_cuvidDestroyDecoder cuvidDestroyDecoder = nullptr;
    PFN_cuvidDecodePicture cuvidDecodePicture = nullptr;
    PFN_cuvidMapVideoFrame64 cuvidMapVideoFrame64 = nullptr;
    PFN_cuvidUnmapVideoFrame64 cuvidUnmapVideoFrame64 = nullptr;

    bool EnsureLoaded() {
        static std::mutex s_mtx;
        std::lock_guard<std::mutex> lock(s_mtx);
        if (loaded) return true;
        cudaMod = LoadLibraryW(L"nvcuda.dll");
        cuvidMod = LoadLibraryW(L"nvcuvid.dll");
        if (!cudaMod || !cuvidMod) {
            if (cudaMod) { FreeLibrary(cudaMod); cudaMod = nullptr; }
            if (cuvidMod) { FreeLibrary(cuvidMod); cuvidMod = nullptr; }
            return false;
        }

        #define LOAD_CU(sym) sym = reinterpret_cast<PFN_##sym>(GetProcAddress(cudaMod, #sym))
        #define LOAD_CU_V2(sym, name) sym = reinterpret_cast<PFN_##sym>(GetProcAddress(cudaMod, name))
        LOAD_CU(cuInit);
        LOAD_CU(cuD3D11GetDevice);
        LOAD_CU_V2(cuCtxCreate, "cuCtxCreate_v2");
        LOAD_CU_V2(cuCtxDestroy, "cuCtxDestroy_v2");
        LOAD_CU_V2(cuCtxPushCurrent, "cuCtxPushCurrent_v2");
        LOAD_CU_V2(cuCtxPopCurrent, "cuCtxPopCurrent_v2");
        LOAD_CU_V2(cuMemcpy2D, "cuMemcpy2D_v2");
        LOAD_CU(cuGraphicsD3D11RegisterResource);
        LOAD_CU(cuGraphicsUnregisterResource);
        LOAD_CU(cuGraphicsMapResources);
        LOAD_CU(cuGraphicsUnmapResources);
        LOAD_CU(cuGraphicsSubResourceGetMappedArray);
        #undef LOAD_CU
        #undef LOAD_CU_V2

        #define LOAD_CV(sym) sym = reinterpret_cast<PFN_##sym>(GetProcAddress(cuvidMod, #sym))
        LOAD_CV(cuvidGetDecoderCaps);
        LOAD_CV(cuvidCreateVideoParser);
        LOAD_CV(cuvidDestroyVideoParser);
        LOAD_CV(cuvidParseVideoData);
        LOAD_CV(cuvidCreateDecoder);
        LOAD_CV(cuvidDestroyDecoder);
        LOAD_CV(cuvidDecodePicture);
        LOAD_CV(cuvidMapVideoFrame64);
        LOAD_CV(cuvidUnmapVideoFrame64);
        #undef LOAD_CV

        if (!cuInit || !cuD3D11GetDevice || !cuCtxCreate || !cuCtxDestroy ||
            !cuCtxPushCurrent || !cuCtxPopCurrent || !cuMemcpy2D ||
            !cuGraphicsD3D11RegisterResource || !cuGraphicsUnregisterResource ||
            !cuGraphicsMapResources || !cuGraphicsUnmapResources ||
            !cuGraphicsSubResourceGetMappedArray || !cuvidGetDecoderCaps ||
            !cuvidCreateVideoParser || !cuvidDestroyVideoParser || !cuvidParseVideoData ||
            !cuvidCreateDecoder || !cuvidDestroyDecoder || !cuvidDecodePicture ||
            !cuvidMapVideoFrame64 || !cuvidUnmapVideoFrame64) {
            FreeLibrary(cudaMod); cudaMod = nullptr;
            FreeLibrary(cuvidMod); cuvidMod = nullptr;
            return false;
        }
        if (cuInit(0) != CUDA_SUCCESS) {
            FreeLibrary(cudaMod); cudaMod = nullptr;
            FreeLibrary(cuvidMod); cuvidMod = nullptr;
            return false;
        }
        loaded = true;
        return true;
    }
};

CudaCuvidLib& GetCuvidLib() {
    static CudaCuvidLib s_lib;
    return s_lib;
}

cudaVideoCodec CodecToCuvid(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Av1:  return cudaVideoCodec_AV1;
        case VideoCodec::Hevc: return cudaVideoCodec_HEVC;
        default:               return cudaVideoCodec_H264;
    }
}

bool CreateCudaContextForD3D11(ID3D11Device* device, CUcontext& outCtx) {
    outCtx = nullptr;
    auto& lib = GetCuvidLib();
    if (!lib.EnsureLoaded() || !device) return false;

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev) return false;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDev->GetAdapter(&adapter)) || !adapter) return false;

    CUdevice cuDev = 0;
    if (lib.cuD3D11GetDevice(&cuDev, adapter.Get()) != CUDA_SUCCESS) return false;
    if (lib.cuCtxCreate(&outCtx, 0, cuDev) != CUDA_SUCCESS) return false;
    // Keep thread CUDA context stack strictly balanced.
    CUcontext prev = nullptr;
    lib.cuCtxPopCurrent(&prev);
    return true;
}

bool CheckCuvidCap(cudaVideoCodec codec, int bitDepthMinus8) {
    auto& lib = GetCuvidLib();
    CUVIDDECODECAPS caps{};
    caps.eCodecType = codec;
    caps.eChromaFormat = cudaVideoChromaFormat_420;
    caps.nBitDepthMinus8 = bitDepthMinus8;
    return lib.cuvidGetDecoderCaps(&caps) == CUDA_SUCCESS && caps.bIsSupported != 0;
}

} // namespace

NvdecProbeReport ProbeNvdecCapabilities(ID3D11Device* device) {
    NvdecProbeReport r;
#ifdef ZEROCAP_HAS_DAV1D
    r.dav1dFallbackAvailable = true;
#endif
    auto& lib = GetCuvidLib();
    if (!lib.EnsureLoaded() || !device) return r;

    CUcontext ctx = nullptr;
    if (!CreateCudaContextForD3D11(device, ctx)) return r;

    r.driverLoaded = true;
    CUcontext prev = nullptr;
    lib.cuCtxPushCurrent(ctx);
    r.h264Supported = CheckCuvidCap(cudaVideoCodec_H264, 0);
    r.hevc8Supported = CheckCuvidCap(cudaVideoCodec_HEVC, 0);
    r.hevc10Supported = CheckCuvidCap(cudaVideoCodec_HEVC, 2);
    r.av1_8Supported = CheckCuvidCap(cudaVideoCodec_AV1, 0);
    r.av1_10Supported = CheckCuvidCap(cudaVideoCodec_AV1, 2);
    lib.cuCtxPopCurrent(&prev);

    lib.cuCtxDestroy(ctx);
    return r;
}

struct NvdecDecoder::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is10Bit = false;
    bool isHdr10 = false;
    FrameCallback onFrame;

    // NVDEC state
    CUcontext cuCtx = nullptr;
    CUvideoparser parser = nullptr;
    CUvideodecoder decoder = nullptr;
    ComPtr<ID3D11Texture2D> gpuOutTex;
    ComPtr<ID3D11Texture2D> gpuYTex;
    ComPtr<ID3D11Texture2D> gpuUvTex;
    ComPtr<ID3D11Texture2D> nvdecStageTex;
    CUgraphicsResource cudaGfxResY = nullptr;
    CUgraphicsResource cudaGfxResUv = nullptr;
    bool usingInterop = false;
    uint32_t outTexW = 0;
    uint32_t outTexH = 0;
    bool outTexIsP010 = false;

    // dav1d fallback state
#ifdef ZEROCAP_HAS_DAV1D
    Dav1dContext* davCtx = nullptr;
    ComPtr<ID3D11Texture2D> davStageTex;
#endif
    bool useDav1d = false;
    bool firstErr = false;

    bool EnsureOutputTexture(uint32_t w, uint32_t h, bool p010) {
        if ((usingInterop ? (gpuYTex && gpuUvTex) : static_cast<bool>(gpuOutTex)) &&
            outTexW == w && outTexH == h && outTexIsP010 == p010) {
            return true;
        }
        auto& lib = GetCuvidLib();
        if (lib.loaded) {
            if (cudaGfxResY) { lib.cuGraphicsUnregisterResource(cudaGfxResY); cudaGfxResY = nullptr; }
            if (cudaGfxResUv) { lib.cuGraphicsUnregisterResource(cudaGfxResUv); cudaGfxResUv = nullptr; }
        }
        gpuYTex.Reset();
        gpuUvTex.Reset();
        gpuOutTex.Reset();
        nvdecStageTex.Reset();
#ifdef ZEROCAP_HAS_DAV1D
        davStageTex.Reset();
#endif
        usingInterop = false;

        if (!useDav1d && cuCtx) {
            // Single-plane Y (R8/R16) + UV (R8G8/R16G16) works reliably with CUDA D3D11 interop
            // (multi-plane DXGI_FORMAT_NV12/P010 is rejected by cuGraphicsD3D11RegisterResource).
            D3D11_TEXTURE2D_DESC yd{};
            yd.Width = w; yd.Height = h;
            yd.MipLevels = 1; yd.ArraySize = 1;
            yd.Format = p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
            yd.SampleDesc.Count = 1;
            yd.Usage = D3D11_USAGE_DEFAULT;
            yd.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            D3D11_TEXTURE2D_DESC uvd = yd;
            uvd.Width = (w + 1u) / 2u;
            uvd.Height = (h + 1u) / 2u;
            uvd.Format = p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

            if (SUCCEEDED(device->CreateTexture2D(&yd, nullptr, &gpuYTex)) &&
                SUCCEEDED(device->CreateTexture2D(&uvd, nullptr, &gpuUvTex))) {
                const CUresult ry = lib.cuGraphicsD3D11RegisterResource(&cudaGfxResY, gpuYTex.Get(), CU_GRAPHICS_REGISTER_FLAGS_NONE);
                const CUresult ruv = (ry == CUDA_SUCCESS)
                    ? lib.cuGraphicsD3D11RegisterResource(&cudaGfxResUv, gpuUvTex.Get(), CU_GRAPHICS_REGISTER_FLAGS_NONE)
                    : CUDA_ERROR_UNKNOWN;
                if (ry == CUDA_SUCCESS && ruv == CUDA_SUCCESS) {
                    usingInterop = true;
                    outTexW = w;
                    outTexH = h;
                    outTexIsP010 = p010;
                    return true;
                }
                if (cudaGfxResY) { lib.cuGraphicsUnregisterResource(cudaGfxResY); cudaGfxResY = nullptr; }
                if (cudaGfxResUv) { lib.cuGraphicsUnregisterResource(cudaGfxResUv); cudaGfxResUv = nullptr; }
                std::fwprintf(stderr, L"[NVDEC] Single-plane D3D11 interop unavailable (ry=%d ruv=%d); using staging copy fallback.\n",
                    static_cast<int>(ry), static_cast<int>(ruv));
            }
            gpuYTex.Reset();
            gpuUvTex.Reset();

            // Fallback: CUDA D2H -> D3D11 staging -> GPU NV12/P010 texture.
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w; td.Height = h;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC sd = td;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &gpuOutTex)) ||
                FAILED(device->CreateTexture2D(&sd, nullptr, &nvdecStageTex))) {
                gpuOutTex.Reset();
                nvdecStageTex.Reset();
                return false;
            }
            outTexW = w;
            outTexH = h;
            outTexIsP010 = p010;
            return true;
        }

        // dav1d path
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &gpuOutTex))) return false;
        outTexW = w;
        outTexH = h;
        outTexIsP010 = p010;
        return true;
    }

    static int CUDAAPI OnSequence(void* user, CUVIDEOFORMAT* fmt) {
        auto* self = static_cast<Impl*>(user);
        auto& lib = GetCuvidLib();
        const uint32_t w = fmt->coded_width > 0 ? fmt->coded_width : self->width;
        const uint32_t h = fmt->coded_height > 0 ? fmt->coded_height : self->height;
        const bool p010 = (fmt->bit_depth_luma_minus8 > 0);
        self->width = fmt->display_area.right > fmt->display_area.left
            ? static_cast<uint32_t>(fmt->display_area.right - fmt->display_area.left)
            : w;
        self->height = fmt->display_area.bottom > fmt->display_area.top
            ? static_cast<uint32_t>(fmt->display_area.bottom - fmt->display_area.top)
            : h;
        self->is10Bit = p010;

        // Detect HDR10 from bitstream color info when present (ITU-T H.273 SMPTE ST.2084 = 16)
        if (fmt->video_signal_description.transfer_characteristics == 16) {
            self->isHdr10 = true;
        } else if (fmt->video_signal_description.transfer_characteristics == 1 ||
                   fmt->video_signal_description.transfer_characteristics == 6 ||
                   fmt->video_signal_description.transfer_characteristics == 13) {
            self->isHdr10 = false;
        }

        if (self->decoder) {
            lib.cuvidDestroyDecoder(self->decoder);
            self->decoder = nullptr;
        }

        CUVIDDECODECREATEINFO ci{};
        ci.CodecType = fmt->codec;
        ci.ChromaFormat = fmt->chroma_format;
        ci.OutputFormat = p010 ? cudaVideoSurfaceFormat_P016 : cudaVideoSurfaceFormat_NV12;
        ci.bitDepthMinus8 = fmt->bit_depth_luma_minus8;
        ci.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
        ci.ulNumOutputSurfaces = 4;
        ci.ulCreationFlags = cudaVideoCreate_PreferCUVID;
        ci.ulNumDecodeSurfaces = std::max<unsigned long>(8, fmt->min_num_decode_surfaces + 4);
        ci.ulWidth = w;
        ci.ulHeight = h;
        ci.ulMaxWidth = w;
        ci.ulMaxHeight = h;
        ci.ulTargetWidth = w;
        ci.ulTargetHeight = h;

        CUresult cr = lib.cuvidCreateDecoder(&self->decoder, &ci);
        if (cr != CUDA_SUCCESS) {
            std::fwprintf(stderr, L"[NVDEC] cuvidCreateDecoder failed (CUresult=%d, %ux%u, p010=%d)\n",
                static_cast<int>(cr), w, h, p010 ? 1 : 0);
            self->firstErr = true;
            return 0;
        }
        if (!self->EnsureOutputTexture(w, h, p010)) {
            std::fwprintf(stderr, L"[NVDEC] EnsureOutputTexture failed (%ux%u, p010=%d)\n", w, h, p010 ? 1 : 0);
            self->firstErr = true;
            return 0;
        }
        return static_cast<int>(ci.ulNumDecodeSurfaces);
    }

    static int CUDAAPI OnDecode(void* user, CUVIDPICPARAMS* pic) {
        auto* self = static_cast<Impl*>(user);
        if (!self->decoder) return 0;
        CUresult cr = GetCuvidLib().cuvidDecodePicture(self->decoder, pic);
        return (cr == CUDA_SUCCESS) ? 1 : 0;
    }

    static int CUDAAPI OnDisplay(void* user, CUVIDPARSERDISPINFO* disp) {
        auto* self = static_cast<Impl*>(user);
        if (!self->decoder || !disp) return 0;
        auto& lib = GetCuvidLib();

        CUVIDPROCPARAMS pp{};
        pp.progressive_frame = disp->progressive_frame;
        pp.second_field = 0;
        pp.top_field_first = disp->top_field_first;
        pp.unpaired_field = 0;

        unsigned long long devPtr = 0;
        unsigned int pitch = 0;
        if (lib.cuvidMapVideoFrame64(self->decoder, disp->picture_index, &devPtr, &pitch, &pp) != CUDA_SUCCESS) {
            return 0;
        }

        const size_t rowBytes = static_cast<size_t>(self->outTexW) * (self->outTexIsP010 ? 2 : 1);
        ID3D11Texture2D* outY = nullptr;
        ID3D11Texture2D* outUv = nullptr;

        if (self->usingInterop && self->cudaGfxResY && self->cudaGfxResUv) {
            CUgraphicsResource resArr[2] = {self->cudaGfxResY, self->cudaGfxResUv};
            if (lib.cuGraphicsMapResources(2, resArr, nullptr) == CUDA_SUCCESS) {
                CUarray yArr = nullptr, uvArr = nullptr;
                lib.cuGraphicsSubResourceGetMappedArray(&yArr, self->cudaGfxResY, 0, 0);
                lib.cuGraphicsSubResourceGetMappedArray(&uvArr, self->cudaGfxResUv, 0, 0);
                if (yArr) {
                    CUDA_MEMCPY2D cY{};
                    cY.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                    cY.srcDevice = static_cast<CUdeviceptr>(devPtr);
                    cY.srcPitch = pitch;
                    cY.dstMemoryType = CU_MEMORYTYPE_ARRAY;
                    cY.dstArray = yArr;
                    cY.WidthInBytes = rowBytes;
                    cY.Height = self->outTexH;
                    lib.cuMemcpy2D(&cY);
                }
                if (uvArr) {
                    CUDA_MEMCPY2D cUv{};
                    cUv.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                    cUv.srcDevice = static_cast<CUdeviceptr>(devPtr + static_cast<unsigned long long>(pitch) * self->outTexH);
                    cUv.srcPitch = pitch;
                    cUv.dstMemoryType = CU_MEMORYTYPE_ARRAY;
                    cUv.dstArray = uvArr;
                    cUv.WidthInBytes = rowBytes;
                    cUv.Height = self->outTexH / 2;
                    lib.cuMemcpy2D(&cUv);
                }
                lib.cuGraphicsUnmapResources(2, resArr, nullptr);
                outY = self->gpuYTex.Get();
                outUv = self->gpuUvTex.Get();
            }
        } else if (self->nvdecStageTex && self->gpuOutTex) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(self->context->Map(self->nvdecStageTex.Get(), 0, D3D11_MAP_WRITE, 0, &mapped))) {
                CUDA_MEMCPY2D cY{};
                cY.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                cY.srcDevice = static_cast<CUdeviceptr>(devPtr);
                cY.srcPitch = pitch;
                cY.dstMemoryType = CU_MEMORYTYPE_HOST;
                cY.dstHost = mapped.pData;
                cY.dstPitch = mapped.RowPitch;
                cY.WidthInBytes = rowBytes;
                cY.Height = self->outTexH;
                lib.cuMemcpy2D(&cY);

                CUDA_MEMCPY2D cUv{};
                cUv.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                cUv.srcDevice = static_cast<CUdeviceptr>(devPtr + static_cast<unsigned long long>(pitch) * self->outTexH);
                cUv.srcPitch = pitch;
                cUv.dstMemoryType = CU_MEMORYTYPE_HOST;
                cUv.dstHost = static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(mapped.RowPitch) * self->outTexH;
                cUv.dstPitch = mapped.RowPitch;
                cUv.WidthInBytes = rowBytes;
                cUv.Height = self->outTexH / 2;
                lib.cuMemcpy2D(&cUv);

                self->context->Unmap(self->nvdecStageTex.Get(), 0);
                self->context->CopyResource(self->gpuOutTex.Get(), self->nvdecStageTex.Get());
                outY = self->gpuOutTex.Get();
                outUv = nullptr;
            }
        }

        lib.cuvidUnmapVideoFrame64(self->decoder, devPtr);

        if (self->onFrame && outY) {
            DecodedGpuFrame df;
            df.texture = outY;
            df.uvTexture = outUv;
            df.width = std::min(self->width, self->outTexW);
            df.height = std::min(self->height, self->outTexH);
            df.texWidth = self->outTexW;
            df.texHeight = self->outTexH;
            df.isP010 = self->outTexIsP010;
            df.isHdr10 = self->isHdr10;
            df.pts100ns = disp->timestamp;
            self->onFrame(df);
        }
        return 1;
    }

#ifdef ZEROCAP_HAS_DAV1D
    void EmitDav1dPicture(Dav1dPicture& pic) {
        const uint32_t w = static_cast<uint32_t>(pic.p.w);
        const uint32_t h = static_cast<uint32_t>(pic.p.h);
        const bool is10 = (pic.p.bpc > 8);
        if (pic.p.layout != DAV1D_PIXEL_LAYOUT_I420 || w < 2 || h < 2) {
            return;
        }
        const uint32_t alignedW = (w + 1u) & ~1u;
        const uint32_t alignedH = (h + 1u) & ~1u;
        if (!EnsureOutputTexture(alignedW, alignedH, is10)) return;

        // Check actual transfer characteristic so 10-bit SDR AV1 is NOT misclassified as HDR10 PQ!
        const bool picIsHdr = (pic.seq_hdr && pic.seq_hdr->trc == DAV1D_TRC_SMPTE2084);

        if (!davStageTex) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = alignedW; sd.Height = alignedH;
            sd.MipLevels = 1; sd.ArraySize = 1;
            sd.Format = is10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device->CreateTexture2D(&sd, nullptr, &davStageTex))) return;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(davStageTex.Get(), 0, D3D11_MAP_WRITE, 0, &mapped))) return;

        const uint8_t* ySrc = static_cast<const uint8_t*>(pic.data[0]);
        const uint8_t* uSrc = static_cast<const uint8_t*>(pic.data[1]);
        const uint8_t* vSrc = static_cast<const uint8_t*>(pic.data[2]);
        const ptrdiff_t yStr = pic.stride[0];
        const ptrdiff_t uvStr = pic.stride[1];
        uint8_t* dst = static_cast<uint8_t*>(mapped.pData);

        if (!is10) {
            for (uint32_t r = 0; r < h; ++r) {
                std::memcpy(dst + r * mapped.RowPitch, ySrc + r * yStr, w);
            }
            uint8_t* dstUv = dst + static_cast<size_t>(mapped.RowPitch) * alignedH;
            for (uint32_t r = 0; r < h / 2; ++r) {
                uint8_t* outRow = dstUv + r * mapped.RowPitch;
                const uint8_t* uRow = uSrc + r * uvStr;
                const uint8_t* vRow = vSrc + r * uvStr;
                for (uint32_t c = 0; c < w / 2; ++c) {
                    outRow[c * 2] = uRow[c];
                    outRow[c * 2 + 1] = vRow[c];
                }
            }
        } else {
            const int shift = 16 - pic.p.bpc;
            for (uint32_t r = 0; r < h; ++r) {
                auto* outRow = reinterpret_cast<uint16_t*>(dst + r * mapped.RowPitch);
                const auto* yRow = reinterpret_cast<const uint16_t*>(ySrc + r * yStr);
                for (uint32_t c = 0; c < w; ++c) outRow[c] = static_cast<uint16_t>(yRow[c] << shift);
            }
            uint8_t* dstUv = dst + static_cast<size_t>(mapped.RowPitch) * alignedH;
            for (uint32_t r = 0; r < h / 2; ++r) {
                auto* outRow = reinterpret_cast<uint16_t*>(dstUv + r * mapped.RowPitch);
                const auto* uRow = reinterpret_cast<const uint16_t*>(uSrc + r * uvStr);
                const auto* vRow = reinterpret_cast<const uint16_t*>(vSrc + r * uvStr);
                for (uint32_t c = 0; c < w / 2; ++c) {
                    outRow[c * 2] = static_cast<uint16_t>(uRow[c] << shift);
                    outRow[c * 2 + 1] = static_cast<uint16_t>(vRow[c] << shift);
                }
            }
        }
        context->Unmap(davStageTex.Get(), 0);
        context->CopyResource(gpuOutTex.Get(), davStageTex.Get());

        if (onFrame && gpuOutTex) {
            DecodedGpuFrame df;
            df.texture = gpuOutTex.Get();
            df.width = w;
            df.height = h;
            df.texWidth = alignedW;
            df.texHeight = alignedH;
            df.isP010 = is10;
            df.isHdr10 = picIsHdr;
            df.pts100ns = pic.m.timestamp;
            onFrame(df);
        }
    }
#endif
};

NvdecDecoder::NvdecDecoder() : m_impl(std::make_unique<Impl>()) {}

NvdecDecoder::~NvdecDecoder() {
    Close();
}

HRESULT NvdecDecoder::Open(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    VideoCodec codec,
    uint32_t width,
    uint32_t height,
    bool is10Bit,
    bool isHdr10,
    const std::vector<uint8_t>& extradata,
    FrameCallback onFrame) {
    Close();
    if (!device || !context || !onFrame) return E_INVALIDARG;

    m_impl->device = device;
    m_impl->context = context;
    m_impl->codec = codec;
    m_impl->width = width;
    m_impl->height = height;
    m_impl->is10Bit = is10Bit;
    m_impl->isHdr10 = isHdr10;
    m_impl->onFrame = std::move(onFrame);
    m_impl->firstErr = false;

    auto& lib = GetCuvidLib();
    const bool cuvidLoaded = lib.EnsureLoaded();
    bool tryNvdec = false;
    if (cuvidLoaded && CreateCudaContextForD3D11(device, m_impl->cuCtx)) {
        CUcontext prev = nullptr;
        lib.cuCtxPushCurrent(m_impl->cuCtx);
        tryNvdec = CheckCuvidCap(CodecToCuvid(codec), is10Bit ? 2 : 0);
        lib.cuCtxPopCurrent(&prev);
    }

    if (tryNvdec) {
        CUcontext prev = nullptr;
        lib.cuCtxPushCurrent(m_impl->cuCtx);
        CUVIDPARSERPARAMS pp{};
        pp.CodecType = CodecToCuvid(codec);
        pp.ulMaxNumDecodeSurfaces = 20;
        pp.ulMaxDisplayDelay = 4;
        pp.pUserData = m_impl.get();
        pp.pfnSequenceCallback = &Impl::OnSequence;
        pp.pfnDecodePicture = &Impl::OnDecode;
        pp.pfnDisplayPicture = &Impl::OnDisplay;

        CUresult cr = lib.cuvidCreateVideoParser(&m_impl->parser, &pp);
        lib.cuCtxPopCurrent(&prev);
        if (cr == CUDA_SUCCESS && m_impl->parser) {
            m_usingDav1d = false;
            m_impl->useDav1d = false;
            m_open = true;
            m_backendName = L"NVIDIA NVDEC (" + std::wstring(CodecToString(codec)) + L")";
            if (!extradata.empty()) {
                DecodePacket(extradata.data(), extradata.size(), 0);
            }
            return S_OK;
        }
    }

    // Automatic bundled dav1d fallback for AV1 (e.g., RTX 20-series lacking HW AV1 decode).
#ifdef ZEROCAP_HAS_DAV1D
    if (codec == VideoCodec::Av1) {
        if (m_impl->cuCtx && lib.loaded) {
            lib.cuCtxDestroy(m_impl->cuCtx);
            m_impl->cuCtx = nullptr;
        }
        Dav1dSettings ds{};
        dav1d_default_settings(&ds);
        ds.n_threads = 0; // auto
        if (dav1d_open(&m_impl->davCtx, &ds) == 0 && m_impl->davCtx) {
            m_usingDav1d = true;
            m_impl->useDav1d = true;
            m_open = true;
            m_backendName = L"VideoLAN dav1d 1.5.1 (AV1 SIMD)";
            if (!extradata.empty()) {
                DecodePacket(extradata.data(), extradata.size(), 0);
            }
            return S_OK;
        }
    }
#endif

    Close();
    return MF_E_TOPO_CODEC_NOT_FOUND;
}

HRESULT NvdecDecoder::DecodePacket(const uint8_t* data, size_t size, int64_t pts100ns) {
    if (!m_open || !data || size == 0) return S_FALSE;

#ifdef ZEROCAP_HAS_DAV1D
    if (m_impl->useDav1d && m_impl->davCtx) {
        Dav1dData dd{};
        uint8_t* buf = dav1d_data_create(&dd, size);
        if (!buf) return E_OUTOFMEMORY;
        std::memcpy(buf, data, size);
        dd.m.timestamp = pts100ns;

        int maxStalls = 32;
        while (dd.sz > 0) {
            int rc = dav1d_send_data(m_impl->davCtx, &dd);
            if (rc < 0 && rc != DAV1D_ERR(EAGAIN)) {
                dav1d_data_unref(&dd);
                return E_FAIL;
            }
            Dav1dPicture pic{};
            int grc = 0;
            int drained = 0;
            while ((grc = dav1d_get_picture(m_impl->davCtx, &pic)) == 0) {
                ++drained;
                m_impl->EmitDav1dPicture(pic);
                dav1d_picture_unref(&pic);
            }
            if (rc == DAV1D_ERR(EAGAIN) && drained == 0) {
                if (grc != DAV1D_ERR(EAGAIN) || --maxStalls <= 0) {
                    dav1d_data_unref(&dd);
                    return E_FAIL;
                }
            }
        }
        return S_OK;
    }
#endif

    auto& lib = GetCuvidLib();
    if (!m_impl->parser || !m_impl->cuCtx) return E_FAIL;

    CUcontext prev = nullptr;
    lib.cuCtxPushCurrent(m_impl->cuCtx);
    CUVIDSOURCEDATAPACKET pkt{};
    pkt.payload = data;
    pkt.payload_size = static_cast<unsigned long>(size);
    pkt.flags = CUVID_PKT_TIMESTAMP;
    pkt.timestamp = pts100ns;
    CUresult cr = lib.cuvidParseVideoData(m_impl->parser, &pkt);
    lib.cuCtxPopCurrent(&prev);
    return (cr == CUDA_SUCCESS && !m_impl->firstErr) ? S_OK : E_FAIL;
}

HRESULT NvdecDecoder::Flush() {
    if (!m_open) return S_OK;

#ifdef ZEROCAP_HAS_DAV1D
    if (m_impl->useDav1d && m_impl->davCtx) {
        Dav1dPicture pic{};
        while (dav1d_get_picture(m_impl->davCtx, &pic) == 0) {
            m_impl->EmitDav1dPicture(pic);
            dav1d_picture_unref(&pic);
        }
        return S_OK;
    }
#endif

    auto& lib = GetCuvidLib();
    if (!m_impl->parser || !m_impl->cuCtx) return S_OK;
    CUcontext prev = nullptr;
    lib.cuCtxPushCurrent(m_impl->cuCtx);
    CUVIDSOURCEDATAPACKET pkt{};
    pkt.flags = CUVID_PKT_ENDOFSTREAM;
    lib.cuvidParseVideoData(m_impl->parser, &pkt);
    lib.cuCtxPopCurrent(&prev);
    return S_OK;
}

void NvdecDecoder::Close() {
    if (!m_impl) return;
#ifdef ZEROCAP_HAS_DAV1D
    if (m_impl->davCtx) {
        dav1d_close(&m_impl->davCtx);
        m_impl->davCtx = nullptr;
    }
    m_impl->davStageTex.Reset();
#endif
    auto& lib = GetCuvidLib();
    if (lib.loaded && m_impl->cuCtx) {
        CUcontext prev = nullptr;
        lib.cuCtxPushCurrent(m_impl->cuCtx);
        if (m_impl->cudaGfxResY) {
            lib.cuGraphicsUnregisterResource(m_impl->cudaGfxResY);
            m_impl->cudaGfxResY = nullptr;
        }
        if (m_impl->cudaGfxResUv) {
            lib.cuGraphicsUnregisterResource(m_impl->cudaGfxResUv);
            m_impl->cudaGfxResUv = nullptr;
        }
        if (m_impl->parser) {
            lib.cuvidDestroyVideoParser(m_impl->parser);
            m_impl->parser = nullptr;
        }
        if (m_impl->decoder) {
            lib.cuvidDestroyDecoder(m_impl->decoder);
            m_impl->decoder = nullptr;
        }
        lib.cuCtxPopCurrent(&prev);
        lib.cuCtxDestroy(m_impl->cuCtx);
        m_impl->cuCtx = nullptr;
    }
    m_impl->gpuYTex.Reset();
    m_impl->gpuUvTex.Reset();
    m_impl->gpuOutTex.Reset();
    m_impl->nvdecStageTex.Reset();
    m_impl->usingInterop = false;
    m_impl->device.Reset();
    m_impl->context.Reset();
    m_open = false;
    m_usingDav1d = false;
}

} // namespace zerocap
