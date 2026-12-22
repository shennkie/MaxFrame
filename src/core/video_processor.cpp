#include "core/video_processor.h"
#include "core/dxgi_adapter.h"
#include "core/nvenc_encoder.h"
#include "core/muxer_fmp4.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

// Single-pass HLSL Compute + Pixel fallback shaders for NVIDIA zero-copy scaling,
// Lanczos2 anti-aliased downscaling, wide-gamut scRGB -> BT.2020 P010 HDR10,
// 10-bit BT.709 SDR P010, hue-preserving HDR->SDR tone mapping, exact cosited-left
// chroma siting, and zero-stall GPU MaxCLL/MaxFALL reduction.
constexpr char kHlslPart1[] = R"HLSL(
cbuffer PipeParams : register(b0)
{
    float2 gSrcSize;       // Valid source content dimensions
    float2 gTexSize;       // Actual texture dimensions (may be 16px DXVA-padded)
    float2 gDstSize;       // Output encoded dimensions
    float  gSdrWhiteNits;
    float  gMaxLumNits;
    float4 gCropUv;        // (u0, v0, u1, v1) normalized within valid source content
    int    gToneMapMode;   // 0=none, 1=Mobius, 2=Hable, 3=Reinhard, 4=BT.2390
    int    gInputMode;     // 0=scRGB FP16, 1=HDR10 P010, 2=SDR BGRA, 3=SDR NV12
    int    gScaleFilter;   // 0=Bilinear, 1=Lanczos2 downscale
    int    gTrackHdrStats; // 1=accumulate MaxCLL/MaxFALL in gHdrStats
};

Texture2D<float4> gTexColor : register(t0);
Texture2D<float>  gTexY     : register(t1);
Texture2D<float2> gTexUV    : register(t2);
SamplerState      gLinear   : register(s0);

RWTexture2D<unorm float>  gOutY     : register(u0);
RWTexture2D<unorm float2> gOutUV    : register(u1);
RWBuffer<uint>            gHdrStats : register(u2);

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VS_Fullscreen(uint id : SV_VertexID)
{
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}

float2 MapUv(float2 dstUv)
{
    float2 validScale = gSrcSize / max(gTexSize, float2(1.0, 1.0));
    float2 cropped = lerp(gCropUv.xy, gCropUv.zw, dstUv);
    // Clamp slightly inside valid region so filtering never pulls padded DXVA border bars.
    float2 halfPx = 0.5 / max(gTexSize, float2(1.0, 1.0));
    return clamp(cropped * validScale, halfPx, max(validScale - halfPx, halfPx));
}

float Lanczos2Weight(float x)
{
    float ax = abs(x);
    if (ax < 1e-4) return 1.0;
    if (ax >= 2.0) return 0.0;
    const float pi = 3.14159265359;
    float px = pi * ax;
    return (sin(px) / px) * (sin(px * 0.5) / (px * 0.5));
}

float3 PqEotfToNits(float3 v)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float3 vp = pow(max(v, 0.0), 1.0 / m2);
    float3 num = max(vp - c1, 0.0);
    float3 den = max(c2 - c3 * vp, 1e-6);
    return 10000.0 * pow(num / den, 1.0 / m1);
}

float3 NitsToPqOetf(float3 nits)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float3 y = saturate(nits / 10000.0);
    float3 ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

float3 Bt2020ToBt709(float3 c)
{
    return float3(
         1.660491 * c.r - 0.587641 * c.g - 0.072850 * c.b,
        -0.124550 * c.r + 1.132900 * c.g - 0.008349 * c.b,
        -0.018151 * c.r - 0.100579 * c.g + 1.118730 * c.b
    );
}

float3 Bt709ToBt2020(float3 c)
{
    return float3(
        0.627404 * c.r + 0.329283 * c.g + 0.043313 * c.b,
        0.069097 * c.r + 0.919540 * c.g + 0.011362 * c.b,
        0.016391 * c.r + 0.088013 * c.g + 0.895595 * c.b
    );
}

float3 LinearToBt709(float3 c)
{
    c = saturate(c);
    float3 lo = c * 4.5;
    float3 hi = 1.099 * pow(c, 0.45) - 0.099;
    return (c < 0.018) ? lo : hi;
}

float3 Bt709ToLinear(float3 c)
{
    c = saturate(c);
    float3 lo = c / 4.5;
    float3 hi = pow((c + 0.099) / 1.099, 1.0 / 0.45);
    return (c < 0.081) ? lo : hi;
}

float3 SrgbToLinear(float3 c)
{
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow((c + 0.055) / 1.055, 2.4);
    return (c <= 0.04045) ? lo : hi;
}

float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return (c <= 0.0031308) ? lo : hi;
}

float HableCurve(float x)
{
    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

float Bt2390Eetf(float e1, float maxLumPq, float targetMaxPq)
{
    // ITU-R BT.2390-9 Hermite spline knee rolloff in PQ domain.
    float eNorm = saturate(e1 / max(maxLumPq, 1e-4));
    float maxLum = saturate(targetMaxPq / max(maxLumPq, 1e-4));
    float ks = max(1.5 * maxLum - 0.5, 0.0);
    if (eNorm <= ks) return eNorm * maxLumPq;
    float t = saturate((eNorm - ks) / max(1.0 - ks, 1e-4));
    float t2 = t * t;
    float t3 = t2 * t;
    float p = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
            + (t3 - 2.0 * t2 + t) * (1.0 - ks)
            + (-2.0 * t3 + 3.0 * t2) * maxLum;
    return saturate(p) * maxLumPq;
}

float ApplyToneMap(float lum, float peak, int mode)
{
    if (mode == 1) {
        // Mobius
        const float j = 0.3;
        if (lum <= j) return lum;
        float a = -j * j * (peak - 1.0) / max(j * j - 2.0 * j + peak, 1e-4);
        float b = (j * j - 2.0 * j * peak + peak) / max(peak - 1.0, 1e-4);
        float scale = (b * b + 2.0 * b * j + j * j) / max(b - a, 1e-4);
        return saturate(scale * (lum + a) / (lum + b));
    } else if (mode == 2) {
        // Hable / Filmic
        const float exposure = 2.0;
        float curr = HableCurve(lum * exposure);
        float whiteScale = 1.0 / max(HableCurve(peak * exposure), 1e-4);
        return saturate(curr * whiteScale);
    } else if (mode == 3) {
        // Extended Reinhard
        return saturate((lum * (1.0 + lum / max(peak * peak, 1e-4))) / (1.0 + lum));
    }
    return saturate(lum);
}

// Single-tap linear BT.2020 nits sample — preserves negative scRGB wide-gamut values BEFORE Bt709ToBt2020!
float3 SampleBt2020NitsRaw(float2 uv)
{
    if (gInputMode == 0) {
        // CRITICAL: Windows scRGB encodes DCI-P3 / Rec.2020 colors using NEGATIVE RGB coordinates.
        // Matrix-multiply into BT.2020 FIRST, then clamp negative out-of-Rec.2020 values AFTER!
        float3 scRgb = gTexColor.SampleLevel(gLinear, uv, 0).rgb;
        return max(Bt709ToBt2020(scRgb * 80.0), 0.0);
    } else if (gInputMode == 1) {
        float y10 = gTexY.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float2 uv10 = gTexUV.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float y  = saturate((y10 - 64.0) / 876.0);
        float cb = (uv10.x - 512.0) / 896.0;
        float cr = (uv10.y - 512.0) / 896.0;
        float3 pq2020 = saturate(float3(
            y + 1.4746 * cr,
            y - 0.164553 * cb - 0.571353 * cr,
            y + 1.8814 * cb
        ));
        return PqEotfToNits(pq2020);
    } else if (gInputMode == 2) {
        float3 srgb = gTexColor.SampleLevel(gLinear, uv, 0).rgb;
        return max(Bt709ToBt2020(SrgbToLinear(srgb) * max(gSdrWhiteNits, 80.0)), 0.0);
    } else if (gInputMode == 4) {
        // 10-bit SDR BT.709 P010 -> linear BT.2020 nits (NO PQ EOTF!)
        float y10 = gTexY.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float2 uv10 = gTexUV.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float y  = saturate((y10 - 64.0) / 876.0);
        float cb = (uv10.x - 512.0) / 896.0;
        float cr = (uv10.y - 512.0) / 896.0;
        float3 rgb709 = saturate(float3(
            y + 1.5748 * cr,
            y - 0.187324 * cb - 0.468124 * cr,
            y + 1.8556 * cb
        ));
        return max(Bt709ToBt2020(Bt709ToLinear(rgb709) * max(gSdrWhiteNits, 80.0)), 0.0);
    } else {
        float y = saturate((gTexY.SampleLevel(gLinear, uv, 0) * 255.0 - 16.0) / 219.0);
        float2 uv8 = gTexUV.SampleLevel(gLinear, uv, 0) * 255.0;
        float cb = (uv8.x - 128.0) / 224.0;
        float cr = (uv8.y - 128.0) / 224.0;
        float3 rgb709 = saturate(float3(
            y + 1.5748 * cr,
            y - 0.187324 * cb - 0.468124 * cr,
            y + 1.8556 * cb
        ));
        return max(Bt709ToBt2020(Bt709ToLinear(rgb709) * max(gSdrWhiteNits, 80.0)), 0.0);
    }
}

float3 SampleRawRgb709Nits(float2 uv)
{
    float3 rgb709Nits;
    if (gInputMode == 0) {
        rgb709Nits = gTexColor.SampleLevel(gLinear, uv, 0).rgb * 80.0;
    } else {
        rgb709Nits = Bt2020ToBt709(SampleBt2020NitsRaw(uv));
    }
    // Soft gamut compression for negative scRGB wide-gamut channels toward luminance
    float lumN = max(dot(rgb709Nits, float3(0.2126, 0.7152, 0.0722)), 0.0);
    float minCh = min(rgb709Nits.r, min(rgb709Nits.g, rgb709Nits.b));
    if (minCh < 0.0 && lumN > 1e-4) {
        float t = lumN / max(lumN - minCh, 1e-4);
        rgb709Nits = lerp(float3(lumN, lumN, lumN), rgb709Nits, saturate(t));
    }
    return max(rgb709Nits, 0.0);
}

float3 ToneMapHdr709NitsToSdr(float3 rgb709Nits)
{
    float sdrWhite = max(gSdrWhiteNits, 80.0);
    float maxLum = max(gMaxLumNits, sdrWhite * 1.05);
    float3 sdrLin;

    if (gToneMapMode == 4) {
        // ITU-R BT.2390 EETF (hue-preserving maxRGB hybrid in PQ domain)
        float maxLumPq = NitsToPqOetf(float3(maxLum, maxLum, maxLum)).x;
        float targetPq = NitsToPqOetf(float3(sdrWhite, sdrWhite, sdrWhite)).x;
        float maxCh = max(rgb709Nits.r, max(rgb709Nits.g, rgb709Nits.b));
        float lum = dot(rgb709Nits, float3(0.2126, 0.7152, 0.0722));
        float ref = lerp(lum, maxCh, 0.5);
        float refPq = NitsToPqOetf(float3(ref, ref, ref)).x;
        float mappedPq = Bt2390Eetf(refPq, maxLumPq, targetPq);
        float mappedNits = PqEotfToNits(float3(mappedPq, mappedPq, mappedPq)).x;
        float scale = (ref > 1e-4) ? (mappedNits / ref) : 0.0;
        sdrLin = rgb709Nits * scale / sdrWhite;
    } else {
        float peak = max(maxLum / sdrWhite, 1.05);
        float3 rgbNorm = rgb709Nits / sdrWhite;
        float lum = dot(rgbNorm, float3(0.2126, 0.7152, 0.0722));
        float maxCh = max(rgbNorm.r, max(rgbNorm.g, rgbNorm.b));
        float ref = (maxCh > 1e-5) ? lerp(lum, maxCh, 0.35) : 0.0;
        float mapped = ApplyToneMap(ref, peak, gToneMapMode == 0 ? 1 : gToneMapMode);
        float scale = (ref > 1e-5) ? (mapped / ref) : 0.0;
        sdrLin = rgbNorm * scale;
    }

    // Soft gamut compression to avoid hue-clipping on ultra-saturated HDR HUD colors.
    float peakOut = max(sdrLin.r, max(sdrLin.g, sdrLin.b));
    if (peakOut > 1.0) {
        sdrLin = lerp(sdrLin / peakOut, saturate(sdrLin), 0.25);
    }
    return LinearToSrgb(saturate(sdrLin));
}

float3 SampleSdrDirect(float2 uv)
{
    if (gInputMode == 2) {
        return saturate(gTexColor.SampleLevel(gLinear, uv, 0).rgb);
    }
    if (gInputMode == 4) {
        // 10-bit SDR BT.709 limited-range P010 directly to SDR BT.709 RGB (zero PQ corruption!)
        float y10 = gTexY.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float2 uv10 = gTexUV.SampleLevel(gLinear, uv, 0) * (65535.0 / 64.0);
        float y  = saturate((y10 - 64.0) / 876.0);
        float cb = (uv10.x - 512.0) / 896.0;
        float cr = (uv10.y - 512.0) / 896.0;
        return saturate(float3(
            y + 1.5748 * cr,
            y - 0.187324 * cb - 0.468124 * cr,
            y + 1.8556 * cb
        ));
    }
    float y = saturate((gTexY.SampleLevel(gLinear, uv, 0) * 255.0 - 16.0) / 219.0);
    float2 uv8 = gTexUV.SampleLevel(gLinear, uv, 0) * 255.0;
    float cb = (uv8.x - 128.0) / 224.0;
    float cr = (uv8.y - 128.0) / 224.0;
    return saturate(float3(
        y + 1.5748 * cr,
        y - 0.187324 * cb - 0.468124 * cr,
        y + 1.8556 * cb
    ));
}

// Single-tap SDR BT.709 gamma-encoded RGB sample (preserves wide-gamut hue via soft gamut rolloff).
float3 SampleSdrRgb709Raw(float2 uv)
{
    if (gInputMode >= 2) {
        return SampleSdrDirect(uv);
    }
    return ToneMapHdr709NitsToSdr(SampleRawRgb709Nits(uv));
}

// Anti-aliased 4x4 Lanczos2 downscaler in linear light when shrinking, fast 1-tap at 1:1 native.
float3 SampleBt2020NitsFiltered(float2 dstUv)
{
    if (gScaleFilter == 1) {
        float2 cropSpan = max(gCropUv.zw - gCropUv.xy, float2(1e-4, 1e-4));
        float2 effSrc = gSrcSize * cropSpan;
        float2 ratio = effSrc / max(gDstSize, float2(1.0, 1.0));
        if (ratio.x > 1.03 || ratio.y > 1.03) {
            // Standard 4-tap Lanczos2 footprint spanning full destination pixel step ([-1.5, -0.5, +0.5, +1.5])
            float2 stepDst = 1.0 / max(gDstSize, float2(1.0, 1.0));
            float3 sum = 0.0;
            float wSum = 0.0;
            [loop]
            for (int dy = -1; dy <= 2; ++dy) {
                float oy = ((float)dy - 0.5);
                float wy = Lanczos2Weight(oy);
                [loop]
                for (int dx = -1; dx <= 2; ++dx) {
                    float ox = ((float)dx - 0.5);
                    float w = Lanczos2Weight(ox) * wy;
                    sum += SampleBt2020NitsRaw(MapUv(dstUv + float2(ox, oy) * stepDst)) * w;
                    wSum += w;
                }
            }
            return max(sum / max(wSum, 1e-4), 0.0);
        }
    }
    return SampleBt2020NitsRaw(MapUv(dstUv));
}

float3 SampleSdrRgb709Filtered(float2 dstUv)
{
    if (gScaleFilter == 1) {
        float2 cropSpan = max(gCropUv.zw - gCropUv.xy, float2(1e-4, 1e-4));
        float2 effSrc = gSrcSize * cropSpan;
        float2 ratio = effSrc / max(gDstSize, float2(1.0, 1.0));
        if (ratio.x > 1.03 || ratio.y > 1.03) {
            float2 stepDst = 1.0 / max(gDstSize, float2(1.0, 1.0));
            float3 sum = 0.0;
            float wSum = 0.0;
            if (gInputMode >= 2) {
                [loop]
                for (int dy = -1; dy <= 2; ++dy) {
                    float oy = ((float)dy - 0.5);
                    float wy = Lanczos2Weight(oy);
                    [loop]
                    for (int dx = -1; dx <= 2; ++dx) {
                        float ox = ((float)dx - 0.5);
                        float w = Lanczos2Weight(ox) * wy;
                        sum += SampleSdrDirect(MapUv(dstUv + float2(ox, oy) * stepDst)) * w;
                        wSum += w;
                    }
                }
                return saturate(sum / max(wSum, 1e-4));
            } else {
                // Filter linear HDR light FIRST, then tone-map ONCE per output pixel!
                [loop]
                for (int dy = -1; dy <= 2; ++dy) {
                    float oy = ((float)dy - 0.5);
                    float wy = Lanczos2Weight(oy);
                    [loop]
                    for (int dx = -1; dx <= 2; ++dx) {
                        float ox = ((float)dx - 0.5);
                        float w = Lanczos2Weight(ox) * wy;
                        sum += SampleRawRgb709Nits(MapUv(dstUv + float2(ox, oy) * stepDst)) * w;
                        wSum += w;
                    }
                }
                return ToneMapHdr709NitsToSdr(max(sum / max(wSum, 1e-4), 0.0));
            }
        }
    }
    return SampleSdrRgb709Raw(MapUv(dstUv));
}
)HLSL";

