#pragma once
#include <bit>
#include <chrono>
#include "../core/Renderer.h"
#include "../pipeline/RenderPass.h"
#include "../scene/environment/EnvironmentSampling.h"
#include "../scene/RtgiSurface.h"
#include "../scene/LightAlias.h"
#include <fstream>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

class SecondaryLighting final
{
  public:
    struct AnalyticLightEntry
    {
        LightAlias alias;
        uint32_t lightIndex;
        float pmf;
        uint32_t kind;
    };
    static_assert(sizeof(AnalyticLightEntry) == 20);
    struct MeshLightEntry
    {
        LightAlias alias;
        uint32_t instance, primitive;
        float pmf, area;
    };
    static_assert(sizeof(MeshLightEntry) == 24);

    // Indexed in mesh-light source order. World-baked meshes can reuse the
    // triangle's geometric normal and precision bounds for every light sample.
    struct CompactMeshLightEntry
    {
        DirectX::XMFLOAT3 position0, position1, position2;
        DirectX::XMFLOAT2 uv0, uv1, uv2;
        uint32_t materialIndex;
        DirectX::XMFLOAT3 normal;
        float inverseMinAltitude;
        DirectX::XMFLOAT3 errorBase;
    };
    static_assert(sizeof(CompactMeshLightEntry) == 92 && alignof(CompactMeshLightEntry) == 4 &&
                  offsetof(CompactMeshLightEntry, materialIndex) == 60 &&
                  offsetof(CompactMeshLightEntry, normal) == 64 &&
                  offsetof(CompactMeshLightEntry, inverseMinAltitude) == 76 &&
                  offsetof(CompactMeshLightEntry, uv0) == 36 && offsetof(CompactMeshLightEntry, errorBase) == 80);

    struct Constants
    {
        DirectX::XMFLOAT4X4 invViewProj;
        DirectX::XMFLOAT4 cameraPos;
        DirectX::XMFLOAT2 texSize;
        uint32_t transportFlags;
        uint32_t frameSeed;
        DirectX::XMUINT4 counts;
        DirectX::XMUINT4 misc;
        DirectX::XMFLOAT4 sunDirCosR, sunIrradiance, sampling;
        DirectX::XMUINT4 environment;
        RtgiSceneRevisions revisions;
        uint64_t materialRevision;
        DirectX::XMUINT4 meshLights; // Triangle count and the float bits of the HDR sky multiplier.
    };
    static_assert(sizeof(Constants) == 256 && offsetof(Constants, revisions) == 192);

    struct InstanceTransform
    {
        DirectX::XMFLOAT4X4 model, inverseModel;
        uint64_t geometry, transformRevision;
        uint32_t instance, generation, surfelOwner, padding;
    };
    static_assert(sizeof(InstanceTransform) == 160);

