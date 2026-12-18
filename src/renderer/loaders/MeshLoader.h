#pragma once
#include <DirectXMath.h>
#include <algorithm>
#include <cctype>
#include <cstdint> // uint8_t / uint32_t
#include <cstdio>  // printf / sscanf
#include <cmath>   // fabsf / sqrtf
#include <vector>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <memory>
#include <set>
#include <atomic>  // Image IDs are unique across model loads.
#include <utility> // std::move
#include <mutex>
#include <array>
#include <cstddef>

#include "../../tinygltf/tiny_gltf.h"

using namespace DirectX;

// Report unsupported features while parsing so callers can inspect partial imports.
inline int &GltfWarnCount()
{
    static int c = 0;
    return c;
}
inline int &GltfErrorCount()
{
    static int c = 0;
    return c;
}
inline int &GltfTangentPresentPrimCount()
{
    static int c = 0;
    return c;
}
inline int &GltfTangentAcceptedPrimCount()
{
    static int c = 0;
    return c;
}
inline int &GltfTangentMissingPrimCount()
{
    static int c = 0;
    return c;
}
inline int &GltfTangentInvalidPrimCount()
{
    static int c = 0;
    return c;
}
inline uint64_t &GltfTangentAcceptedVertexCount()
{
    static uint64_t c = 0;
    return c;
}
inline void GltfResetCounters()
{
    GltfWarnCount() = 0;
    GltfErrorCount() = 0;
    GltfTangentPresentPrimCount() = 0;
    GltfTangentAcceptedPrimCount() = 0;
    GltfTangentMissingPrimCount() = 0;
    GltfTangentInvalidPrimCount() = 0;
    GltfTangentAcceptedVertexCount() = 0;
}
inline void GltfWarn(const char *msg)
{
    ++GltfWarnCount();
    printf("[glTF][warn] %s\n", msg);
    fflush(stdout);
}
inline void GltfError(const char *msg)
{
    ++GltfErrorCount();
    printf("[glTF][error] %s\n", msg);
    fflush(stdout);
}

inline bool IsFiniteFloat3(XMFLOAT3 v)
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
inline bool IsFiniteFloat4(XMFLOAT4 v)
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}
inline XMFLOAT3 SafeTangentFromNormal(XMFLOAT3 n)
{
    XMVECTOR N = DirectX::XMLoadFloat3(&n);
    float n2 = DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(N));
    if (!(n2 > 1e-12f) || !std::isfinite(n2))
        N = DirectX::XMVectorSet(0.f, 1.f, 0.f, 0.f);
    else
        N = DirectX::XMVector3Normalize(N);
    XMFLOAT3 nf;
    DirectX::XMStoreFloat3(&nf, N);
    const XMVECTOR ref =
        (fabsf(nf.x) < 0.9f) ? DirectX::XMVectorSet(1.f, 0.f, 0.f, 0.f) : DirectX::XMVectorSet(0.f, 1.f, 0.f, 0.f);
    XMVECTOR T = DirectX::XMVector3Cross(ref, N);
    float t2 = DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(T));
    if (!(t2 > 1e-12f) || !std::isfinite(t2))
        T = DirectX::XMVectorSet(1.f, 0.f, 0.f, 0.f);
    else
        T = DirectX::XMVector3Normalize(T);
    XMFLOAT3 out;
    DirectX::XMStoreFloat3(&out, T);
    return out;
}

inline std::string GltfLowerExt(const char *path)
{
    std::string p = path ? path : "";
    const size_t dot = p.find_last_of('.');
    if (dot == std::string::npos)
        return "";
    std::string e = p.substr(dot);
    for (char &ch : e)
        ch = (char)tolower((unsigned char)ch);
    return e;
}

struct Vertex
{
    XMFLOAT3 pos;
    XMFLOAT3 normal;
    XMFLOAT3 color;
    XMFLOAT2 uv;
    XMFLOAT4 tangent = {0.f, 0.f, 0.f, 0.f};
};

// Original glTF node and its contiguous geometry inside a static draw batch.
struct MeshSourcePart
{
    int node;
    uint32_t vertexEnd;
    XMFLOAT3 minimum, maximum;
    std::string name;
};

struct MeshData
{
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indicies;
    std::vector<uint32_t> sourcePartEnds; // Exclusive primitive ends in a statically batched mesh.
    std::vector<MeshSourcePart> sourceParts;
    XMFLOAT4X4 modelMat{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    XMFLOAT3 center{};
    float raidus = 0;
    // Preserve valid glTF tangents through the node transform. Rebuild only missing or invalid sets.
    bool assetTangents = false;
    uint32_t degenerateUvTriangles = 0;
    bool pairedGlassShell = false; // Outer surface plus a generated inner copy. Use the odd-even fill rule.
};

// Decode each glTF image once. Texture views share pixels but retain independent
// samplers. Upload selects the format for each material slot.
using TextureDigest = std::array<uint8_t, 32>;

inline std::atomic<uint64_t> g_nextImageAssetId{1};

struct GltfImageData
{
    const uint64_t assetId = g_nextImageAssetId.fetch_add(1, std::memory_order_relaxed);
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    // Published image assets are immutable. Cache the content fingerprint once;
    // a copied/edited asset receives a fresh identity and an uncached digest.
    const TextureDigest &ContentDigest() const;

    GltfImageData() = default;
    // Copies and moves create a distinct asset identity.
    GltfImageData(const GltfImageData &o) : w(o.w), h(o.h), rgba(o.rgba) {}
    GltfImageData(GltfImageData &&o) noexcept : w(o.w), h(o.h), rgba(std::move(o.rgba)) {}
    GltfImageData &operator=(const GltfImageData &) = delete;
    GltfImageData &operator=(GltfImageData &&) = delete;

    bool Valid() const { return !rgba.empty(); }
    size_t ByteSize() const { return rgba.size(); }

