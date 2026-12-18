#pragma once
#include "../loaders/MeshLoader.h"
#include "../loaders/AssetLoader.h"
#include "../loaders/GaussianLoader.h"
#include "Camera.h"
#include "Light.h"
#include "../resources/GpuResources.h"
#include "../resources/GpuDeferredRelease.h"
#include "../resources/Descriptors.h"
#include "../pipeline/ShaderData.h"
#include <deque>
#include <optional>
#include <atomic>
#include <bit>
#include <limits>
#include <vector>
#include <array>
#include <cstring>
#include <exception>
#include <functional>
#include <string>
#include <memory>
#include <unordered_map>
#include <wrl.h>
using Microsoft::WRL::ComPtr;

inline std::atomic<uint64_t> g_nextObjectStorageOwnerId{1};

inline uint64_t AllocObjectStorageOwnerId()
{
    uint64_t id = g_nextObjectStorageOwnerId.fetch_add(1, std::memory_order_relaxed);
    if (id == 0)
        id = g_nextObjectStorageOwnerId.fetch_add(1, std::memory_order_relaxed);
    return id;
}

struct ObjectHandle
{
    uint64_t ownerId = 0;
    uint32_t index = 0xFFFFFFFFu;
    uint32_t generation = 0;
    bool IsValid() const { return ownerId != 0 && index != 0xFFFFFFFFu; }
    bool operator==(const ObjectHandle &o) const = default;
};
constexpr ObjectHandle kInvalidObjectHandle{};

struct ObjectHandleHash
{
    size_t operator()(const ObjectHandle &h) const noexcept
    {
        size_t x = std::hash<uint64_t>{}(h.ownerId);
        x ^= std::hash<uint32_t>{}(h.index) + 0x9e3779b97f4a7c15ull + (x << 6) + (x >> 2);
        x ^= std::hash<uint32_t>{}(h.generation) + 0x9e3779b97f4a7c15ull + (x << 6) + (x >> 2);
        return x;
    }
};

class ScenePreparation;
struct Scene;
struct SceneConfig
{
    std::string name;
    std::vector<std::string> models;
    std::function<void(Scene &)> build;
};
using ModelHandle = uint32_t;
inline constexpr float kDisplayGaussianScale = .1f;
struct DisplayCloudPart
{
    uint64_t id;
    uint32_t first, count;
    std::string path;
    MeshBounds bounds;
    XMFLOAT4X4 placement;
    ModelHandle owner = UINT32_MAX;
};
struct SceneModel
{
    LoadedModel data;
    std::string path;
    std::vector<ObjectHandle> objects;
    bool removed = false;
    bool rayProxy = false;
    bool psrPlanarX = false; // Explicit planar faces with local normal +/-X.
    ObjectHandle *role = nullptr;
    std::function<void(float, XMFLOAT4X4 &)> animate;
};
class Pipeline;

inline bool ValidateGPUGeometry(const GPUGeometry &g)
{
    return ::ValidateGPUGeometry(g, sizeof(Vertex));
}
inline bool ValidateGPUGeometryForReuse(const GPUGeometry &g, const MeshData &mesh)
{
    return ::ValidateGPUGeometryForReuse(g, sizeof(Vertex), (UINT)mesh.vertices.size(), (UINT)mesh.indicies.size());
}

// Scene.h

struct Material
{
    TexHandle basecolor, mr, normal, ao, emissive, transmissionMap;
    DielectricMaterial dielectric;
    float metallic = 0.f, roughness = 0.5f;
    uint32_t flags = 0;
    // glTF alpha modes are 0 opaque, 1 mask and 2 blend (color decals only).
    // Bit 3 matches doubleSided in DXR MaterialGpuData.
    uint32_t alphaMode = 0;
    float alphaCutoff = 0.5f;
    bool doubleSided = false;
    bool colorDecal = false; // Albedo overlay, never a separate surface or shadow caster.
    // Linear RGBA multiplier.
    DirectX::XMFLOAT4 baseColorFactor = {1.f, 1.f, 1.f, 1.f};
    DirectX::XMFLOAT3 emissiveRadiance{};
    bool Emits() const { return emissiveRadiance.x > 0 || emissiveRadiance.y > 0 || emissiveRadiance.z > 0; }
};