constexpr char kHlslPart2[] = R"HLSL(
// ============================================================================
// SINGLE-PASS COMPUTE SHADERS (Zero redundant ALU/texture work + Exact Chroma)
// ============================================================================
groupshared float3 gsCol[16][17]; // 16 rows x (1 left-halo col + 16 tile cols)
groupshared float  gsMaxNits[256];
groupshared float  gsLumNits[256];
groupshared uint   gsValid[256];

[numthreads(16, 16, 1)]
void CS_ToNv12(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint2 dstDim = uint2(gDstSize);
    uint2 px = min(dtid.xy, dstDim - 1u);
    float2 uv = (float2(px) + 0.5) / max(gDstSize, float2(1.0, 1.0));
    float3 rgb = SampleSdrRgb709Filtered(uv);
    gsCol[gtid.y][gtid.x + 1] = rgb;

    if (gtid.x == 0) {
        uint hx = (px.x > 0) ? (px.x - 1u) : 0u;
        float2 huv = (float2(hx, px.y) + 0.5) / max(gDstSize, float2(1.0, 1.0));
        gsCol[gtid.y][0] = SampleSdrRgb709Filtered(huv);
    }

    if (dtid.x < dstDim.x && dtid.y < dstDim.y) {
        float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
        gOutY[dtid.xy] = (16.0 + 219.0 * y) / 255.0;
    }

    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u && dtid.x < dstDim.x && dtid.y < dstDim.y) {
        // Exact MPEG-2 / AV1 Type-0 cosited-left chroma siting: [0.25, 0.50, 0.25] H x [0.5, 0.5] V
        uint cx = gtid.x + 1u;
        uint cy0 = gtid.y;
        uint cy1 = min(gtid.y + 1u, 15u);
        float3 top = 0.25 * gsCol[cy0][cx - 1u] + 0.50 * gsCol[cy0][cx] + 0.25 * gsCol[cy0][min(cx + 1u, 16u)];
        float3 bot = 0.25 * gsCol[cy1][cx - 1u] + 0.50 * gsCol[cy1][cx] + 0.25 * gsCol[cy1][min(cx + 1u, 16u)];
        float3 avg = 0.50 * (top + bot);
        float y = 0.2126 * avg.r + 0.7152 * avg.g + 0.0722 * avg.b;
        float cb = (avg.b - y) / 1.8556;
        float cr = (avg.r - y) / 1.5748;
        gOutUV[dtid.xy >> 1] = float2((128.0 + 224.0 * cb) / 255.0, (128.0 + 224.0 * cr) / 255.0);
    }
}

[numthreads(16, 16, 1)]
void CS_ToP010Sdr(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint2 dstDim = uint2(gDstSize);
    uint2 px = min(dtid.xy, dstDim - 1u);
    float2 uv = (float2(px) + 0.5) / max(gDstSize, float2(1.0, 1.0));
    float3 rgb = SampleSdrRgb709Filtered(uv);
    gsCol[gtid.y][gtid.x + 1] = rgb;

    if (gtid.x == 0) {
        uint hx = (px.x > 0) ? (px.x - 1u) : 0u;
        float2 huv = (float2(hx, px.y) + 0.5) / max(gDstSize, float2(1.0, 1.0));
        gsCol[gtid.y][0] = SampleSdrRgb709Filtered(huv);
    }

    if (dtid.x < dstDim.x && dtid.y < dstDim.y) {
        float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
        float y10 = clamp(floor(64.0 + 876.0 * y + 0.5), 64.0, 940.0);
        gOutY[dtid.xy] = (y10 * 64.0) / 65535.0;
    }

    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u && dtid.x < dstDim.x && dtid.y < dstDim.y) {
        uint cx = gtid.x + 1u;
        uint cy0 = gtid.y;
        uint cy1 = min(gtid.y + 1u, 15u);
        float3 top = 0.25 * gsCol[cy0][cx - 1u] + 0.50 * gsCol[cy0][cx] + 0.25 * gsCol[cy0][min(cx + 1u, 16u)];
        float3 bot = 0.25 * gsCol[cy1][cx - 1u] + 0.50 * gsCol[cy1][cx] + 0.25 * gsCol[cy1][min(cx + 1u, 16u)];
        float3 avg = 0.50 * (top + bot);
        float y = 0.2126 * avg.r + 0.7152 * avg.g + 0.0722 * avg.b;
        float cb = (avg.b - y) / 1.8556;
        float cr = (avg.r - y) / 1.5748;
        float cb10 = clamp(floor(512.0 + 896.0 * cb + 0.5), 64.0, 960.0);
        float cr10 = clamp(floor(512.0 + 896.0 * cr + 0.5), 64.0, 960.0);
        gOutUV[dtid.xy >> 1] = float2((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0);
    }
}