  private:
    mutable TextureDigest digest_ = {};
    mutable bool digestReady_ = false;
};

struct GltfSampler
{
    int samplerIndex = -1; // -1 selects the glTF default sampler.
    int minFilter = -1;    // -1 uses LINEAR_MIPMAP_LINEAR.
    int magFilter = -1;    // -1 uses LINEAR.
    int wrapS = 10497;     // REPEAT
    int wrapT = 10497;     // REPEAT
};

struct GltfImage
{
    int w = 0, h = 0;
    std::shared_ptr<const GltfImageData> image;
    int imageIndex = -1;
    int textureIndex = -1;
    GltfSampler sampler;

    // Read-only view for upload. The shared image owns the pixels.
    struct RgbaView
    {
        const std::shared_ptr<const GltfImageData> *owner = nullptr;
        const uint8_t *data() const { return (owner && owner->get()) ? (*owner)->rgba.data() : nullptr; }
        size_t size() const { return (owner && owner->get()) ? (*owner)->rgba.size() : 0; }
        bool empty() const { return size() == 0; }
    } rgba;

    GltfImage() { rgba.owner = &image; }
    GltfImage(const GltfImage &o) { CopyFrom(o); }
    GltfImage &operator=(const GltfImage &o)
    {
        if (this != &o)
            CopyFrom(o);
        return *this;
    }
    GltfImage(GltfImage &&o) noexcept
        : w(o.w), h(o.h), image(std::move(o.image)), imageIndex(o.imageIndex), textureIndex(o.textureIndex),
          sampler(o.sampler)
    {
        rgba.owner = &image;
        o.rgba.owner = &o.image;
    }
    GltfImage &operator=(GltfImage &&o) noexcept
    {
        if (this != &o)
        {
            w = o.w;
            h = o.h;
            image = std::move(o.image);
            imageIndex = o.imageIndex;
            textureIndex = o.textureIndex;
            sampler = o.sampler;
        }
        rgba.owner = &image;
        o.rgba.owner = &o.image;
        return *this;
    }
    void CopyFrom(const GltfImage &o)
    {
        w = o.w;
        h = o.h;
        image = o.image;
        imageIndex = o.imageIndex;
        textureIndex = o.textureIndex;
        sampler = o.sampler;
        rgba.owner = &image;
    }
    bool Valid() const { return image && !image->rgba.empty(); }
    size_t ByteSize() const { return image ? image->rgba.size() : 0; } // Logical size including shared data.
};

struct DielectricMaterial
{
    float transmission = 0.f;
    float ior = 1.5f;
    float thickness = 0.f;          // Zero denotes an infinitely thin sheet in glTF.
    DirectX::XMFLOAT3 absorption{}; // Beer-Lambert extinction per scene metre.
    uint32_t priority = 0;          // Optional priority for overlapping volumes.
};

struct GltfMaterial
{
    GltfImage basecolor, mr, normal, emissive, transmissionMap;
    DielectricMaterial dielectric;
    float metallic = 1.f, roughness = 1.f;
    float baseColorFactor[4] = {1.f, 1.f, 1.f, 1.f};
    DirectX::XMFLOAT3 emissiveFactor{};
    float emissiveStrength = 1.f;
    int materialIndex = -1;   // -1 indicates no material.
    int alphaMode = 0;        // 0=OPAQUE / 1=MASK / 2=BLEND
    float alphaCutoff = 0.5f; // Only applies to alpha masking.
    bool doubleSided = false;
    bool colorDecal = false;
};

struct GltfPart
{
    MeshData mesh;
    GltfMaterial material;
    int materialIndex = -1;
    std::string sourceNodeName;
    int sourceNode = -1;
};

struct GltfModel
{
    std::string materialSurfelUri;
    std::vector<uint8_t> materialSurfelPayload;
    std::vector<GltfPart> parts;
    // Indexed by glTF image. Shared ownership keeps decoded pixels alive across model moves.
    std::vector<std::shared_ptr<const GltfImageData>> images;
    XMFLOAT3 center{};
    float raidus = 0;
};

inline void PrintGltfTangentStats(const char *tag, const GltfModel &model)
{
    size_t parts = model.parts.size();
    size_t withAsset = 0, missing = 0;
    uint64_t vertsWithTangent = 0, totalVerts = 0;
    uint64_t nonFiniteT = 0, nonFiniteN = 0, zeroT = 0, badW = 0;
    uint32_t degenerateUv = 0;
    for (const GltfPart &p : model.parts)
    {
        if (p.mesh.assetTangents)
            ++withAsset;
        else
            ++missing;
        degenerateUv += p.mesh.degenerateUvTriangles;
        for (const Vertex &v : p.mesh.vertices)
        {
            ++totalVerts;
            if (p.mesh.assetTangents)
                ++vertsWithTangent;
            const float t2 = v.tangent.x * v.tangent.x + v.tangent.y * v.tangent.y + v.tangent.z * v.tangent.z;
            if (!IsFiniteFloat4(v.tangent))
                ++nonFiniteT;
            if (!IsFiniteFloat3(v.normal))
                ++nonFiniteN;
            if (!(t2 > 1e-12f))
                ++zeroT;
            if (v.tangent.w != 1.f && v.tangent.w != -1.f)
                ++badW;
        }
    }
    printf("[Tangent] %s glTF tangent import: parts=%zu assetTangentParts=%zu missingTangentParts=%zu "
           "verticesWithAssetTangent=%llu totalVertices=%llu degenerateUvTriangles=%u "
           "nonFiniteTangentVerts=%llu nonFiniteNormalVerts=%llu zeroTangentVerts=%llu badHandednessW=%llu\n",
           tag ? tag : "", parts, withAsset, missing, (unsigned long long)vertsWithTangent,
           (unsigned long long)totalVerts, degenerateUv, (unsigned long long)nonFiniteT,
           (unsigned long long)nonFiniteN, (unsigned long long)zeroT, (unsigned long long)badW);
    fflush(stdout);
}

struct MeshIndex
{
    unsigned a;
    unsigned b;
    unsigned c;
};

// Reconstruct only when imported tangents are unavailable.
inline void ComputeTangents(MeshData &mesh)
{
    mesh.assetTangents = false;
    mesh.degenerateUvTriangles = 0;
    if (mesh.vertices.empty())
        return;

    std::vector<XMFLOAT3> T_acc(mesh.vertices.size(), XMFLOAT3{0.f, 0.f, 0.f});
    std::vector<XMFLOAT3> B_acc(mesh.vertices.size(), XMFLOAT3{0.f, 0.f, 0.f});
    const size_t triCount = mesh.indicies.size() / 3;
    for (size_t t = 0; t < triCount; ++t)
    {
        const uint32_t i0 = mesh.indicies[t * 3 + 0];
        const uint32_t i1 = mesh.indicies[t * 3 + 1];
        const uint32_t i2 = mesh.indicies[t * 3 + 2];
        if (i0 >= mesh.vertices.size() || i1 >= mesh.vertices.size() || i2 >= mesh.vertices.size())
            continue;
        const Vertex &v0 = mesh.vertices[i0];
        const Vertex &v1 = mesh.vertices[i1];
        const Vertex &v2 = mesh.vertices[i2];
        const XMVECTOR e1 = DirectX::XMLoadFloat3(&v1.pos) - DirectX::XMLoadFloat3(&v0.pos);
        const XMVECTOR e2 = DirectX::XMLoadFloat3(&v2.pos) - DirectX::XMLoadFloat3(&v0.pos);
        XMFLOAT2 duv1, duv2;
        DirectX::XMStoreFloat2(&duv1, DirectX::XMLoadFloat2(&v1.uv) - DirectX::XMLoadFloat2(&v0.uv));
        DirectX::XMStoreFloat2(&duv2, DirectX::XMLoadFloat2(&v2.uv) - DirectX::XMLoadFloat2(&v0.uv));
        const float det = duv1.x * duv2.y - duv2.x * duv1.y;
        if (!(fabsf(det) > 1e-8f) || !std::isfinite(det))
        {
            // Degenerate UVs contribute no reliable direction.
            ++mesh.degenerateUvTriangles;
            continue;
        }
        const XMVECTOR T = (duv2.y * e1 - duv1.y * e2) / det;
        const XMVECTOR B = (-duv2.x * e1 + duv1.x * e2) / det;
        XMFLOAT3 t3, b3;
        DirectX::XMStoreFloat3(&t3, T);
        DirectX::XMStoreFloat3(&b3, B);
        if (!IsFiniteFloat3(t3) || !IsFiniteFloat3(b3))
        {
            ++mesh.degenerateUvTriangles;
            continue;
        }
        for (uint32_t idx : {i0, i1, i2})
        {
            T_acc[idx].x += t3.x;
            T_acc[idx].y += t3.y;
            T_acc[idx].z += t3.z;
            B_acc[idx].x += b3.x;
            B_acc[idx].y += b3.y;
            B_acc[idx].z += b3.z;
        }
    }

    for (size_t i = 0; i < mesh.vertices.size(); ++i)
    {
        Vertex &v = mesh.vertices[i];
        // Correct the stored normal as well so downstream shading stays finite.
        XMVECTOR N = DirectX::XMLoadFloat3(&v.normal);
        float n2 = DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(N));
        if (!(n2 > 1e-12f) || !std::isfinite(n2))
        {
            N = DirectX::XMVectorSet(0.f, 1.f, 0.f, 0.f);
            v.normal = XMFLOAT3{0.f, 1.f, 0.f};
        }
        else
        {
            N = DirectX::XMVector3Normalize(N);
        }
        XMVECTOR T = DirectX::XMLoadFloat3(&T_acc[i]);
        T = T - N * DirectX::XMVector3Dot(T, N);
        float t2 = DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(T));
        XMFLOAT3 nf;
        DirectX::XMStoreFloat3(&nf, N);
        XMFLOAT3 t3;
        if (!(t2 > 1e-12f) || !std::isfinite(t2))
        {
            // Unsampled vertices and cancelling contributions need a stable orthogonal tangent.
            t3 = SafeTangentFromNormal(nf);
        }
        else
        {
            T = DirectX::XMVector3Normalize(T);
            DirectX::XMStoreFloat3(&t3, T);
        }
        v.tangent.x = t3.x;
        v.tangent.y = t3.y;
        v.tangent.z = t3.z;
        // Orient cross(N, T) toward the UV bitangent. Default to positive handedness.
        const XMVECTOR Tn = DirectX::XMLoadFloat3(&t3);
        const XMVECTOR B = DirectX::XMLoadFloat3(&B_acc[i]);
        const float d = DirectX::XMVectorGetX(DirectX::XMVector3Dot(DirectX::XMVector3Cross(N, Tn), B));
        v.tangent.w = (std::isfinite(d) && d < 0.f) ? -1.f : 1.f;
    }
}