struct MeshObject
{
    bool rayProxy = false;
    ModelHandle modelHandle = UINT32_MAX;
    int sourceNode = -1;
    std::string sourceName;
    uint32_t renderId = 0; // Stable R32_UINT identity; zero is background.
    MeshData mesh;
    std::shared_ptr<const GPUGeometry> geometry; // Shared immutable buffers retire at the last user's GPU fence.
    ComPtr<ID3D12Resource> vb, ib;               // Owning mirrors of the same geometry buffers.
    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    std::function<void(float, XMFLOAT4X4 &)> animate;
    std::array<TexHandle, 6> textureUsers{};
    uint32_t materialIndex = 0;
    MeshBounds worldBounds; // Refreshed from immutable geometry + current model before all passes.
    MeshBounds boundsSource;
    XMFLOAT4X4 boundsModel{};
    uint64_t boundsGeometryIdentity = 0;
    bool boundsPrepared = false;
    uint64_t transformRevision = 0;
};

// Keep ObjectHandle across frames. GPU dense indices are valid for one frame only.
// The registry owns meshes and rebuilds the render list. Queue mutations for frame boundaries.
struct Scene
{
  private:
    class ObjectStorage
    {
      public:
        using DenseIndex = uint32_t;
        static constexpr uint32_t kInvalidIndex = 0xFFFFFFFFu;
        static constexpr uint32_t kMaxGeneration = 0xFFFFFFFFu;

        ObjectStorage() : ownerId_(AllocObjectStorageOwnerId()) {}
        ObjectStorage(const ObjectStorage &) = delete;
        ObjectStorage &operator=(const ObjectStorage &) = delete;

        ObjectStorage(ObjectStorage &&o) noexcept
            : slots_(std::move(o.slots_)), freeList_(std::move(o.freeList_)), dense_(std::move(o.dense_)),
              aliveCount_(o.aliveCount_), ownerId_(o.ownerId_)
        {
            o.slots_.clear();
            o.freeList_.clear();
            o.dense_.clear();
            o.aliveCount_ = 0;
            o.ownerId_ = 0;
        }

        ObjectStorage &operator=(ObjectStorage &&o) noexcept
        {
            if (this != &o)
            {
                slots_ = std::move(o.slots_);
                freeList_ = std::move(o.freeList_);
                dense_ = std::move(o.dense_);
                aliveCount_ = o.aliveCount_;
                ownerId_ = o.ownerId_;
                o.slots_.clear();
                o.freeList_.clear();
                o.dense_.clear();
                o.aliveCount_ = 0;
                o.ownerId_ = 0;
            }
            return *this;
        }

        uint64_t OwnerId() const { return ownerId_; }

        template <class... Args> ObjectHandle Create(Args &&...args)
        {
            if (ownerId_ == 0)
                ownerId_ = AllocObjectStorageOwnerId();

            const bool fromFree = !freeList_.empty();
            const uint32_t slotIdx = fromFree ? freeList_.back() : (uint32_t)slots_.size();

            if (!fromFree)
                slots_.emplace_back();
            try
            {
                dense_.reserve(dense_.size() + 1);
            }
            catch (...)
            {
                if (!fromFree)
                    slots_.pop_back();
                throw;
            }
            Slot &s = slots_[slotIdx];
            try
            {
                s.value.emplace(std::forward<Args>(args)...);
            }
            catch (...)
            {
                if (!fromFree)
                    slots_.pop_back();
                throw;
            }

            if (fromFree)
                freeList_.pop_back();
            s.alive = true;
            s.denseIndex = (uint32_t)dense_.size();
            dense_.push_back(slotIdx);
            ++aliveCount_;
            return ObjectHandle{ownerId_, slotIdx, s.generation};
        }