    static uint32_t RandomFrameSeed(uint32_t seed, uint64_t frame)
    {
        return seed ^ uint32_t(frame) ^ (uint32_t(frame >> 32) * 0x9e3779b9u);
    }
    bool AllEmittersBaked() const { return !meshEntries_.empty() && bakedEmitterCount_ == meshEntries_.size(); }
    const GpuBuffer &InstanceTransformBuffer() const { return transforms_; }
    bool AllInstanceTransformsIdentity() const { return allInstanceTransformsIdentity_; }
    const GpuBuffer &CompactMeshLightBuffer() const { return compactMeshLights_; }
    // Both ray passes use the same frame's transforms, light PMFs and Sun-Split environment.
    const Constants &PrepareSecondaryLighting(RenderContext &ctx)
    {
        InitializeLightingResources(ctx);
        if (preparedFrame_ == ctx.renderer->frameNumber && preparedScene_ == ctx.scene->Identity())
            return secondary_;
        const auto &settings = ctx.Settings();
        const auto &scene = *ctx.scene;
        const auto &frame = ctx.Scene().LightFrame();
        const RtgiSceneRevisions revisions{scene.Identity(), scene.topologyVersion, scene.VisibilityRevision(),
                                           frame.sourceVersion, ctx.renderer->environmentVersion};
        const std::array lightRevision{revisions.scene, frame.sourceVersion, ctx.renderer->environmentVersion,
                                       scene.sunMotion.SunEnergyRevision()};
        if (lightRevision != analyticRevision_)
        {
            BuildAnalyticLights(ctx, frame);
            UploadEntries(ctx, analyticLights_, analyticEntries_);
            analyticCount_ = static_cast<uint32_t>(analyticEntries_.size());
            analyticRevision_ = lightRevision;
        }
        const std::array transformRevision{revisions.scene, revisions.topology, revisions.visibility};
        if (transformRevision != transformRevision_)
        {
            allInstanceTransformsIdentity_ = true;
            instanceTransforms_.resize(scene.ObjectCount());
            for (size_t i = 0; i < instanceTransforms_.size(); ++i)
            {
                auto &transform = instanceTransforms_[i];
                const auto &object = scene.ObjectAt(i);
                const auto handle = scene.HandleAt(i);
                transform.model = object.mesh.modelMat;
                allInstanceTransformsIdentity_ &=
                    DirectX::XMMatrixIsIdentity(DirectX::XMLoadFloat4x4(&transform.model));
                transform.geometry = object.geometry ? object.geometry->identity : 0;
                transform.transformRevision = object.transformRevision;
                transform.instance = handle.index;
                transform.generation = handle.generation;
                transform.surfelOwner = scene.SurfelOwner(object);
                const auto model = DirectX::XMLoadFloat4x4(&transform.model);
                DirectX::XMStoreFloat4x4(&transform.inverseModel, DirectX::XMMatrixInverse(nullptr, model));
            }
            UploadEntries(ctx, transforms_, instanceTransforms_);
            transformRevision_ = transformRevision;
        }
        RefreshMeshLights(ctx);
        const auto &environment = ctx.renderer->rtgiEnvironment;
        if (uploadedEnvironmentVersion_ != ctx.renderer->environmentVersion)
        {
            UploadEntries(ctx, environmentCdf_, environment.entries);
            // First possible entry per random-word bin and per texel bin. All
            // probabilities and interval endpoints still come from the original CDF.
            std::vector<XMUINT2> directory;
            if (environment.entries.size() > 65536)
            {
                constexpr uint32_t bins = 65536;
                const uint32_t stride = (environment.width * environment.height + bins - 1) / bins;
                directory.resize(bins + 1);
                size_t wordIndex = 0, cellIndex = 0;
                for (uint32_t i = 0; i <= bins; ++i)
                {
                    while (wordIndex < environment.entries.size() &&
                           environment.entries[wordIndex].cdfEnd <= (uint64_t(i) << 16))
                        ++wordIndex;
                    while (cellIndex < environment.entries.size() &&
                           environment.entries[cellIndex].texelIndex < uint64_t(i) * stride)
                        ++cellIndex;
                    directory[i] = {UINT(wordIndex), UINT(cellIndex)};
                }
            }
            UploadEntries(ctx, environmentDirectory_, directory);
            uploadedEnvironmentVersion_ = ctx.renderer->environmentVersion;
        }
        const auto *pf = static_cast<const PerFrameData *>(ctx.cbPtr);
        Constants cb{};
        cb.invViewProj = pf->invViewProj;
        cb.cameraPos = pf->cameraPos;
        cb.texSize = {float(ctx.Width()), float(ctx.Height())};
        cb.counts = {static_cast<UINT>(frame.lights.size()), analyticCount_,
                     environment.valid ? static_cast<UINT>(environment.entries.size()) : 0u,
                     ctx.Scene().Tables().InstanceCount()};
        cb.misc = {ctx.Scene().Tables().MaterialCount(), settings.shadowMode, settings.rtgiDebugMode,
                   settings.rtgiDiagnostics ? 1u : 0u};
        cb.sunDirCosR = ctx.renderer->envSunDirCosR;
        cb.sunIrradiance = ctx.renderer->envSunIrradiance;
        cb.frameSeed = RandomFrameSeed(settings.rtgiSeed, settings.rtgiFreezeSeed ? 0 : ctx.renderer->frameNumber);
        cb.sampling = {1.f, 0.f, settings.rtgiMaxRayT, 0.f};
        cb.environment = {
            environment.width, environment.height,
            ctx.Scene().DescriptorBase() + SceneGpuTables::kEnvironmentSrvSlot,
            environment.entries.size() > 65536 ? (environment.width * environment.height + 65535) / 65536 : 0u};
        // FastVRRT traces the visible environment and selects one primary BSDF lobe.
        constexpr uint32_t traceEnvironment = 1u, singleLobe = 32u;
        cb.transportFlags =
            traceEnvironment | singleLobe | (settings.secondaryEnvironmentBsdf ? 2u : 0u) |
            (environment.black ? 4u : 0u) |
            (settings.sampleOneSecondaryLightFamily && !settings.rtgiDiagnostics && !settings.rtgiDebugMode ? 16u
                                                                                                            : 0u) |
            (settings.reflectionMeshSampling == ReflectionMeshSampling::AllRIS4 ? 64u : 0u) |
            (settings.reflectionMeshSampling == ReflectionMeshSampling::RoughMetalRIS4 ? 128u : 0u) |
            ((std::min)(scene.materialPathSegments, 16u) << 8);
        cb.revisions = revisions;
        cb.materialRevision = scene.materialVersion;
        const auto &sky = scene.sunMotion.skyScale;
        cb.meshLights = {uint32_t(meshEntries_.size()), std::bit_cast<uint32_t>(sky.x),
                         std::bit_cast<uint32_t>(sky.y), std::bit_cast<uint32_t>(sky.z)};

        preparedFrame_ = ctx.renderer->frameNumber;
        preparedScene_ = ctx.scene->Identity();
        secondary_ = cb;
        return secondary_;
    }