inline const uint8_t *GetAccessorElement(const tinygltf::Model &model, int accIndex, int i)
{
    const tinygltf::Accessor &acc = model.accessors[accIndex];
    const tinygltf::BufferView &bv = model.bufferViews[acc.bufferView];
    const tinygltf::Buffer &buf = model.buffers[bv.buffer];
    const uint8_t *start = buf.data.data() + bv.byteOffset + acc.byteOffset;

    size_t stride = bv.byteStride;
    if (stride == 0)
    {
        stride = tinygltf::GetComponentSizeInBytes(acc.componentType) * tinygltf::GetNumComponentsInType(acc.type);
    }

    return start + i * stride;
}

inline bool CreateFloor(float halfSize, float y, int tiles, MeshData &out)
{
    out.vertices.clear();
    out.indicies.clear();

    XMFLOAT3 n(0.f, 1.f, 0.f);
    float t = (float)tiles;

    out.vertices.push_back(
        Vertex(XMFLOAT3(-halfSize, y, -halfSize), n, XMFLOAT3(0.8f, 0.8f, 0.8f), XMFLOAT2(0.f, 0.f)));
    out.vertices.push_back(
        Vertex(XMFLOAT3(halfSize, y, -halfSize), n, XMFLOAT3(0.8f, 0.8f, 0.8f), XMFLOAT2(t, 0.f)));
    out.vertices.push_back(
        Vertex(XMFLOAT3(-halfSize, y, halfSize), n, XMFLOAT3(0.8f, 0.8f, 0.8f), XMFLOAT2(0.f, t)));
    out.vertices.push_back(Vertex(XMFLOAT3(halfSize, y, halfSize), n, XMFLOAT3(0.8f, 0.8f, 0.8f), XMFLOAT2(t, t)));

    out.indicies = {0, 2, 1, 2, 3, 1};

    out.center = XMFLOAT3(0.f, 0.f, 0.f);
    out.raidus = halfSize * 1.414f;
    return true;
}