        bool Destroy(const ObjectHandle &h)
        {
            if (!Alive(h))
                return false;
            Slot &s = slots_[h.index];
            s.alive = false;
            s.value.reset();

            const uint32_t densePos = s.denseIndex;
            const uint32_t lastSlot = dense_.back();
            dense_[densePos] = lastSlot;
            slots_[lastSlot].denseIndex = densePos;
            dense_.pop_back();
            s.denseIndex = kInvalidIndex;
            --aliveCount_;

            if (s.generation == kMaxGeneration)
            {
                printf("[ObjectStorage][warn] slot %u generation overflow -> retired\n", h.index);
            }
            else
            {
                ++s.generation;
                freeList_.push_back(h.index);
            }
            return true;
        }

        bool Alive(const ObjectHandle &h) const
        {
            if (h.ownerId == 0 || h.ownerId != ownerId_)
                return false;
            if ((size_t)h.index >= slots_.size())
                return false;
            const Slot &s = slots_[h.index];
            return s.alive && s.generation == h.generation;
        }

        MeshObject *TryGet(const ObjectHandle &h)
        {
            if (!Alive(h))
                return nullptr;
            return slots_[h.index].value ? &*slots_[h.index].value : nullptr;
        }
        const MeshObject *TryGet(const ObjectHandle &h) const
        {
            if (!Alive(h))
                return nullptr;
            const Slot &s = slots_[h.index];
            return s.value ? &*s.value : nullptr;
        }

        size_t AliveCount() const { return aliveCount_; }
        size_t SlotCount() const { return slots_.size(); }
        size_t FreeSlotCount() const { return freeList_.size(); }
        bool Empty() const { return aliveCount_ == 0; }

        void Clear()
        {
            slots_.clear();
            freeList_.clear();
            dense_.clear();
            aliveCount_ = 0;
            ownerId_ = AllocObjectStorageOwnerId();
        }

        const std::vector<uint32_t> &DenseIndices() const { return dense_; }
        uint32_t DenseIndexOf(const ObjectHandle &h) const
        {
            return Alive(h) ? slots_[h.index].denseIndex : kInvalidIndex;
        }
        ObjectHandle DenseHandle(DenseIndex d) const
        {
            if (d >= dense_.size())
                return kInvalidObjectHandle;
            const uint32_t slot = dense_[d];
            return ObjectHandle{ownerId_, slot, slots_[slot].generation};
        }

        template <class Fn> void ForEachAlive(Fn &&fn)
        {
            for (uint32_t slot : dense_)
                fn(ObjectHandle{ownerId_, slot, slots_[slot].generation}, *slots_[slot].value);
        }
        template <class Fn> void ForEachAlive(Fn &&fn) const
        {
            for (uint32_t slot : dense_)
                fn(ObjectHandle{ownerId_, slot, slots_[slot].generation}, *slots_[slot].value);
        }

      private:
        struct Slot
        {
            std::optional<MeshObject> value;
            uint32_t generation = 0;
            bool alive = false;
            uint32_t denseIndex = kInvalidIndex;
        };

        std::deque<Slot> slots_;
        std::vector<uint32_t> freeList_;
        std::vector<uint32_t> dense_;
        size_t aliveCount_ = 0;
        uint64_t ownerId_ = 0;
    };

    ObjectStorage objects_;
    std::exception_ptr loadFailure_;
    uint32_t nextRenderId_ = 1;
    LightManager lights_;
    Light *primaryDirectional_ = nullptr;
    uint64_t lastDirectionalSearch_ = 0;
    uint64_t environmentRevision_ = 0;
    uint64_t visibilityRevision_ = 0;
    uint64_t visibilityContentRevision_ = 0;
    bool nativeGeometryMayDiffer_ = false;
    bool materialCloudChanged_ = false;

    void InvalidateMaterialCloud()
    {
        materialCloudDirty = true;
        materialCloudChanged_ = true;
        ++visibilityRevision_;
        ++visibilityContentRevision_;
    }

  public:
    static constexpr uint32_t kInvalidObjectIndex = ObjectStorage::kInvalidIndex;