    // Consume the current mesh proposal in source order after degenerate triangles have been removed.
    void PrepareCompactMeshLights(RenderContext &ctx)
    {
        const auto &scene = *ctx.scene;
        if (preparedFrame_ != ctx.renderer->frameNumber || preparedScene_ != scene.Identity())
            throw std::logic_error("Compact emitters require the current frame's mesh-light proposal");
        if (bakedEmitterCount_.has_value())
            return;
        const auto started = std::chrono::steady_clock::now();
        if (!compactMeshLights_.Valid())
            compactMeshLights_ =
                ctx.CreateBuffer("RTGI.CompactMeshLights", BufferDesc{.stride = sizeof(CompactMeshLightEntry)});
        compactMeshEntries_.clear();
        compactMeshEntries_.reserve(meshEntries_.size());
        size_t baked = 0, mask = 0, two = 0, textured = 0, identity = 0;
        double mass = 0, maskMass = 0;
        for (const auto &e : meshEntries_)
        {
            const auto &obj = scene.ObjectAt(e.instance);
            const auto &mesh = obj.mesh;
            const auto first = 3 * size_t(e.primitive);
            const auto &v0 = mesh.vertices.at(mesh.indicies.at(first));
            const auto &v1 = mesh.vertices.at(mesh.indicies.at(first + 1));
            const auto &v2 = mesh.vertices.at(mesh.indicies.at(first + 2));
            CompactMeshLightEntry t{v0.pos, v1.pos, v2.pos, v0.uv, v1.uv, v2.uv, obj.materialIndex};
            const bool world = XMMatrixIsIdentity(XMLoadFloat4x4(&mesh.modelMat));
            if (world)
                BakeWorldTriangle(t);
            compactMeshEntries_.push_back(t);
            const auto &mat = scene.materials.at(t.materialIndex);
            const auto finite = [](XMFLOAT3 p)
            { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); };
            const bool valid = world && t.inverseMinAltitude > 0 && std::isfinite(t.inverseMinAltitude) &&
                               finite(t.normal) && finite(t.errorBase) && finite(t.position0) &&
                               finite(t.position1) && finite(t.position2);
            identity += world;
            baked += valid;
            mass += valid ? e.pmf : 0;
            mask += mat.alphaMode == 1;
            maskMass += mat.alphaMode == 1 ? e.pmf : 0;
            two += mat.doubleSided;
            textured += mat.emissive.Valid();
        }
        std::printf("[Emitter] entries=%zu identity=%zu baked=%zu mass=%.10g mask=%zu maskMass=%.10g two=%zu "
                    "texture=%zu buildMs=%.5f\n",
                    meshEntries_.size(), identity, baked, mass, mask, maskMass, two, textured,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        UploadEntries(ctx, compactMeshLights_, compactMeshEntries_);
        bakedEmitterCount_ = baked;
    }

    void BindSecondaryLighting(RenderContext &ctx, UINT firstRoot)
    {
        const auto &cb = PrepareSecondaryLighting(ctx);
        ctx.BindBuffer(firstRoot, ctx.Scene().LightBuffer());
        ctx.BindBuffer(firstRoot + 1, analyticLights_);
        ctx.BindBuffer(firstRoot + 2, environmentCdf_);
        ctx.BindBuffer(firstRoot + 3, transforms_);
        ctx.BindBuffer(firstRoot + 4, meshLights_);
        ctx.BindConstants(firstRoot + 5, cb);
        ctx.BindBuffer(firstRoot + 6, environmentDirectory_);
    }