#include "ObjReader.h"

inline void ExtractIndices(const tinygltf::Model &model, const tinygltf::Primitive &prim, MeshData &out)
{
    const tinygltf::Accessor &indAcc = model.accessors[prim.indices];
    out.indicies.resize(indAcc.count);
    for (int i = 0; i < (int)indAcc.count; i++)
    {
        const uint8_t *p = GetAccessorElement(model, prim.indices, i);
        switch (indAcc.componentType)
        {
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
            out.indicies[i] = (uint32_t)(*(const uint8_t *)p);
            break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
            out.indicies[i] = (uint32_t)(*(const uint16_t *)p);
            break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
            out.indicies[i] = (uint32_t)(*(const uint32_t *)p);
            break;
        default:
        {
            static bool warned = false;
            if (!warned)
            {
                warned = true;
                GltfWarn("unsupported index componentType; indices set to 0");
            }
            out.indicies[i] = 0;
            break;
        }
        }
    }
}

inline void ExtractPrimitive(const tinygltf::Model &model, const tinygltf::Primitive &prim, MeshData &out)
{
    auto itPos = prim.attributes.find("POSITION");
    if (itPos == prim.attributes.end())
    {
        GltfWarn("primitive without POSITION attribute; skipped");
        return;
    }
    if (prim.indices < 0)
    {
        GltfWarn("primitive without indices; skipped");
        return;
    }

    const int posAccIndex = itPos->second;
    const tinygltf::Accessor &posAcc = model.accessors[posAccIndex];
    auto itN = prim.attributes.find("NORMAL");
    auto itUV = prim.attributes.find("TEXCOORD_0");

    if (posAcc.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || posAcc.type != TINYGLTF_TYPE_VEC3)
    {
        GltfWarn("unsupported POSITION accessor format (expect FLOAT VEC3); primitive skipped");
        return;
    }
    if (itN != prim.attributes.end())
    {
        const tinygltf::Accessor &nAcc = model.accessors[itN->second];
        if (nAcc.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || nAcc.type != TINYGLTF_TYPE_VEC3)
        {
            GltfWarn("unsupported NORMAL accessor format (expect FLOAT VEC3); normal set to +Y");
            itN = prim.attributes.end();
        }
    }
    if (itUV != prim.attributes.end())
    {
        const tinygltf::Accessor &uAcc = model.accessors[itUV->second];
        if (uAcc.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || uAcc.type != TINYGLTF_TYPE_VEC2)
        {
            GltfWarn("unsupported TEXCOORD_0 accessor format (expect FLOAT VEC2); uv set to 0");
            itUV = prim.attributes.end();
        }
    }
    // Honor both the accessor offset and interleaved vertex stride for FLOAT VEC4 tangents.
    auto itTan = prim.attributes.find("TANGENT");
    bool assetTangentCandidate = false;
    if (itTan != prim.attributes.end())
    {
        ++GltfTangentPresentPrimCount();
        const tinygltf::Accessor &tAcc = model.accessors[itTan->second];
        const bool formatOk = (tAcc.componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) &&
                              (tAcc.type == TINYGLTF_TYPE_VEC4) && (tAcc.count == posAcc.count) &&
                              (tAcc.bufferView >= 0) && (tAcc.bufferView < (int)model.bufferViews.size()) &&
                              !tAcc.sparse.isSparse;
        if (formatOk)
        {
            assetTangentCandidate = true;
        }
        else
        {
            ++GltfTangentInvalidPrimCount();
            GltfWarn("invalid TANGENT accessor (expect non-sparse FLOAT VEC4, count == POSITION); fallback "
                     "to ComputeTangents");
            itTan = prim.attributes.end();
        }
    }
    else
    {
        ++GltfTangentMissingPrimCount();
    }
    static bool warnedExtraAttrs = false;
    if (!warnedExtraAttrs)
    {
        for (const auto &kv : prim.attributes)
        {
            const std::string &name = kv.first;
            if (name == "POSITION" || name == "NORMAL" || name == "TEXCOORD_0" || name == "TANGENT")
                continue;
            warnedExtraAttrs = true;
            printf("[glTF][warn] unsupported vertex attribute '%s' ignored\n", name.c_str());
            fflush(stdout);
            break;
        }
    }

    out.vertices.resize(posAcc.count);
    for (int i = 0; i < (int)posAcc.count; i++)
    {
        Vertex tempV = {};
        tempV.pos = *(const XMFLOAT3 *)GetAccessorElement(model, posAccIndex, i);
        tempV.normal = (itN != prim.attributes.end()) ? *(const XMFLOAT3 *)GetAccessorElement(model, itN->second, i)
                                                      : XMFLOAT3(0.f, 1.f, 0.f);
        tempV.uv = (itUV != prim.attributes.end()) ? *(const XMFLOAT2 *)GetAccessorElement(model, itUV->second, i)
                                                   : XMFLOAT2(0.f, 0.f);
        tempV.color = XMFLOAT3(1.f, 1.f, 1.f);
        if (assetTangentCandidate)
        {
            tempV.tangent = *(const XMFLOAT4 *)GetAccessorElement(model, itTan->second, i);
        }
        out.vertices[i] = tempV;
    }
    ExtractIndices(model, prim, out);

    // One invalid tangent invalidates the imported set for the entire primitive.
    if (assetTangentCandidate)
    {
        uint32_t invalidVerts = 0;
        for (const Vertex &v : out.vertices)
        {
            const float t2 = v.tangent.x * v.tangent.x + v.tangent.y * v.tangent.y + v.tangent.z * v.tangent.z;
            if (!IsFiniteFloat4(v.tangent) || !(t2 > 1e-12f) || v.tangent.w == 0.f)
                ++invalidVerts;
        }
        if (invalidVerts == 0)
        {
            out.assetTangents = true;
            for (Vertex &v : out.vertices)
                v.tangent.w = (v.tangent.w < 0.f) ? -1.f : 1.f;
            ++GltfTangentAcceptedPrimCount();
            GltfTangentAcceptedVertexCount() += (uint64_t)out.vertices.size();
        }
        else
        {
            ++GltfTangentInvalidPrimCount();
            GltfWarn("TANGENT contains invalid/degenerate vertices; fallback to ComputeTangents for this "
                     "primitive");
            for (Vertex &v : out.vertices)
                v.tangent = XMFLOAT4{0.f, 0.f, 0.f, 0.f};
        }
    }
}