    Scene() = default;
    explicit Scene(SceneConfig config) : config(std::move(config)) {}
    Scene(const Scene &) = delete;
    Scene &operator=(const Scene &) = delete;
    uint64_t Identity() const { return objects_.OwnerId(); }
    LightManager &Lights() { return lights_; }
    const LightManager &Lights() const { return lights_; }
    Light *PrimaryDirectional()
    {
        if (primaryDirectional_ && primaryDirectional_->IsAlive())
        {
            const auto d = primaryDirectional_->GetDesc();
            if (d.enabled && d.type == LightType::Directional)
                return primaryDirectional_;
        }
        if (lastDirectionalSearch_ != lights_.Version())
        {
            primaryDirectional_ = nullptr;
            lights_.ForEach(
                [&](Light &l)
                {
                    if (!primaryDirectional_)
                    {
                        const auto d = l.GetDesc();
                        if (d.enabled && d.type == LightType::Directional)
                            primaryDirectional_ = &l;
                    }
                });
            lastDirectionalSearch_ = lights_.Version();
        }
        return primaryDirectional_;
    }
    SceneConfig config;
    bool initialized = false;
    std::vector<std::shared_ptr<SceneModel>> models;
    XMFLOAT4 areaTarget{};
    std::string environment = "uvs/kloofendal_1k.hdr";
    float environmentIntensity = 1.f;
    float acesInputScale = 1.f;
    float environmentYaw = 0.f; // Radians, positive from +X toward +Z.
    bool environmentSunSplit = true;
    // NRD Sample's sun sweep keeps elevation fixed, moving azimuth +/-10 degrees.
    struct SunMotion
    {
        Light *light = nullptr;
        XMFLOAT4 initialRotation{};
        bool playing = false, moveSky = false;
        double startTime = -1;
        float initialSkyYaw = 0, skyYaw = 0, angle = 0;
        // Angular offsets from the extracted HDR sun. Scale its energy separately from the sky.
        float elevationDelta = 0;
        XMFLOAT3 sunScale{1, 1, 1}, skyScale{1, 1, 1};

        uint64_t SunEnergyRevision() const
        {
            return Combine(Combine(Combine(1469598103934665603ull, sunScale.x), sunScale.y), sunScale.z);
        }
        uint64_t Revision() const
        {
            auto revision = Combine(Combine(SunEnergyRevision(), skyYaw), elevationDelta);
            return Combine(Combine(Combine(revision, skyScale.x), skyScale.y), skyScale.z);
        }
        void StartSky()
        {
            light = nullptr;
            moveSky = true;
            BeginOrbit();
        }
        void StartLight(Light &target)
        {
            light = &target;
            initialRotation = target.GetDesc().rotation;
            moveSky = false;
            BeginOrbit();
        }
        void StartLightAndSky(Light &target)
        {
            light = &target;
            initialRotation = target.GetDesc().rotation;
            moveSky = true;
            BeginOrbit();
        }

      private:
        static uint64_t Combine(uint64_t seed, float value)
        {
            return (seed ^ std::bit_cast<uint32_t>(value)) * 1099511628211ull;
        }
        void BeginOrbit()
        {
            initialSkyYaw = skyYaw;
            startTime = -1;
            angle = 0;
            playing = true;
        }

