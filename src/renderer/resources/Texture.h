#pragma once
#include <d3d12.h>
#include <cstdint>
#include <stdexcept>
#include <wrl.h>
#include <memory>
#include "EmissiveSamplingImage.h"
using Microsoft::WRL::ComPtr;
namespace opacity
{
struct AlphaSource;
}

struct Texture
{
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    UINT width = 0, height = 0;
    UINT mipLevels = 1;
    UINT arraySize = 1;          // Slice count, a multiple of six for cubes.
    uint64_t contentVersion = 0; // Managed writes invalidate alpha-caster shadow caches.
    // Valid when every texel in every uploaded material mip has the same RGBA8 value.
    uint64_t uniformTexelVersion = UINT64_MAX;
    uint32_t uniformTexel = 0;
    std::shared_ptr<const EmissiveSamplingImage> emissiveSampling;
    uint64_t emissiveSamplingVersion = 0;
    std::shared_ptr<const opacity::AlphaSource> opacityAlpha;
    uint64_t opacityAlphaVersion = 0;
    bool arrayView = false; // Use an array SRV even with one slice.
    bool cube = false;
    int srv = -1;
    int uav = -1;
    int rtv = -1;
    int dsv = -1;

    void TransitionTo(ID3D12GraphicsCommandList *cl, D3D12_RESOURCE_STATES next)
    {
        if (state == next)
            return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = state;
        b.Transition.StateAfter = next;
        cl->ResourceBarrier(1, &b);
        state = next;
    }

    void Reset(ComPtr<ID3D12Resource> newRes, D3D12_RESOURCE_STATES s)
    {
        res = newRes;
        state = s;
        uniformTexelVersion = UINT64_MAX;
        emissiveSampling.reset();
        opacityAlpha.reset();
    }
};

// Device and GpuResources must construct identical SRVs and full-array DSVs.
inline void ValidateTextureArraySize(UINT arraySize)
{
    if (!arraySize || arraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)
        throw std::runtime_error("Invalid texture array size");
}

inline void ValidateCubeFaces(UINT arraySize)
{
    if (arraySize % 6)
        throw std::runtime_error("Cubemap array size must be a multiple of 6");
}

inline D3D12_SHADER_RESOURCE_VIEW_DESC TextureSrvDesc(const Texture &texture, DXGI_FORMAT format, UINT mips)
{
    ValidateTextureArraySize(texture.arraySize);
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : format;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (texture.cube)
    {
        ValidateCubeFaces(texture.arraySize);
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        d.TextureCubeArray.MostDetailedMip = 0;
        d.TextureCubeArray.MipLevels = mips;
        d.TextureCubeArray.First2DArrayFace = 0;
        d.TextureCubeArray.NumCubes = texture.arraySize / 6;
    }
    else if (texture.arraySize > 1 || texture.arrayView)
    {
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MostDetailedMip = 0;
        d.Texture2DArray.MipLevels = mips;
        d.Texture2DArray.FirstArraySlice = 0;
        d.Texture2DArray.ArraySize = texture.arraySize;
        d.Texture2DArray.PlaneSlice = 0;
    }
    else
    {
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MostDetailedMip = 0;
        d.Texture2D.MipLevels = mips;
        d.Texture2D.PlaneSlice = 0;
    }
    return d;
}

inline D3D12_DEPTH_STENCIL_VIEW_DESC TextureDsvDesc(DXGI_FORMAT format, UINT arraySize)
{
    ValidateTextureArraySize(arraySize);
    D3D12_DEPTH_STENCIL_VIEW_DESC d = {};
    d.Format = format;
    if (arraySize > 1)
    {
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice = 0;
        d.Texture2DArray.FirstArraySlice = 0;
        d.Texture2DArray.ArraySize = arraySize;
    }
    else
    {
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
    }
    return d;
}