// glTF has no core decal flag. Require a whole name token as well as BLEND.
inline bool HasDecalToken(std::string name)
{
    for (char &ch : name)
        ch = char(std::tolower(static_cast<unsigned char>(ch)));
    const auto word = [](unsigned char c) { return std::isalnum(c) != 0; };
    for (size_t i = name.find("decal"); i != std::string::npos; i = name.find("decal", i + 5))
        if ((i == 0 || !word(name[i - 1])) && (i + 5 == name.size() || !word(name[i + 5])))
            return true;
    return false;
}

inline void ExtractMaterial(const tinygltf::Model &model, const tinygltf::Primitive &prim, GltfMaterial &outMat,
                            const std::vector<std::shared_ptr<const GltfImageData>> &imagePool)
{
    outMat.materialIndex = (prim.material >= 0) ? prim.material : -1;
    if (prim.material < 0)
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            GltfWarn("primitive without material; using default material");
        }
        return;
    }
    const tinygltf::Material &mat = model.materials[prim.material];

    if (mat.alphaMode == "MASK")
        outMat.alphaMode = 1;
    else if (mat.alphaMode == "BLEND")
        outMat.alphaMode = 2;
    else
        outMat.alphaMode = 0;
    outMat.alphaCutoff = (float)mat.alphaCutoff;
    outMat.doubleSided = mat.doubleSided;
    if (outMat.alphaMode == 1)
    {
        static bool warnedMask = false;
        if (!warnedMask)
        {
            warnedMask = true;
            GltfWarn("alphaMode=MASK retained (G3-S3-F07: raster/ShadowMap/DXR alpha test supported)");
        }
    }
    if (outMat.doubleSided)
    {
        static bool warnedDs = false;
        if (!warnedDs)
        {
            warnedDs = true;
            GltfWarn("doubleSided=true retained (G3-S3-F07: raster cull none + DXR cull disable + "
                     "SV_IsFrontFace)");
        }
    }
    if (mat.occlusionTexture.index >= 0)
    {
        static bool warnedExtraTex = false;
        if (!warnedExtraTex)
        {
            warnedExtraTex = true;
            GltfWarn("occlusion texture present but not retained by GltfMaterial");
        }
    }

    outMat.metallic = (float)mat.pbrMetallicRoughness.metallicFactor;
    outMat.roughness = (float)mat.pbrMetallicRoughness.roughnessFactor;
    if (mat.emissiveFactor.size() == 3)
        outMat.emissiveFactor = {float(mat.emissiveFactor[0]), float(mat.emissiveFactor[1]),
                                 float(mat.emissiveFactor[2])};
    const auto extensionObject = [&](const char *name) -> const tinygltf::Value &
    {
        static const tinygltf::Value empty;
        const auto entry = mat.extensions.find(name);
        return entry == mat.extensions.end() ? empty : entry->second;
    };
    const auto scalar = [](const tinygltf::Value &object, const char *key, float fallback)
    {
        if (!object.IsObject() || !object.Has(key))
            return fallback;
        const auto &v = object.Get(key);
        if (!v.IsNumber() || !std::isfinite(v.GetNumberAsDouble()))
            throw std::runtime_error(std::string("Invalid glTF dielectric property: ") + key);
        return float(v.GetNumberAsDouble());
    };
    const auto &transmission = extensionObject("KHR_materials_transmission");
    const auto &volume = extensionObject("KHR_materials_volume");
    auto &d = outMat.dielectric;
    d.transmission = std::clamp(scalar(transmission, "transmissionFactor", 0.f), 0.f, 1.f);
    d.ior = (std::max)(1.f, scalar(extensionObject("KHR_materials_ior"), "ior", 1.5f));
    d.thickness = (std::max)(0.f, scalar(volume, "thicknessFactor", 0.f));
    if (mat.extras.IsObject())
        d.priority = uint32_t(std::clamp(scalar(mat.extras, "volumePriority", 0.f), 0.f, 255.f));
    if (volume.IsObject() && volume.Has("attenuationColor"))
    {
        const auto &c = volume.Get("attenuationColor");
        const float distance = scalar(volume, "attenuationDistance", FLT_MAX);
        if (c.ArrayLen() != 3 || !(distance > 0))
            throw std::runtime_error("Invalid glTF volume attenuation");
        const auto extinction = [&](size_t i)
        { return float(-std::log(std::clamp(c.Get(i).GetNumberAsDouble(), 1e-30, 1.0)) / distance); };
        d.absorption = {extinction(0), extinction(1), extinction(2)};
    }
    const auto extension = mat.extensions.find("KHR_materials_emissive_strength");
    if (extension != mat.extensions.end() && extension->second.IsObject() &&
        extension->second.Has("emissiveStrength"))
    {
        const auto &value = extension->second.Get("emissiveStrength");
        if (!value.IsNumber() || !std::isfinite(value.GetNumberAsDouble()) || value.GetNumberAsDouble() < 0 ||
            value.GetNumberAsDouble() > FLT_MAX)
            throw std::runtime_error("Invalid glTF emissiveStrength");
        outMat.emissiveStrength = float(value.GetNumberAsDouble());
    }
    const std::vector<double> &bcf = mat.pbrMetallicRoughness.baseColorFactor;
    if (bcf.size() >= 4)
    {
        outMat.baseColorFactor[0] = (float)bcf[0];
        outMat.baseColorFactor[1] = (float)bcf[1];
        outMat.baseColorFactor[2] = (float)bcf[2];
        outMat.baseColorFactor[3] = (float)bcf[3];
    }

    // Retain the sampler on the view, independently of the underlying image.
    auto fillTexture = [&](GltfImage &dst, int texIdx)
    {
        dst = GltfImage{};
        if (texIdx < 0 || texIdx >= (int)model.textures.size())
            return;
        const tinygltf::Texture &tex = model.textures[texIdx];
        dst.textureIndex = texIdx;
        dst.imageIndex = tex.source;
        dst.sampler.samplerIndex = tex.sampler;
        if (tex.sampler >= 0 && tex.sampler < (int)model.samplers.size())
        {
            const tinygltf::Sampler &s = model.samplers[tex.sampler];
            dst.sampler.minFilter = s.minFilter;
            dst.sampler.magFilter = s.magFilter;
            dst.sampler.wrapS = s.wrapS;
            dst.sampler.wrapT = s.wrapT;
        }
        if (tex.source >= 0 && tex.source < (int)imagePool.size() && imagePool[tex.source])
        {
            dst.image = imagePool[tex.source];
            dst.w = dst.image->w;
            dst.h = dst.image->h;
        }
    };
    fillTexture(outMat.basecolor, mat.pbrMetallicRoughness.baseColorTexture.index);
    fillTexture(outMat.mr, mat.pbrMetallicRoughness.metallicRoughnessTexture.index);
    fillTexture(outMat.normal, mat.normalTexture.index);
    if (mat.emissiveTexture.index >= 0 && mat.emissiveTexture.texCoord != 0)
        throw std::runtime_error("Emissive textures currently require TEXCOORD_0");
    fillTexture(outMat.emissive, mat.emissiveTexture.index);
    if (transmission.IsObject() && transmission.Has("transmissionTexture"))
    {
        const auto &texture = transmission.Get("transmissionTexture");
        if (scalar(texture, "texCoord", 0.f) != 0)
            throw std::runtime_error("Transmission textures require TEXCOORD_0");
        fillTexture(outMat.transmissionMap, int(scalar(texture, "index", -1.f)));
    }
    const auto &e = outMat.emissiveFactor;
    outMat.colorDecal = outMat.alphaMode == 2 && HasDecalToken(mat.name) && !transmission.IsObject() &&
                        !volume.IsObject() && mat.emissiveTexture.index < 0 && e.x == 0 && e.y == 0 && e.z == 0;
    if (outMat.alphaMode == 2 && !outMat.colorDecal)
    {
        static bool warnedBlend = false;
        if (!warnedBlend)
        {
            warnedBlend = true;
            GltfWarn("Non-decal alphaMode=BLEND rendered as OPAQUE (no OIT/sorting)");
        }
    }
}