      public:
        void Update(double time)
        {
            if (!playing)
                return;
            if (light && !light->IsAlive())
            {
                playing = false;
                light = nullptr;
                return;
            }
            if (startTime < 0)
                startTime = time;
            angle = XMConvertToRadians(10.f) * static_cast<float>(std::sin((time - startTime) * .3));
            if (light)
            {
                auto sample = light->GetDesc();
                XMStoreFloat4(&sample.rotation,
                              XMQuaternionMultiply(XMLoadFloat4(&initialRotation),
                                                   XMQuaternionRotationAxis(XMVectorSet(0, 1, 0, 0), -angle)));
                light->Animate(sample);
            }
            if (moveSky)
                skyYaw = initialSkyYaw + angle;
        }
    } sunMotion;
    uint32_t materialPathSegments = 0; // Training scene only. Includes the segment leaving P0.
    void ReloadEnvironment() { ++environmentRevision_; }
    uint64_t EnvironmentRevision() const { return environmentRevision_; }
    uint64_t VisibilityRevision() const { return visibilityRevision_; }
    // Geometry/content changes invalidate temporal filtering globally. Rigid model
    // motion only changes VisibilityRevision and is handled by motion vectors.
    uint64_t VisibilityContentRevision() const { return visibilityContentRevision_; }
    // Notify native/in-place geometry or alpha-texture updates outside managed writes.
    void InvalidateShadows()
    {
        ++visibilityRevision_;
        ++visibilityContentRevision_;
        nativeGeometryMayDiffer_ = true;
    }
    bool NativeGeometryMayDiffer() const { return nativeGeometryMayDiffer_ || materialCloudChanged_; }
    bool MeshDataMayDiffer() const
    {
        // Moving a managed material cloud leaves authored mesh data intact.
        return nativeGeometryMayDiffer_;
    }
    uint64_t materialVersion = 0;
    void Initialize()
    {
        if (initialized)
            return;
        if (loadFailure_)
            std::rethrow_exception(loadFailure_);
        try
        {
            for (const auto &path : config.models)
                Load(path);
            if (config.build)
                config.build(*this);
            initialized = true;
        }
        catch (...)
        {
            // A builder can fail after queuing uploads. Never publish or replay a partial scene.
            loadFailure_ = std::current_exception();
            throw;
        }
    }
    ModelHandle Load(const std::string &path) { return AddLoaded(path, AssetLoader::Load(path)); }
    ModelHandle AddLoaded(const std::string &path, LoadedModel data)
    {
        auto model = std::make_shared<SceneModel>();
        model->path = path;
        model->data = std::move(data);
        model->rayProxy = model->data.materialRef;
        if (model->data.materialRef)
            materialCloudDirty = true;
        auto handle = static_cast<ModelHandle>(models.size());
        models.push_back(std::move(model));
        RequestAdd([handle](Scene &scene, ScenePreparation &builder, ID3D12GraphicsCommandList *list)
                   { scene.UploadModel(handle, builder, list); });
        return handle;
    }
    ModelHandle AddMesh(MeshData mesh, GltfMaterial material = {})
    {
        auto model = std::make_shared<SceneModel>();
        GltfPart part;
        part.mesh = std::move(mesh);
        part.material = std::move(material);
        part.materialIndex = 0;
        model->data.model.center = part.mesh.center;
        model->data.model.raidus = part.mesh.raidus;
        model->data.model.parts.push_back(std::move(part));
        auto handle = static_cast<ModelHandle>(models.size());
        models.push_back(std::move(model));
        RequestAdd([handle](Scene &scene, ScenePreparation &builder, ID3D12GraphicsCommandList *list)
                   { scene.UploadModel(handle, builder, list); });
        return handle;
    }
    SceneModel &Model(ModelHandle handle)
    {
        if (handle >= models.size() || models[handle]->removed)
            throw std::runtime_error("Invalid scene model handle");
        return *models[handle];
    }
    void SetTransform(ModelHandle handle, const XMFLOAT4X4 &transform)
    {
        auto &model = Model(handle);
        if (model.data.materialRef)
        {
            const auto m = XMLoadFloat4x4(&transform);
            if (XMMatrixIsNaN(m) || XMMatrixIsInfinite(m) || transform._14 != 0 || transform._24 != 0 ||
                transform._34 != 0 || transform._44 != 1 || XMVectorGetX(XMMatrixDeterminant(m)) == 0)
                throw std::invalid_argument("MaterialRef placement requires an invertible affine transform");
            InvalidateMaterialCloud();
        }
        model.animate = {};
        for (auto &part : model.data.model.parts)
            part.mesh.modelMat = transform;
        for (auto object : model.objects)
            if (auto *instance = TryGetObject(object))
            {
                instance->mesh.modelMat = transform;
                instance->animate = {};
            }
        ++sceneVersion;
    }
    void SetMaterialColor(ModelHandle handle, const XMFLOAT4 &color)
    {
        auto &model = Model(handle);
        for (auto &part : model.data.model.parts)
        {
            part.material.baseColorFactor[0] = color.x;
            part.material.baseColorFactor[1] = color.y;
            part.material.baseColorFactor[2] = color.z;
            part.material.baseColorFactor[3] = color.w;
        }
        for (auto object : model.objects)
            if (auto *instance = TryGetObject(object))
                materials[instance->materialIndex].baseColorFactor = color;
        ++materialVersion;
    }
    void Remove(ModelHandle handle)
    {
        auto &model = Model(handle);
        model.removed = true;
        model.animate = {};
        if (model.data.materialRef)
            InvalidateMaterialCloud();
        if (model.data.gaussian)
            for (const auto &part : displayCloudParts)
                if (part.owner == handle)
                    RemoveDisplayCloud(part.id);
        for (auto object : model.objects)
            RequestRemoveObject(object);
        model.data = {};
    }
    void SetMaterialEmission(ModelHandle handle, const XMFLOAT3 &linearRadiance)
    {
        if (!MeshBounds::Finite(linearRadiance) || linearRadiance.x < 0 || linearRadiance.y < 0 ||
            linearRadiance.z < 0)
            throw std::invalid_argument("Emission must be finite and nonnegative");
        auto &model = Model(handle);
        for (auto &part : model.data.model.parts)
        {
            part.material.emissiveFactor = linearRadiance;
            part.material.emissiveStrength = 1;
        }
        for (const auto object : model.objects)
            if (const auto *instance = TryGetObject(object))
                materials[instance->materialIndex].emissiveRadiance = linearRadiance;
        ++materialVersion;
    }
    void UploadModel(ModelHandle, ScenePreparation &, ID3D12GraphicsCommandList *);

