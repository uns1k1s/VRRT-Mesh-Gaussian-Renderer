#pragma once
#include "Scene.h"
#include "GlassBoundaryTriangle.h"
#include "LightGpuData.h"
#include "ShadowCapacity.h"
#include "../resources/Device.h"
#include "../resources/GpuResources.h"
#include "../resources/Descriptors.h"
#include "../resources/Texture.h"
#include "../raytracing/AccelerationStructureManager.h"
#include <algorithm>
#include <bit>
#include <climits>
#include <chrono>
#include <cstring>
#include <stdexcept>

// Match the 32-byte InstanceGpuData in RayTracedReflection.hlsl.
struct InstanceGpuData
{
    UINT vbSrv; // Raw vertex SRV index.
    UINT ibSrv; // Raw index SRV, 32-bit indices.
    UINT vertexCount;
    UINT indexCount;
    UINT materialIndex;
    UINT vertexStride; // Bytes per vertex.
    UINT alphaTriangleSrv;
    UINT glassBoundarySrv; // Low 31 bits: descriptor. High bit: generated paired glass shell.
};

// Mirrors shaders/scene_geometry.hlsli. Bit 3 marks double-sided surfaces.
// Ray queries test alpha mode and cutoff before accepting candidate hits.
struct MaterialGpuData
{
    DirectX::XMFLOAT4 baseColorFactor;  // Linear RGBA.
    float metallic;                     // 16
    float roughness;                    // 20
    UINT flags;                         // 24：bit0 baseColor / bit1 MR / bit2 normal / bit3 doubleSided
    UINT alphaMode;                     // 28：0=OPAQUE / 1=MASK / 2=BLEND
    UINT baseColorSrv;                  // Missing textures use a white fallback.
    UINT mrSrv;                         // 36
    UINT normalSrv;                     // 40
    float alphaCutoff;                  // 44
    DirectX::XMFLOAT3 emissiveRadiance; // 48: linear factor * strength
    UINT emissiveSrv;                   // 60
    float transmission, ior, thickness;
    UINT priority;
    DirectX::XMFLOAT3 absorption;
    UINT transmissionSrv;
};
static_assert(sizeof(MaterialGpuData) == 96 && offsetof(MaterialGpuData, emissiveRadiance) == 48);

class SceneGpuTables
{
  public:
    // Shared table prefix: environment, white fallback, instances and materials.
    static constexpr UINT kFixedSrvSlots = 4;
    static constexpr UINT kEnvironmentSrvSlot = 0;
    static constexpr UINT kWhiteSrvSlot = 1;

    // Existing scenes consume four texture descriptors per material. Transmission
    // maps allocate a descriptor only for materials that actually carry one.
    static UINT64 DescriptorCount(const Scene &scene)
    {
        UINT64 count = UINT64(scene.ObjectCount()) * 2 + UINT64(scene.materials.size()) * 4;
        for (size_t i = 0; i < scene.ObjectCount(); ++i)
        {
            const auto &g = scene.ObjectAt(i).geometry;
            count += g && g->alphaTriangles;
            count += g && g->glassBoundaries;
        }
        for (const auto &material : scene.materials)
            count += material.transmissionMap.Valid();
        return count;
    }

    bool Init(Device *dev)
    {
        if (dev == nullptr || dev->device == nullptr)
            return false;
        dev_ = dev;
        GrowBuffer(instanceBuffer_, instancesMapped_, instanceCapacity_, 1);
        GrowBuffer(materialBuffer_, materialsMapped_, materialCapacity_, 1);
        return true;
    }

    bool Ready() const { return instancesMapped_ != nullptr && materialsMapped_ != nullptr; }