inline void VertexBounds(const MeshData &mesh, XMFLOAT3 &bmin, XMFLOAT3 &bmax)
{
    bmin = XMFLOAT3(FLT_MAX, FLT_MAX, FLT_MAX);
    bmax = XMFLOAT3(-FLT_MAX, -FLT_MAX, -FLT_MAX);
    for (const Vertex &v : mesh.vertices)
    {
        bmin.x = (std::min)(bmin.x, v.pos.x);
        bmin.y = (std::min)(bmin.y, v.pos.y);
        bmin.z = (std::min)(bmin.z, v.pos.z);
        bmax.x = (std::max)(bmax.x, v.pos.x);
        bmax.y = (std::max)(bmax.y, v.pos.y);
        bmax.z = (std::max)(bmax.z, v.pos.z);
    }
}

inline void SetBoundsFromAABB(MeshData &mesh, XMFLOAT3 bmin, XMFLOAT3 bmax)
{
    mesh.center = XMFLOAT3((bmin.x + bmax.x) * 0.5f, (bmin.y + bmax.y) * 0.5f, (bmin.z + bmax.z) * 0.5f);
    float r = 0.f;
    for (int c = 0; c < 8; c++)
    {
        XMFLOAT3 corner = {(c & 1) ? bmax.x : bmin.x, (c & 2) ? bmax.y : bmin.y, (c & 4) ? bmax.z : bmin.z};
        float d = sqrtf((corner.x - mesh.center.x) * (corner.x - mesh.center.x) +
                        (corner.y - mesh.center.y) * (corner.y - mesh.center.y) +
                        (corner.z - mesh.center.z) * (corner.z - mesh.center.z));
        r = (std::max)(r, d);
    }
    mesh.raidus = r;
}

