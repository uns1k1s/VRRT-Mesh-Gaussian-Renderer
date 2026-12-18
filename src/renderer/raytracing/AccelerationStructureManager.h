#pragma once
#include "../resources/GpuResources.h"
#include "../resources/GpuDeferredRelease.h"
// Share a BLAS across instances of the same geometry. Size the TLAS and scratch
// from prebuild information at maximum capacity so topology changes can reuse them.
// Keep upload descriptors per frame in flight. Serialize ray reads and AS writes
// with UAV barriers, including when reusing scratch.
#include <windows.h> // HANDLE / WaitForSingleObject
#include <d3d12.h>
#include <wrl.h> // ComPtr
#include <DirectXMath.h>
#include <cstdio>
#include <cstring> // memcpy
#include <vector>
#include <cstdint>
#include <array>
#include <chrono>
#include <bit>

#include "../scene/Scene.h" // MeshObject / Scene

using Microsoft::WRL::ComPtr;

#include "OpacityMicromaps.h"
class AccelerationStructureManager
{
    std::shared_ptr<opacity::Resources> opacity_;

  public:
    ID3D12Resource *OpacityLights() const { return opacity::lights(opacity_); }
    ID3D12Resource *OpacityTlas() const { return opacity::tlas(opacity_); }
    opacity::Mode ActiveOpacityMode(const Scene &scene) const
    {
        if (!opacity::viewerMip2())
            return opacity::mode();
        return viewerOpacityActive_ && opacityKey_[0] == scene.Identity() && !scene.Empty()
                   ? opacity::linkedMode(opacity_)
                   : opacity::Mode::Off;
    }
    static constexpr UINT kFrames = 2; // Matches allocator slots, independent of the swap chain.
    static constexpr UINT kNoBlas = 0xFFFFFFFFu;

    struct BlasCacheEntry
    {
        UINT64 vbVA = 0;
        UINT64 ibVA = 0;
        UINT32 vertexCount = 0;
        UINT32 indexCount = 0;
        ComPtr<ID3D12Resource> blas; // BLAS result
        ComPtr<ID3D12Resource> scratch;
        UINT64 resultBytes = 0;
        UINT64 scratchBytes = 0;
        // Masked geometry must report nonopaque ray candidates.
        bool nonOpaque = false;
        bool emitter = false;
        // Hold the geometry until the last BLAS reference has passed its retirement fence.
        std::shared_ptr<const GPUGeometry> geometry;
    };