// D3D12 floors each mip dimension. Partition all source texels between destinations
// to retain the last row and column for odd sizes. MASK coverage correction affects
// only alpha below mip zero.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace TextureMipChain
{

enum class Filter
{
    SrgbRgb, // Filter base color in linear light, storing RGB as sRGB.
    Linear,  // Unencoded data such as metallic and roughness.
    BoxTruncate = 3,
    Normal = 2, // Average tangent-space normal vectors and renormalize.
};

inline uint32_t MipDim(uint32_t base, uint32_t mip)
{
    const uint32_t v = base >> mip;
    return v ? v : 1u;
}

inline uint32_t ComputeMipLevels(uint32_t w, uint32_t h)
{
    uint32_t levels = 1;
    uint32_t mw = w ? w : 1u;
    uint32_t mh = h ? h : 1u;
    while (mw > 1u || mh > 1u)
    {
        mw = (mw > 1u) ? (mw >> 1) : 1u;
        mh = (mh > 1u) ? (mh >> 1) : 1u;
        ++levels;
    }
    return levels;
}

// Use the piecewise sRGB transfer function.
inline float SrgbToLinearFloat(float s)
{
    return (s <= 0.04045f) ? (s / 12.92f) : powf((s + 0.055f) / 1.055f, 2.4f);
}
inline float LinearToSrgbFloat(float l)
{
    return (l <= 0.0031308f) ? (l * 12.92f) : (1.055f * powf(l, 1.0f / 2.4f) - 0.055f);
}

inline const float *SrgbDecodeTable()
{
    static float table[256];
    static bool ready = false;
    if (!ready)
    {
        for (int i = 0; i < 256; ++i)
            table[i] = SrgbToLinearFloat((float)i / 255.0f);
        ready = true;
    }
    return table;
}
// Interpolate 4096 intervals before quantizing to eight bits.
inline const float *SrgbEncodeTable()
{
    static constexpr int kSize = 4096;
    static float table[kSize + 1];
    static bool ready = false;
    if (!ready)
    {
        for (int i = 0; i <= kSize; ++i)
            table[i] = LinearToSrgbFloat((float)i / (float)kSize);
        ready = true;
    }
    return table;
}
inline uint8_t LinearToSrgb8(float lin)
{
    const float *table = SrgbEncodeTable();
    constexpr int kSize = 4096;
    const float c = (lin < 0.0f) ? 0.0f : ((lin > 1.0f) ? 1.0f : lin);
    const float f = c * (float)kSize;
    const int i0 = (int)f;
    const int i1 = (i0 < kSize) ? (i0 + 1) : kSize;
    const float t = f - (float)i0;
    const float s = table[i0] + (table[i1] - table[i0]) * t;
    const int v = (int)std::lround(s * 255.0f);
    return (uint8_t)(std::min)(255, (std::max)(0, v));
}
inline uint8_t Srgb8ToLinear8RoundTrip(uint8_t c)
{
    return LinearToSrgb8(SrgbDecodeTable()[c]);
}

// The caller supplies each destination extent as max(1, source / 2).
inline void DownsampleLevel(const uint8_t *src, uint32_t srcW, uint32_t srcH, uint8_t *dst, uint32_t dstW,
                            uint32_t dstH, Filter filter)
{
    const float *decode = (filter == Filter::SrgbRgb) ? SrgbDecodeTable() : nullptr;
    for (uint32_t y = 0; y < dstH; ++y)
    {
        uint32_t sy0 = (uint32_t)(((uint64_t)y * srcH) / dstH);
        uint32_t sy1 = (uint32_t)(((uint64_t)(y + 1) * srcH) / dstH);
        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        if (sy1 > srcH)
            sy1 = srcH;
        for (uint32_t x = 0; x < dstW; ++x)
        {
            uint32_t sx0 = (uint32_t)(((uint64_t)x * srcW) / dstW);
            uint32_t sx1 = (uint32_t)(((uint64_t)(x + 1) * srcW) / dstW);
            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            if (sx1 > srcW)
                sx1 = srcW;
            const uint32_t count = (sx1 - sx0) * (sy1 - sy0);
            const size_t di = ((size_t)y * dstW + x) * 4;

            if (filter == Filter::SrgbRgb)
            {
                float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                for (uint32_t sy = sy0; sy < sy1; ++sy)
                {
                    const uint8_t *row = src + ((size_t)sy * srcW) * 4;
                    for (uint32_t sx = sx0; sx < sx1; ++sx)
                    {
                        const uint8_t *p = row + (size_t)sx * 4;
                        r += decode[p[0]];
                        g += decode[p[1]];
                        b += decode[p[2]];
                        a += (float)p[3];
                    }
                }
                const float inv = 1.0f / (float)count;
                dst[di + 0] = LinearToSrgb8(r * inv);
                dst[di + 1] = LinearToSrgb8(g * inv);
                dst[di + 2] = LinearToSrgb8(b * inv);
                dst[di + 3] = (uint8_t)(std::min)(255, (int)std::lround(a * inv));
            }
            else if (filter == Filter::Linear)
            {
                uint32_t r = 0, g = 0, b = 0, a = 0;
                for (uint32_t sy = sy0; sy < sy1; ++sy)
                {
                    const uint8_t *row = src + ((size_t)sy * srcW) * 4;
                    for (uint32_t sx = sx0; sx < sx1; ++sx)
                    {
                        const uint8_t *p = row + (size_t)sx * 4;
                        r += p[0];
                        g += p[1];
                        b += p[2];
                        a += p[3];
                    }
                }
                const uint32_t half = count / 2u;
                dst[di + 0] = (uint8_t)((r + half) / count);
                dst[di + 1] = (uint8_t)((g + half) / count);
                dst[di + 2] = (uint8_t)((b + half) / count);
                dst[di + 3] = (uint8_t)((a + half) / count);
            }
            else
            { // Normal
                float nx = 0.0f, ny = 0.0f, nz = 0.0f, a = 0.0f;
                for (uint32_t sy = sy0; sy < sy1; ++sy)
                {
                    const uint8_t *row = src + ((size_t)sy * srcW) * 4;
                    for (uint32_t sx = sx0; sx < sx1; ++sx)
                    {
                        const uint8_t *p = row + (size_t)sx * 4;
                        nx += (float)p[0] / 127.5f - 1.0f;
                        ny += (float)p[1] / 127.5f - 1.0f;
                        nz += (float)p[2] / 127.5f - 1.0f;
                        a += (float)p[3];
                    }
                }
                const float inv = 1.0f / (float)count;
                float vx = nx * inv, vy = ny * inv, vz = nz * inv;
                // Opposite normals can leave an 8-bit quantization bias of about 0.004 per axis.
                // Below length 0.01 use tangent-space +Z to avoid normalizing that noise.
                const float len2 = vx * vx + vy * vy + vz * vz;
                if (len2 < 1e-4f)
                {
                    vx = 0.0f;
                    vy = 0.0f;
                    vz = 1.0f;
                }
                else
                {
                    const float invLen = 1.0f / sqrtf(len2);
                    vx *= invLen;
                    vy *= invLen;
                    vz *= invLen;
                }
                const float enc[3] = {vx * 0.5f + 0.5f, vy * 0.5f + 0.5f, vz * 0.5f + 0.5f};
                for (int c = 0; c < 3; ++c)
                {
                    const float cc = (enc[c] < 0.0f) ? 0.0f : ((enc[c] > 1.0f) ? 1.0f : enc[c]);
                    dst[di + c] = (uint8_t)(std::min)(255, (int)std::lround(cc * 255.0f));
                }
                dst[di + 3] = (uint8_t)(std::min)(255, (int)std::lround(a * inv));
            }
        }
    }
}

// Deterministic 4x4 samples per bilinear cell (WRAP, as used by the material samplers).
// Count filtered alpha, not just texel centers: the latter can improve a histogram while
// making the actual Sample/SampleGrad silhouette worse. Include RGBA8 quantization/clamping.
inline uint8_t ScaledAlpha(uint8_t a, float scale)
{
    return static_cast<uint8_t>((std::min)(255u, static_cast<unsigned>(a * scale + .5f)));
}
inline double AlphaCoverage(const std::vector<uint8_t> &level, uint32_t w, uint32_t h, float cutoff,
                            float scale = 1.f)
{
    std::array<uint8_t, 256> alpha{};
    for (unsigned a = 0; a < 256; ++a)
        alpha[a] = ScaledAlpha(static_cast<uint8_t>(a), scale);
    uint64_t kept = 0;
    const float threshold = cutoff * 255.f;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint32_t nx = (x + 1) % w, ny = (y + 1) % h;
            const float a = alpha[level[(size_t(y) * w + x) * 4 + 3]];
            const float b = alpha[level[(size_t(y) * w + nx) * 4 + 3]];
            const float c = alpha[level[(size_t(ny) * w + x) * 4 + 3]];
            const float d = alpha[level[(size_t(ny) * w + nx) * 4 + 3]];
            if ((std::min)({a, b, c, d}) >= threshold)
                kept += 16;
            else if ((std::max)({a, b, c, d}) >= threshold)
                for (unsigned sy = 1; sy < 8; sy += 2)
                    for (unsigned sx = 1; sx < 8; sx += 2)
                    {
                        const float u = sx * .125f, v = sy * .125f;
                        kept += (a + (b - a) * u) * (1.f - v) + (c + (d - c) * u) * v >= threshold;
                    }
        }
    return double(kept) / (double(w) * h * 16);
}
inline void PreserveAlphaCoverage(std::vector<uint8_t> &level, uint32_t w, uint32_t h, double target, float cutoff)
{
    float bestScale = 1.f, low = 0.f, high = 255.f;
    double bestError = std::abs(AlphaCoverage(level, w, h, cutoff, bestScale) - target);
    for (unsigned i = 0; i < 24 && bestError > 0; ++i)
    {
        const float scale = (low + high) * .5f;
        const double value = AlphaCoverage(level, w, h, cutoff, scale), error = std::abs(value - target);
        if (error < bestError || (error == bestError && std::abs(scale - 1.f) < std::abs(bestScale - 1.f)))
        {
            bestError = error;
            bestScale = scale;
        }
        if (value < target)
            low = scale;
        else
            high = scale;
    }
    for (size_t i = 3; i < level.size(); i += 4)
        level[i] = ScaledAlpha(level[i], bestScale);
}