    // Shared light tables can also be used without allocating the legacy GI
    // outputs or compiling its ray pipeline.
    void InitializeLightingResources(RenderContext &ctx)
    {
        if (analyticLights_.Valid())
            return;
        analyticLights_ = ctx.CreateBuffer("RTGI.AnalyticLights", BufferDesc{.stride = sizeof(AnalyticLightEntry)});
        environmentCdf_ =
            ctx.CreateBuffer("RTGI.EnvironmentCdf", BufferDesc{.stride = sizeof(RtgiEnvironment::CdfEntry)});
        environmentDirectory_ =
            ctx.CreateBuffer("RTGI.EnvironmentDirectory", BufferDesc{.stride = sizeof(XMUINT2)});
        transforms_ = ctx.CreateBuffer("RTGI.Transforms", BufferDesc{.stride = sizeof(InstanceTransform)});
        meshLights_ = ctx.CreateBuffer("RTGI.MeshLights", BufferDesc{.stride = sizeof(MeshLightEntry)});
    }

  private:
    template <class T> void UploadEntries(RenderContext &ctx, GpuBuffer &buffer, const std::vector<T> &entries)
    {
        ctx.EnsureCapacity(buffer, (std::max)(size_t(1), entries.size()));
        if (entries.empty())
        {
            const T dummy{};
            ctx.Upload(buffer, std::span(&dummy, 1));
        }
        else
            ctx.Upload(buffer, std::span<const T>(entries));
    }

    static uint64_t EmissiveTextureRevision(RenderContext &ctx)
    {
        uint64_t revision = 0;
        for (const auto &material : ctx.scene->materials)
        {
            if (!material.Emits() || !material.emissive.Valid())
                continue;

            const auto &handle = material.emissive;
            const auto &texture = ctx.Resources().Get(handle);
            revision ^= handle.index ^ (uint64_t(handle.generation) << 32) ^ texture.contentVersion;
            revision *= 1099511628211ull;
        }
        return revision;
    }

    void RefreshMeshLights(RenderContext &ctx)
    {
        const auto &scene = *ctx.scene;
        const bool useGuide = ctx.Settings().meshLightTextureProposal;
        const uint64_t textureRevision = useGuide ? EmissiveTextureRevision(ctx) : 0;
        const std::array meshRevision{scene.Identity(),      scene.topologyVersion,
                                      scene.materialVersion, scene.VisibilityContentRevision(),
                                      uint64_t(useGuide),    textureRevision};
        if (meshRevision == meshRevision_ &&
            std::ranges::none_of(meshTransforms_, [&](const auto &saved)
                                 { return scene.ObjectAt(saved.first).transformRevision != saved.second; }))
            return;
        auto entries = BuildMeshLights(ctx);
        UploadEntries(ctx, meshLights_, entries);
        meshEntries_ = std::move(entries);
        meshRevision_ = meshRevision;
        bakedEmitterCount_.reset();
    }

    static void BakeWorldTriangle(CompactMeshLightEntry &light)
    {
        const auto e1 = XMVectorSubtract(XMLoadFloat3(&light.position1), XMLoadFloat3(&light.position0));
        const auto e2 = XMVectorSubtract(XMLoadFloat3(&light.position2), XMLoadFloat3(&light.position0));
        const auto e3 = XMVectorSubtract(e2, e1);
        const auto normal = XMVector3Cross(e1, e2);
        const float twiceArea = XMVectorGetX(XMVector3Length(normal));
        const float longest =
            std::sqrt((std::max)({XMVectorGetX(XMVector3LengthSq(e1)), XMVectorGetX(XMVector3LengthSq(e2)),
                                  XMVectorGetX(XMVector3LengthSq(e3))}));
        const float inverseAltitude = longest / twiceArea;
        if (twiceArea > 0 && std::isfinite(1.f / twiceArea) && inverseAltitude > 0 &&
            std::isfinite(inverseAltitude))
        {
            XMStoreFloat3(&light.normal, XMVectorScale(normal, 1.0f / twiceArea));
            light.inverseMinAltitude = inverseAltitude;
            // Constant terms of the DXR triangle-origin error bound in triangle_spawn.hlsli.
            const auto extent = XMVectorMax(XMVectorAbs(e1), XMVectorAbs(e2));
            const float maxEdge = (std::max)({XMVectorGetX(extent), XMVectorGetY(extent), XMVectorGetZ(extent)});
            const auto vertexError =
                XMVectorScale(XMVectorAbs(XMLoadFloat3(&light.position0)), 5.9604644775390625e-8f);
            XMStoreFloat3(&light.errorBase,
                          XMVectorAdd(vertexError, XMVectorReplicate(2 * maxEdge * 1.7881397695873602e-7f)));
        }
    }