  private:
    friend class ScenePreparation;
    // The owner supplies either fresh descriptors and retired buffers, or an idle table.
    void Rebuild(Scene &scene, GpuResources *rm, ID3D12DescriptorHeap *heap, UINT descriptorBase,
                 UINT whiteSrvIndex, UINT descriptorCapacity)
    {
        if (!Ready() || rm == nullptr || heap == nullptr)
            return;
        const UINT inc = device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE heapCpu = heap->GetCPUDescriptorHandleForHeapStart();
        // Drop old tail entries so heap growth never recreates views of removed geometry.
        ForgetDescriptors(device(), heap, descriptorBase, descriptorCapacity);

        const UINT objectCount = (UINT)scene.ObjectCount();
        GrowBuffer(instanceBuffer_, instancesMapped_, instanceCapacity_, objectCount);
        GrowBuffer(materialBuffer_, materialsMapped_, materialCapacity_, static_cast<UINT>(scene.materials.size()));
        scene.ForEachObject(
            [&](ObjectHandle, const MeshObject &o)
            {
                if (o.materialIndex >= scene.materials.size())
                    throw std::runtime_error("Invalid DXR material index");
            });
        const UINT instCount = objectCount;
        const UINT64 needed = DescriptorCount(scene);
        if (needed > descriptorCapacity)
            throw std::runtime_error("DXR scene descriptor capacity exceeded");
        // Reuse a fixed region only with an explicit completed-submission proof.
        base_ = descriptorBase;
        cursor_ = base_;
        whiteSrv_ = whiteSrvIndex;

        for (UINT i = 0; i < instCount; ++i)
        {
            MeshObject &obj = scene.ObjectAt((size_t)i);
            InstanceGpuData d = {};
            d.vbSrv = AllocSrv(heapCpu, inc, obj.vb.Get(), obj.vbv.SizeInBytes);
            d.ibSrv = AllocSrv(heapCpu, inc, obj.ib.Get(), obj.ibv.SizeInBytes);
            if (obj.geometry && obj.geometry->alphaTriangles)
            {
                auto *triangles = obj.geometry->alphaTriangles.Get();
                d.alphaTriangleSrv = AllocSrv(heapCpu, inc, triangles, triangles->GetDesc().Width);
            }
            const auto &g = obj.geometry;
            if (g && (g->glassBoundaries || g->pairedGlassShell) && obj.vb.Get() == g->vb.Get() &&
                obj.ib.Get() == g->ib.Get() && obj.vbv.BufferLocation == g->vbv.BufferLocation &&
                obj.ibv.BufferLocation == g->ibv.BufferLocation && obj.vbv.SizeInBytes == g->vbv.SizeInBytes &&
                obj.ibv.SizeInBytes == g->ibv.SizeInBytes && obj.vbv.StrideInBytes == g->vbv.StrideInBytes &&
                obj.ibv.Format == g->ibv.Format)
            {
                if (auto *triangles = g->glassBoundaries.Get())
                    d.glassBoundarySrv = AllocSrv(heapCpu, inc, triangles, triangles->GetDesc().Width);
                if (g->pairedGlassShell)
                    d.glassBoundarySrv |= 1u << 31;
            }
            d.vertexCount = obj.vbv.SizeInBytes / (UINT)sizeof(Vertex);
            d.indexCount = obj.ibv.SizeInBytes / 4;
            d.materialIndex = obj.materialIndex;
            d.vertexStride = (UINT)sizeof(Vertex);
            instancesMapped_[i] = d;
        }
        instanceCount_ = instCount;

        const UINT matCount = (UINT)scene.materials.size();
        const UINT matLimit = matCount;
        hasMaskTextures_ = false;
        glassInstances_.clear();
        bool foundEmitter = false;
        XMFLOAT3 firstEmission{};
        sameEmitterPower_ = true;
        allEmittersOpaque_ = true;
        for (UINT i = 0; i < objectCount; ++i)
        {
            const Material &mat = scene.materials[scene.ObjectAt(i).materialIndex];
            if (mat.dielectric.transmission > 0)
            {
                glassInstances_.push_back(i);
                continue;
            }
            if (!mat.Emits())
                continue;
            if (!foundEmitter)
                firstEmission = mat.emissiveRadiance;
            foundEmitter = true;
            sameEmitterPower_ &= mat.emissiveRadiance.x == firstEmission.x &&
                                 mat.emissiveRadiance.y == firstEmission.y &&
                                 mat.emissiveRadiance.z == firstEmission.z;
            allEmittersOpaque_ &= mat.alphaMode != 1;
        }
        for (UINT m = 0; m < matLimit; ++m)
        {
            const Material &mat = scene.materials[m];
            hasMaskTextures_ |= mat.alphaMode == 1 && (mat.flags & 1u) && rm->Alive(mat.basecolor);
            MaterialGpuData g = {};
            // Match the raster GBuffer's base color multiplier.
            g.baseColorFactor = mat.baseColorFactor;
            g.metallic = mat.metallic;
            g.roughness = mat.roughness;
            g.flags = mat.flags | (mat.doubleSided ? 8u : 0u); // Texture bits 0 through 2, double-sided bit 3.
            // Cache exact texture-size exponents for ray-cone sampling. Zero
            // tells the shader to query the descriptor (including NPOT maps).
            const TexHandle coneMaps[] = {mat.basecolor, mat.mr, mat.normal, mat.emissive};
            for (UINT slot = 0; slot < 4; ++slot)
            {
                const Texture *texture = rm->TryGet(coneMaps[slot]);
                const UINT extent = texture ? (std::max)(texture->width, texture->height) : 0;
                if (std::has_single_bit(extent))
                    g.flags |= std::bit_width(extent) << (8 + 4 * slot);
            }
            g.alphaMode = mat.alphaMode; // 0 = opaque, 1 = alpha mask.
            g.alphaCutoff = mat.alphaCutoff;
            g.baseColorSrv = AllocTextureSrv(heapCpu, inc, rm, mat.basecolor, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            g.mrSrv = AllocTextureSrv(heapCpu, inc, rm, mat.mr, DXGI_FORMAT_R8G8B8A8_UNORM);
            g.normalSrv = AllocTextureSrv(heapCpu, inc, rm, mat.normal, DXGI_FORMAT_R8G8B8A8_UNORM);
            g.emissiveRadiance = mat.emissiveRadiance;
            g.emissiveSrv = AllocTextureSrv(heapCpu, inc, rm, mat.emissive, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            if (rm->Alive(mat.emissive))
                g.flags |= 16u;
            g.transmission = mat.dielectric.transmission;
            if (mat.transmissionMap.Valid())
                g.flags |= 32u;
            g.ior = mat.dielectric.ior;
            g.thickness = mat.dielectric.thickness;
            g.priority = mat.dielectric.priority;
            g.absorption = mat.dielectric.absorption;
            g.transmissionSrv = mat.transmissionMap.Valid() ? AllocTextureSrv(heapCpu, inc, rm, mat.transmissionMap,
                                                                              DXGI_FORMAT_R8G8B8A8_UNORM)
                                                            : whiteSrv_;
            materialsMapped_[m] = g;
        }
        materialCount_ = matLimit;

        printf("[DXR][SceneTables] scene data rebuilt: instances=%u materials=%u (descriptor cursor=%u/%u)\n",
               instanceCount_, materialCount_, cursor_ - base_, descriptorCapacity);
        fflush(stdout);
    }

  public:
    ID3D12Resource *InstanceBuffer() const { return instanceBuffer_.Get(); }
    ID3D12Resource *MaterialBuffer() const { return materialBuffer_.Get(); }
    UINT InstanceCount() const { return instanceCount_; }
    UINT MaterialCount() const { return materialCount_; }
    bool HasMaskTextures() const { return hasMaskTextures_; }
    bool SameEmitterPower() const { return sameEmitterPower_; }
    bool AllEmittersOpaque() const { return allEmittersOpaque_; }
    const std::vector<UINT> &GlassInstances() const { return glassInstances_; }

  private:
    template <class T>
    void GrowBuffer(Microsoft::WRL::ComPtr<ID3D12Resource> &resource, T *&mapped, UINT &capacity, UINT required)
    {
        required = (std::max)(required, 1u);
        if (capacity >= required && resource)
            return;
        UINT grown = capacity ? capacity : 1;
        while (grown < required)
        {
            if (grown > UINT_MAX / 2)
                throw std::overflow_error("Scene GPU buffer element count overflow");
            grown *= 2;
        }
        auto replacement = dev_->CreateCommonBuffer(UINT64(grown) * sizeof(T), D3D12_HEAP_TYPE_UPLOAD,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ);
        T *newMapped = nullptr;
        CHECK_HR(replacement->Map(0, nullptr, reinterpret_cast<void **>(&newMapped)));
        if (resource && mapped)
            resource->Unmap(0, nullptr);
        resource = std::move(replacement);
        mapped = newMapped;
        capacity = grown;
    }
    ID3D12Device *device() const { return dev_->device.Get(); }

    // Raw SRVs count 32-bit words.
    UINT AllocSrv(const D3D12_CPU_DESCRIPTOR_HANDLE &heapCpu, UINT inc, ID3D12Resource *res, UINT64 byteSize)
    {
        const UINT slot = cursor_++;
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = (UINT)(byteSize / 4);
        d.Buffer.StructureByteStride = 0;
        d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heapCpu;
        cpu.ptr += (SIZE_T)slot * inc;
        CreateSrv(NativeDevice(device()), res, &d, cpu);
        return slot;
    }

    // Destroyed or missing handles use the reserved white texture.
    UINT AllocTextureSrv(const D3D12_CPU_DESCRIPTOR_HANDLE &heapCpu, UINT inc, GpuResources *rm, TexHandle h,
                         DXGI_FORMAT fmt)
    {
        if (!rm->Alive(h))
            return whiteSrv_;
        const Texture &tex = rm->Get(h);
        if (tex.res.Get() == nullptr)
            return whiteSrv_;
        const UINT slot = cursor_++;
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = tex.mipLevels;
        d.Texture2D.MostDetailedMip = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heapCpu;
        cpu.ptr += (SIZE_T)slot * inc;
        CreateSrv(NativeDevice(device()), tex.res.Get(), &d, cpu);
        return slot;
    }

    Device *dev_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> instanceBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> materialBuffer_;
    InstanceGpuData *instancesMapped_ = nullptr;
    MaterialGpuData *materialsMapped_ = nullptr;
    UINT instanceCount_ = 0;
    UINT materialCount_ = 0;
    bool hasMaskTextures_ = false;
    bool sameEmitterPower_ = false, allEmittersOpaque_ = false;
    std::vector<UINT> glassInstances_;
    UINT instanceCapacity_ = 0, materialCapacity_ = 0;
    UINT whiteSrv_ = 0;
    UINT cursor_ = 0;
    UINT base_ = 0;
};

// Scene upload, GPU tables and derived-data preparation share one owner.
// Acceleration-structure construction retains its dedicated algorithm implementation.
class ScenePreparation
{
  public:
    Device *dev = nullptr;
    GpuResources *rm = nullptr;
    Scene *scene = nullptr;
    D3D12DescriptorHeapAdapter *srvDynamic = nullptr;
    TexHandle hPlaceholder;
    TexHandle hEnvMap;

    // Check the shared cache before generating mips. On a miss, upload the full chain
    // together. CPU data can be dropped once staging owns a copy.
    uint64_t mipGenTextures = 0;
    uint64_t mipGenTexels = 0;
    double mipGenMs = 0.0;

    TexHandle UploadGltfImage(const GltfImage &img, DXGI_FORMAT fmt, TextureMipChain::Filter filter,
                              ID3D12GraphicsCommandList *cl, float alphaCutoff = -1.f)
    {
        if (!img.Valid() || !img.image)
            return kInvalidTex;
        const UINT w = (UINT)img.image->w;
        const UINT h = (UINT)img.image->h;
        if (w == 0 || h == 0)
            return kInvalidTex;
        const UINT mips = TextureMipChain::ComputeMipLevels(w, h);
        const TexHandle hit = rm->FindTextureContent(img.image->ContentDigest(), w, h, fmt, mips,
                                                     static_cast<uint32_t>(filter), alphaCutoff);
        if (hit.Valid())
            return hit;

        const auto t0 = std::chrono::high_resolution_clock::now();
        std::vector<std::vector<uint8_t>> chain;
        TextureMipChain::GenerateMipChain(img.image->rgba.data(), w, h, filter, chain, alphaCutoff);
        std::vector<D3D12_SUBRESOURCE_DATA> subs((size_t)mips);
        for (UINT m = 0; m < mips; ++m)
        {
            const UINT mw = TextureMipChain::MipDim(w, m);
            const UINT mh = TextureMipChain::MipDim(h, m);
            subs[m].pData = chain[(size_t)m].data();
            subs[m].RowPitch = (LONG_PTR)mw * 4;
            subs[m].SlicePitch = (LONG_PTR)mw * mh * 4;
            mipGenTexels += (uint64_t)mw * mh;
        }
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();
        mipGenMs += ms;
        ++mipGenTextures;
        const TexHandle loaded = rm->LoadTextureContent(img.image->ContentDigest(), cl, w, h, fmt, mips,
                                                        subs.data(), static_cast<uint32_t>(filter), alphaCutoff);
        if (loaded.Valid() && alphaCutoff >= 0 && fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
            opacity::capture(rm->Get(loaded), w, h, chain);
        if (filter == TextureMipChain::Filter::Linear || filter == TextureMipChain::Filter::Normal)
        {
            // Comparing a mip with its one-texel shift proves it is uniform.
            // Also require its value to agree with mip 0 after normal filtering.
            const auto *first = chain.front().data();
            const bool uniform =
                std::all_of(chain.begin(), chain.end(),
                            [first](const auto &mip)
                            {
                                return std::memcmp(mip.data(), first, 4) == 0 &&
                                       std::memcmp(mip.data(), mip.data() + 4, mip.size() - 4) == 0;
                            });
            if (uniform)
            {
                Texture &texture = rm->Get(loaded);
                std::memcpy(&texture.uniformTexel, first, 4);
                texture.uniformTexelVersion = texture.contentVersion;
            }
        }
        return loaded;
    }

    static float MaskTextureCutoff(const GltfMaterial &material)
    {
        // alphaTexture * factor.a >= cutoff; OPAQUE/BLEND and constant pass/fail need no correction.
        const float factor = material.baseColorFactor[3];
        const float cutoff = factor > 0.f ? material.alphaCutoff / factor : -1.f;
        return material.alphaMode == 1 && std::isfinite(cutoff) && cutoff > 0.f && cutoff <= 1.f ? cutoff : -1.f;
    }

    void PrintMipStats(const char *tag) const
    {
        printf("[TextureMips] %s mip-generation: textures=%llu texels=%llu cpuMs=%.1f\n", tag ? tag : "",
               (unsigned long long)mipGenTextures, (unsigned long long)mipGenTexels, mipGenMs);
        fflush(stdout);
    }

    void UploadMaterialEmission(Material &mat, const GltfMaterial &gmat, ID3D12GraphicsCommandList *cl)
    {
        mat.emissiveRadiance = {gmat.emissiveFactor.x * gmat.emissiveStrength,
                                gmat.emissiveFactor.y * gmat.emissiveStrength,
                                gmat.emissiveFactor.z * gmat.emissiveStrength};
        if (!MeshBounds::Finite(mat.emissiveRadiance) || mat.emissiveRadiance.x < 0 || mat.emissiveRadiance.y < 0 ||
            mat.emissiveRadiance.z < 0)
            throw std::runtime_error("Invalid glTF emissive radiance");
        mat.emissive =
            UploadGltfImage(gmat.emissive, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, TextureMipChain::Filter::SrgbRgb, cl);
        if (mat.emissive.Valid() && gmat.emissive.image)
        {
            auto &texture = rm->Get(mat.emissive);
            if (!texture.emissiveSampling)
            {
                const auto &image = *gmat.emissive.image;
                texture.emissiveSampling = std::make_shared<EmissiveSamplingImage>(
                    EmissiveSamplingImage::Build(image.rgba, uint32_t(image.w), uint32_t(image.h)));
                texture.emissiveSamplingVersion = texture.contentVersion;
            }
        }
    }

    Material UploadGltfMaterial(const GltfMaterial &gmat, ID3D12GraphicsCommandList *cl)
    {
        Material mat;
        mat.metallic = gmat.metallic;
        mat.roughness = gmat.roughness;
        mat.alphaMode = (uint32_t)((gmat.alphaMode >= 0 && gmat.alphaMode <= 2) ? gmat.alphaMode : 0);
        mat.alphaCutoff = gmat.alphaCutoff;
        mat.colorDecal = gmat.colorDecal;
        mat.dielectric = gmat.dielectric;
        mat.transmissionMap =
            UploadGltfImage(gmat.transmissionMap, DXGI_FORMAT_R8G8B8A8_UNORM, TextureMipChain::Filter::Linear, cl);
        mat.doubleSided = gmat.doubleSided;
        if (mat.doubleSided)
            mat.flags |= 8u; // Bit 3 is shared by DXR and raster.
        mat.baseColorFactor = DirectX::XMFLOAT4(gmat.baseColorFactor[0], gmat.baseColorFactor[1],
                                                gmat.baseColorFactor[2], gmat.baseColorFactor[3]);

        // Filter color in linear light, data as stored, and normals as vectors.
        mat.basecolor = UploadGltfImage(gmat.basecolor, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                        TextureMipChain::Filter::SrgbRgb, cl, MaskTextureCutoff(gmat));
        mat.mr = UploadGltfImage(gmat.mr, DXGI_FORMAT_R8G8B8A8_UNORM, TextureMipChain::Filter::Linear, cl);
        mat.normal = UploadGltfImage(gmat.normal, DXGI_FORMAT_R8G8B8A8_UNORM, TextureMipChain::Filter::Normal, cl);
        UploadMaterialEmission(mat, gmat, cl);

        if (mat.basecolor.Valid())
            mat.flags |= 1; // useTexture
        if (mat.mr.Valid())
            mat.flags |= 2; // hasMRMap
        if (mat.normal.Valid())
            mat.flags |= 4; // hasNormalMap

        return mat;
    }

    MeshObject CreateObject(MeshData &&mesh, const GltfMaterial &gmat, ID3D12GraphicsCommandList *cl)
    {
        return CreateObject(std::move(mesh), UploadGltfMaterial(gmat, cl), cl);
    }

    uint64_t geometryCreates = 0;
    uint64_t geometryUploads = 0; // Count each VB/IB pair as one upload.
    uint64_t geometrySharedUses = 0;

    std::shared_ptr<GPUGeometry> BuildMaterialGeometry(const MeshData &m, ID3D12GraphicsCommandList *cl,
                                                       const Material &material)
    {
        auto g = std::make_shared<GPUGeometry>();
        g->pairedGlassShell = m.pairedGlassShell;
        const UINT64 vbBytes = UINT64(m.vertices.size()) * sizeof(Vertex);
        const UINT64 ibBytes = UINT64(m.indicies.size()) * sizeof(uint32_t);
        if (vbBytes == 0 || ibBytes == 0)
            throw std::runtime_error("Mesh VB/IB is empty");
        if (vbBytes > 0xFFFFFFFFull || ibBytes > 0xFFFFFFFFull)
            throw std::runtime_error("Mesh VB/IB exceeds D3D12 view SizeInBytes (UINT) range");
        XMFLOAT3 minimum, maximum;
        VertexBounds(m, minimum, maximum);
        g->bounds = MeshBounds::FromMinMax(minimum, maximum);
        for (const auto &vertex : m.vertices)
            if (!MeshBounds::Finite(vertex.pos))
            {
                g->bounds = {}; // Never derive a too-small box by silently ignoring NaN vertices.
                break;
            }

        // Raster IA, BLAS builds and compute and pixel shader ray queries share these buffers.
        g->vb = dev->UploadStaticBuffer(cl, m.vertices.data(), vbBytes,
                                        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        g->vbv.BufferLocation = g->vb->GetGPUVirtualAddress();
        g->vbv.SizeInBytes = static_cast<UINT>(vbBytes);
        g->vbv.StrideInBytes = sizeof(Vertex);

        g->ib =
            dev->UploadStaticBuffer(cl, m.indicies.data(), ibBytes,
                                    D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        g->ibv.BufferLocation = g->ib->GetGPUVirtualAddress();
        g->ibv.SizeInBytes = static_cast<UINT>(ibBytes);
        g->ibv.Format = DXGI_FORMAT_R32_UINT;

        // A traversal can visit many alpha-tested leaf triangles before committing
        // a hit. Fetch position and UV directly by primitive ID in this hot loop.
        struct AlphaTriangle
        {
            XMFLOAT3 p[3];
            XMFLOAT2 uv[3];
        };
        static_assert(sizeof(AlphaTriangle) == 60);
        const size_t triangleCount = m.indicies.size() / 3;
        if (material.alphaMode == 1 && triangleCount && triangleCount <= UINT_MAX / sizeof(AlphaTriangle))
        {
            std::vector<AlphaTriangle> triangles(triangleCount);
            for (size_t i = 0; i < triangleCount; ++i)
                for (size_t j = 0; j < 3; ++j)
                {
                    const auto &v = m.vertices.at(m.indicies[i * 3 + j]);
                    triangles[i].p[j] = v.pos;
                    triangles[i].uv[j] = v.uv;
                }
            g->alphaTriangles =
                dev->UploadStaticBuffer(cl, triangles.data(), triangles.size() * sizeof(AlphaTriangle),
                                        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        }

        const auto &glass = material.dielectric;
        if (glass.transmission == 1 && glass.thickness > 0 && !material.transmissionMap.Valid())
        {
            auto triangles = MakeGlassBoundaryTriangles(m);
            if (!triangles.empty())
                g->glassBoundaries =
                    dev->UploadStaticBuffer(cl, triangles.data(), triangles.size() * sizeof(GlassBoundaryTriangle),
                                            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        }
        g->vertexCount = (UINT)m.vertices.size();
        g->indexCount = (UINT)m.indicies.size();
        ++geometryCreates;
        ++geometryUploads;
        return g;
    }

    MeshObject CreateObject(MeshData &&mesh, const Material &material, ID3D12GraphicsCommandList *cl)
    {
        std::shared_ptr<GPUGeometry> geom = BuildMaterialGeometry(mesh, cl, material);
        return CreateObjectImpl(std::move(geom), std::move(mesh), material);
    }

    // Validate before sharing buffers. The new object keeps its own transform and material.
    MeshObject CreateObjectReusingGeometry(std::shared_ptr<const GPUGeometry> geometry, MeshData &&mesh,
                                           const Material &material)
    {
        if (!geometry)
        {
            printf("[GeometryRetire][error] CreateObjectReusingGeometry rejected: null geometry\n");
            fflush(stdout);
            throw std::runtime_error("CreateObjectReusingGeometry: null geometry");
        }
        if (!ValidateGPUGeometryForReuse(*geometry, mesh))
        {
            printf("[GeometryRetire][error] CreateObjectReusingGeometry rejected: invalid geometry "
                   "(geom vb=%p ib=%p vc=%u/%u ic=%u/%u vbvSize=%u ibvSize=%u fmt=%d)\n",
                   (void *)geometry->vb.Get(), (void *)geometry->ib.Get(), geometry->vertexCount,
                   (UINT)mesh.vertices.size(), geometry->indexCount, (UINT)mesh.indicies.size(),
                   geometry->vbv.SizeInBytes, geometry->ibv.SizeInBytes, (int)geometry->ibv.Format);
            fflush(stdout);
            throw std::runtime_error("CreateObjectReusingGeometry: invalid geometry");
        }
        ++geometrySharedUses;
        return CreateObjectImpl(std::move(geometry), std::move(mesh), material);
    }

    void PrintGeometryStats(const char *tag) const
    {
        printf("[TextureCache] %s geometry: creates=%llu uploads=%llu sharedUses=%llu\n", tag ? tag : "",
               (unsigned long long)geometryCreates, (unsigned long long)geometryUploads,
               (unsigned long long)geometrySharedUses);
        fflush(stdout);
    }

  private:
    MeshObject CreateObjectImpl(std::shared_ptr<const GPUGeometry> geom, MeshData &&mesh, const Material &material)
    {
        MeshObject obj;
        obj.geometry = std::move(geom);
        // These views and owning references alias the shared geometry.
        obj.vb = obj.geometry->vb;
        obj.ib = obj.geometry->ib;
        obj.vbv = obj.geometry->vbv;
        obj.ibv = obj.geometry->ibv;
        obj.mesh = std::move(mesh);

        // Copy before vector growth: the argument may refer to an existing slot.
        obj.materialIndex = scene->StoreMaterial(Material(material));
        Material &stored = scene->materials[obj.materialIndex];
        if (stored.basecolor.Valid())
            stored.flags |= 1;
        if (stored.mr.Valid())
            stored.flags |= 2;
        if (stored.normal.Valid())
            stored.flags |= 4;
        try
        {
            RetainMaterialTextures(obj, stored);
        }
        catch (...)
        {
            scene->ReleaseUnusedMaterial(obj.materialIndex);
            throw;
        } // Reacquire after possible reallocation.
        return obj;
    }

    // Register descriptor references even when runtime instances reuse a material.
  public:
    void RetainMaterialTextures(MeshObject &object, const Material &material)
    {
        object.textureUsers = {material.basecolor, material.mr,       material.normal,
                               material.ao,        material.emissive, material.transmissionMap};
        for (auto texture : object.textureUsers)
            if (texture.Valid())
                rm->AddTextureUser(texture);
    }

    // Reuse geometry and the material slot. The CPU mesh copy keeps per-instance state separate.
    uint32_t CreateGltfMaterial(const GltfMaterial &gmat, ID3D12GraphicsCommandList *cl)
    {
        return scene->StoreMaterial(UploadGltfMaterial(gmat, cl));
    }

    // Each primitive has its own geometry but can share a material.
    MeshObject CreateObjectWithMaterial(MeshData &&mesh, uint32_t materialIndex, ID3D12GraphicsCommandList *cl)
    {
        if (materialIndex >= scene->materials.size())
            throw std::runtime_error("CreateObjectWithMaterial: invalid materialIndex");
        std::shared_ptr<GPUGeometry> geom = BuildMaterialGeometry(mesh, cl, scene->materials[materialIndex]);
        MeshObject obj;
        obj.geometry = geom;
        obj.vb = geom->vb;
        obj.ib = geom->ib;
        obj.vbv = geom->vbv;
        obj.ibv = geom->ibv;
        obj.mesh = std::move(mesh);
        obj.materialIndex = materialIndex;
        RetainMaterialTextures(obj, scene->materials[materialIndex]);
        return obj;
    }

    MeshObject CreateSharedInstance(const MeshObject &source, uint32_t materialIndex)
    {
        if (!source.geometry)
            throw std::runtime_error("CreateSharedInstance: source has no geometry");
        MeshObject obj;
        obj.geometry = source.geometry;
        obj.vb = source.geometry->vb;
        obj.ib = source.geometry->ib;
        obj.vbv = source.geometry->vbv;
        obj.ibv = source.geometry->ibv;
        obj.mesh.modelMat = source.mesh.modelMat;
        obj.mesh.center = source.mesh.center;
        obj.mesh.raidus = source.mesh.raidus; // Instances share immutable CPU/GPU geometry.
        obj.materialIndex = materialIndex;
        RetainMaterialTextures(obj, scene->materials.at(materialIndex));
        ++geometrySharedUses;
        return obj;
    }

  public:
    // Keep the five reserved slots for reuse, but drop the heap relocation records
    // before the last cloud releases the underlying buffers.
    void ClearGaussianViews(int base)
    {
        if (base >= 0)
            ForgetDescriptors(NativeDevice(dev->device), dev->srvHeap.Get(), static_cast<UINT>(base), 5);
    }

    // Per Gaussian, upload two padded float4s for position and DC color, nine covariance
    // floats, 45 remaining SH coefficients and one opacity. Keep staging until the copy fence.
    // Reloads reuse five contiguous SRVs to avoid exhausting the linear heap.
    void CreateGaussianCloud(GaussianCloud &cloud, ID3D12GraphicsCommandList *cl, int srvBase = -1)
    {
        if (cloud.count == 0)
        {
            printf("CreateGaussianCloud: skipping empty cloud\n");
            return;
        }

        if (cloud.materialSurfels)
            DirectX::BoundingBox::CreateFromPoints(cloud.materialCenterBounds, cloud.count,
                                                   reinterpret_cast<const DirectX::XMFLOAT3 *>(cloud.pos.data()),
                                                   sizeof(DirectX::XMFLOAT4));

        UINT reloadSrvIndex = 0;
        auto upload = [&](const void *data, UINT64 bytes, UINT64 elemCount, UINT stride,
                          ComPtr<ID3D12Resource> &dst) -> int
        {
            dst = dev->CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            ComPtr<ID3D12Resource> staging =
                dev->CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            void *p = nullptr;
            staging->Map(0, nullptr, &p);
            memcpy(p, data, (size_t)bytes);
            staging->Unmap(0, nullptr);

            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = dst.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            dev->tracking.Barrier(cl, 1, &b);

            cl->CopyBufferRegion(dst.Get(), 0, staging.Get(), 0, bytes);

            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            dev->tracking.Barrier(cl, 1, &b);

            // A second cloud in this upload batch can replace dst before the copy executes.
            // Keep both resources until the batch's submission fence completes.
            dev->deferredDelete.push_back(staging);
            dev->deferredDelete.push_back(dst);

            if (srvBase < 0)
                return (int)dev->CreateBufferSRV(dst.Get(), (UINT)elemCount, stride);

            const UINT slot = (UINT)srvBase + reloadSrvIndex++;
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.Format = DXGI_FORMAT_UNKNOWN;
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.FirstElement = 0;
            d.Buffer.NumElements = (UINT)elemCount;
            d.Buffer.StructureByteStride = stride;
            d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
            CreateSrv(NativeDevice(dev->device), dst.Get(), &d, dev->srvSlots.Cpu(slot));
            return (int)slot;
        };

        const UINT64 n = cloud.count;
        cloud.srvPos = upload(cloud.pos.data(), n * sizeof(XMFLOAT4), n, 16, cloud.bufPos);
        cloud.srvCov3d = upload(cloud.cov3d.data(), n * 9 * sizeof(float), n * 9, 4, cloud.bufCov3d);
        cloud.srvShDC = upload(cloud.shDC.data(), n * sizeof(XMFLOAT4), n, 16, cloud.bufShDC);
        cloud.srvShRest = upload(cloud.shRest.data(), cloud.shRest.size() * sizeof(float), cloud.shRest.size(), 4,
                                 cloud.bufShRest);
        cloud.srvOpacity = upload(cloud.opacity.data(), n * sizeof(float), n, 4, cloud.bufOpacity);

        printf("CreateGaussianCloud: %llu Gaussians, 5 buffers uploaded (SRVs %d/%d/%d/%d/%d)\n",
               (unsigned long long)n, cloud.srvPos, cloud.srvCov3d, cloud.srvShDC, cloud.srvShRest,
               cloud.srvOpacity);
    }

  public:
    void Initialize(Device &device, ::Scene &cpuScene, GpuResources &textures,
                    D3D12DescriptorHeapAdapter &descriptors, Texture &white, GpuResources &managed)
    {
        dev = &device;
        scene = &cpuScene;
        rm = &textures;
        srvDynamic = &descriptors;
        managed_ = &managed;
        if (!tables_.Init(&device))
            throw std::runtime_error("Scene GPU tables initialization failed");
        fixed_ = descriptors.Allocate(SceneGpuTables::kFixedSrvSlots);
        if (!fixed_.IsValid())
            throw std::runtime_error("Cannot allocate scene fixed views");
        WriteFixedViews(white);
    }

  private:
    void WriteFixedViews(const Texture &white)
    {
        base_ = srvDynamic->DynamicBase() + fixed_.start;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        CreateSrv(NativeDevice(dev->device), white.res.Get(), &view,
                  srvDynamic->CpuAt(fixed_, SceneGpuTables::kWhiteSrvSlot));
        SetEnvironment(hEnvMap);
    }

  public:
    void SetEnvironment(TexHandle handle)
    {
        hEnvMap = handle;
        const Texture &environment = rm->Get(handle);
        const auto environmentView =
            TextureSrvDesc(environment, DXGI_FORMAT_R32G32B32A32_FLOAT, environment.mipLevels);
        CreateSrv(NativeDevice(dev->device), environment.res.Get(), &environmentView,
                  srvDynamic->CpuAt(fixed_, SceneGpuTables::kEnvironmentSrvSlot));
    }
    void SetScene(::Scene &value)
    {
        scene = &value;
        lightFrame_ = {};
        uploadedLights_.clear();
        lightBuildKey_.clear();
    }
    void PrepareLights(const RenderSettings &settings)
    {
        const auto begin = std::chrono::steady_clock::now();
        auto &key = lightBuildScratch_;
        key.clear();
        auto add = [&]<class T>(const T &value)
        {
            const size_t n = key.size();
            key.resize(n + sizeof(T));
            memcpy(key.data() + n, &value, sizeof(T));
        };
        add(scene->Identity());
        add(scene->Lights().HistoryVersion());
        add(scene->hasWorldBounds);
        add(scene->worldBoundsMin);
        add(scene->worldBoundsMax);
        add(scene->worldRadius);
        add(scene->areaTarget);
        const auto *object = scene->TryGetObject(scene->bunnyHandle);
        if (!object && scene->ObjectCount())
            object = &scene->ObjectAt(0);
        add(object ? object->renderId : 0u);
        add(object ? object->mesh.center : XMFLOAT3{});
        add(object ? object->mesh.raidus : 0.f);
        add(settings.shadowMapResolution);
        add(settings.localShadowMapResolution);
        add(settings.shadowBiasTexels);
        add(settings.directionalShadowBiasScale);
        add(settings.areaLightEnabled);
        add(settings.areaLightSizeScale);
        add(settings.areaLightHeightScale);
        add(settings.areaLightLateral);
        add(settings.areaLightLeScale);
        const bool historyChanged = key != lightBuildKey_;
        const auto lightsVersion = scene->Lights().Version();
        const bool inputsChanged = historyChanged || lightsVersion != preparedLightsVersion_;
        if (!settings.lightFrameCacheEnabled || inputsChanged)
        {
            // Keep the last complete frame if an invalid light aborts preflight.
            BuildLightFrame(*scene, settings, pendingLightFrame_);
            std::swap(lightFrame_, pendingLightFrame_);
            if (inputsChanged)
                ++lightFrameRevision_;
            if (historyChanged)
                ++lightFrameHistoryRevision_;
            preparedLightsVersion_ = lightsVersion;
            lightBuildKey_ = key;
            ++lightFrameBuildCount;
        }
        // This CPU preflight runs before per-frame GPU command recording and
        // map destruction/allocation, including when the light-frame cache hits.
        if (settings.shadowMode != 2)
        {
            if (settings.DirectionalShadowsNeeded())
                PlanShadowArray("Directional", settings.shadowMapResolution, lightFrame_.directionalShadowCount);
            if (settings.SpotShadowMapsNeeded())
                PlanShadowArray("Spot", settings.localShadowMapResolution, lightFrame_.spotShadowCount);
            if (settings.PointShadowMapsNeeded())
                PlanShadowArray("Point", settings.localShadowMapResolution, lightFrame_.pointShadowCount, 6);
        }
        lightPrepareCpuMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    }
    void UploadLights(CommandContext &commands)
    {
        if (!managed_)
            throw std::runtime_error("Light upload requires GPU resources");
        const size_t count = lightFrame_.lights.size();
        if (!lightBuffer_.Valid())
        {
            BufferDesc desc;
            desc.stride = sizeof(GpuLight);
            desc.capacity = (std::max<UINT64>)(1, count);
            lightBuffer_ = managed_->CreateBuffer("Scene.LightBuffer", desc);
        }
        managed_->EnsureCapacity(lightBuffer_, (std::max<UINT64>)(1, count), commands);
        const bool unchanged = count == uploadedLights_.size() &&
                               (count == 0 || std::memcmp(lightFrame_.lights.data(), uploadedLights_.data(),
                                                          count * sizeof(GpuLight)) == 0);
        if (!unchanged && count != 0)
        {
            const auto bytes = std::as_bytes(std::span(lightFrame_.lights));
            managed_->Upload(lightBuffer_, bytes, commands);
        }
        if (!unchanged)
            uploadedLights_ = lightFrame_.lights;
    }
    const LightFrameData &LightFrame() const { return lightFrame_; }
    // Includes effective Rect size, position and emission after interactive controls.
    uint64_t LightFrameRevision() const { return lightFrameRevision_; }
    // Continuous light motion updates sampling without restarting temporal histories.
    uint64_t LightFrameHistoryRevision() const { return lightFrameHistoryRevision_; }
    const GpuBuffer &LightBuffer() const { return lightBuffer_; }
    double lightPrepareCpuMs = 0.0;
    uint64_t lightFrameBuildCount = 0;
    void Synchronize(const GpuIdleToken &idle)
    {
        idle.Validate();
        const UINT64 needed64 = SceneGpuTables::DescriptorCount(*scene);
        if (needed64 > UINT_MAX)
            throw std::overflow_error("Scene descriptor count overflow");
        UINT needed = (std::max)(1u, static_cast<UINT>(needed64));
        if (!data_.IsValid() || data_.count < needed)
        {
            UINT capacity = data_.IsValid() ? data_.count : 1;
            while (capacity < needed)
            {
                if (capacity > UINT_MAX / 2)
                    throw std::overflow_error("Scene descriptor capacity overflow");
                capacity *= 2;
            }
            if (data_.IsValid())
            {
                srvDynamic->Retire(data_, 0);
                srvDynamic->Collect(0);
            }
            srvDynamic->EnsureCapacity(srvDynamic->Used() + capacity, idle);
            data_ = srvDynamic->Allocate(capacity);
            if (!data_.IsValid())
            {
                srvDynamic->EnsureCapacity(srvDynamic->Capacity() + capacity, idle);
                data_ = srvDynamic->Allocate(capacity);
            }
            if (!data_.IsValid())
                throw std::runtime_error("Cannot allocate scene descriptor table");
        }
        WriteTables();
    }

    // With two frames in flight at most one previous upload pair is busy at BeginFrame.
    // Allocate a spare only for edits that overlap GPU reads. Never relocate the heap here.
    bool TryReplaceTables(ID3D12Fence *fence, UINT64 submitted)
    {
        const UINT64 completed = fence->GetCompletedValue();
        if (completed >= submitted || completed < spareFence_ || !data_.IsValid() ||
            SceneGpuTables::DescriptorCount(*scene) > data_.count)
            return false;
        auto nextData = srvDynamic->TryAllocateWithoutGrowth(data_.count);
        if (!nextData.IsValid())
            return false;
        auto nextFixed = srvDynamic->TryAllocateWithoutGrowth(SceneGpuTables::kFixedSrvSlots);
        if (!nextFixed.IsValid())
        {
            srvDynamic->Retire(nextData, 0);
            srvDynamic->Collect(0);
            return false;
        }
        if (!spare_.Ready() && !spare_.Init(dev))
            throw std::runtime_error("Cannot initialize scene tables for deletion");
        std::swap(spare_, tables_);
        spareFence_ = submitted;
        srvDynamic->Retire(fixed_, submitted);
        srvDynamic->Retire(data_, submitted);
        fixed_ = nextFixed;
        data_ = nextData;
        WriteFixedViews(rm->Get(hPlaceholder));
        WriteTables();
        return true;
    }
    ::Scene &Cpu() const { return *scene; }
    GpuResources &Textures() const { return *rm; }
    SceneGpuTables &Tables() { return tables_; }
    const SceneGpuTables &Tables() const { return tables_; }
    UINT DescriptorBase() const { return base_; }
    UINT DescriptorCapacity() const { return data_.count + SceneGpuTables::kFixedSrvSlots; }
    UINT InstanceSrvIndex() const { return base_ + 2; }
    UINT MaterialSrvIndex() const { return base_ + 3; }
    D3D12_CPU_DESCRIPTOR_HANDLE CpuBase() const { return srvDynamic->Cpu(fixed_); }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuBase() const { return srvDynamic->Gpu(fixed_); }
    ID3D12DescriptorHeap *Heap() const { return srvDynamic->Heap(); }
    ID3D12Resource *InstanceBuffer() const { return tables_.InstanceBuffer(); }
    GpuBuffer Instances() const { return managed_->ImportBuffer(InstanceBuffer(), sizeof(InstanceGpuData)); }
    ID3D12Resource *MaterialBuffer() const { return tables_.MaterialBuffer(); }
    GpuBuffer Materials() const { return managed_->ImportBuffer(MaterialBuffer(), sizeof(MaterialGpuData)); }
    void RequireAccelerationStructures() { accelerationRequested_ = true; }
    bool NeedsAccelerationStructures() const { return accelerationRequested_; }
    ID3D12Resource *Tlas() const { return accelerationStructures.TlasResource(); }
    AccelerationStructureManager accelerationStructures;

  private:
    void WriteTables()
    {
        const UINT dataBase = srvDynamic->DynamicBase() + data_.start;
        tables_.Rebuild(*scene, rm, Heap(), dataBase, base_ + SceneGpuTables::kWhiteSrvSlot, data_.count);
        StructuredSrv(tables_.InstanceBuffer(), sizeof(InstanceGpuData), 2);
        StructuredSrv(tables_.MaterialBuffer(), sizeof(MaterialGpuData), 3);
    }
    void StructuredSrv(ID3D12Resource *resource, UINT stride, UINT offset)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_UNKNOWN;
        view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.NumElements = static_cast<UINT>(resource->GetDesc().Width / stride);
        view.Buffer.StructureByteStride = stride;
        CreateSrv(NativeDevice(dev->device), resource, &view, srvDynamic->CpuAt(fixed_, offset));
    }
    UINT base_ = 0;
    DescriptorAllocationHandle fixed_{}, data_{};
    bool accelerationRequested_ = false;
    GpuResources *managed_ = nullptr;
    LightFrameData lightFrame_, pendingLightFrame_;
    std::vector<std::byte> lightBuildKey_, lightBuildScratch_;
    uint64_t lightFrameRevision_ = 0;
    uint64_t lightFrameHistoryRevision_ = 0;
    uint64_t preparedLightsVersion_ = 0;
    std::vector<GpuLight> uploadedLights_;
    GpuBuffer lightBuffer_;
    SceneGpuTables tables_, spare_;
    UINT64 spareFence_ = 0;
};