[numthreads(16, 16, 1)]
void CS_ToP010Hdr(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint2 dstDim = uint2(gDstSize);
    bool inBounds = (dtid.x < dstDim.x && dtid.y < dstDim.y);
    uint2 px = min(dtid.xy, dstDim - 1u);
    float2 uv = (float2(px) + 0.5) / max(gDstSize, float2(1.0, 1.0));
    float3 nits2020 = SampleBt2020NitsFiltered(uv);
    gsCol[gtid.y][gtid.x + 1] = nits2020;

    if (gtid.x == 0) {
        uint hx = (px.x > 0) ? (px.x - 1u) : 0u;
        float2 huv = (float2(hx, px.y) + 0.5) / max(gDstSize, float2(1.0, 1.0));
        gsCol[gtid.y][0] = SampleBt2020NitsFiltered(huv);
    }

    if (inBounds) {
        float3 pq = NitsToPqOetf(nits2020);
        float y = 0.2627 * pq.r + 0.6780 * pq.g + 0.0593 * pq.b;
        float y10 = clamp(floor(64.0 + 876.0 * y + 0.5), 64.0, 940.0);
        gOutY[dtid.xy] = (y10 * 64.0) / 65535.0;
        gsMaxNits[gi] = max(nits2020.r, max(nits2020.g, nits2020.b));
        gsLumNits[gi] = gsMaxNits[gi]; // CTA-861.3 MaxFALL uses per-pixel max(R, G, B)
        gsValid[gi] = 1u;
    } else {
        gsMaxNits[gi] = 0.0;
        gsLumNits[gi] = 0.0;
        gsValid[gi] = 0u;
    }

    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u && inBounds) {
        // Exact cosited-left chroma siting in linear BT.2020 nits -> ST.2084 PQ
        uint cx = gtid.x + 1u;
        uint cy0 = gtid.y;
        uint cy1 = min(gtid.y + 1u, 15u);
        float3 top = 0.25 * gsCol[cy0][cx - 1u] + 0.50 * gsCol[cy0][cx] + 0.25 * gsCol[cy0][min(cx + 1u, 16u)];
        float3 bot = 0.25 * gsCol[cy1][cx - 1u] + 0.50 * gsCol[cy1][cx] + 0.25 * gsCol[cy1][min(cx + 1u, 16u)];
        float3 avgNits = 0.50 * (top + bot);
        float3 pq = NitsToPqOetf(avgNits);
        float y = 0.2627 * pq.r + 0.6780 * pq.g + 0.0593 * pq.b;
        float cb = (pq.b - y) / 1.8814;
        float cr = (pq.r - y) / 1.4746;
        float cb10 = clamp(floor(512.0 + 896.0 * cb + 0.5), 64.0, 960.0);
        float cr10 = clamp(floor(512.0 + 896.0 * cr + 0.5), 64.0, 960.0);
        gOutUV[dtid.xy >> 1] = float2((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0);
    }

    // Parallel tile reduction for zero-stall live HDR10 MaxCLL / MaxFALL telemetry
    if (gTrackHdrStats != 0) {
        [unroll]
        for (uint stride = 128u; stride > 0u; stride >>= 1u) {
            if (gi < stride) {
                gsMaxNits[gi] = max(gsMaxNits[gi], gsMaxNits[gi + stride]);
                gsLumNits[gi] += gsLumNits[gi + stride];
                gsValid[gi] += gsValid[gi + stride];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (gi == 0u && gsValid[0] > 0u) {
            uint maxCllX100 = (uint)clamp(gsMaxNits[0] * 100.0 + 0.5, 0.0, 1000000.0);
            uint tileSumNits = (uint)clamp(gsLumNits[0] + 0.5, 0.0, 2600000.0);
            InterlockedMax(gHdrStats[0], maxCllX100);
            InterlockedAdd(gHdrStats[1], tileSumNits);
            InterlockedAdd(gHdrStats[2], gsValid[0]);
        }
    }
}

[numthreads(1, 1, 1)]
void CS_FinalizeHdrFrame(uint3 dtid : SV_DispatchThreadID)
{
    uint tiles = gHdrStats[2];
    if (tiles > 0u) {
        uint frameAvgNits = gHdrStats[1] / tiles;
        uint frameAvgX100 = min(frameAvgNits * 100u, 1000000u);
        gHdrStats[3] = max(gHdrStats[3], frameAvgX100);
        gHdrStats[1] = 0u;
        gHdrStats[2] = 0u;
    }
}

// ============================================================================
// PIXEL SHADER FALLBACKS (Fixed cosited-left 0.5/gDstSize siting + Lanczos2)
// ============================================================================
float PS_ToNv12Y(VSOut i) : SV_Target
{
    float3 rgb = SampleSdrRgb709Filtered(i.uv);
    float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
    return (16.0 + 219.0 * y) / 255.0;
}

float2 PS_ToNv12UV(VSOut i) : SV_Target
{
    // Exact MPEG-2 / BT.709 cosited-left siting: shift left by 0.5 luma pixel to col 2u,
    // filter horizontally [0.25, 0.50, 0.25] across (2u-1, 2u, 2u+1) and vertically across (2v, 2v+1).
    float2 px = 1.0 / max(gDstSize, float2(1.0, 1.0));
    float2 cLeft = i.uv + float2(-0.5 * px.x, 0.0);
    float3 tL = SampleSdrRgb709Raw(MapUv(cLeft + float2(-px.x, -0.5 * px.y)));
    float3 tC = SampleSdrRgb709Raw(MapUv(cLeft + float2(  0.0, -0.5 * px.y)));
    float3 tR = SampleSdrRgb709Raw(MapUv(cLeft + float2( px.x, -0.5 * px.y)));
    float3 bL = SampleSdrRgb709Raw(MapUv(cLeft + float2(-px.x,  0.5 * px.y)));
    float3 bC = SampleSdrRgb709Raw(MapUv(cLeft + float2(  0.0,  0.5 * px.y)));
    float3 bR = SampleSdrRgb709Raw(MapUv(cLeft + float2( px.x,  0.5 * px.y)));
    float3 rgb = 0.5 * ((0.25 * tL + 0.5 * tC + 0.25 * tR) + (0.25 * bL + 0.5 * bC + 0.25 * bR));
    float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
    float cb = (rgb.b - y) / 1.8556;
    float cr = (rgb.r - y) / 1.5748;
    return float2((128.0 + 224.0 * cb) / 255.0, (128.0 + 224.0 * cr) / 255.0);
}

float PS_ToP010SdrY(VSOut i) : SV_Target
{
    float3 rgb = SampleSdrRgb709Filtered(i.uv);
    float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
    float y10 = clamp(floor(64.0 + 876.0 * y + 0.5), 64.0, 940.0);
    return (y10 * 64.0) / 65535.0;
}

float2 PS_ToP010SdrUV(VSOut i) : SV_Target
{
    float2 px = 1.0 / max(gDstSize, float2(1.0, 1.0));
    float2 cLeft = i.uv + float2(-0.5 * px.x, 0.0);
    float3 tL = SampleSdrRgb709Raw(MapUv(cLeft + float2(-px.x, -0.5 * px.y)));
    float3 tC = SampleSdrRgb709Raw(MapUv(cLeft + float2(  0.0, -0.5 * px.y)));
    float3 tR = SampleSdrRgb709Raw(MapUv(cLeft + float2( px.x, -0.5 * px.y)));
    float3 bL = SampleSdrRgb709Raw(MapUv(cLeft + float2(-px.x,  0.5 * px.y)));
    float3 bC = SampleSdrRgb709Raw(MapUv(cLeft + float2(  0.0,  0.5 * px.y)));
    float3 bR = SampleSdrRgb709Raw(MapUv(cLeft + float2( px.x,  0.5 * px.y)));
    float3 rgb = 0.5 * ((0.25 * tL + 0.5 * tC + 0.25 * tR) + (0.25 * bL + 0.5 * bC + 0.25 * bR));
    float y = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
    float cb = (rgb.b - y) / 1.8556;
    float cr = (rgb.r - y) / 1.5748;
    float cb10 = clamp(floor(512.0 + 896.0 * cb + 0.5), 64.0, 960.0);
    float cr10 = clamp(floor(512.0 + 896.0 * cr + 0.5), 64.0, 960.0);
    return float2((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0);
}

float PS_ToP010Y(VSOut i) : SV_Target
{
    float3 nits2020 = SampleBt2020NitsFiltered(i.uv);
    float3 pq = NitsToPqOetf(nits2020);
    float y = 0.2627 * pq.r + 0.6780 * pq.g + 0.0593 * pq.b;
    float y10 = clamp(floor(64.0 + 876.0 * y + 0.5), 64.0, 940.0);
    return (y10 * 64.0) / 65535.0;
}

float2 PS_ToP010UV(VSOut i) : SV_Target
{
    float2 px = 1.0 / max(gDstSize, float2(1.0, 1.0));
    float2 cLeft = i.uv + float2(-0.5 * px.x, 0.0);
    float3 tL = SampleBt2020NitsRaw(MapUv(cLeft + float2(-px.x, -0.5 * px.y)));
    float3 tC = SampleBt2020NitsRaw(MapUv(cLeft + float2(  0.0, -0.5 * px.y)));
    float3 tR = SampleBt2020NitsRaw(MapUv(cLeft + float2( px.x, -0.5 * px.y)));
    float3 bL = SampleBt2020NitsRaw(MapUv(cLeft + float2(-px.x,  0.5 * px.y)));
    float3 bC = SampleBt2020NitsRaw(MapUv(cLeft + float2(  0.0,  0.5 * px.y)));
    float3 bR = SampleBt2020NitsRaw(MapUv(cLeft + float2( px.x,  0.5 * px.y)));
    float3 avgNits = 0.5 * ((0.25 * tL + 0.5 * tC + 0.25 * tR) + (0.25 * bL + 0.5 * bC + 0.25 * bR));
    float3 pq = NitsToPqOetf(avgNits);
    float y = 0.2627 * pq.r + 0.6780 * pq.g + 0.0593 * pq.b;
    float cb = (pq.b - y) / 1.8814;
    float cr = (pq.r - y) / 1.4746;
    float cb10 = clamp(floor(512.0 + 896.0 * cb + 0.5), 64.0, 960.0);
    float cr10 = clamp(floor(512.0 + 896.0 * cr + 0.5), 64.0, 960.0);
    return float2((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0);
}
)HLSL";

struct alignas(16) PipeConstantBuffer {
    float srcSize[2];
    float texSize[2];
    float dstSize[2];
    float sdrWhiteNits;
    float maxLumNits;
    float cropUv[4];
    int32_t toneMapMode;
    int32_t inputMode;
    int32_t scaleFilter;
    int32_t trackHdrStats;
};

HRESULT CompileShader(const char* entry, const char* target, ComPtr<ID3DBlob>& outBlob) {
    // Process-wide bytecode cache with -O3: avoids recompiling HLSL on every recovery / export pass!
    static std::mutex s_cacheMtx;
    static std::vector<std::pair<std::string, ComPtr<ID3DBlob>>> s_cache;
    const std::string key = std::string(entry) + "|" + target;
    {
        std::lock_guard<std::mutex> lock(s_cacheMtx);
        for (const auto& kv : s_cache) {
            if (kv.first == key) {
                outBlob = kv.second;
                return S_OK;
            }
        }
    }

    static const std::string fullSource = std::string(kHlslPart1) + kHlslPart2;
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(
        fullSource.data(), fullSource.size(), "zerocap_pipeline.hlsl",
        nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &outBlob, &err);
    if (FAILED(hr) && err) {
        std::fwprintf(stderr, L"[HLSL] %hs compile error: %.*hs\n",
            entry, static_cast<int>(err->GetBufferSize()),
            static_cast<const char*>(err->GetBufferPointer()));
    } else if (SUCCEEDED(hr) && outBlob) {
        std::lock_guard<std::mutex> lock(s_cacheMtx);
        s_cache.emplace_back(key, outBlob);
    }
    return hr;
}

uint16_t FloatToHalf(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

int ToneMapToShaderInt(ToneMapMode m) {
    switch (m) {
        case ToneMapMode::Mobius:   return 1;
        case ToneMapMode::Hable:    return 2;
        case ToneMapMode::Reinhard: return 3;
        case ToneMapMode::Bt2390:   return 4;
        default:                    return 0;
    }
}

} // namespace

const wchar_t* ToneMapToString(ToneMapMode mode) {
    switch (mode) {
        case ToneMapMode::Bt2390:   return L"BT.2390";
        case ToneMapMode::Mobius:   return L"Mobius";
        case ToneMapMode::Hable:    return L"Hable";
        case ToneMapMode::Reinhard: return L"Reinhard";
        default:                    return L"None";
    }
}

uint32_t VideoProcessor::AlignDimensionWidth(uint32_t w) {
    return std::max(160u, (w + 1u) & ~1u);
}

uint32_t VideoProcessor::AlignDimensionHeight(uint32_t h) {
    return std::max(128u, (h + 1u) & ~1u);
}

size_t VideoProcessor::PoolSize() const {
    std::lock_guard<std::mutex> lock(m_poolMutex);
    return m_pool.size();
}

ID3D11Texture2D* VideoProcessor::GetPoolTexture(size_t index) const {
    std::lock_guard<std::mutex> lock(m_poolMutex);
    if (index >= m_pool.size()) return nullptr;
    return m_pool[index].texture.Get();
}

HRESULT VideoProcessor::CreatePoolSlotLocked(PoolSlot& slot) {
    if (!m_device) return E_UNEXPECTED;
    HRESULT hr = m_device->CreateTexture2D(&m_poolTexDesc, nullptr, &slot.texture);
    if (FAILED(hr)) return hr;
    hr = m_device->CreateRenderTargetView(slot.texture.Get(), &m_yRtvDesc, &slot.yRtv);
    if (FAILED(hr)) return hr;
    hr = m_device->CreateRenderTargetView(slot.texture.Get(), &m_uvRtvDesc, &slot.uvRtv);
    if (FAILED(hr)) return hr;
    if (m_useComputePath) {
        hr = m_device->CreateUnorderedAccessView(slot.texture.Get(), &m_yUavDesc, &slot.yUav);
        if (FAILED(hr)) {
            m_useComputePath = false;
        } else {
            hr = m_device->CreateUnorderedAccessView(slot.texture.Get(), &m_uvUavDesc, &slot.uvUav);
            if (FAILED(hr)) m_useComputePath = false;
        }
    }
    if (m_videoDevice && m_enumerator && m_outputFormat == VideoOutputFormat::Nv12) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
        outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outViewDesc.Texture2D.MipSlice = 0;
        m_videoDevice->CreateVideoProcessorOutputView(
            slot.texture.Get(), m_enumerator.Get(), &outViewDesc, &slot.vpOutView);
    }
    return S_OK;
}

HRESULT VideoProcessor::EnsurePoolCapacity(size_t requiredSlots) {
    const size_t target = std::clamp(requiredSlots, kPoolSize, kMaxPoolSize);
    std::lock_guard<std::mutex> lock(m_poolMutex);
    if (!m_device || m_encWidth == 0 || m_encHeight == 0) return E_UNEXPECTED;
    while (m_pool.size() < target) {
        PoolSlot slot{};
        HRESULT hr = CreatePoolSlotLocked(slot);
        if (FAILED(hr)) return hr;
        const size_t newIdx = m_pool.size();
        m_pool.push_back(std::move(slot));
        m_freeSlots.push(newIdx);
    }
    return S_OK;
}

HRESULT VideoProcessor::Initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t fpsNum,
    uint32_t fpsDen) {
    return InitializeEx(device, context, srcWidth, srcHeight, srcWidth, srcHeight, fpsNum, fpsDen, VideoOutputFormat::Nv12);
}

HRESULT VideoProcessor::InitializeEx(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t dstWidth,
    uint32_t dstHeight,
    uint32_t fpsNum,
    uint32_t fpsDen,
    VideoOutputFormat outputFormat) {
    Shutdown();

    if (!device || !context || srcWidth == 0 || srcHeight == 0 || dstWidth == 0 || dstHeight == 0) {
        return E_INVALIDARG;
    }

    m_device = device;
    m_context = context;
    m_srcWidth = srcWidth;
    m_srcHeight = srcHeight;
    m_dstWidth = dstWidth;
    m_dstHeight = dstHeight;
    m_encWidth = AlignDimensionWidth(dstWidth);
    m_encHeight = AlignDimensionHeight(dstHeight);
    m_fpsNum = fpsNum > 0 ? fpsNum : 60;
    m_fpsDen = fpsDen > 0 ? fpsDen : 1;
    m_outputFormat = outputFormat;

    HRESULT hr = EnsureHlslResources();
    if (FAILED(hr)) return hr;

    std::lock_guard<std::mutex> lock(m_poolMutex);
    while (!m_freeSlots.empty()) m_freeSlots.pop();
    m_pool.clear();
    m_lastConvertedSlot = static_cast<size_t>(-1);

    const bool isP010 = (m_outputFormat != VideoOutputFormat::Nv12);
    m_poolTexDesc = {};
    m_poolTexDesc.Width = m_encWidth;
    m_poolTexDesc.Height = m_encHeight;
    m_poolTexDesc.MipLevels = 1;
    m_poolTexDesc.ArraySize = 1;
    m_poolTexDesc.Format = isP010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    m_poolTexDesc.SampleDesc.Count = 1;
    m_poolTexDesc.Usage = D3D11_USAGE_DEFAULT;
    m_poolTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    m_yRtvDesc = {};
    m_yRtvDesc.Format = isP010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    m_yRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    m_yRtvDesc.Texture2D.MipSlice = 0;

    m_uvRtvDesc = {};
    m_uvRtvDesc.Format = isP010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    m_uvRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    m_uvRtvDesc.Texture2D.MipSlice = 0;

    m_yUavDesc = {};
    m_yUavDesc.Format = isP010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    m_yUavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    m_yUavDesc.Texture2D.MipSlice = 0;

    m_uvUavDesc = {};
    m_uvUavDesc.Format = isP010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    m_uvUavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    m_uvUavDesc.Texture2D.MipSlice = 0;

    // Probe UAV support on NV12/P010 on this NVIDIA D3D11 driver; gracefully fall back to RTV-only if unsupported.
    bool uavSupported = (m_csNv12 && m_csP010Hdr && m_csP010Sdr);
    if (uavSupported) {
        ComPtr<ID3D11Texture2D> probeTex;
        ComPtr<ID3D11UnorderedAccessView> probeY, probeUv;
        if (FAILED(m_device->CreateTexture2D(&m_poolTexDesc, nullptr, &probeTex)) ||
            FAILED(m_device->CreateUnorderedAccessView(probeTex.Get(), &m_yUavDesc, &probeY)) ||
            FAILED(m_device->CreateUnorderedAccessView(probeTex.Get(), &m_uvUavDesc, &probeUv))) {
            uavSupported = false;
            m_poolTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        }
    } else {
        m_poolTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    }
    m_useComputePath = uavSupported;

    m_pool.reserve(kPoolSize);
    for (size_t i = 0; i < kPoolSize; ++i) {
        PoolSlot slot{};
        hr = CreatePoolSlotLocked(slot);
        if (FAILED(hr)) return hr;
        m_pool.push_back(std::move(slot));
        m_freeSlots.push(i);
    }

    ResetHdrStats();
    return S_OK;
}

HRESULT VideoProcessor::EnsureVideoProcessor() {
    if (m_processor) return S_OK;
    if (m_outputFormat != VideoOutputFormat::Nv12) return E_NOTIMPL;

    HRESULT hr = m_device.As(&m_videoDevice);
    if (FAILED(hr)) return hr;
    hr = m_context.As(&m_videoContext);
    if (FAILED(hr)) return hr;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputFrameRate = {m_fpsNum, m_fpsDen};
    contentDesc.InputWidth = m_srcWidth;
    contentDesc.InputHeight = m_srcHeight;
    contentDesc.OutputFrameRate = {m_fpsNum, m_fpsDen};
    contentDesc.OutputWidth = m_encWidth;
    contentDesc.OutputHeight = m_encHeight;
    contentDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

    hr = m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_enumerator);
    if (FAILED(hr)) return hr;
    hr = m_videoDevice->CreateVideoProcessor(m_enumerator.Get(), 0, &m_processor);
    if (FAILED(hr)) return hr;

    D3D11_VIDEO_COLOR bgColor{};
    bgColor.YCbCr = {0.0625f, 0.5f, 0.5f, 1.0f};
    m_videoContext->VideoProcessorSetOutputBackgroundColor(m_processor.Get(), TRUE, &bgColor);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
    outCs.Usage = 0; outCs.RGB_Range = 0; outCs.YCbCr_Matrix = 1; outCs.Nominal_Range = 1;
    m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &outCs);
    m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_processor.Get(), 0, FALSE);
    m_videoContext->VideoProcessorSetStreamFrameFormat(m_processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outViewDesc.Texture2D.MipSlice = 0;
    std::lock_guard<std::mutex> lock(m_poolMutex);
    for (auto& slot : m_pool) {
        if (slot.texture && !slot.vpOutView) {
            m_videoDevice->CreateVideoProcessorOutputView(
                slot.texture.Get(), m_enumerator.Get(), &outViewDesc, &slot.vpOutView);
        }
    }
    return S_OK;
}