    std::vector<ObjectHandle> renderHandles;
    std::vector<ObjectHandle> pendingRemoves;
    uint64_t topologyVersion = 0; // Structural changes only.
    uint64_t sceneVersion = 0;    // Includes object state changes.
    ObjectHandle bunnyHandle{};
    ObjectHandle floorHandle{};
    uint32_t bunnyMaterialIndex = 0; // Shared instances reuse the material slot.
    // Large scenes use world bounds to fit lighting and shadows.
    bool hasWorldBounds = false;
    XMFLOAT3 worldBoundsMin = {};
    XMFLOAT3 worldBoundsMax = {};
    float worldRadius = 1.f;
    uint64_t lastTopologyVersionSeen = 0;

    std::vector<GaussianCloud> gaussians;
    std::vector<DisplayCloudPart> displayCloudParts;
    uint64_t displayCloudLayout = 0;
    bool displayCloudsTransformed = false;
    void TransformDisplayCloud(uint64_t id, FXMMATRIX delta);
    void RemoveDisplayCloud(uint64_t id);
    void TrackDisplayCloud(const GaussianCloud &source, const std::string &path, uint32_t first,
                           ModelHandle owner = UINT32_MAX)
    {
        if (!first)
        {
            displayCloudParts.clear();
            displayCloudsTransformed = false;
        }
        XMVECTOR lo = XMVectorReplicate(FLT_MAX), hi = -lo;
        const float scale = source.materialSurfels ? 1.f : kDisplayGaussianScale;
        for (size_t i = 0; i < source.count; ++i)
        {
            const auto &p = source.pos[i];
            const auto *cov = source.cov3d.data() + 9 * i;
            const auto center = XMLoadFloat4(&p) * scale;
            const auto extent =
                XMVectorSqrt(XMVectorMax(XMVectorSet(cov[0], cov[4], cov[8], 0), XMVectorZero())) * (3 * scale);
            lo = XMVectorMin(lo, center - extent);
            hi = XMVectorMax(hi, center + extent);
        }
        XMFLOAT3 low, high;
        XMStoreFloat3(&low, lo);
        XMStoreFloat3(&high, hi);
        DisplayCloudPart part{
            ++displayCloudLayout, first, source.count, path, MeshBounds::FromMinMax(low, high), {}};
        XMStoreFloat4x4(&part.placement, XMMatrixIdentity());
        part.owner = owner;
        displayCloudParts.push_back(std::move(part));
    }
    GaussianCloud materialCloud;
    bool materialCloudDirty = false;
    int materialSrvBase = -1;
    uint64_t materialCloudRevision = 0;
    uint32_t GaussianCapacity() const
    {
        return (std::max)(materialCloud.count, gaussians.empty() ? 0u : gaussians[0].count);
    }
    void RebuildMaterialCloud(ScenePreparation &, ID3D12GraphicsCommandList *);
    std::string currentGaussianPly;
    int gaussianSrvBase = -1;
    std::vector<uint32_t> freeMaterialSlots;
    std::vector<Material> materials; // Append only. Leave tombstones to keep indices stable.
    std::vector<std::function<void(Scene &, ScenePreparation &, ID3D12GraphicsCommandList *)>> pendingAdd;
    Camera cam;
    std::function<void(float)> advanceInteractive; // Active viewer time in seconds since the last frame.