    std::vector<MeshLightEntry> BuildMeshLights(RenderContext &ctx)
    {
        const auto &scene = *ctx.scene;
        std::vector<MeshLightEntry> entries;
        std::vector<double> weights;
        double totalWeight = 0;
        meshTransforms_.clear();
        for (uint32_t i = 0; i < scene.ObjectCount(); ++i)
        {
            const auto &object = scene.ObjectAt(i);
            const auto &material = scene.materials.at(object.materialIndex);
            if (!material.Emits())
                continue;
            meshTransforms_.push_back({i, object.transformRevision});
            const auto &mesh = object.mesh;
            const auto &m = mesh.modelMat;
            auto edge = [&](const XMFLOAT3 &a, const XMFLOAT3 &b)
            {
                const double x = double(b.x) - a.x, y = double(b.y) - a.y, z = double(b.z) - a.z;
                return std::array{x * m._11 + y * m._21 + z * m._31, x * m._12 + y * m._22 + z * m._32,
                                  x * m._13 + y * m._23 + z * m._33};
            };
            const auto &e = material.emissiveRadiance;
            const EmissiveSamplingImage *guide = nullptr;
            if (ctx.Settings().meshLightTextureProposal && material.emissive.Valid())
            {
                const auto &texture = ctx.Resources().Get(material.emissive);
                if (texture.emissiveSamplingVersion == texture.contentVersion)
                    guide = texture.emissiveSampling.get();
            }
            for (uint32_t p = 0; p < mesh.indicies.size() / 3; ++p)
            {
                const auto first = 3 * size_t(p);
                const auto &v0 = mesh.vertices.at(mesh.indicies[first]);
                const auto &v1 = mesh.vertices.at(mesh.indicies[first + 1]);
                const auto &v2 = mesh.vertices.at(mesh.indicies[first + 2]);
                const auto u = edge(v0.pos, v1.pos);
                const auto v = edge(v0.pos, v2.pos);
                const double area = .5 * std::hypot(u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
                                                    u[0] * v[1] - u[1] * v[0]);
                if (area == 0)
                    continue;
                if (!std::isfinite(area) || !std::isfinite(float(area)) || float(area) == 0)
                    throw std::runtime_error("Emissive triangle area exceeds GPU representation");
                double luminance = .2126 * e.x + .7152 * e.y + .0722 * e.z;
                if (guide)
                {
                    const auto rgb =
                        guide->TriangleAverage({v0.uv.x, v0.uv.y}, {v1.uv.x, v1.uv.y}, {v2.uv.x, v2.uv.y});
                    // The downsampled guide may miss a small, bright feature.
                    // Keep a floor relative to the untextured sampling score.
                    luminance = (std::max)(.01 * luminance,
                                           .2126 * e.x * rgb[0] + .7152 * e.y * rgb[1] + .0722 * e.z * rgb[2]);
                }
                const double weight = area * luminance * (material.doubleSided ? 2 : 1);
                entries.push_back({{}, i, p, 0, float(area)});
                weights.push_back(weight);
                totalWeight += weight;
            }
        }
        constexpr uint64_t total = uint64_t{1} << 32;
        if (entries.size() >= total || !std::isfinite(totalWeight))
            throw std::overflow_error("Emissive triangle proposal exceeds its supported domain");
        // Reserve one RNG word per triangle before distributing remaining mass.
        // Dark texture texels or MASK rejection leave zero integrand, not zero support.
        double prefix = 0;
        uint64_t previous = 0;
        std::vector<uint64_t> mass(entries.size());
        for (size_t i = 0; i < entries.size(); ++i)
        {
            prefix += weights[i];
            const uint64_t end =
                i + 1 == entries.size()
                    ? total
                    : uint64_t(i + 1) + uint64_t(std::llround((totalWeight > 0 ? prefix / totalWeight
                                                                               : double(i + 1) / entries.size()) *
                                                              (total - entries.size())));
            mass[i] = end - previous;
            entries[i].pmf = float(double(end - previous) / total);
            previous = end;
        }
        LightAliasScratch scratch;
        BuildLightAliases(entries, mass, scratch);
        return entries;
    }

