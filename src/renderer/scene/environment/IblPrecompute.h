#pragma once
// Match EnvUV in the shaders. Polar angle is pi*v from +Y, azimuth is 2*pi*(u-0.5)
// from +X towards +Z. Weight each texel by sin(theta) dtheta dphi.
// SH stores cosine-convolved irradiance. Apply 1/pi once in the diffuse BRDF.
// Specular uses prefiltered radiance times (F0*A + B) from the split-sum LUT.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace IblPrecompute
{

constexpr int kShCoeffCount = 9;      // L2 (l = 0..2).
constexpr int kPrefilterMipCount = 8; // Roughness maps linearly across mip levels.
constexpr int kPrefilterWidth = 512;
constexpr int kPrefilterHeight = 256;
constexpr int kPrefilterSourceMip = 1; // Source environment mip at the prefilter base resolution.
constexpr int kBrdfLutSize = 128;
// HDR probes showed 20-30% outliers with 1024 samples. Using 4096 reduces
// quadrature noise without changing the target integral or runtime texture cost.
constexpr int kPrefilterSamples = 4096;
constexpr int kBrdfLutSamples = 1024;
constexpr int kValidationSamples = 16384; // Independent higher-sample reference.

constexpr float kPi = 3.14159265358979323846f;

// Cosine kernel by band (Ramamoorthi and Hanrahan).
inline float CosineKernel(int l)
{
    if (l == 0)
        return kPi;
    if (l == 1)
        return 2.0f * kPi / 3.0f;
    return kPi / 4.0f;
}

inline float RadicalInverseVdC(uint32_t bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10f; // / 2^32
}
inline void Hammersley(uint32_t i, uint32_t n, float &x, float &y)
{
    x = (float)i / (float)n;
    y = RadicalInverseVdC(i);
}

inline void SphereDir(int x, int y, int w, int h, float out[3])
{
    const float theta = ((float)y + 0.5f) / (float)h * kPi;
    const float phi = (((float)x + 0.5f) / (float)w - 0.5f) * (2.0f * kPi);
    const float st = sinf(theta);
    out[0] = st * cosf(phi);
    out[1] = cosf(theta);
    out[2] = st * sinf(phi);
}
inline void DirectionToUV(const float d[3], float &u, float &v)
{
    u = atan2f(d[2], d[0]) / (2.0f * kPi) + 0.5f;
    v = acosf((std::max)(-1.0f, (std::min)(1.0f, d[1]))) / kPi;
}
// Wrap longitude and clamp latitude.
inline void SampleEquirectRGBA(const float *rgba, int w, int h, const float d[3], float out[3])
{
    float u, v;
    DirectionToUV(d, u, v);
    const float fx = u * (float)w - 0.5f;
    const float fy = v * (float)h - 0.5f;
    const int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    auto fetch = [&](int xx, int yy, float o[3])
    {
        xx = ((xx % w) + w) % w;
        yy = (std::max)(0, (std::min)(h - 1, yy));
        const float *p = rgba + ((size_t)yy * (size_t)w + (size_t)xx) * 4;
        o[0] = p[0];
        o[1] = p[1];
        o[2] = p[2];
    };
    float c00[3], c10[3], c01[3], c11[3];
    fetch(x0, y0, c00);
    fetch(x0 + 1, y0, c10);
    fetch(x0, y0 + 1, c01);
    fetch(x0 + 1, y0 + 1, c11);
    for (int c = 0; c < 3; ++c)
    {
        const float a = c00[c] + (c10[c] - c00[c]) * tx;
        const float b = c01[c] + (c11[c] - c01[c]) * tx;
        out[c] = a + (b - a) * ty;
    }
}

// Keep the real SH order and normalization identical to HLSL.
inline void ShBasis(const float d[3], float y[9])
{
    y[0] = 0.2820947918f;
    y[1] = 0.4886025119f * d[1];
    y[2] = 0.4886025119f * d[2];
    y[3] = 0.4886025119f * d[0];
    y[4] = 1.0925484306f * d[0] * d[1];
    y[5] = 1.0925484306f * d[1] * d[2];
    y[6] = 0.3153915653f * (3.0f * d[2] * d[2] - 1.0f);
    y[7] = 1.0925484306f * d[0] * d[2];
    y[8] = 0.5462742153f * (d[0] * d[0] - d[1] * d[1]);
}
inline int ShBand(int k)
{
    return (k == 0) ? 0 : (k <= 3 ? 1 : 2);
}

// Sample GGX with V = N = +Z and alpha = roughness squared.
inline void ImportanceSampleGGX(float u1, float u2, float alpha, float h[3])
{
    const float phi = 2.0f * kPi * u1;
    const float a2 = alpha * alpha;
    const float cosTheta = sqrtf((std::max)(0.0f, (1.0f - u2) / (1.0f + (a2 - 1.0f) * u2)));
    const float sinTheta = sqrtf((std::max)(0.0f, 1.0f - cosTheta * cosTheta));
    h[0] = sinTheta * cosf(phi);
    h[1] = sinTheta * sinf(phi);
    h[2] = cosTheta;
}
inline void BasisFromDir(const float n[3], float t[3], float b[3])
{
    const float up[3] = {(fabsf(n[2]) < 0.999f) ? 0.0f : 1.0f, 0.0f, (fabsf(n[2]) < 0.999f) ? 1.0f : 0.0f};
    t[0] = up[1] * n[2] - up[2] * n[1];
    t[1] = up[2] * n[0] - up[0] * n[2];
    t[2] = up[0] * n[1] - up[1] * n[0];
    const float tl = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
    if (tl > 1e-8f)
    {
        t[0] /= tl;
        t[1] /= tl;
        t[2] /= tl;
    }
    b[0] = n[1] * t[2] - n[2] * t[1];
    b[1] = n[2] * t[0] - n[0] * t[2];
    b[2] = n[0] * t[1] - n[1] * t[0];
}

struct EnvRadianceData
{
    int w = 0, h = 0;
    std::vector<float> dir;    // Unit directions, three floats per texel.
    std::vector<float> domega; // w*h
    std::vector<float> rgb;    // Sun-removed RGB radiance.
};

inline void BuildEnvRadianceData(const float *rgba, int w, int h, EnvRadianceData &out)
{
    out.w = w;
    out.h = h;
    const size_t count = (size_t)w * (size_t)h;
    out.dir.resize(count * 3);
    out.domega.resize(count);
    out.rgb.resize(count * 3);
    const float dtheta = kPi / (float)h;
    const float dphi = 2.0f * kPi / (float)w;
    for (int y = 0; y < h; ++y)
    {
        const float theta = ((float)y + 0.5f) / (float)h * kPi;
        const float st = sinf(theta);
        const float dw = st * dtheta * dphi;
        for (int x = 0; x < w; ++x)
        {
            const size_t i = (size_t)y * (size_t)w + (size_t)x;
            float d[3];
            SphereDir(x, y, w, h, d);
            out.dir[i * 3 + 0] = d[0];
            out.dir[i * 3 + 1] = d[1];
            out.dir[i * 3 + 2] = d[2];
            out.domega[i] = dw;
            out.rgb[i * 3 + 0] = rgba[i * 4 + 0];
            out.rgb[i * 3 + 1] = rgba[i * 4 + 1];
            out.rgb[i * 3 + 2] = rgba[i * 4 + 2];
        }
    }
}

inline void ComputeShIrradianceCoeffs(const EnvRadianceData &env, float out[9][3])
{
    double acc[9][3] = {};
    const size_t count = (size_t)env.w * (size_t)env.h;
    for (size_t i = 0; i < count; ++i)
    {
        const float *d = &env.dir[i * 3];
        float y[9];
        ShBasis(d, y);
        const double dw = (double)env.domega[i];
        const double r = env.rgb[i * 3 + 0], g = env.rgb[i * 3 + 1], b = env.rgb[i * 3 + 2];
        for (int k = 0; k < 9; ++k)
        {
            const double w = (double)y[k] * dw;
            acc[k][0] += r * w;
            acc[k][1] += g * w;
            acc[k][2] += b * w;
        }
    }
    for (int k = 0; k < 9; ++k)
    {
        const float a = CosineKernel(ShBand(k));
        out[k][0] = (float)acc[k][0] * a;
        out[k][1] = (float)acc[k][1] * a;
        out[k][2] = (float)acc[k][2] * a;
    }
}

// Direct hemisphere integration for validating the SH convolution.

inline void ParallelForRows(int rows, int threads, const std::function<void(int, int)> &fn)
{
    threads = (std::max)(1, (std::min)(threads, rows));
    if (threads == 1)
    {
        fn(0, rows);
        return;
    }
    std::vector<std::thread> ts;
    ts.reserve((size_t)threads);
    for (int t = 0; t < threads; ++t)
    {
        const int begin = rows * t / threads;
        const int end = rows * (t + 1) / threads;
        ts.emplace_back([&fn, begin, end]() { fn(begin, end); });
    }
    for (auto &th : ts)
        th.join();
}
inline int DefaultThreads()
{
    const unsigned hc = std::thread::hardware_concurrency();
    return hc ? (std::max)(1, std::min<int>((int)hc, 16)) : 4;
}

// Use the sun-removed radiance mip as input.
inline std::vector<std::vector<float>> ComputeGGXPrefilter(const float *srcRGBA, int srcW, int srcH,
                                                           int samples = kPrefilterSamples, int threads = 0)
{
    if (threads <= 0)
        threads = DefaultThreads();
    std::vector<std::vector<float>> mips((size_t)kPrefilterMipCount);
    int w = kPrefilterWidth, h = kPrefilterHeight;
    for (int m = 0; m < kPrefilterMipCount; ++m)
    {
        mips[(size_t)m].assign((size_t)w * (size_t)h * 4, 0.0f);
        const float rough = (kPrefilterMipCount > 1) ? (float)m / (float)(kPrefilterMipCount - 1) : 0.0f;
        if (m == 0)
        {
            // Mip zero preserves the source radiance for an ideal mirror.
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    const size_t di = ((size_t)y * (size_t)w + (size_t)x) * 4;
                    if (srcW == w && srcH == h)
                    {
                        for (int c = 0; c < 4; ++c)
                            mips[(size_t)m][di + c] = srcRGBA[di + c];
                    }
                    else
                    {
                        float d[3];
                        SphereDir(x, y, w, h, d);
                        float c3[3];
                        SampleEquirectRGBA(srcRGBA, srcW, srcH, d, c3);
                        mips[(size_t)m][di + 0] = c3[0];
                        mips[(size_t)m][di + 1] = c3[1];
                        mips[(size_t)m][di + 2] = c3[2];
                        mips[(size_t)m][di + 3] = 1.0f;
                    }
                }
            }
        }
        else
        {
            const float alpha = rough * rough;
            ParallelForRows(h, threads,
                            [&](int y0, int y1)
                            {
                                for (int y = y0; y < y1; ++y)
                                {
                                    for (int x = 0; x < w; ++x)
                                    {
                                        float n[3];
                                        SphereDir(x, y, w, h, n);
                                        float t[3], b[3];
                                        BasisFromDir(n, t, b);
                                        double acc[3] = {0.0, 0.0, 0.0};
                                        double wsum = 0.0;
                                        for (int s = 0; s < samples; ++s)
                                        {
                                            float u1, u2;
                                            Hammersley((uint32_t)s, (uint32_t)samples, u1, u2);
                                            float hv[3];
                                            ImportanceSampleGGX(u1, u2, alpha, hv);
                                            const float nhc = (std::max)(hv[2], 0.0f);
                                            const float Hw[3] = {t[0] * hv[0] + b[0] * hv[1] + n[0] * hv[2],
                                                                 t[1] * hv[0] + b[1] * hv[1] + n[1] * hv[2],
                                                                 t[2] * hv[0] + b[2] * hv[1] + n[2] * hv[2]};
                                            const float L[3] = {2.0f * nhc * Hw[0] - n[0],
                                                                2.0f * nhc * Hw[1] - n[1],
                                                                2.0f * nhc * Hw[2] - n[2]};
                                            const float nol = L[0] * n[0] + L[1] * n[1] + L[2] * n[2];
                                            if (nol <= 0.0f)
                                                continue;
                                            float c3[3];
                                            SampleEquirectRGBA(srcRGBA, srcW, srcH, L, c3);
                                            acc[0] += (double)c3[0] * nol;
                                            acc[1] += (double)c3[1] * nol;
                                            acc[2] += (double)c3[2] * nol;
                                            wsum += nol;
                                        }
                                        const float inv = (wsum > 1e-12) ? (float)(1.0 / wsum) : 0.0f;
                                        const size_t di = ((size_t)y * (size_t)w + (size_t)x) * 4;
                                        mips[(size_t)m][di + 0] = (float)acc[0] * inv;
                                        mips[(size_t)m][di + 1] = (float)acc[1] * inv;
                                        mips[(size_t)m][di + 2] = (float)acc[2] * inv;
                                        mips[(size_t)m][di + 3] = 1.0f;
                                    }
                                }
                            });
        }
        w = (std::max)(1, w / 2);
        h = (std::max)(1, h / 2);
    }
    return mips;
}