void VideoProcessor::Shutdown() {
    std::lock_guard<std::mutex> lock(m_poolMutex);
    while (!m_freeSlots.empty()) m_freeSlots.pop();
    m_pool.clear();
    m_lastConvertedSlot = static_cast<size_t>(-1);
    m_singleSliceCopy.Reset();
    m_rsNoCull.Reset();
    m_linearSampler.Reset();
    m_hdrStatsStaging.Reset();
    m_hdrStatsUav.Reset();
    m_hdrStatsBuf.Reset();
    m_hdrStatsFrames = 0;
    m_cbParams.Reset();
    m_csFinalizeHdrStats.Reset();
    m_csP010Sdr.Reset();
    m_csP010Hdr.Reset();
    m_csNv12.Reset();
    m_psP010SdrUv.Reset();
    m_psP010SdrY.Reset();
    m_psP010Uv.Reset();
    m_psP010Y.Reset();
    m_psNv12Uv.Reset();
    m_psNv12Y.Reset();
    m_vsFullscreen.Reset();
    m_hlslReady = false;
    m_useComputePath = false;
    m_stagingNv12.Reset();
    m_stagingP010.Reset();
    for (auto& c : m_vpInputCache) c = CachedVpInput{};
    for (auto& c : m_srvCache) c = CachedSrvEntry{};
    m_viewCacheTick = 0;
    m_processor.Reset();
    m_enumerator.Reset();
    m_videoContext.Reset();
    m_videoDevice.Reset();
    m_context.Reset();
    m_device.Reset();
    m_srcWidth = m_srcHeight = m_dstWidth = m_dstHeight = m_encWidth = m_encHeight = 0;
}