    void BuildAnalyticLights(RenderContext &ctx, const LightFrameData &frame)
    {
        auto &scores = analyticScores_;
        auto &sources = analyticSources_;
        auto &entries = analyticEntries_;
        auto &mass = analyticMass_;
        scores.clear();
        sources.clear();
        entries.clear();
        mass.clear();
        auto add = [&](uint32_t index, uint32_t kind, double score)
        {
            if (!std::isfinite(score) || score < 0)
                throw std::runtime_error("RTGI light proposal score is invalid");
            if (score > 0)
            {
                sources.push_back({index, kind});
                scores.push_back(score);
            }
        };
        for (uint32_t i = 0; i < frame.lights.size(); ++i)
        {
            const auto &light = frame.lights[i];
            if (light.intensity <= 0 || (light.color.x <= 0 && light.color.y <= 0 && light.color.z <= 0))
                continue;
            const double energy = .2126 * light.color.x + .7152 * light.color.y + .0722 * light.color.z;
            double score = energy * light.intensity;
            if (light.type == uint32_t(LightType::RectArea))
            {
                const auto u = DirectX::XMLoadFloat3(&light.areaU);
                const auto v = DirectX::XMLoadFloat3(&light.areaV);
                const double area =
                    4 * DirectX::XMVectorGetX(DirectX::XMVector3Length(DirectX::XMVector3Cross(u, v)));
                score *= area * ((light.flags & kLightGpuTwoSided) ? 2 : 1);
            }
            add(i, light.type, score);
        }
        const auto &sun = ctx.renderer->envSunIrradiance;
        add(kInvalidLightIndex, 4, .2126 * sun.x + .7152 * sun.y + .0722 * sun.z);
        if (sources.empty())
            return;
        double maximum = 0;
        for (double score : scores)
            maximum = (std::max)(maximum, score);
        double sum = 0;
        for (double score : scores)
            sum += score / maximum;
        if (!(sum > 0) || !std::isfinite(sum))
            throw std::runtime_error("RTGI light proposal normalization failed");
        constexpr uint64_t total = uint64_t{1} << 32;
        uint64_t previous = 0;
        double cdf = 0;
        for (size_t i = 0; i < sources.size(); ++i)
        {
            cdf += (scores[i] / maximum) / sum;
            uint64_t end = i + 1 == sources.size() ? total : uint64_t(std::llround(cdf * double(total)));
            end = (std::min)(end, total);
            if (end > previous)
            {
                mass.push_back(end - previous);
                entries.push_back(
                    {{}, sources[i].first, float(double(end - previous) / double(total)), sources[i].second});
            }
            previous = end;
        }
        BuildLightAliases(entries, mass, analyticScratch_);
    }

    Constants secondary_{};
    uint64_t preparedFrame_ = UINT64_MAX, preparedScene_ = 0;
    GpuBuffer transforms_;
    std::vector<InstanceTransform> instanceTransforms_;
    bool allInstanceTransformsIdentity_ = false;
    uint64_t uploadedEnvironmentVersion_ = 0;
    GpuBuffer meshLights_;
    GpuBuffer compactMeshLights_;
    std::vector<CompactMeshLightEntry> compactMeshEntries_;
    // Empty until the compact upload matches the shared table. Zero is a valid result.
    std::optional<size_t> bakedEmitterCount_;
    std::array<uint64_t, 6> meshRevision_{};
    std::vector<std::pair<uint32_t, uint64_t>> meshTransforms_;
    std::array<uint64_t, 3> transformRevision_{};
    std::vector<MeshLightEntry> meshEntries_;
    // Animated lights reuse the proposal and alias workspaces after the first frame.
    LightAliasScratch analyticScratch_;
    std::vector<double> analyticScores_;
    std::vector<std::pair<uint32_t, uint32_t>> analyticSources_;
    std::vector<AnalyticLightEntry> analyticEntries_;
    std::vector<uint64_t> analyticMass_;
    std::array<uint64_t, 4> analyticRevision_{};
    uint32_t analyticCount_ = 0;
    GpuBuffer analyticLights_, environmentCdf_, environmentDirectory_;
};