    uint32_t StoreMaterial(Material value)
    {
        if (!freeMaterialSlots.empty())
        {
            auto i = freeMaterialSlots.back();
            freeMaterialSlots.pop_back();
            materials[i] = std::move(value);
            return i;
        }
        materials.push_back(std::move(value));
        return static_cast<uint32_t>(materials.size() - 1);
    }
    void ReleaseUnusedMaterial(uint32_t index)
    {
        for (size_t i = 0; i < ObjectCount(); ++i)
            if (ObjectAt(i).materialIndex == index)
                return;
        if (index >= materials.size() ||
            std::find(freeMaterialSlots.begin(), freeMaterialSlots.end(), index) != freeMaterialSlots.end())
            return;
        materials[index] = Material{};
        freeMaterialSlots.push_back(index);
    }
    void ClearMaterials()
    {
        materials.clear();
        freeMaterialSlots.clear();
    }
    void UpdateWorldBounds()
    {
        // Do not compact Scene/TLAS/history indices using a camera-visible list.
        // Test every frame, but transform only changed bounds/models. Geometry has
        // a stable identity: replacement can change content while keeping its bounds.
        ForEachObject(
            [&](ObjectHandle, MeshObject &object)
            {
                const MeshBounds local = object.geometry ? object.geometry->bounds : MeshBounds{};
                const uint64_t geometryIdentity = object.geometry ? object.geometry->identity : 0;
                const bool sameContent =
                    object.boundsPrepared && geometryIdentity == object.boundsGeometryIdentity &&
                    local.valid == object.boundsSource.valid &&
                    memcmp(&local.center, &object.boundsSource.center, sizeof(XMFLOAT3)) == 0 &&
                    memcmp(&local.extents, &object.boundsSource.extents, sizeof(XMFLOAT3)) == 0;
                const bool sameModel = object.boundsPrepared &&
                                       memcmp(&object.mesh.modelMat, &object.boundsModel, sizeof(XMFLOAT4X4)) == 0;
                if (sameContent && sameModel)
                    return;
                if (!sameModel)
                    ++object.transformRevision;
                if (!sameContent)
                    ++visibilityContentRevision_;
                ++visibilityRevision_;
                object.worldBounds = local.Transform(DirectX::XMLoadFloat4x4(&object.mesh.modelMat));
                object.boundsSource = local;
                object.boundsModel = object.mesh.modelMat;
                object.boundsGeometryIdentity = geometryIdentity;
                object.boundsPrepared = true;
            });
    }
    ObjectHandle AddObject(MeshObject &&object)
    {
        if (nextRenderId_ == 0)
            throw std::overflow_error("Scene object identity exhausted");
        object.renderId = nextRenderId_++;
        ObjectHandle h = objects_.Create(std::move(object));
        ++topologyVersion;
        ++sceneVersion;
        return h;
    }
    MeshObject *TryGetObject(ObjectHandle h) { return objects_.TryGet(h); }
    const MeshObject *TryGetObject(ObjectHandle h) const { return objects_.TryGet(h); }
    void ValidateCompactRasterIdentity() const
    {
        if (nextRenderId_ == 0 || nextRenderId_ > 65535u || ObjectCount() > 65535u)
            throw std::overflow_error("VRRT compact identity exhausted (65534 monotonic owners, 65535 instances)");
    }
    uint32_t SurfelOwner(const MeshObject &object) const
    {
        if (!object.rayProxy || object.modelHandle >= models.size())
            return 0;
        const auto &parts = models[object.modelHandle]->objects;
        const auto *owner = parts.empty() ? nullptr : TryGetObject(parts.front());
        return owner ? owner->renderId : 0;
    }
    bool AliveObject(ObjectHandle h) const { return objects_.Alive(h); }
    size_t ObjectCount() const { return objects_.AliveCount(); }
    bool Empty() const { return objects_.Empty(); }
    uint32_t DenseIndexOf(ObjectHandle handle) const { return objects_.DenseIndexOf(handle); }
    ObjectHandle HandleAt(size_t dense) const { return objects_.DenseHandle((uint32_t)dense); }
    MeshObject &ObjectAt(size_t dense)
    {
        ObjectHandle h = HandleAt(dense);
        MeshObject *o = objects_.TryGet(h);
        assert(o != nullptr && "ObjectAt dense index out of range");
        return *o;
    }
    const MeshObject &ObjectAt(size_t dense) const
    {
        ObjectHandle h = HandleAt(dense);
        const MeshObject *o = objects_.TryGet(h);
        assert(o != nullptr && "ObjectAt dense index out of range");
        return *o;
    }
    bool RemoveObject(ObjectHandle h)
    {
        const auto *instance = TryGetObject(h);
        if (!instance)
            return false;
        if (instance->modelHandle < models.size())
        {
            auto &model = *models[instance->modelHandle];
            std::erase(model.objects, h);
            if (model.objects.empty() && !model.removed)
            {
                if (model.data.materialRef)
                    InvalidateMaterialCloud();
                model.removed = true;
                model.animate = {};
                model.data = {};
            }
        }
        if (!objects_.Destroy(h))
            return false;
        ++visibilityRevision_;
        ++visibilityContentRevision_;
        ++topologyVersion;
        ++sceneVersion;
        return true;
    }
    bool RequestRemoveObject(ObjectHandle h)
    {
        if (!objects_.Alive(h) ||
            std::find(pendingRemoves.begin(), pendingRemoves.end(), h) != pendingRemoves.end())
            return false;
        pendingRemoves.push_back(h);
        return true;
    }
    void BuildRenderHandles()
    {
        renderHandles.clear();
        renderHandles.reserve(ObjectCount());
        for (size_t i = 0; i < ObjectCount(); ++i)
            renderHandles.push_back(HandleAt(i));
        lastTopologyVersionSeen = topologyVersion;
    }
    template <class Fn> void ForEachObject(Fn &&fn)
    {
        for (size_t i = 0; i < ObjectCount(); ++i)
            fn(HandleAt(i), ObjectAt(i));
    }
    template <class Fn> void ForEachObject(Fn &&fn) const
    {
        for (size_t i = 0; i < ObjectCount(); ++i)
            fn(HandleAt(i), ObjectAt(i));
    }

    void RequestAdd(std::function<void(Scene &, ScenePreparation &, ID3D12GraphicsCommandList *)> job)
    {
        pendingAdd.push_back(std::move(job));
    }
    void FlushPending(ScenePreparation &builder, ID3D12GraphicsCommandList *cl)
    {
        auto jobs = std::move(pendingAdd);
        pendingAdd.clear();
        for (auto &job : jobs)
            job(*this, builder, cl);
        if (materialCloudDirty)
            RebuildMaterialCloud(builder, cl);
    }

    void Update(float t, double sunTime = -1)
    {
        if (sunMotion.playing)
            sunMotion.Update(sunTime >= 0 ? sunTime : double(t));
        objects_.ForEachAlive(
            [&](ObjectHandle, MeshObject &obj)
            {
                if (obj.animate)
                    obj.animate(t, obj.mesh.modelMat);
            });
        ++sceneVersion;
    }
};