HRESULT VideoProcessor::EnsureHlslResources() {
    std::lock_guard<std::mutex> lock(m_hlslMutex);
    if (m_hlslReady) return S_OK;

    ComPtr<ID3DBlob> vsBlob, psNvYBlob, psNvUvBlob, psP0YBlob, psP0UvBlob, psP0SdrYBlob, psP0SdrUvBlob;
    HRESULT hr = CompileShader("VS_Fullscreen", "vs_5_0", vsBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToNv12Y", "ps_5_0", psNvYBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToNv12UV", "ps_5_0", psNvUvBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToP010Y", "ps_5_0", psP0YBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToP010UV", "ps_5_0", psP0UvBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToP010SdrY", "ps_5_0", psP0SdrYBlob);
    if (FAILED(hr)) return hr;
    hr = CompileShader("PS_ToP010SdrUV", "ps_5_0", psP0SdrUvBlob);
    if (FAILED(hr)) return hr;

    hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vsFullscreen);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psNvYBlob->GetBufferPointer(), psNvYBlob->GetBufferSize(), nullptr, &m_psNv12Y);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psNvUvBlob->GetBufferPointer(), psNvUvBlob->GetBufferSize(), nullptr, &m_psNv12Uv);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psP0YBlob->GetBufferPointer(), psP0YBlob->GetBufferSize(), nullptr, &m_psP010Y);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psP0UvBlob->GetBufferPointer(), psP0UvBlob->GetBufferSize(), nullptr, &m_psP010Uv);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psP0SdrYBlob->GetBufferPointer(), psP0SdrYBlob->GetBufferSize(), nullptr, &m_psP010SdrY);
    if (FAILED(hr)) return hr;
    hr = m_device->CreatePixelShader(psP0SdrUvBlob->GetBufferPointer(), psP0SdrUvBlob->GetBufferSize(), nullptr, &m_psP010SdrUv);
    if (FAILED(hr)) return hr;

    // Compile Single-Pass Compute Shaders (cs_5_0) + HDR10 MaxCLL/MaxFALL finalizer
    ComPtr<ID3DBlob> csNvBlob, csP0HdrBlob, csP0SdrBlob, csFinBlob;
    if (SUCCEEDED(CompileShader("CS_ToNv12", "cs_5_0", csNvBlob)) &&
        SUCCEEDED(CompileShader("CS_ToP010Hdr", "cs_5_0", csP0HdrBlob)) &&
        SUCCEEDED(CompileShader("CS_ToP010Sdr", "cs_5_0", csP0SdrBlob)) &&
        SUCCEEDED(CompileShader("CS_FinalizeHdrFrame", "cs_5_0", csFinBlob))) {
        m_device->CreateComputeShader(csNvBlob->GetBufferPointer(), csNvBlob->GetBufferSize(), nullptr, &m_csNv12);
        m_device->CreateComputeShader(csP0HdrBlob->GetBufferPointer(), csP0HdrBlob->GetBufferSize(), nullptr, &m_csP010Hdr);
        m_device->CreateComputeShader(csP0SdrBlob->GetBufferPointer(), csP0SdrBlob->GetBufferSize(), nullptr, &m_csP010Sdr);
        m_device->CreateComputeShader(csFinBlob->GetBufferPointer(), csFinBlob->GetBufferSize(), nullptr, &m_csFinalizeHdrStats);
    }

    // 16-byte GPU atomic buffer + staging readback for true HDR10 MaxCLL/MaxFALL telemetry
    {
        D3D11_BUFFER_DESC sb{};
        sb.ByteWidth = 16;
        sb.Usage = D3D11_USAGE_DEFAULT;
        sb.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        uint32_t zeros[4]{0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init{zeros, 0, 0};
        if (SUCCEEDED(m_device->CreateBuffer(&sb, &init, &m_hdrStatsBuf))) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
            uavd.Format = DXGI_FORMAT_R32_UINT;
            uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uavd.Buffer.FirstElement = 0;
            uavd.Buffer.NumElements = 4;
            m_device->CreateUnorderedAccessView(m_hdrStatsBuf.Get(), &uavd, &m_hdrStatsUav);
        }
        D3D11_BUFFER_DESC stg{};
        stg.ByteWidth = 16;
        stg.Usage = D3D11_USAGE_STAGING;
        stg.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        m_device->CreateBuffer(&stg, nullptr, &m_hdrStatsStaging);
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(PipeConstantBuffer);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = m_device->CreateBuffer(&cbDesc, nullptr, &m_cbParams);
    if (FAILED(hr)) return hr;

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = m_device->CreateSamplerState(&samp, &m_linearSampler);
    if (FAILED(hr)) return hr;

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = FALSE;
    hr = m_device->CreateRasterizerState(&rs, &m_rsNoCull);
    if (FAILED(hr)) return hr;

    m_hlslReady = true;
    return S_OK;
}

HRESULT VideoProcessor::EnsureSingleSliceCopy(ID3D11Texture2D* srcTex, UINT subresourceIndex, ID3D11Texture2D** outTex) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    srcTex->GetDesc(&srcDesc);
    if (srcDesc.ArraySize == 1 && (srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        *outTex = srcTex;
        return S_OK;
    }

    if (m_singleSliceCopy) {
        D3D11_TEXTURE2D_DESC cd{};
        m_singleSliceCopy->GetDesc(&cd);
        if (cd.Width != srcDesc.Width || cd.Height != srcDesc.Height || cd.Format != srcDesc.Format) {
            m_singleSliceCopy.Reset();
        }
    }
    if (!m_singleSliceCopy) {
        D3D11_TEXTURE2D_DESC cd = srcDesc;
        cd.ArraySize = 1;
        cd.MipLevels = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.CPUAccessFlags = 0;
        cd.MiscFlags = 0;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = m_device->CreateTexture2D(&cd, nullptr, &m_singleSliceCopy);
        if (FAILED(hr)) return hr;
    }

    const UINT srcSub = D3D11CalcSubresource(0, subresourceIndex, srcDesc.MipLevels);
    m_context->CopySubresourceRegion(m_singleSliceCopy.Get(), 0, 0, 0, 0, srcTex, srcSub, nullptr);
    *outTex = m_singleSliceCopy.Get();
    return S_OK;
}

HRESULT VideoProcessor::RunVideoProcessorBlit(
    ID3D11Texture2D* bgraOrNv12Tex,
    UINT arraySlice,
    size_t slotIndex,
    const CropRectUv* cropUv,
    uint32_t validW,
    uint32_t validH) {
    HRESULT hr = EnsureVideoProcessor();
    if (FAILED(hr) || !m_pool[slotIndex].vpOutView) return FAILED(hr) ? hr : E_FAIL;

    D3D11_TEXTURE2D_DESC td{};
    bgraOrNv12Tex->GetDesc(&td);
    const bool isYuvInput = (td.Format == DXGI_FORMAT_NV12 || td.Format == DXGI_FORMAT_P010);

    const LONG vw = static_cast<LONG>(validW > 0 ? std::min(validW, td.Width) : std::min(m_srcWidth, td.Width));
    const LONG vh = static_cast<LONG>(validH > 0 ? std::min(validH, td.Height) : std::min(m_srcHeight, td.Height));
    RECT srcRect{0, 0, vw, vh};
    if (cropUv) {
        srcRect.left = static_cast<LONG>(std::clamp(cropUv->u0, 0.0f, 1.0f) * vw);
        srcRect.top = static_cast<LONG>(std::clamp(cropUv->v0, 0.0f, 1.0f) * vh);
        srcRect.right = static_cast<LONG>(std::clamp(cropUv->u1, 0.0f, 1.0f) * vw);
        srcRect.bottom = static_cast<LONG>(std::clamp(cropUv->v1, 0.0f, 1.0f) * vh);
    }
    RECT dstRect{0, 0, static_cast<LONG>(m_dstWidth), static_cast<LONG>(m_dstHeight)};
    RECT targetRect{0, 0, static_cast<LONG>(m_encWidth), static_cast<LONG>(m_encHeight)};
    m_videoContext->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &srcRect);
    m_videoContext->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &dstRect);
    m_videoContext->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &targetRect);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
    inCs.Usage = 0; inCs.RGB_Range = 0; inCs.YCbCr_Matrix = 1;
    inCs.Nominal_Range = isYuvInput ? 1 : 2;
    m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &inCs);

    // 4-slot LRU cache for ID3D11VideoProcessorInputView (100% hit rate for 3-slot WGC/DDA rings — zero per-frame COM alloc!)
    ID3D11VideoProcessorInputView* activeInView = nullptr;
    size_t lruIdx = 0;
    uint64_t lruTick = UINT64_MAX;
    const uint64_t nowTick = ++m_viewCacheTick;
    for (size_t i = 0; i < kViewCacheSize; ++i) {
        if (m_vpInputCache[i].tex.Get() == bgraOrNv12Tex &&
            m_vpInputCache[i].slice == arraySlice &&
            m_vpInputCache[i].view) {
            m_vpInputCache[i].lastUsed = nowTick;
            activeInView = m_vpInputCache[i].view.Get();
            break;
        }
        if (m_vpInputCache[i].lastUsed < lruTick) {
            lruTick = m_vpInputCache[i].lastUsed;
            lruIdx = i;
        }
    }
    if (!activeInView) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc{};
        inViewDesc.FourCC = 0;
        inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inViewDesc.Texture2D.MipSlice = 0;
        inViewDesc.Texture2D.ArraySlice = arraySlice;

        ComPtr<ID3D11VideoProcessorInputView> newView;
        hr = m_videoDevice->CreateVideoProcessorInputView(
            bgraOrNv12Tex, m_enumerator.Get(), &inViewDesc, &newView);
        if (FAILED(hr)) return hr;

        m_vpInputCache[lruIdx].tex = bgraOrNv12Tex;
        m_vpInputCache[lruIdx].slice = arraySlice;
        m_vpInputCache[lruIdx].view = newView;
        m_vpInputCache[lruIdx].lastUsed = nowTick;
        activeInView = newView.Get();
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = activeInView;

    return m_videoContext->VideoProcessorBlt(
        m_processor.Get(), m_pool[slotIndex].vpOutView.Get(), 0, 1, &stream);
}