// High-sample reference at one direction and roughness.

// Use exact Smith-GGX with alpha = roughness squared for the split-sum LUT.
// The direct-light Schlick approximation loses energy at grazing angles.
inline float G1_SmithGGXIbl(float NoX, float alpha)
{
    const float a2 = alpha * alpha;
    const float denom = NoX + sqrtf(a2 + (1.0f - a2) * NoX * NoX);
    return 2.0f * NoX / (std::max)(denom, 1e-6f);
}
inline float G_SmithIbl(float cosNL, float cosNV, float roughness)
{
    const float alpha = roughness * roughness;
    return G1_SmithGGXIbl(cosNV, alpha) * G1_SmithGGXIbl(cosNL, alpha);
}
inline void IntegrateBrdf(float NoV, float rough, int samples, float &outA, float &outB)
{
    const float NoVc = (std::max)(NoV, 1e-4f);
    const float alpha = rough * rough;
    const float vx = sqrtf((std::max)(0.0f, 1.0f - NoVc * NoVc));
    double aSum = 0.0, bSum = 0.0;
    for (int s = 0; s < samples; ++s)
    {
        float u1, u2;
        Hammersley((uint32_t)s, (uint32_t)samples, u1, u2);
        float hv[3];
        ImportanceSampleGGX(u1, u2, alpha, hv);
        const float voh = vx * hv[0] + NoVc * hv[2];
        const float L[3] = {2.0f * voh * hv[0] - vx, 2.0f * voh * hv[1], 2.0f * voh * hv[2] - NoVc};
        const float NoL = L[2];
        if (NoL <= 0.0f)
            continue;
        const float NoH = (std::max)(hv[2], 1e-6f);
        const float G = G_SmithIbl(NoL, NoVc, rough);
        const float GVis = G * (std::max)(voh, 0.0f) / (NoH * NoVc);
        const float Fc = powf(1.0f - (std::max)(voh, 0.0f), 5.0f);
        aSum += (double)((1.0f - Fc) * GVis);
        bSum += (double)(Fc * GVis);
    }
    outA = (float)(aSum / (double)samples);
    outB = (float)(bSum / (double)samples);
}
inline std::vector<float> ComputeBrdfLut(int size = kBrdfLutSize, int samples = kBrdfLutSamples, int threads = 0)
{
    if (threads <= 0)
        threads = DefaultThreads();
    std::vector<float> lut((size_t)size * (size_t)size * 2, 0.0f);
    ParallelForRows(size, threads,
                    [&](int y0, int y1)
                    {
                        for (int y = y0; y < y1; ++y)
                        {
                            const float rough = ((float)y + 0.5f) / (float)size;
                            for (int x = 0; x < size; ++x)
                            {
                                const float NoV = ((float)x + 0.5f) / (float)size;
                                float A, B;
                                IntegrateBrdf(NoV, rough, samples, A, B);
                                lut[((size_t)y * (size_t)size + (size_t)x) * 2 + 0] = A;
                                lut[((size_t)y * (size_t)size + (size_t)x) * 2 + 1] = B;
                            }
                        }
                    });
    return lut;
}

} // namespace IblPrecompute