inline void BakeTransform(MeshData &mesh, XMMATRIX xf)
{
    // Bake the node transform once. Runtime transforms then place the object in the scene.
    // Use inverse transpose for normals and re-orthogonalize transformed tangent directions.
    // Reflections flip the bitangent sign.
    XMMATRIX nrm;
    {
        XMVECTOR det = XMMatrixDeterminant(xf);
        const float det4 = XMVectorGetX(det);
        nrm = XMMatrixTranspose(XMMatrixInverse(nullptr, xf));
        // A singular transform has no safe inverse. Validate individual normals below.
        if (!(fabsf(det4) > 1e-20f) || !std::isfinite(det4))
            nrm = XMMatrixIdentity();
    }
    const float det3 = XMVectorGetX(XMMatrixDeterminant(xf));
    const float handedness = (det3 < 0.f) ? -1.f : 1.f;
    const bool hadAssetTangents = mesh.assetTangents;
    for (Vertex &v : mesh.vertices)
    {
        XMStoreFloat3(&v.pos, XMVector3TransformCoord(XMLoadFloat3(&v.pos), xf));
        XMVECTOR N = XMVector3TransformNormal(XMLoadFloat3(&v.normal), nrm);
        float n2 = XMVectorGetX(XMVector3LengthSq(N));
        if (!(n2 > 1e-12f) || !std::isfinite(n2))
        {
            N = XMVectorSet(0.f, 1.f, 0.f, 0.f);
            v.normal = XMFLOAT3{0.f, 1.f, 0.f};
        }
        else
        {
            N = XMVector3Normalize(N);
            XMStoreFloat3(&v.normal, N);
        }
        if (hadAssetTangents)
        {
            XMVECTOR T = XMVector3TransformNormal(XMVectorSet(v.tangent.x, v.tangent.y, v.tangent.z, 0.f), xf);
            T = T - N * XMVector3Dot(T, N);
            float t2 = XMVectorGetX(XMVector3LengthSq(T));
            XMFLOAT3 t3;
            if (!(t2 > 1e-12f) || !std::isfinite(t2))
            {
                XMFLOAT3 nf;
                XMStoreFloat3(&nf, N);
                t3 = SafeTangentFromNormal(nf);
            }
            else
            {
                T = XMVector3Normalize(T);
                XMStoreFloat3(&t3, T);
            }
            v.tangent.x = t3.x;
            v.tangent.y = t3.y;
            v.tangent.z = t3.z;
            const float w0 = (v.tangent.w < 0.f) ? -1.f : 1.f;
            v.tangent.w = w0 * handedness;
        }
    }
    if (!hadAssetTangents)
        ComputeTangents(mesh);

    XMFLOAT3 bmin, bmax;
    VertexBounds(mesh, bmin, bmax);
    SetBoundsFromAABB(mesh, bmin, bmax);
}

inline void WalkNode(const tinygltf::Model &model, int nodeIdx, XMMATRIX parentXf, GltfModel &out)
{
    if (nodeIdx < 0 || nodeIdx >= (int)model.nodes.size())
        return;
    const tinygltf::Node &node = model.nodes[nodeIdx];

    XMMATRIX local;
    if (node.matrix.size() == 16)
    {
        XMFLOAT4X4 m;
        for (int i = 0; i < 16; i++)
            ((float *)&m)[i] = (float)node.matrix[i];
        local = XMLoadFloat4x4(&m);
    }
    else
    {
        XMVECTOR t = XMVectorSet(0.f, 0.f, 0.f, 0.f);
        XMVECTOR r = XMVectorSet(0.f, 0.f, 0.f, 1.f);
        XMVECTOR s = XMVectorSet(1.f, 1.f, 1.f, 0.f);
        if (node.translation.size() == 3)
            t = XMVectorSet((float)node.translation[0], (float)node.translation[1], (float)node.translation[2],
                            0.f);
        if (node.rotation.size() == 4)
            r = XMVectorSet((float)node.rotation[0], (float)node.rotation[1], (float)node.rotation[2],
                            (float)node.rotation[3]);
        if (node.scale.size() == 3)
            s = XMVectorSet((float)node.scale[0], (float)node.scale[1], (float)node.scale[2], 0.f);
        local = XMMatrixScalingFromVector(s) * XMMatrixRotationQuaternion(r) * XMMatrixTranslationFromVector(t);
    }
    const XMMATRIX world = local * parentXf; // Match modelMat's row-vector convention.

    if (node.mesh >= 0 && node.mesh < (int)model.meshes.size())
    {
        for (const tinygltf::Primitive &prim : model.meshes[node.mesh].primitives)
        {
            if (prim.mode != TINYGLTF_MODE_TRIANGLES)
            {
                static bool warnedMode = false;
                if (!warnedMode)
                {
                    warnedMode = true;
                    GltfWarn("primitive mode != TRIANGLES; primitive skipped (unsupported mode)");
                }
                continue;
            }
            GltfPart part;
            part.sourceNodeName = node.name;
            part.sourceNode = nodeIdx;
            part.materialIndex = prim.material;
            ExtractPrimitive(model, prim, part.mesh);
            if (part.mesh.vertices.empty() || part.mesh.indicies.empty())
                continue;
            BakeTransform(part.mesh, world);
            ExtractMaterial(model, prim, part.material, out.images);
            out.parts.push_back(std::move(part));
        }
    }
    for (int child : node.children)
        WalkNode(model, child, world, out);
}