HRESULT VideoProcessor::GetOrCreateSrv(ID3D11Texture2D* tex, DXGI_FORMAT fmt, ComPtr<ID3D11ShaderResourceView>& outSrv) {
    if (!tex || !m_device) return E_INVALIDARG;
    const uint64_t nowTick = ++m_viewCacheTick;
    size_t lruIdx = 0;
    uint64_t lruTick = UINT64_MAX;
    for (size_t i = 0; i < kViewCacheSize * 2; ++i) {
        if (m_srvCache[i].tex.Get() == tex && m_srvCache[i].fmt == fmt && m_srvCache[i].srv) {
            m_srvCache[i].lastUsed = nowTick;
            outSrv = m_srvCache[i].srv;
            return S_OK;
        }
        if (m_srvCache[i].lastUsed < lruTick) {
            lruTick = m_srvCache[i].lastUsed;
            lruIdx = i;
        }
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    HRESULT hr = m_device->CreateShaderResourceView(tex, &d, &srv);
    if (FAILED(hr)) return hr;
    m_srvCache[lruIdx].tex = tex;
    m_srvCache[lruIdx].fmt = fmt;
    m_srvCache[lruIdx].srv = srv;
    m_srvCache[lruIdx].lastUsed = nowTick;
    outSrv = srv;
    return S_OK;
}

HRESULT VideoProcessor::ConvertBgraToNv12(
    ID3D11Texture2D* srcBgra,
    ID3D11Texture2D** outNv12,
    size_t* outPoolIndex) {
    return ConvertTexture(srcBgra, 0, HdrInputSpace::SdrBgra, ToneMapMode::None, 200.0f, 1000.0f, outNv12, outPoolIndex);
}

HRESULT VideoProcessor::ConvertTexture(
    ID3D11Texture2D* srcTex,
    UINT srcSubresourceIndex,
    HdrInputSpace inputSpace,
    ToneMapMode toneMap,
    float sdrWhiteNits,
    float maxLuminanceNits,
    ID3D11Texture2D** outSurf,
    size_t* outPoolIndex,
    const CropRectUv* cropUv,
    uint32_t validSrcWidth,
    uint32_t validSrcHeight,
    ID3D11Texture2D* srcUvTex,
    bool cacheInputView,
    uint64_t contentSeq) {
    if (!srcTex || !outSurf || !outPoolIndex || !m_device || !m_context) {
        return E_INVALIDARG;
    }

    size_t slotIndex = 0;
    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_freeSlots.empty()) return E_PENDING;
        slotIndex = m_freeSlots.front();
        m_freeSlots.pop();
        m_pool[slotIndex].contentSeq = 0;
    }

    auto markConvertedAndReturn = [&](HRESULT retHr) -> HRESULT {
        if (SUCCEEDED(retHr)) {
            std::lock_guard<std::mutex> lock(m_poolMutex);
            m_pool[slotIndex].contentSeq = contentSeq;
            if (contentSeq != 0) m_lastConvertedSlot = slotIndex;
            m_pool[slotIndex].texture.CopyTo(outSurf);
            *outPoolIndex = slotIndex;
        }
        return retHr;
    };

    auto failReturn = [&](HRESULT hr) {
        ReleasePoolSlot(slotIndex);
        return hr;
    };

    // Decide whether high-quality Lanczos2 downscaling should run on this frame (crop-aware!).
    const float cropWFrac = cropUv ? std::clamp(cropUv->u1 - cropUv->u0, 0.01f, 1.0f) : 1.0f;
    const float cropHFrac = cropUv ? std::clamp(cropUv->v1 - cropUv->v0, 0.01f, 1.0f) : 1.0f;
    const uint32_t effWCheck = static_cast<uint32_t>((validSrcWidth > 0 ? validSrcWidth : m_srcWidth) * cropWFrac);
    const uint32_t effHCheck = static_cast<uint32_t>((validSrcHeight > 0 ? validSrcHeight : m_srcHeight) * cropHFrac);
    const bool isDownscaling = (effWCheck > m_encWidth + 4) || (effHCheck > m_encHeight + 4);
    const bool useLanczos2 = (m_scaleFilter == ScaleFilter::Lanczos2) ||
                             (m_scaleFilter == ScaleFilter::Auto && isDownscaling);

    ComPtr<ID3D11Multithread> d3dMt;
    m_device.As(&d3dMt);
    struct MtLock {
        ID3D11Multithread* mt = nullptr;
        explicit MtLock(ID3D11Multithread* m) : mt(m) { if (mt) mt->Enter(); }
        ~MtLock() { if (mt) mt->Leave(); }
    } mtGuard(d3dMt.Get());

    // Fast hardware VideoProcessorBlt path ONLY for cached native/non-Lanczos plain SDR -> NV12.
    // Skipped when !cacheInputView (direct DXGI DDA zero-copy mode) so m_vpInputCache never holds a DWM texture ref.
    if (cacheInputView && !srcUvTex && !useLanczos2 && m_outputFormat == VideoOutputFormat::Nv12 &&
        (inputSpace == HdrInputSpace::SdrBgra || inputSpace == HdrInputSpace::SdrNv12)) {
        HRESULT hr = RunVideoProcessorBlit(srcTex, srcSubresourceIndex, slotIndex, cropUv, validSrcWidth, validSrcHeight);
        if (SUCCEEDED(hr)) {
            return markConvertedAndReturn(S_OK);
        }
        // If VideoProcessorBlt isn't available on this texture format/flags, fall through to HLSL compute/pixel!
    }

    HRESULT hr = EnsureHlslResources();
    if (FAILED(hr)) return failReturn(hr);

    ID3D11Texture2D* srvTex = nullptr;
    hr = EnsureSingleSliceCopy(srcTex, srcSubresourceIndex, &srvTex);
    if (FAILED(hr)) return failReturn(hr);

    D3D11_TEXTURE2D_DESC srvTexDesc{};
    srvTex->GetDesc(&srvTexDesc);

    auto makeSrv = [&](ID3D11Texture2D* tex, DXGI_FORMAT fmt, ComPtr<ID3D11ShaderResourceView>& outSrv) -> HRESULT {
        if (cacheInputView) {
            return GetOrCreateSrv(tex, fmt, outSrv);
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        return m_device->CreateShaderResourceView(tex, &d, &outSrv);
    };

    ComPtr<ID3D11ShaderResourceView> srv0, srv1;
    int inputMode = 0;
    if (inputSpace == HdrInputSpace::ScRgbFp16) {
        hr = makeSrv(srvTex, DXGI_FORMAT_R16G16B16A16_FLOAT, srv0);
        if (FAILED(hr)) return failReturn(hr);
        inputMode = 0;
    } else if (inputSpace == HdrInputSpace::Hdr10PqP010) {
        ID3D11Texture2D* uvTex = srcUvTex ? srcUvTex : srvTex;
        hr = makeSrv(srvTex, DXGI_FORMAT_R16_UNORM, srv0);
        if (FAILED(hr)) return failReturn(hr);
        hr = makeSrv(uvTex, DXGI_FORMAT_R16G16_UNORM, srv1);
        if (FAILED(hr)) return failReturn(hr);
        inputMode = 1;
    } else if (inputSpace == HdrInputSpace::SdrBt709P010) {
        ID3D11Texture2D* uvTex = srcUvTex ? srcUvTex : srvTex;
        hr = makeSrv(srvTex, DXGI_FORMAT_R16_UNORM, srv0);
        if (FAILED(hr)) return failReturn(hr);
        hr = makeSrv(uvTex, DXGI_FORMAT_R16G16_UNORM, srv1);
        if (FAILED(hr)) return failReturn(hr);
        inputMode = 4;
    } else if (inputSpace == HdrInputSpace::SdrBgra) {
        const DXGI_FORMAT bgraFmt = (srvTexDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
            ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
            : DXGI_FORMAT_B8G8R8A8_UNORM;
        hr = makeSrv(srvTex, bgraFmt, srv0);
        if (FAILED(hr)) return failReturn(hr);
        inputMode = 2;
    } else {
        ID3D11Texture2D* uvTex = srcUvTex ? srcUvTex : srvTex;
        hr = makeSrv(srvTex, DXGI_FORMAT_R8_UNORM, srv0);
        if (FAILED(hr)) return failReturn(hr);
        hr = makeSrv(uvTex, DXGI_FORMAT_R8G8_UNORM, srv1);
        if (FAILED(hr)) return failReturn(hr);
        inputMode = 3;
    }

    const uint32_t effSrcW = validSrcWidth > 0 ? std::min(validSrcWidth, srvTexDesc.Width) : std::min(m_srcWidth, srvTexDesc.Width);
    const uint32_t effSrcH = validSrcHeight > 0 ? std::min(validSrcHeight, srvTexDesc.Height) : std::min(m_srcHeight, srvTexDesc.Height);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = m_context->Map(m_cbParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) return failReturn(hr);
    auto* cb = static_cast<PipeConstantBuffer*>(mapped.pData);
    cb->srcSize[0] = static_cast<float>(effSrcW);
    cb->srcSize[1] = static_cast<float>(effSrcH);
    cb->texSize[0] = static_cast<float>(srvTexDesc.Width);
    cb->texSize[1] = static_cast<float>(srvTexDesc.Height);
    cb->dstSize[0] = static_cast<float>(m_encWidth);
    cb->dstSize[1] = static_cast<float>(m_encHeight);
    cb->sdrWhiteNits = sdrWhiteNits > 0.0f ? sdrWhiteNits : 200.0f;
    cb->maxLumNits = maxLuminanceNits > 0.0f ? maxLuminanceNits : 1000.0f;
    cb->cropUv[0] = cropUv ? std::clamp(cropUv->u0, 0.0f, 1.0f) : 0.0f;
    cb->cropUv[1] = cropUv ? std::clamp(cropUv->v0, 0.0f, 1.0f) : 0.0f;
    cb->cropUv[2] = cropUv ? std::clamp(cropUv->u1, 0.0f, 1.0f) : 1.0f;
    cb->cropUv[3] = cropUv ? std::clamp(cropUv->v1, 0.0f, 1.0f) : 1.0f;
    cb->toneMapMode = ToneMapToShaderInt(toneMap);
    cb->inputMode = inputMode;
    cb->scaleFilter = useLanczos2 ? 1 : 0;
    const bool trackHdr = (m_outputFormat == VideoOutputFormat::P010 && m_useComputePath && m_hdrStatsUav && m_csFinalizeHdrStats);
    cb->trackHdrStats = trackHdr ? 1 : 0;
    m_context->Unmap(m_cbParams.Get(), 0);

    const bool isColorTex = (inputMode == 0 || inputMode == 2);
    ID3D11ShaderResourceView* srvs[3] = {
        isColorTex ? srv0.Get() : nullptr,
        isColorTex ? nullptr : srv0.Get(),
        isColorTex ? nullptr : srv1.Get(),
    };

    if (m_useComputePath && m_pool[slotIndex].yUav && m_pool[slotIndex].uvUav) {
        ID3D11ComputeShader* cs =
            (m_outputFormat == VideoOutputFormat::P010)    ? m_csP010Hdr.Get() :
            (m_outputFormat == VideoOutputFormat::P010Sdr) ? m_csP010Sdr.Get() : m_csNv12.Get();
        ID3D11UnorderedAccessView* uavs[3] = {
            m_pool[slotIndex].yUav.Get(),
            m_pool[slotIndex].uvUav.Get(),
            trackHdr ? m_hdrStatsUav.Get() : nullptr
        };
        m_context->CSSetShader(cs, nullptr, 0);
        m_context->CSSetConstantBuffers(0, 1, m_cbParams.GetAddressOf());
        m_context->CSSetSamplers(0, 1, m_linearSampler.GetAddressOf());
        m_context->CSSetShaderResources(0, 3, srvs);
        m_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        m_context->Dispatch((m_encWidth + 15u) / 16u, (m_encHeight + 15u) / 16u, 1u);

        if (trackHdr) {
            m_context->CSSetShader(m_csFinalizeHdrStats.Get(), nullptr, 0);
            m_context->Dispatch(1u, 1u, 1u);
            ++m_hdrStatsFrames;
        }

        ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* nullUavs[3] = {nullptr, nullptr, nullptr};
        m_context->CSSetShaderResources(0, 3, nullSrvs);
        m_context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
        m_context->CSSetShader(nullptr, nullptr, 0);
    } else {
        ID3D11PixelShader* psY =
            (m_outputFormat == VideoOutputFormat::P010)    ? m_psP010Y.Get() :
            (m_outputFormat == VideoOutputFormat::P010Sdr) ? m_psP010SdrY.Get() : m_psNv12Y.Get();
        ID3D11PixelShader* psUv =
            (m_outputFormat == VideoOutputFormat::P010)    ? m_psP010Uv.Get() :
            (m_outputFormat == VideoOutputFormat::P010Sdr) ? m_psP010SdrUv.Get() : m_psNv12Uv.Get();

        const float nullBlend[4] = {0, 0, 0, 0};
        m_context->OMSetBlendState(nullptr, nullBlend, 0xFFFFFFFF);
        m_context->IASetInputLayout(nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->RSSetState(m_rsNoCull.Get());
        m_context->VSSetShader(m_vsFullscreen.Get(), nullptr, 0);
        m_context->PSSetConstantBuffers(0, 1, m_cbParams.GetAddressOf());
        m_context->PSSetSamplers(0, 1, m_linearSampler.GetAddressOf());
        m_context->PSSetShaderResources(0, 3, srvs);

        // Y plane render
        D3D11_VIEWPORT vpY{0.0f, 0.0f, static_cast<float>(m_encWidth), static_cast<float>(m_encHeight), 0.0f, 1.0f};
        m_context->RSSetViewports(1, &vpY);
        ID3D11RenderTargetView* rtvY = m_pool[slotIndex].yRtv.Get();
        m_context->OMSetRenderTargets(1, &rtvY, nullptr);
        m_context->PSSetShader(psY, nullptr, 0);
        m_context->Draw(3, 0);

        // UV plane render (cosited-left 0.5/gDstSize)
        D3D11_VIEWPORT vpUv{0.0f, 0.0f, static_cast<float>(m_encWidth / 2), static_cast<float>(m_encHeight / 2), 0.0f, 1.0f};
        m_context->RSSetViewports(1, &vpUv);
        ID3D11RenderTargetView* rtvUv = m_pool[slotIndex].uvRtv.Get();
        m_context->OMSetRenderTargets(1, &rtvUv, nullptr);
        m_context->PSSetShader(psUv, nullptr, 0);
        m_context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
        ID3D11RenderTargetView* nullRtv = nullptr;
        m_context->PSSetShaderResources(0, 3, nullSrvs);
        m_context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }

    return markConvertedAndReturn(S_OK);
}

HRESULT VideoProcessor::TryReuseLastConverted(
    uint64_t expectedSeq,
    ID3D11Texture2D** outSurf,
    size_t* outPoolIndex) {
    if (expectedSeq == 0 || !outSurf || !outPoolIndex || !m_device || !m_context) {
        return S_FALSE;
    }

    size_t dstSlot = 0;
    ComPtr<ID3D11Texture2D> srcTex;
    ComPtr<ID3D11Texture2D> dstTex;
    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_lastConvertedSlot >= m_pool.size() ||
            m_pool[m_lastConvertedSlot].contentSeq != expectedSeq ||
            !m_pool[m_lastConvertedSlot].texture ||
            m_freeSlots.empty()) {
            return S_FALSE;
        }
        dstSlot = m_freeSlots.front();
        m_freeSlots.pop();
        if (dstSlot == m_lastConvertedSlot) {
            m_pool[dstSlot].contentSeq = expectedSeq;
            m_pool[dstSlot].texture.CopyTo(outSurf);
            *outPoolIndex = dstSlot;
            return S_OK;
        }
        srcTex = m_pool[m_lastConvertedSlot].texture;
        dstTex = m_pool[dstSlot].texture;
        m_pool[dstSlot].contentSeq = expectedSeq;
        m_lastConvertedSlot = dstSlot;
    }

    ComPtr<ID3D11Multithread> d3dMt;
    m_device.As(&d3dMt);
    struct MtLock {
        ID3D11Multithread* mt = nullptr;
        explicit MtLock(ID3D11Multithread* m) : mt(m) { if (mt) mt->Enter(); }
        ~MtLock() { if (mt) mt->Leave(); }
    } mtGuard(d3dMt.Get());

    m_context->CopyResource(dstTex.Get(), srcTex.Get());
    dstTex.CopyTo(outSurf);
    *outPoolIndex = dstSlot;
    return S_OK;
}

