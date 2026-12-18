#include "OpacityMicromaps.h"
#include "../scene/Scene.h"
#include "../resources/Texture.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <filesystem>
#include <fstream>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#include <omm.h>
#include <stdexcept>
#include <string_view>
#include <wrl.h>
namespace opacity
{
using Microsoft::WRL::ComPtr;
static void require(bool ok, const char *why)
{
    if (!ok)
    {
        fprintf(stderr, "[OMM] REJECT %s\n", why);
        throw std::runtime_error(why);
    }
}
static bool viewerUsesMip2 = false;

bool configureViewerMip2()
{
    viewerUsesMip2 = true;
    return true;
}

bool viewerMip2()
{
    return viewerUsesMip2;
}

Mode mode()
{
    return viewerMip2() ? Mode::Mip2 : Mode::Off;
}
void enable(D3D12_COMPUTE_PIPELINE_STATE_DESC &p, Mode active)
{
    if (active != Mode::Off)
        p.Flags = D3D12_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS;
}
void enableGlass(D3D12_GRAPHICS_PIPELINE_STATE_DESC &p, Mode active)
{
    if (usesMicromaps(active))
        p.Flags = D3D12_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS;
}
static auto formatDXR()
{
    return mode() == Mode::Mip2 ? D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_2_STATE
                                : D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE;
}
struct Mip
{
    unsigned w, h;
    std::vector<float> alpha;
};
using Chain = std::vector<Mip>;
struct AlphaSource
{
    struct Level
    {
        unsigned width, height;
        std::vector<uint8_t> bytes;
    };
    std::vector<Level> levels;
};

void capture(Texture &texture, unsigned w, unsigned h, const std::vector<std::vector<uint8_t>> &rgba)
{
    if (mode() != Mode::On && !singleMip())
        return;
    // Keep only alpha bytes with the shared texture so revisiting a scene can
    // bake from a cache hit. A managed write makes this upload snapshot stale.
    if (!w || !h || rgba.empty() || rgba.size() != size_t(1 + std::log2(std::max(w, h))) || (w & (w - 1)) ||
        (h & (h - 1)))
        return;
    auto source = std::make_shared<AlphaSource>();
    const size_t levels = singleMip() ? 1 : std::max<size_t>(1, rgba.size() > 7 ? rgba.size() - 7 : 1);
    for (size_t i = 0; i < levels; i++)
    {
        require(rgba[i].size() == size_t(w) * h * 4, "upload shape");
        AlphaSource::Level level{w, h, {}};
        level.bytes.reserve(size_t(w) * h);
        for (size_t j = 3; j < rgba[i].size(); j += 4)
            level.bytes.push_back(rgba[i][j]);
        source->levels.push_back(std::move(level));
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    texture.opacityAlpha = std::move(source);
    texture.opacityAlphaVersion = texture.contentVersion;
}

static Chain DecodeAlpha(const AlphaSource &source)
{
    Chain decoded;
    decoded.reserve(source.levels.size());
    for (const auto &level : source.levels)
    {
        auto &mip = decoded.emplace_back(Mip{level.width, level.height, {}});
        mip.alpha.reserve(level.bytes.size());
        for (uint8_t alpha : level.bytes)
            mip.alpha.push_back(alpha / 255.f);
    }
    return decoded;
}
struct UV
{
    double x, y;
};
static UV interpolate(const UV *t, double u, double v)
{
    return {t[0].x * (1 - u - v) + t[1].x * u + t[2].x * v, t[0].y * (1 - u - v) + t[1].y * u + t[2].y * v};
}
// Decode DXR bird-curve cell coordinates following the SDK bird::index2bary convention.
static std::array<UV, 3> cell(const UV *t, unsigned index, unsigned level)
{
    unsigned u = 0, v = 0, fx = 0, fy = 0, orientation = 1;
    for (unsigned i = level; i-- > 0;)
    {
        unsigned a = (index >> (2 * i)) & 1, b = (index >> (2 * i + 1)) & 1;
        fx ^= a;
        fy ^= a & !b;
        unsigned swap = fy ^ b;
        unsigned x = swap ? (!a && !fx) : (fx | a), y = fy ^ a, z = swap ? (!a && fx) : unsigned(!fx || a);
        u = 2 * u + x;
        v = 2 * v + y;
        orientation = x ^ y ^ z;
    }
    double scale = 1.0 / (1u << level), step = orientation ? scale : -scale;
    double x = (u + !orientation) * scale, y = (v + !orientation) * scale;
    return {interpolate(t, x, y), interpolate(t, x + step, y), interpolate(t, x, y + step)};
}
// Only downgrade SDK states. Cover the entire UV rectangle, one extra texel
// on either side of the bilinear footprint, every integer LOD and wrap seam.
// Trilinear interpolation stays within the extrema. Near cutoff stays unknown.
static bool proven(const Chain &chain, const std::array<UV, 3> &t, float factor, float cutoff, bool opaque)
{
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
    {
        auto &m = *it;
        int x0 = int(floor(std::min({t[0].x, t[1].x, t[2].x}) * m.w - .5)) - 1;
        int x1 = int(floor(std::max({t[0].x, t[1].x, t[2].x}) * m.w - .5)) + 2;
        int y0 = int(floor(std::min({t[0].y, t[1].y, t[2].y}) * m.h - .5)) - 1;
        int y1 = int(floor(std::max({t[0].y, t[1].y, t[2].y}) * m.h - .5)) + 2;
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++)
            {
                float a = m.alpha[(unsigned(y) & (m.h - 1)) * m.w + (unsigned(x) & (m.w - 1))] * factor;
                if (opaque ? a < cutoff + .005f : a > cutoff - .005f)
                    return false;
            }
    }
    return true;
}
struct Bake
{
    ommBaker baker{};
    ommCpuTexture texture{};
    ommCpuBakeResult result{};
    ~Bake()
    {
        if (result)
            ommCpuDestroyBakeResult(result);
        if (texture)
            ommCpuDestroyTexture(baker, texture);
        if (baker)
            ommDestroyBaker(baker);
    }
    std::vector<unsigned> data, indices;
    std::vector<D3D12_RAYTRACING_OPACITY_MICROMAP_DESC> desc;
    unsigned long long counts[4]{};
    void run(const MeshObject &obj, const Material &mat, const Chain &chain);
};
void Bake::run(const MeshObject &obj, const Material &mat, const Chain &chain)
{
    auto &mesh = obj.mesh;
    require(mesh.vertices.size() == obj.geometry->vertexCount && mesh.indicies.size() == obj.geometry->indexCount,
            "CPU geometry mismatch");
    for (auto &v : mesh.vertices)
        if (!(fabs(v.uv.x) <= 16 && fabs(v.uv.y) <= 16))
            return;
    auto bc = ommBakerCreationDescDefault();
    bc.type = ommBakerType_CPU;
    require(ommCreateBaker(&bc, &baker) == ommResult_SUCCESS, "create baker");
    std::vector<ommCpuTextureMipDesc> mips;
    for (auto &m : chain)
        mips.push_back({m.w, m.h, 0, m.alpha.data()});
    auto td = ommCpuTextureDescDefault();
    td.format = ommCpuTextureFormat_FP32;
    td.mips = mips.data();
    td.mipCount = UINT(mips.size());
    require(ommCpuCreateTexture(baker, &td, &texture) == ommResult_SUCCESS, "create texture");
    auto b = ommCpuBakeInputDescDefault();
    b.bakeFlags = ommCpuBakeFlags(ommCpuBakeFlags_EnableInternalThreads | ommCpuBakeFlags_Force32BitIndices |
                                  ommCpuBakeFlags_DisableSpecialIndices);
    b.texture = texture;
    const bool binary = mode() == Mode::Mip2;
    if (binary)
    {
        b.format = ommFormat_OC1_2_State;
        b.unknownStatePromotion = ommUnknownStatePromotion_Nearest;
    }
    const unsigned bits = binary ? 1 : 2;
    b.alphaMode = ommAlphaMode_Test;
    b.runtimeSamplerDesc.addressingMode = ommTextureAddressMode_Wrap;
    b.runtimeSamplerDesc.filter = ommTextureFilterMode_Linear;
    b.texCoords = &mesh.vertices[0].uv;
    b.texCoordStrideInBytes = sizeof(Vertex);
    b.texCoordFormat = ommTexCoordFormat_UV32_FLOAT;
    b.indexBuffer = mesh.indicies.data();
    b.indexCount = UINT(mesh.indicies.size());
    b.indexFormat = ommIndexFormat_UINT_32;
    b.maxSubdivisionLevel = 4;
    b.alphaCutoff = mat.alphaCutoff / mat.baseColorFactor.w;
    require(ommCpuBake(baker, &b, &result) == ommResult_SUCCESS, "CPU bake");
    puts("[OMM] SDK bake finished");
    fflush(stdout);
    const ommCpuBakeResultDesc *r = nullptr;
    require(ommCpuGetBakeResultDesc(result, &r) == ommResult_SUCCESS && r->indexFormat == ommIndexFormat_UINT_32 &&
                r->indexCount == b.indexCount / 3,
            "result ABI");
    // Expand reused blocks before validation. Different UV footprints may
    // require different conservative demotions even for identical SDK bits.
    for (unsigned i = 0; i < r->indexCount; i++)
    {
        unsigned id = static_cast<const unsigned *>(r->indexBuffer)[i];
        if (id >= r->descArrayCount)
        {
            require(!singleMip(), "unexpected special index in Mip 0 bake");
            require(id >= unsigned(-4), "unexpected OMM index");
            indices.push_back(unsigned(-4));
            counts[3]++;
            continue;
        }
        auto d = r->descArray[id];
        require(d.subdivisionLevel <= 4 && d.format == b.format, "OC1 level");
        unsigned count = 1u << (2 * d.subdivisionLevel), base = UINT(data.size());
        require(d.offset + (count * bits + 7) / 8 <= r->arrayDataSize, "array bounds");
        indices.push_back(UINT(desc.size()));
        desc.push_back({base * 4, d.subdivisionLevel, formatDXR()});
        data.resize(base + (count * bits + 31) / 32);
        UV uv[3];
        for (unsigned j = 0; j < 3; j++)
        {
            auto v = mesh.vertices.at(mesh.indicies[3 * i + j]).uv;
            uv[j] = {v.x, v.y};
        }
        for (unsigned j = 0; j < count; j++)
        {
            const unsigned bit = j * bits;
            unsigned state = (static_cast<const unsigned char *>(r->arrayData)[d.offset + bit / 8] >> (bit % 8)) &
                             ((1u << bits) - 1);
            if (!binary && state < 2 &&
                !proven(chain, cell(uv, j, d.subdivisionLevel), mat.baseColorFactor.w, mat.alphaCutoff, state == 1))
                state += 2;
            data[base + bit / 32] |= state << (bit % 32);
            counts[state]++;
        }
    }
}

#include "OpacityCache.inl"
#include "OpacityBuild.inl"