inline bool LoadGltf(const char *path, GltfModel &out, GltfMaterial *outMat = nullptr)
{
    // Runtime imports can parse in the background while a scene preset initializes.
    // The glTF importer's shared diagnostics are updated during node traversal.
    static std::mutex parseMutex;
    std::lock_guard lock(parseMutex);
    tinygltf::TinyGLTF loader;
    tinygltf::Model model;
    std::string err, warn;
    // Resolve external buffers and textures relative to the glTF file.
    const std::string ext = GltfLowerExt(path);
    const bool ascii = (ext == ".gltf");
    printf("[glTF] LoadGltf: %s (%s)\n", path, ascii ? "ASCII .gltf" : "BINARY .glb");
    fflush(stdout);
    bool ok = ascii ? loader.LoadASCIIFromFile(&model, &err, &warn, path)
                    : loader.LoadBinaryFromFile(&model, &err, &warn, path);
    if (!warn.empty())
    {
        ++GltfWarnCount();
        printf("[glTF][warn] tinygltf: %s\n", warn.c_str());
        fflush(stdout);
    }
    if (!ok)
    {
        ++GltfErrorCount();
        printf("[glTF][error] LoadGltf failed: %s — %s\n", path, err.c_str());
        fflush(stdout);
        return false;
    }

    out.materialSurfelUri.clear();
    out.materialSurfelPayload.clear();
    if (model.asset.extras.Has("materialRefSurfelBufferView"))
    {
        const auto &index = model.asset.extras.Get("materialRefSurfelBufferView");
        if (!index.IsInt() || size_t(index.GetNumberAsInt()) >= model.bufferViews.size() ||
            model.asset.extras.Has("materialRefSurfels"))
            throw std::runtime_error("Invalid embedded surfel buffer view");
        const auto &view = model.bufferViews[index.GetNumberAsInt()];
        const auto &data = model.buffers.at(view.buffer).data;
        if (view.byteOffset > data.size() || view.byteLength < 16 ||
            view.byteLength > data.size() - view.byteOffset)
            throw std::runtime_error("Truncated embedded surfel buffer");
        out.materialSurfelPayload.assign(data.begin() + view.byteOffset,
                                         data.begin() + view.byteOffset + view.byteLength);
    }
    if (model.asset.extras.Has("materialRefSurfels"))
    {
        const auto &uri = model.asset.extras.Get("materialRefSurfels");
        if (!uri.IsString() || uri.Get<std::string>().empty())
            throw std::runtime_error("Invalid materialRefSurfels in glTF asset metadata");
        out.materialSurfelUri = uri.Get<std::string>();
    }
    out.parts.clear();
    // Share decoded images across parts. Keep only images referenced by supported slots.
    std::set<int> neededImages;
    for (const tinygltf::Material &m : model.materials)
    {
        const auto &pmr = m.pbrMetallicRoughness;
        auto addTex = [&](int ti)
        {
            if (ti >= 0 && ti < (int)model.textures.size())
                neededImages.insert(model.textures[ti].source);
        };
        addTex(pmr.baseColorTexture.index);
        addTex(pmr.metallicRoughnessTexture.index);
        addTex(m.normalTexture.index);
        addTex(m.emissiveTexture.index);
    }
    out.images.clear();
    out.images.resize(model.images.size());
    for (size_t i = 0; i < model.images.size(); ++i)
    {
        tinygltf::Image &im = model.images[i]; // Move pixels out of tinygltf to avoid retaining a second copy.
        if (im.image.empty())
            continue;
        if (neededImages.count((int)i) == 0)
        {
            im.image.clear();
            im.image.shrink_to_fit();
            continue;
        }
        auto data = std::make_shared<GltfImageData>();
        data->w = im.width;
        data->h = im.height;
        data->rgba = std::move(im.image);
        out.images[i] = std::move(data);
    }

    std::vector<int> roots;
    int sceneIdx = model.defaultScene;
    if (sceneIdx < 0 || sceneIdx >= (int)model.scenes.size())
        sceneIdx = model.scenes.empty() ? -1 : 0;
    if (sceneIdx >= 0)
    {
        roots = model.scenes[sceneIdx].nodes;
    }
    else
    {
        std::vector<bool> isChild(model.nodes.size(), false);
        for (const tinygltf::Node &n : model.nodes)
            for (int c : n.children)
                if (c >= 0 && c < (int)isChild.size())
                    isChild[c] = true;
        for (int i = 0; i < (int)model.nodes.size(); i++)
            if (!isChild[i])
                roots.push_back(i);
    }
    for (int rootIdx : roots)
        WalkNode(model, rootIdx, XMMatrixIdentity(), out);

    if (out.parts.empty())
    {
        printf("LoadGltf: no parts in %s\n", path);
        return false;
    }

    XMFLOAT3 bmin = XMFLOAT3(FLT_MAX, FLT_MAX, FLT_MAX);
    XMFLOAT3 bmax = XMFLOAT3(-FLT_MAX, -FLT_MAX, -FLT_MAX);
    for (const GltfPart &p : out.parts)
    {
        for (const Vertex &v : p.mesh.vertices)
        {
            bmin.x = (std::min)(bmin.x, v.pos.x);
            bmin.y = (std::min)(bmin.y, v.pos.y);
            bmin.z = (std::min)(bmin.z, v.pos.z);
            bmax.x = (std::max)(bmax.x, v.pos.x);
            bmax.y = (std::max)(bmax.y, v.pos.y);
            bmax.z = (std::max)(bmax.z, v.pos.z);
        }
    }
    out.center = XMFLOAT3((bmin.x + bmax.x) * 0.5f, (bmin.y + bmax.y) * 0.5f, (bmin.z + bmax.z) * 0.5f);
    float r = 0.f;
    for (int c = 0; c < 8; c++)
    {
        XMFLOAT3 corner = {(c & 1) ? bmax.x : bmin.x, (c & 2) ? bmax.y : bmin.y, (c & 4) ? bmax.z : bmin.z};
        float d = sqrtf((corner.x - out.center.x) * (corner.x - out.center.x) +
                        (corner.y - out.center.y) * (corner.y - out.center.y) +
                        (corner.z - out.center.z) * (corner.z - out.center.z));
        r = (std::max)(r, d);
    }
    out.raidus = r;

    if (outMat)
        *outMat = out.parts[0].material;
    return true;
}