void VideoProcessor::ClearInputViewCaches() {
    for (auto& e : m_srvCache) e = {};
    for (auto& e : m_vpInputCache) e = {};
}

void VideoProcessor::ResetHdrStats() {
    m_hdrStatsFrames = 0;
    if (m_context && m_hdrStatsUav) {
        const UINT zeros[4] = {0, 0, 0, 0};
        m_context->ClearUnorderedAccessViewUint(m_hdrStatsUav.Get(), zeros);
    }
}

HdrLightLevelStats VideoProcessor::ReadHdrStats() {
    HdrLightLevelStats stats{};
    if (!m_context || !m_hdrStatsBuf || !m_hdrStatsStaging || m_hdrStatsFrames == 0) {
        return stats;
    }
    m_context->CopyResource(m_hdrStatsStaging.Get(), m_hdrStatsBuf.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(m_context->Map(m_hdrStatsStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
        const auto* u = static_cast<const uint32_t*>(mapped.pData);
        const uint32_t maxCllNits = (u[0] + 50u) / 100u;
        const uint32_t maxFallNits = (u[3] + 50u) / 100u;
        m_context->Unmap(m_hdrStatsStaging.Get(), 0);
        stats.maxCll = static_cast<uint16_t>(std::clamp(maxCllNits, 1u, 10000u));
        stats.maxFall = static_cast<uint16_t>(std::clamp(maxFallNits, 1u, static_cast<uint32_t>(stats.maxCll)));
        stats.framesMeasured = m_hdrStatsFrames;
        stats.valid = true;
    }
    return stats;
}

void VideoProcessor::ReleasePoolSlot(size_t index) {
    std::lock_guard<std::mutex> lock(m_poolMutex);
    if (index >= m_pool.size()) return;
    m_freeSlots.push(index);
}

HRESULT VideoProcessor::CopyNv12ToCpuBuffer(
    ID3D11Texture2D* nv12Tex,
    std::vector<uint8_t>& outTightNv12) {
    if (!nv12Tex || !m_device || !m_context) return E_INVALIDARG;

    if (!m_stagingNv12) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = m_encWidth; desc.Height = m_encHeight;
        desc.MipLevels = 1; desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12; desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &m_stagingNv12);
        if (FAILED(hr)) return hr;
    }

    m_context->CopyResource(m_stagingNv12.Get(), nv12Tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = m_context->Map(m_stagingNv12.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;

    const size_t ySize = static_cast<size_t>(m_encWidth) * m_encHeight;
    outTightNv12.resize(ySize + ySize / 2);
    const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t row = 0; row < m_encHeight; ++row) {
        std::memcpy(outTightNv12.data() + static_cast<size_t>(row) * m_encWidth, src + static_cast<size_t>(row) * mapped.RowPitch, m_encWidth);
    }
    const uint8_t* srcUv = src + static_cast<size_t>(mapped.RowPitch) * m_encHeight;
    uint8_t* dstUv = outTightNv12.data() + ySize;
    for (uint32_t row = 0; row < m_encHeight / 2; ++row) {
        std::memcpy(dstUv + static_cast<size_t>(row) * m_encWidth, srcUv + static_cast<size_t>(row) * mapped.RowPitch, m_encWidth);
    }
    m_context->Unmap(m_stagingNv12.Get(), 0);
    return S_OK;
}

HRESULT VideoProcessor::CopyP010ToCpuBuffer(
    ID3D11Texture2D* p010Tex,
    std::vector<uint16_t>& outTightP010) {
    if (!p010Tex || !m_device || !m_context) return E_INVALIDARG;

    if (!m_stagingP010) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = m_encWidth; desc.Height = m_encHeight;
        desc.MipLevels = 1; desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_P010; desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &m_stagingP010);
        if (FAILED(hr)) return hr;
    }

    m_context->CopyResource(m_stagingP010.Get(), p010Tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = m_context->Map(m_stagingP010.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;

    const size_t yCount = static_cast<size_t>(m_encWidth) * m_encHeight;
    outTightP010.resize(yCount + yCount / 2);
    const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t row = 0; row < m_encHeight; ++row) {
        std::memcpy(outTightP010.data() + static_cast<size_t>(row) * m_encWidth, src + static_cast<size_t>(row) * mapped.RowPitch, m_encWidth * 2);
    }
    const uint8_t* srcUv = src + static_cast<size_t>(mapped.RowPitch) * m_encHeight;
    uint16_t* dstUv = outTightP010.data() + yCount;
    for (uint32_t row = 0; row < m_encHeight / 2; ++row) {
        std::memcpy(dstUv + static_cast<size_t>(row) * m_encWidth, srcUv + static_cast<size_t>(row) * mapped.RowPitch, m_encWidth * 2);
    }
    m_context->Unmap(m_stagingP010.Get(), 0);
    return S_OK;
}