    // Finish the initial build before recording any DXR consumers.
    bool Build(ID3D12Device *device, ID3D12Device5 *device5, ID3D12CommandQueue *queue,
               ID3D12GraphicsCommandList *cmdList, ID3D12GraphicsCommandList4 *cmdList4, ID3D12Fence *fence,
               HANDLE fenceEvent, UINT64 *fenceValuePtr, Scene &scene, GpuResources &resources)
    {
        if (built_)
            return true;
        if (!device || !queue || !cmdList || !cmdList4 || !fence || !fenceEvent)
        {
            Fail("Build: null interface");
            return false;
        }
        if (scene.ObjectCount() > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE)
        {
            Fail("Build: scene.ObjectCount() exceeds capacity_");
            return false;
        }

        device_ = device;
        fence_ = fence;
        fenceEvent_ = fenceEvent;
        submittedFence_ = fenceValuePtr;

        ComPtr<ID3D12Device5> device5Local;
        if (device5 == nullptr)
        {
            HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device5Local));
            if (FAILED(hr) || device5Local.Get() == nullptr)
            {
                Fail("ID3D12Device5 QI", hr);
                return false;
            }
            device5Owned_ = device5Local; // Keep the queried interface alive for subsequent rebuilds.
            device5 = device5Owned_.Get();
        }
        device5_ = device5;

        HRESULT hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&buildAllocator_));
        if (FAILED(hr) || buildAllocator_.Get() == nullptr)
        {
            Fail("build command allocator", hr);
            return false;
        }
        hr = cmdList->Reset(buildAllocator_.Get(), nullptr);
        if (FAILED(hr))
        {
            Fail("Build: command list Reset", hr);
            return false;
        }

        if (!MapSceneBlas(cmdList4, scene))
            return false;

        printf("[DXR][BLAS] %u unique geometries → %u BLAS(cache reuse)\n", (unsigned)scene.ObjectCount(),
               (unsigned)blasCache_.size());
        for (UINT i = 0; i < (UINT)blasCache_.size(); ++i)
        {
            const BlasCacheEntry &e = blasCache_[i];
            printf("[DXR][BLAS] #%u tris=%u result=%llu scratch=%llu\n", i, e.indexCount / 3,
                   (unsigned long long)e.resultBytes, (unsigned long long)e.scratchBytes);
        }

        {
            UINT opaqueCount = 0, nonOpaqueCount = 0;
            for (const BlasCacheEntry &e : blasCache_)
            {
                if (e.nonOpaque)
                    ++nonOpaqueCount;
                else
                    ++opaqueCount;
            }
            size_t maskInstances = 0, doubleSidedInstances = 0;
            for (size_t i = 0; i < scene.ObjectCount(); ++i)
            {
                const MeshObject &o = scene.ObjectAt(i);
                if (o.materialIndex >= scene.materials.size())
                    continue;
                const Material &m = scene.materials[o.materialIndex];
                if (m.alphaMode == 1u)
                    ++maskInstances;
                if (m.doubleSided)
                    ++doubleSidedInstances;
            }
            printf("[DXR][Alpha] BLAS opacity: opaque=%u nonOpaque=%u | instances: mask=%zu doubleSided=%zu "
                   "(doubleSided instances use TRIANGLE_CULL_DISABLE)\n",
                   opaqueCount, nonOpaqueCount, maskInstances, doubleSidedInstances);
            fflush(stdout);
        }

        const UINT instanceCount = (UINT)scene.ObjectCount();
        if (!SetupTlasCapacity(instanceCount))
            return false;

        StageInstanceDescs(scene);
        if (!UploadInstanceDescs(0))
            return false;
        RecordTlas(cmdList4, TlasBuild(0, instanceCount), tlasScratch_.Get());
        if (instanceCount && !opacity::viewerMip2())
            opacity_ =
                opacity::build(device5_, cmdList4, scene, lastDescs_, resources, FindResourceStates(device_), 0);

        if (!SubmitAndWait(queue, cmdList, fence, fenceEvent, fenceValuePtr))
            return false;

        opacity::retireUploads(opacity_);
        built_ = true;
        instanceCount_ = instanceCount;
        lastSignature_ = ComputeSceneSignature(scene);
        printf("[DXR][Scene] Multi-mesh acceleration structures built\n");
        fflush(stdout);
        return true;
    }

    // Update before tracing. Refit changed instance transforms in place.
    // A topology change requires a full build and a fresh object-to-BLAS mapping.
    bool UpdateTlasInstances(ID3D12GraphicsCommandList4 *cmdList4, UINT frameIndex, Scene &scene)
    {
        if (!built_ || cmdList4 == nullptr || tlas_.Get() == nullptr)
            return false;
        if (!opacity::viewerMip2())
            opacity::validateScene(opacity_, scene);
        if (frameIndex >= kFrames)
            frameIndex = 0;

        const UINT count = (UINT)scene.ObjectCount();
        if (count > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE)
        {
            if (!warnedInstanceRange_)
            {
                warnedInstanceRange_ = true;
                WarnOnce("UpdateTlasInstances: instance count out of range");
            }
            return false;
        }

        if (count > capacity_)
        {
            if (!SetupTlasCapacity(count))
                return false;
            lastSignature_ = 0;
        }
        const UINT64 signature = ComputeSceneSignature(scene);
        const bool topologyChanged = (signature != lastSignature_) || (count != instanceCount_);
        if (topologyChanged && !opacity::viewerMip2() && opacity::singleMip() && !opacity_)
            for (size_t i = 0; i < count; ++i)
                if (ObjectUsesMask(scene, scene.ObjectAt(i)))
                    throw std::runtime_error("Mip 0 scene gained MASK geometry; restart to bake");
        const UINT previousCount = instanceCount_;

        if (topologyChanged)
        {
            const auto previousBlas = blasCache_.size();
            if (!MapSceneBlas(cmdList4, scene))
                return false;
            for (size_t i = previousBlas; i < blasCache_.size(); ++i)
            {
                const auto &e = blasCache_[i];
                printf("[DXR][BLAS] #%zu (runtime) tris=%u result=%llu scratch=%llu\n", i, e.indexCount / 3,
                       (unsigned long long)e.resultBytes, (unsigned long long)e.scratchBytes);
            }
        }

        viewerOpacityActive_ = false;
        const bool descriptorsChanged = StageInstanceDescs(scene);
        if (!topologyChanged && !descriptorsChanged)
            return true;
        if (!opacity::viewerMip2() && opacity_)
            throw std::runtime_error("Static micromap study requires a restart after scene edits");
        if (!UploadInstanceDescs(frameIndex))
            return false;

        if (topologyChanged)
        {
            RecordTlas(cmdList4, TlasBuild(frameIndex, count), tlasScratch_.Get());
            printf("[DXR][TLAS] rebuild submitted (instances: %u -> %u)\n", previousCount, count);
            fflush(stdout);
        }
        else
        {
            auto refit = TlasBuild(frameIndex, count);
            refit.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            refit.SourceAccelerationStructureData = refit.DestAccelerationStructureData;
            RecordTlas(cmdList4, refit, tlasUpdateScratch_.Get());
            // Only log the first three refits.
            ++tlasRefitCount_;
            if (tlasRefitCount_ <= 3)
            {
                printf("[DXR][TLAS] update submitted #%u (frameIndex=%u)\n", tlasRefitCount_, frameIndex);
                fflush(stdout);
            }
        }

        instanceCount_ = count;
        lastSignature_ = signature;
        return true;
    }

    // Retire the BLAS with its geometry after the last instance leaves the scene.
    bool RetireGeometryBlas(const std::shared_ptr<const GPUGeometry> &geometry, uint64_t lastUsedFence)
    {
        if (!geometry)
            return false;
        const bool retired = RetireMatchingEntries(
                                 blasCache_, retiredBlas_, [&](const auto &entry)
                                 { return entry.geometry.get() == geometry.get(); }, lastUsedFence) > 0;
        if (retired)
        {
            objectBlasIndex_.clear();
            lastSignature_ = 0;
        }
        return retired;
    }
    size_t CollectRetiredBlas(uint64_t completedFence)
    {
        const size_t before = retiredBlas_.size();
        std::erase_if(retiredBlas_, [&](const RetiredBlasEntry &e) { return e.fenceValue <= completedFence; });
        const size_t released = before - retiredBlas_.size();
        if (released)
            printf("[DXR][BLAS] retired BLAS released=%zu pending=%zu (completedFence=%llu)\n", released,
                   retiredBlas_.size(), (unsigned long long)completedFence);
        return released;
    }
    size_t PendingRetiredBlas() const { return retiredBlas_.size(); }

    ID3D12Resource *TlasResource() const { return tlas_.Get(); }
    // The sample's LightBVH contains only opaque emitters. Instance descriptors
    // reference the existing BLAS and preserve their material/geometry mapping.
    ID3D12Resource *PrepareEmitterTlas(ID3D12GraphicsCommandList4 *list, UINT frame)
    {
        if (emitterRevision_ == descriptorRevision_)
            return emitterCount_ ? emitterTlas_.Get() : nullptr;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> lights;
        for (const auto &instance : lastDescs_)
            if ((instance.InstanceMask & 3u) == 3u && instance.AccelerationStructure)
                lights.push_back(instance);
        const UINT count = UINT(lights.size());
        if (!count)
        {
            emitterRevision_ = descriptorRevision_;
            emitterCount_ = 0;
            return nullptr;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.NumDescs = count;
        if (count > emitterCapacity_)
        {
            if (emitterCapacity_ && fence_->GetCompletedValue() < *submittedFence_)
            {
                CHECK_HR(fence_->SetEventOnCompletion(*submittedFence_, fenceEvent_));
                WaitForSingleObject(fenceEvent_, INFINITE);
            }
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
            device5_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
            ComPtr<ID3D12Resource> tlas, scratch, descs;
            if (!info.ResultDataMaxSizeInBytes ||
                !CreateDefaultBuffer(Align256(info.ResultDataMaxSizeInBytes),
                                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &tlas) ||
                !CreateDefaultBuffer(ScratchAllocSize(info.ScratchDataSizeInBytes), D3D12_RESOURCE_STATE_COMMON,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &scratch) ||
                !CreateUploadBuffer(UINT64(kFrames) * count * sizeof(lights[0]), &descs))
                throw std::runtime_error("Could not allocate emitter TLAS");
            emitterTlas_ = std::move(tlas);
            emitterScratch_ = std::move(scratch);
            emitterDescs_ = std::move(descs);
            emitterCapacity_ = count;
        }
        const UINT64 offset = UINT64(frame % kFrames) * emitterCapacity_ * sizeof(lights[0]);
        void *mapped;
        const D3D12_RANGE noRead{};
        CHECK_HR(emitterDescs_->Map(0, &noRead, &mapped));
        std::memcpy(static_cast<char *>(mapped) + offset, lights.data(), count * sizeof(lights[0]));
        const D3D12_RANGE written{SIZE_T(offset), SIZE_T(offset + count * sizeof(lights[0]))};
        emitterDescs_->Unmap(0, &written);
        build.Inputs.InstanceDescs = emitterDescs_->GetGPUVirtualAddress() + offset;
        build.DestAccelerationStructureData = emitterTlas_->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = emitterScratch_->GetGPUVirtualAddress();
        RecordUavBarrier(list, emitterTlas_.Get());
        RecordUavBarrier(list, emitterScratch_.Get());
        list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        RecordUavBarrier(list, emitterTlas_.Get());
        emitterRevision_ = descriptorRevision_;
        emitterCount_ = count;
        return emitterTlas_.Get();
    }
    UINT Capacity() const { return capacity_; }
    UINT InstanceCount() const { return instanceCount_; }
    UINT BlasCount() const { return (UINT)blasCache_.size(); }
    UINT BlasIndexForObject(size_t objIndex) const
    {
        return (objIndex < objectBlasIndex_.size()) ? objectBlasIndex_[objIndex] : kNoBlas;
    }
    bool Built() const { return built_; }
    UINT64 TlasResultBytes() const { return tlasResultBytes_; }
    UINT64 TlasUpdateScratchBytes() const { return tlasUpdateScratchBytes_; }

    void RefreshViewerOpacity(const Scene &scene, GpuResources &resources)
    {
        CollectOpacity();
        if (opacity_)
            InvalidateStaleOpacity(scene, resources);
    }

  private:
    void CollectOpacity()
    {
        const UINT64 complete = fence_->GetCompletedValue();
        std::erase_if(retiredOpacity_,
                      [&](const auto &entry)
                      {
                          if (entry.fence > complete)
                              return false;
                          opacity::forgetStates(entry.resources);
                          return true;
                      });
        if (opacityUploadFence_ && opacityUploadFence_ <= complete)
        {
            opacity::retireUploads(opacity_);
            opacityUploadFence_ = 0;
        }
        viewerOpacityActive_ = false;
    }

    void InvalidateStaleOpacity(const Scene &scene, GpuResources &resources)
    {
        // Alpha/UV geometry changes invalidate the linkage. Rigid transforms,
        // emission and render history only affect TLAS instances or lighting.
        uint64_t alphaRevision = 1469598103934665603ull;
        const auto add = [&](uint64_t value) { alphaRevision = (alphaRevision ^ value) * 1099511628211ull; };
        for (size_t i = 0; i < scene.ObjectCount(); ++i)
        {
            const auto &object = scene.ObjectAt(i);
            const auto &material = scene.materials.at(object.materialIndex);
            if (material.alphaMode != 1)
                continue;
            const auto *tex = resources.TryGet(material.basecolor);
            add(i);
            add(object.vbv.BufferLocation);
            add(object.ibv.BufferLocation);
            add(object.geometry->vertexCount);
            add(object.geometry->indexCount);
            add(object.rayProxy);
            add(material.flags & 1u);
            add(std::bit_cast<uint32_t>(material.baseColorFactor.w));
            add(std::bit_cast<uint32_t>(material.alphaCutoff));
            add(tex ? reinterpret_cast<uintptr_t>(tex->res.Get()) : 0);
            add(tex ? tex->contentVersion : UINT64_MAX);
        }
        const std::array key{scene.Identity(), scene.topologyVersion, alphaRevision};
        const auto now = std::chrono::steady_clock::now();
        if (key != opacityKey_)
        {
            const bool newScene = opacityKey_[0] != key[0];
            if (opacity_)
            {
                retiredOpacity_.push_back({*submittedFence_, opacity_});
                opacity_.reset();
            }
            opacityUploadFence_ = 0;
            opacityKey_ = key;
            opacityAttempted_ = false;
            // Scene switches bake immediately. Changing alpha repeatedly
            // uses the ordinary AS until the edit settles.
            opacityReadyAt_ = newScene ? now : now + std::chrono::milliseconds(200);
        }
    }

  public:
    void UpdateViewerOpacity(ID3D12GraphicsCommandList4 *list, UINT frameIndex, const Scene &scene,
                             GpuResources &resources)
    {
        CollectOpacity();
        InvalidateStaleOpacity(scene, resources);
        if (!opacityAttempted_ && std::chrono::steady_clock::now() >= opacityReadyAt_)
        {
            opacityAttempted_ = true;
            opacity_ = opacity::build(device5_, list, scene, lastDescs_, resources, FindResourceStates(device_),
                                      frameIndex);
            opacityInstanceRevision_ = descriptorRevision_;
            printf("[OMM] viewer scene=%s linked=%s\n", scene.config.name.c_str(), OpacityTlas() ? "yes" : "no");
            if (OpacityTlas())
                opacityUploadFence_ = *submittedFence_ + 1;
            else if (opacity_)
            {
                // Failed attempts can have already recorded build commands.
                retiredOpacity_.push_back({*submittedFence_ + 1, opacity_});
                opacity_.reset();
            }
        }
        if (OpacityTlas() && opacityInstanceRevision_ != descriptorRevision_)
        {
            if (!opacity::updateInstances(opacity_, list, frameIndex, lastDescs_))
            {
                retiredOpacity_.push_back({*submittedFence_ + 1, opacity_});
                opacity_.reset();
                opacityUploadFence_ = 0;
            }
            opacityInstanceRevision_ = descriptorRevision_;
        }
        viewerOpacityActive_ = OpacityTlas() != nullptr;
    }

  private:
    struct RetiredOpacity
    {
        UINT64 fence;
        std::shared_ptr<opacity::Resources> resources;
    };
    std::vector<RetiredOpacity> retiredOpacity_;
    std::array<uint64_t, 3> opacityKey_{};
    uint64_t opacityInstanceRevision_ = 0;
    std::chrono::steady_clock::time_point opacityReadyAt_{};
    UINT64 opacityUploadFence_ = 0;
    bool viewerOpacityActive_ = false;
    bool opacityAttempted_ = false;

    UINT capacity_ = 0;
    ComPtr<ID3D12Resource> emitterTlas_, emitterScratch_, emitterDescs_;
    UINT emitterCapacity_ = 0, emitterCount_ = 0;
    uint64_t descriptorRevision_ = 0, emitterRevision_ = UINT64_MAX;
    ID3D12Fence *fence_ = nullptr;
    HANDLE fenceEvent_ = nullptr;
    UINT64 *submittedFence_ = nullptr;
    // Only MASK geometry needs candidate alpha tests. Color decals are masked out in the TLAS.
    static bool ObjectUsesMask(const Scene &scene, const MeshObject &o)
    {
        if (o.materialIndex >= scene.materials.size())
            return false;
        return scene.materials[o.materialIndex].alphaMode == 1u;
    }
    static bool IsEmitter(const Scene &scene, const MeshObject &o)
    {
        return o.materialIndex < scene.materials.size() && scene.materials[o.materialIndex].Emits();
    }

    // Transpose the DirectXMath row-vector transform into DXR's row-major 3x4
    // column-vector representation, including translation.
    static void MakeInstanceTransform(const DirectX::XMFLOAT4X4 &m, float out[3][4])
    {
        out[0][0] = m._11;
        out[0][1] = m._21;
        out[0][2] = m._31;
        out[0][3] = m._41;
        out[1][0] = m._12;
        out[1][1] = m._22;
        out[1][2] = m._32;
        out[1][3] = m._42;
        out[2][0] = m._13;
        out[2][1] = m._23;
        out[2][2] = m._33;
        out[2][3] = m._43;
    }

    // Leave transforms out of the topology signature so rigid motion can use refits.
    static UINT64 ComputeSceneSignature(const Scene &scene)
    {
        UINT64 h = 1469598103934665603ull;
        auto mix = [&h](UINT64 v)
        {
            for (int i = 0; i < 8; ++i)
            {
                h ^= (v & 0xFFull);
                h *= 1099511628211ull;
                v >>= 8;
            }
        };
        mix((UINT64)scene.ObjectCount());
        mix(scene
                .topologyVersion); // Replacing objects can preserve counts and geometry while invalidating the mapping.
        scene.ForEachObject(
            [&](ObjectHandle, const MeshObject &o)
            {
                mix(o.vbv.BufferLocation);
                mix(o.ibv.BufferLocation);
                mix((UINT64)o.geometry->vertexCount);
                mix((ObjectUsesMask(scene, o) ? 1ull : 0ull) | (IsEmitter(scene, o) ? 2ull : 0ull) |
                    (o.materialIndex < scene.materials.size() &&
                             scene.materials[o.materialIndex].dielectric.transmission > 0
                         ? 4ull
                         : 0ull));
                mix((UINT64)o.geometry->indexCount);
            });
        return h;
    }

    static UINT64 Align256(UINT64 v) { return (v + 255ull) & ~255ull; }
    // Even zero-byte scratch requests need a valid, aligned address.
    static UINT64 ScratchAllocSize(UINT64 reported) { return Align256(reported ? reported : 1ull); }

    void WarnOnce(const char *what)
    {
        printf("[DXR][AS] %s\n", what);
        fflush(stdout);
    }

    static void Fail(const char *what, HRESULT hr = S_OK)
    {
        printf("[DXR][AS] FAILED: %s (hr = 0x%08lX)\n", what, (unsigned long)hr);
        fflush(stdout);
    }

    D3D12_GPU_VIRTUAL_ADDRESS InstanceDescSlotVA(UINT frameIndex) const
    {
        return instanceDescs_->GetGPUVirtualAddress() +
               (UINT64)frameIndex * capacity_ * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
    }

    bool StageInstanceDescs(const Scene &scene)
    {
        const auto count = static_cast<UINT>(scene.ObjectCount());
        pendingDescs_.resize(count);
        for (UINT i = 0; i < count; ++i)
        {
            D3D12_RAYTRACING_INSTANCE_DESC desc = {};
            MakeInstanceTransform(scene.ObjectAt(i).mesh.modelMat, desc.Transform);
            desc.InstanceID = i; // InstanceID indexes the shading table.
            const MeshObject &mo = scene.ObjectAt(i);
            // Opaque, emissive, dielectric and Gaussian proxy queries each have their own bit.
            const Material &material = scene.materials.at(mo.materialIndex);
            // Keep instance indices stable. PSR, GI and visibility rays all hit the receiver.
            desc.InstanceMask = material.colorDecal
                                    ? 0u
                                    : (material.dielectric.transmission > 0 ? 4u : 1u) |
                                          (IsEmitter(scene, mo) ? 2u : 0u) | (mo.rayProxy ? 8u : 0u);
            desc.InstanceContributionToHitGroupIndex = 0;
            UINT instFlags = (UINT)D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
            if (mo.materialIndex < scene.materials.size() && scene.materials[mo.materialIndex].doubleSided)
            {
                instFlags |= (UINT)D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            }
            desc.Flags = instFlags;
            const UINT blasIndex = (i < objectBlasIndex_.size()) ? objectBlasIndex_[i] : kNoBlas;
            desc.AccelerationStructure = (blasIndex != kNoBlas && blasIndex < blasCache_.size())
                                             ? blasCache_[blasIndex].blas->GetGPUVirtualAddress()
                                             : 0;
            pendingDescs_[i] = desc;
        }
        return lastDescs_.size() != count ||
               (count && std::memcmp(lastDescs_.data(), pendingDescs_.data(),
                                     size_t(count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC)) != 0);
    }

    // Write only the frame slot whose fence has completed.
    bool UploadInstanceDescs(UINT frameIndex)
    {
        if (!instanceDescs_ || pendingDescs_.size() > capacity_ || frameIndex >= kFrames)
            return false;
        if (pendingDescs_.empty())
        {
            lastDescs_.clear();
            ++descriptorRevision_;
            return true;
        }
        const size_t bytes = pendingDescs_.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        void *mapped = nullptr;
        HRESULT hr = instanceDescs_->Map(0, nullptr, &mapped);
        if (FAILED(hr) || mapped == nullptr)
        {
            Fail("instance desc Map", hr);
            return false;
        }

        BYTE *slotBase = (BYTE *)mapped + (size_t)frameIndex * capacity_ * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        std::memcpy(slotBase, pendingDescs_.data(), bytes);
        lastDescs_.swap(pendingDescs_);
        ++descriptorRevision_;
        instanceDescs_->Unmap(0, nullptr);
        return true;
    }

    bool MapSceneBlas(ID3D12GraphicsCommandList4 *list, const Scene &scene)
    {
        objectBlasIndex_.resize(scene.ObjectCount());
        for (size_t i = 0; i < scene.ObjectCount(); ++i)
        {
            const auto &object = scene.ObjectAt(i);
            if (!object.geometry || object.materialIndex >= scene.materials.size())
            {
                Fail("BLAS: invalid geometry or material");
                return false;
            }
            objectBlasIndex_[i] = CreateOrGetBlas(list, object, scene.materials[object.materialIndex]);
            if (objectBlasIndex_[i] == kNoBlas)
                return false;
        }
        return true;
    }

    UINT CreateOrGetBlas(ID3D12GraphicsCommandList4 *cmdList4, const MeshObject &obj, const Material &material)
    {
        const bool nonOpaque = material.alphaMode == 1u;
        const bool emitter = material.Emits();
        const UINT vertexCount = obj.geometry->vertexCount;
        const UINT indexCount = obj.geometry->indexCount;
        const UINT64 vbVA = obj.vbv.BufferLocation;
        const UINT64 ibVA = obj.ibv.BufferLocation;

        if (vertexCount == 0 || indexCount < 3)
        {
            Fail("BLAS: mesh empty");
            return kNoBlas;
        }
        if (vbVA == 0 || ibVA == 0 || obj.vbv.StrideInBytes == 0)
        {
            Fail("BLAS: invalid VB/IB view");
            return kNoBlas;
        }
        if (obj.ibv.Format != DXGI_FORMAT_R32_UINT && obj.ibv.Format != DXGI_FORMAT_R16_UINT)
        {
            Fail("BLAS: index format is not 16/32-bit uint");
            return kNoBlas;
        }
        const UINT indexStride = (obj.ibv.Format == DXGI_FORMAT_R16_UINT) ? 2u : 4u;
        if ((UINT64)obj.vbv.SizeInBytes < (UINT64)vertexCount * obj.vbv.StrideInBytes ||
            (UINT64)obj.ibv.SizeInBytes < (UINT64)indexCount * indexStride)
        {
            Fail("BLAS: VB/IB view smaller than mesh data");
            return kNoBlas;
        }

        for (UINT i = 0; i < (UINT)blasCache_.size(); ++i)
        {
            const BlasCacheEntry &e = blasCache_[i];
            const bool sameGeometry = obj.geometry && e.geometry.get() == obj.geometry.get();
            if (e.nonOpaque == nonOpaque && e.emitter == emitter &&
                (sameGeometry ||
                 (e.vbVA == vbVA && e.ibVA == ibVA && e.vertexCount == vertexCount && e.indexCount == indexCount)))
            {
                return i;
            }
        }

        D3D12_RAYTRACING_GEOMETRY_DESC geometry = {};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        // Masked triangles need an opacity test in the shader. Keep hardware acceptance for opaque hits.
        geometry.Flags = nonOpaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.Transform3x4 = 0; // The node transform is already baked into the vertices.
        if (emitter)
            geometry.Flags |= D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;
        geometry.Triangles.IndexFormat = obj.ibv.Format;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT; // Vertex.pos is an XMFLOAT3 at offset 0.
        geometry.Triangles.IndexCount = indexCount;
        geometry.Triangles.VertexCount = vertexCount;
        geometry.Triangles.IndexBuffer = ibVA;
        geometry.Triangles.VertexBuffer.StartAddress = vbVA;
        geometry.Triangles.VertexBuffer.StrideInBytes = (UINT64)obj.vbv.StrideInBytes;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = 1;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = &geometry;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        device5_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        if (info.ResultDataMaxSizeInBytes == 0)
        {
            Fail("BLAS prebuild returned 0 result size");
            return kNoBlas;
        }

        BlasCacheEntry entry;
        entry.emitter = emitter;
        entry.vbVA = vbVA;
        entry.ibVA = ibVA;
        entry.vertexCount = vertexCount;
        entry.indexCount = indexCount;
        entry.resultBytes = info.ResultDataMaxSizeInBytes;
        entry.scratchBytes = info.ScratchDataSizeInBytes;
        entry.geometry = obj.geometry;
        entry.nonOpaque = nonOpaque;

        if (!CreateDefaultBuffer(Align256(entry.resultBytes),
                                 D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &entry.blas))
        {
            Fail("BLAS result alloc");
            return kNoBlas;
        }
        if (!CreateDefaultBuffer(ScratchAllocSize(entry.scratchBytes), D3D12_RESOURCE_STATE_COMMON,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &entry.scratch))
        {
            Fail("BLAS scratch alloc");
            return kNoBlas;
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
        build.DestAccelerationStructureData = entry.blas->GetGPUVirtualAddress();
        build.Inputs = inputs;
        build.SourceAccelerationStructureData = 0;
        build.ScratchAccelerationStructureData = entry.scratch->GetGPUVirtualAddress();
        cmdList4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        // Publish BLAS writes before the TLAS reads them.
        RecordUavBarrier(cmdList4, entry.blas.Get());

        const auto index = static_cast<UINT>(blasCache_.size());
        blasCache_.push_back(std::move(entry));
        return index;
    }

    bool SetupTlasCapacity(UINT currentInstanceCount)
    {
        if (currentInstanceCount <= capacity_ && tlas_)
            return true;
        UINT grown = capacity_ ? capacity_ : 1;
        while (grown < currentInstanceCount)
            grown = (grown <= D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE / 2)
                        ? grown * 2
                        : D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE;
        if (fence_ && submittedFence_ && fence_->GetCompletedValue() < *submittedFence_)
        {
            if (FAILED(fence_->SetEventOnCompletion(*submittedFence_, fenceEvent_)))
                return false;
            WaitForSingleObject(fenceEvent_, INFINITE);
        }
        capacity_ = grown;

        // One array of instance descriptors per frame in flight.
        if (!CreateUploadBuffer((UINT64)kFrames * capacity_ * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                                &instanceDescs_))
        {
            Fail("TLAS instance desc alloc");
            return false;
        }

        // Query at capacity so a later rebuild can add instances without reallocating.
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlasBuildFlags_ = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
                          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        inputs.Flags = tlasBuildFlags_;
        inputs.NumDescs = capacity_;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.InstanceDescs = InstanceDescSlotVA(0);

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        device5_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        if (info.ResultDataMaxSizeInBytes == 0)
        {
            Fail("TLAS prebuild returned 0 result size");
            return false;
        }

        tlasResultBytes_ = info.ResultDataMaxSizeInBytes;
        tlasScratchBytes_ = info.ScratchDataSizeInBytes;
        tlasUpdateScratchBytes_ = info.UpdateScratchDataSizeInBytes;
        if (tlasUpdateScratchBytes_ == 0)
        {
            tlasUpdateScratchBytes_ = tlasScratchBytes_;
            printf("[DXR][TLAS] UpdateScratchDataSizeInBytes = 0 → fallback to normal scratch (%llu bytes)\n",
                   (unsigned long long)tlasUpdateScratchBytes_);
        }

        if (!CreateDefaultBuffer(Align256(tlasResultBytes_), D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &tlas_))
        {
            Fail("TLAS result alloc");
            return false;
        }
        if (!CreateDefaultBuffer(ScratchAllocSize(tlasScratchBytes_), D3D12_RESOURCE_STATE_COMMON,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &tlasScratch_))
        {
            Fail("TLAS build scratch alloc");
            return false;
        }
        if (!CreateDefaultBuffer(ScratchAllocSize(tlasUpdateScratchBytes_), D3D12_RESOURCE_STATE_COMMON,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &tlasUpdateScratch_))
        {
            Fail("TLAS update scratch alloc");
            return false;
        }

        printf("[DXR][TLAS] instances=%u capacity=%u result=%llu updateScratch=%llu\n", currentInstanceCount,
               capacity_, (unsigned long long)tlasResultBytes_, (unsigned long long)tlasUpdateScratchBytes_);
        return true;
    }

    static void RecordUavBarrier(ID3D12GraphicsCommandList4 *cmdList4, ID3D12Resource *res)
    {
        if (res == nullptr)
            return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.UAV.pResource = res;
        cmdList4->ResourceBarrier(1, &b);
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC TlasBuild(UINT frameIndex, UINT count) const
    {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
        desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        desc.Inputs.Flags = tlasBuildFlags_;
        desc.Inputs.NumDescs = count;
        desc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        desc.Inputs.InstanceDescs = InstanceDescSlotVA(frameIndex);
        desc.DestAccelerationStructureData = tlas_->GetGPUVirtualAddress();
        return desc;
    }

    void RecordTlas(ID3D12GraphicsCommandList4 *cmdList4, D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc,
                    ID3D12Resource *scratch)
    {
        // In-place refits alias source and destination. Order TLAS access and scratch reuse.
        RecordUavBarrier(cmdList4, tlas_.Get());
        RecordUavBarrier(cmdList4, scratch);
        desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        cmdList4->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
        RecordUavBarrier(cmdList4, tlas_.Get());
    }

    bool SubmitAndWait(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *cmdList, ID3D12Fence *fence,
                       HANDLE fenceEvent, UINT64 *fenceValuePtr)
    {
        HRESULT hr = cmdList->Close();
        if (FAILED(hr))
        {
            Fail("command list Close", hr);
            return false;
        }

        ID3D12CommandList *lists[] = {cmdList};
        queue->ExecuteCommandLists(1, lists);

        UINT64 signalValue = 0;
        if (fenceValuePtr)
        {
            signalValue = ++(*fenceValuePtr);
        }
        else
        {
            signalValue = fence->GetCompletedValue() + 1;
        }
        hr = queue->Signal(fence, signalValue);
        if (FAILED(hr))
        {
            Fail("queue Signal", hr);
            return false;
        }
        hr = fence->SetEventOnCompletion(signalValue, fenceEvent);
        if (FAILED(hr))
        {
            Fail("fence SetEventOnCompletion", hr);
            return false;
        }
        if (WaitForSingleObject(fenceEvent, INFINITE) != WAIT_OBJECT_0)
        {
            Fail("WaitForSingleObject(fence)");
            return false;
        }
        return true;
    }

    bool CreateDefaultBuffer(UINT64 size, D3D12_RESOURCE_STATES initialState, D3D12_RESOURCE_FLAGS flags,
                             ComPtr<ID3D12Resource> *out)
    {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        heap.CreationNodeMask = 0;
        heap.VisibleNodeMask = 0;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;

        ComPtr<ID3D12Resource> res;
        HRESULT hr = CreateGpuResource(NativeDevice(device_), &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState,
                                       nullptr, IID_PPV_ARGS(&res));
        if (FAILED(hr) || res.Get() == nullptr)
        {
            Fail("CreateCommittedResource(DEFAULT heap)", hr);
            return false;
        }
        *out = res;
        return true;
    }

    bool CreateUploadBuffer(UINT64 size, ComPtr<ID3D12Resource> *out)
    {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        heap.CreationNodeMask = 0;
        heap.VisibleNodeMask = 0;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ComPtr<ID3D12Resource> res;
        HRESULT hr = CreateGpuResource(NativeDevice(device_), &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res));
        if (FAILED(hr) || res.Get() == nullptr)
        {
            Fail("CreateCommittedResource(UPLOAD heap)", hr);
            return false;
        }
        *out = res;
        return true;
    }

    // Borrowed from the renderer.
    ID3D12Device *device_ = nullptr;
    ID3D12Device5 *device5_ = nullptr;
    ComPtr<ID3D12Device5> device5Owned_; // Retained only when the builder queried ID3D12Device5.

    std::vector<BlasCacheEntry> blasCache_;
    struct RetiredBlasEntry
    {
        BlasCacheEntry entry;
        uint64_t fenceValue = 0;
    };
    std::vector<RetiredBlasEntry> retiredBlas_;
    std::vector<UINT> objectBlasIndex_;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> pendingDescs_, lastDescs_;

    ComPtr<ID3D12Resource> tlas_;
    ComPtr<ID3D12Resource> tlasScratch_;
    ComPtr<ID3D12Resource> tlasUpdateScratch_;
    ComPtr<ID3D12Resource> instanceDescs_; // Upload heap, kFrames x capacity_ x 64 bytes.
    ComPtr<ID3D12CommandAllocator> buildAllocator_;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS tlasBuildFlags_ =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
    bool built_ = false;
    bool warnedInstanceRange_ = false;
    UINT instanceCount_ = 0;
    UINT tlasRefitCount_ = 0;
    UINT64 lastSignature_ = 0;
    UINT64 tlasResultBytes_ = 0;
    UINT64 tlasScratchBytes_ = 0;
    UINT64 tlasUpdateScratchBytes_ = 0;
};