// Includes a copy of mip zero. For MASK pass cutoff divided by baseColorFactor.a.
// Negative values disable coverage preservation.
inline void GenerateMipChain(const uint8_t *src, uint32_t w, uint32_t h, Filter filter,
                             std::vector<std::vector<uint8_t>> &out, float alphaCutoff = -1.f)
{
    w = (w ? w : 1u);
    h = (h ? h : 1u);
    const uint32_t levels = ComputeMipLevels(w, h);
    out.clear();
    out.resize(levels);
    out[0].assign(src, src + (size_t)w * h * 4);
    uint32_t sw = w, sh = h;
    for (uint32_t m = 1; m < levels; ++m)
    {
        const uint32_t dw = (sw > 1u) ? (sw >> 1) : 1u;
        const uint32_t dh = (sh > 1u) ? (sh >> 1) : 1u;
        out[m].assign((size_t)dw * dh * 4, 0);
        if (filter == Filter::BoxTruncate)
        {
            for (uint32_t y = 0; y < dh; ++y)
                for (uint32_t x = 0; x < dw; ++x)
                    for (uint32_t c = 0; c < 4; ++c)
                    {
                        uint32_t sum = 0;
                        for (uint32_t oy = 0; oy < 2; ++oy)
                            for (uint32_t ox = 0; ox < 2; ++ox)
                                sum +=
                                    out[m - 1]
                                       [(((std::min)(sh - 1, y * 2 + oy)) * sw + (std::min)(sw - 1, x * 2 + ox)) *
                                            4 +
                                        c];
                        out[m][(y * dw + x) * 4 + c] = uint8_t(sum / 4);
                    }
        }
        else
            DownsampleLevel(out[m - 1].data(), sw, sh, out[m].data(), dw, dh, filter);
        sw = dw;
        sh = dh;
    }
    if (alphaCutoff > 0.f && alphaCutoff <= 1.f && (filter == Filter::SrgbRgb || filter == Filter::Linear))
    {
        const double target = AlphaCoverage(out[0], w, h, alphaCutoff);
        for (uint32_t m = 1; m < levels; ++m)
            PreserveAlphaCoverage(out[m], MipDim(w, m), MipDim(h, m), target, alphaCutoff);
    }
}

} // namespace TextureMipChain