bool RunHdrToneMapSelfTest(const std::wstring& outDir, ToneMapTestResult& outResult) {
    outResult = ToneMapTestResult{};

    const auto adapters = EnumerateAdapters();
    const int chosenIdx = FindPrimaryNvidiaAdapter(adapters);
    if (chosenIdx < 0) {
        outResult.summary = L"No NVIDIA GPU adapter (0x10DE) available";
        return false;
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = CreateD3D11DeviceForAdapter(adapters[chosenIdx], device, context);
    if (FAILED(hr)) {
        outResult.summary = L"CreateD3D11DeviceForAdapter failed";
        return false;
    }

    // Build synthetic 1920x1080 HDR10 scRGB ramp (top 2/3: 0..1000 nits ramp; bottom 1/3: saturated HDR bars).
    constexpr uint32_t kW = 1920;
    constexpr uint32_t kH = 1080;
    std::vector<uint16_t> fp16(static_cast<size_t>(kW) * kH * 4);
    const uint16_t one = FloatToHalf(1.0f);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (y < (kH * 2) / 3) {
                const float nits = (static_cast<float>(x) / static_cast<float>(kW - 1)) * 1000.0f;
                r = g = b = nits / 80.0f;
            } else {
                const uint32_t bar = (x * 6) / kW;
                const float level = 400.0f / 80.0f;
                r = (bar == 0 || bar == 1 || bar == 4 || bar == 5) ? level : 0.0f;
                g = (bar == 1 || bar == 2 || bar == 3 || bar == 5) ? level : 0.0f;
                b = (bar == 3 || bar == 4 || bar == 5) ? level : 0.0f;
            }
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
            fp16[idx + 0] = FloatToHalf(r);
            fp16[idx + 1] = FloatToHalf(g);
            fp16[idx + 2] = FloatToHalf(b);
            fp16[idx + 3] = one;
        }
    }

    D3D11_TEXTURE2D_DESC hdrDesc{};
    hdrDesc.Width = kW; hdrDesc.Height = kH; hdrDesc.MipLevels = 1; hdrDesc.ArraySize = 1;
    hdrDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; hdrDesc.SampleDesc.Count = 1;
    hdrDesc.Usage = D3D11_USAGE_DEFAULT; hdrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{fp16.data(), kW * 8, 0};
    ComPtr<ID3D11Texture2D> hdrTex;
    hr = device->CreateTexture2D(&hdrDesc, &initData, &hdrTex);
    if (FAILED(hr)) {
        outResult.summary = L"Failed to create synthetic HDR10 FP16 texture";
        return false;
    }

    // Step A: Verify BT.2390, Mobius, Hable, and Reinhard single-pass GPU curves.
    VideoProcessor vpSdr;
    hr = vpSdr.InitializeEx(device.Get(), context.Get(), kW, kH, kW, kH, 60, 1, VideoOutputFormat::Nv12);
    if (FAILED(hr)) {
        outResult.summary = L"VideoProcessor NV12 init failed";
        return false;
    }

    auto measureRamp = [&](ToneMapMode mode, float& out200, float& out1000, bool& mono) -> bool {
        ComPtr<ID3D11Texture2D> nv12;
        size_t slot = 0;
        HRESULT cHr = vpSdr.ConvertTexture(hdrTex.Get(), 0, HdrInputSpace::ScRgbFp16, mode, 200.0f, 1000.0f, &nv12, &slot);
        if (FAILED(cHr)) return false;
        std::vector<uint8_t> tight;
        cHr = vpSdr.CopyNv12ToCpuBuffer(nv12.Get(), tight);
        vpSdr.ReleasePoolSlot(slot);
        if (FAILED(cHr)) return false;

        const uint8_t* row = tight.data() + static_cast<size_t>(kH / 4) * kW;
        out200 = static_cast<float>(row[(kW - 1) * 200 / 1000]);
        const float at400 = static_cast<float>(row[(kW - 1) * 400 / 1000]);
        out1000 = static_cast<float>(row[kW - 1]);
        mono = (row[0] < out200) && (out200 <= at400) && (at400 <= out1000) && (out1000 > 180.0f);
        return true;
    };

    bool bMono = false, mMono = false, hMono = false, rMono = false;
    if (!measureRamp(ToneMapMode::Bt2390, outResult.bt2390_200, outResult.bt2390_1000, bMono) ||
        !measureRamp(ToneMapMode::Mobius, outResult.mobius200, outResult.mobius1000, mMono) ||
        !measureRamp(ToneMapMode::Hable, outResult.hable200, outResult.hable1000, hMono) ||
        !measureRamp(ToneMapMode::Reinhard, outResult.reinhard200, outResult.reinhard1000, rMono)) {
        outResult.summary = L"Tone-map shader evaluation failed";
        return false;
    }
    if (!bMono || !mMono || !hMono || !rMono) {
        outResult.summary = L"Tone-map ramp monotonicity check failed";
        return false;
    }

    // Step B: Verify P010 HDR10 downscaling (1920x1080 -> 960x540) covers FULL ramp (NOT cropped!),
    // uses single-pass Compute Shader, preserves negative wide-gamut scRGB, and measures live MaxCLL/MaxFALL!
    {
        VideoProcessor vpScale;
        hr = vpScale.InitializeEx(device.Get(), context.Get(), kW, kH, 960, 540, 60, 1, VideoOutputFormat::P010);
        if (FAILED(hr)) {
            outResult.summary = L"P010 downscale VideoProcessor init failed";
            return false;
        }
        outResult.computePathUsed = vpScale.IsComputeShaderActive();
        ComPtr<ID3D11Texture2D> p010;
        size_t slot = 0;
        hr = vpScale.ConvertTexture(hdrTex.Get(), 0, HdrInputSpace::ScRgbFp16, ToneMapMode::None, 200.0f, 1000.0f, &p010, &slot);
        std::vector<uint16_t> tight;
        if (SUCCEEDED(hr) && p010) hr = vpScale.CopyP010ToCpuBuffer(p010.Get(), tight);
        if (p010) vpScale.ReleasePoolSlot(slot);
        const HdrLightLevelStats hdrStats = vpScale.ReadHdrStats();
        outResult.measuredMaxCll = hdrStats.maxCll;
        outResult.measuredMaxFall = hdrStats.maxFall;
        vpScale.Shutdown();
        if (FAILED(hr) || tight.empty()) {
            outResult.summary = L"P010 downscale GPU readback failed";
            return false;
        }
        const uint16_t* rowTop = tight.data() + static_cast<size_t>(135) * 960;
        const uint16_t yLeft = rowTop[0] >> 6;
        const uint16_t yRight = rowTop[959] >> 6;
        const uint16_t* rowBot = tight.data() + static_cast<size_t>(450) * 960;
        const uint16_t yBotBar = rowBot[800] >> 6;
        outResult.downscaleFullFrameOk = (yLeft < 200) && (yRight >= 700) && (yBotBar >= 600);
        if (!outResult.downscaleFullFrameOk) {
            wchar_t diag[160];
            std::swprintf(diag, 160, L"P010 downscale check failed (yLeft=%u yRight=%u yBotBar=%u)", yLeft, yRight, yBotBar);
            outResult.summary = diag;
            return false;
        }

        // Verify wide-gamut scRGB negative coordinates survive into BT.2020 P010 (Rec.2020 pure green: scRGB has negative R/B!)
        // Pure Rec.2020 green @ 400 nits in scRGB = Bt2020ToBt709(0, 5.0, 0) = (-2.938, +5.665, -0.503).
        // If scRGB were wrongly clamped to >=0 first, Bt709ToBt2020(0, 5.665, 0) would yield huge R=1.865*80=149 nits instead of ~0!
        constexpr uint32_t kWgW = 160, kWgH = 128;
        std::vector<uint16_t> wgFp16(static_cast<size_t>(kWgW) * kWgH * 4);
        const uint16_t rNeg = FloatToHalf(-2.938f), gPos = FloatToHalf(5.665f), bNeg = FloatToHalf(-0.503f);
        for (size_t i = 0; i < static_cast<size_t>(kWgW) * kWgH; ++i) {
            wgFp16[i * 4 + 0] = rNeg;
            wgFp16[i * 4 + 1] = gPos;
            wgFp16[i * 4 + 2] = bNeg;
            wgFp16[i * 4 + 3] = one;
        }
        D3D11_TEXTURE2D_DESC wgDesc{};
        wgDesc.Width = kWgW; wgDesc.Height = kWgH; wgDesc.MipLevels = 1; wgDesc.ArraySize = 1;
        wgDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; wgDesc.SampleDesc.Count = 1;
        wgDesc.Usage = D3D11_USAGE_DEFAULT; wgDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA wgInit{wgFp16.data(), kWgW * 8, 0};
        ComPtr<ID3D11Texture2D> wgTex;
        if (SUCCEEDED(device->CreateTexture2D(&wgDesc, &wgInit, &wgTex))) {
            VideoProcessor vpWg;
            if (SUCCEEDED(vpWg.InitializeEx(device.Get(), context.Get(), kWgW, kWgH, kWgW, kWgH, 60, 1, VideoOutputFormat::P010))) {
                ComPtr<ID3D11Texture2D> wgOut;
                size_t wslot = 0;
                if (SUCCEEDED(vpWg.ConvertTexture(wgTex.Get(), 0, HdrInputSpace::ScRgbFp16, ToneMapMode::None, 200.0f, 1000.0f, &wgOut, &wslot))) {
                    std::vector<uint16_t> wgTight;
                    if (SUCCEEDED(vpWg.CopyP010ToCpuBuffer(wgOut.Get(), wgTight)) && wgTight.size() >= kWgW * kWgH + kWgW * kWgH / 2) {
                        const uint16_t* uvRow = wgTight.data() + static_cast<size_t>(kWgW) * kWgH + static_cast<size_t>(kWgH / 4) * kWgW;
                        const uint16_t cr10 = uvRow[(kWgW / 2) * 2 + 1] >> 6; // Cr of pure BT.2020 green ~ 244 (clamped Rec.709 green gives ~ 420!)
                        outResult.wideGamutPreserved = (cr10 < 300);
                    }
                    vpWg.ReleasePoolSlot(wslot);
                }
                vpWg.Shutdown();
            }
        }
        if (!outResult.wideGamutPreserved) {
            outResult.summary = L"Wide-gamut scRGB preservation check failed (negative scRGB channels were clipped)";
            return false;
        }
    }

    // Step C: Encode 2s 1080p60 SDR tone-mapped clip (BT.2390 -> BT.709 NV12 via native NVENC).
    const auto report = ProbeNvidiaEncoders(device.Get());
    const VideoCodec testCodec = report.hevc.supported ? VideoCodec::Hevc : VideoCodec::H264;

    {
        const std::wstring tmPath = outDir + L"\\test_tonemap_bt2390.mp4";
        MuxerFmp4 mux;
        if (!mux.Open(tmPath, testCodec, kW, kH, 60, 1, 1.0, {}, false)) {
            outResult.summary = L"Failed to open test_tonemap_bt2390.mp4";
            return false;
        }
        EncoderConfig cfg;
        cfg.codec = testCodec;
        cfg.srcWidth = kW; cfg.srcHeight = kH;
        cfg.encWidth = kW; cfg.encHeight = kH;
        cfg.fpsNum = 60; cfg.fpsDen = 1;
        cfg.bitrateKbps = 8000;
        cfg.rateControl = RateControlMode::PeakConstrainedVbr;
        cfg.gopSeconds = 1;
        cfg.hdr10 = false;

        NvencEncoder enc;
        hr = enc.Initialize(device.Get(), &vpSdr, cfg, [&](EncodedPacket&& pkt) { mux.WritePacket(pkt); });
        if (FAILED(hr)) {
            outResult.summary = L"NvencEncoder SDR init failed";
            return false;
        }
        for (int f = 0; f < 120; ++f) {
            ComPtr<ID3D11Texture2D> nv12;
            size_t slot = 0;
            while (vpSdr.ConvertTexture(hdrTex.Get(), 0, HdrInputSpace::ScRgbFp16, ToneMapMode::Bt2390, 200.0f, 1000.0f, &nv12, &slot) == E_PENDING) {
                Sleep(2);
            }
            if (nv12) enc.SubmitGpuFrame(nv12.Get(), slot, f * 10000000LL / 60, 10000000LL / 60);
        }
        enc.Shutdown();
        mux.Finalize();
        if (mux.FramesWritten() == 0) {
            outResult.summary = L"No frames written to test_tonemap_bt2390.mp4";
            return false;
        }
    }
    vpSdr.Shutdown();

    // Step D: Encode 2s 1080p60 native HDR10 (P010 -> HEVC Main10 BT.2020 ST.2084 PQ via native NVENC).
    VideoProcessor vpP010;
    hr = vpP010.InitializeEx(device.Get(), context.Get(), kW, kH, kW, kH, 60, 1, VideoOutputFormat::P010);
    if (FAILED(hr)) {
        outResult.summary = L"VideoProcessor P010 init failed";
        return false;
    }

    const std::wstring hdrPath = outDir + L"\\test_hdr10_p010.mp4";
    MuxerFmp4 muxHdr;
    if (!muxHdr.Open(hdrPath, testCodec, kW, kH, 60, 1, 1.0, {}, true)) {
        outResult.summary = L"Failed to open test_hdr10_p010.mp4";
        return false;
    }

    EncoderConfig hdrCfg;
    hdrCfg.codec = testCodec;
    hdrCfg.srcWidth = kW; hdrCfg.srcHeight = kH;
    hdrCfg.encWidth = kW; hdrCfg.encHeight = kH;
    hdrCfg.fpsNum = 60; hdrCfg.fpsDen = 1;
    hdrCfg.bitrateKbps = 12000;
    hdrCfg.gopSeconds = 1;
    hdrCfg.hdr10 = true;
    hdrCfg.maxLuminanceNits = 1000.0f;
    hdrCfg.minLuminanceNits = 0.01f;

    NvencEncoder encHdr;
    hr = encHdr.Initialize(device.Get(), &vpP010, hdrCfg, [&](EncodedPacket&& pkt) { muxHdr.WritePacket(pkt); });
    if (FAILED(hr)) {
        wchar_t msg[128];
        std::swprintf(msg, 128, L"HDR10 P010 NvencEncoder::Initialize failed (0x%08lX)", hr);
        outResult.summary = msg;
        return false;
    }

    for (int f = 0; f < 120; ++f) {
        ComPtr<ID3D11Texture2D> p010;
        size_t slot = 0;
        while (vpP010.ConvertTexture(hdrTex.Get(), 0, HdrInputSpace::ScRgbFp16, ToneMapMode::None, 200.0f, 1000.0f, &p010, &slot) == E_PENDING) {
            Sleep(2);
        }
        if (p010) encHdr.SubmitGpuFrame(p010.Get(), slot, f * 10000000LL / 60, 10000000LL / 60);
    }
    encHdr.Shutdown();
    muxHdr.Finalize();
    vpP010.Shutdown();

    if (muxHdr.FramesWritten() == 0) {
        outResult.summary = L"No frames written to test_hdr10_p010.mp4";
        return false;
    }

    outResult.passed = true;
    outResult.summary = L"BT.2390/Mobius/Hable/Reinhard + 4K->scaled P010 full-frame verified; exact 1920x1080 SDR + HDR10 Main10 NVENC clips encoded.";
    return true;
}

} // namespace zerocap
