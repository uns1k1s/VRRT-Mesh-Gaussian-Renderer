#pragma once
#include "../RenderOptions.h"
#include "NrdSignalPass.h"
#include "NrdDenoiserPass.h"
#include "RadianceCache.h"
#include "VrrtShaderVariants.h"
#include "RadianceHistoryConfidence.h"
#include "VrrtSampling.h"
#include "MirrorBlur.h"
#include "../backend/d3d12/ShaderCache.h"
#include <random>
#include <bit>
#include <map>
#include <cstdlib>
#include <string_view>

// Raster visibility followed by one stochastic diffuse/GGX path. Direct and
// indirect radiance share the same physical signals and one NRD instance.
class CachedPathTracingPass final : public RenderPass
{
  public:
    CachedPathTracingPass() : RenderPass("VRRT.TraceAndResolve") {}
    int ProfileSlot() const override { return 16; }
    void UsePreparedOutputs(const Passes &graph, uint64_t revision, const NrdDenoiserPass &denoiser,
                            const RenderPass &compose)
    {
        preparedGraph_ = &graph;
        preparedRevision_ = revision;
        preparedDenoiser_ = &denoiser;
        preparedCompose_ = &compose;
    }
    RadianceCache &Cache() { return cache_; }
    bool UsesPathMapping() const { return mappingActive_; }
    const VrrtSampling *VariableSampling() const { return &variable_; }
    VrrtSampling *VariableSampling() { return &variable_; }
    void DrawVariableDebug(RenderContext &ctx) { variable_.DrawDebug(ctx); }
    bool ReusedConfidenceMeasurement() const { return useConfidence_ && confidence_.ReusedMeasurement(); }
    SecondaryLighting &Lighting() { return lighting_; }
    const SecondaryLighting::Constants &FrameLighting() const { return frameLighting_; }

    opacity::Mode ActiveOpacityMode() const { return selectedMode_; }

    bool CanPreviewWithoutBounce(const Pipeline &pipeline, UINT width, UINT height) const
    {
        return (opacity::viewerMip2() || opacity::mode() == opacity::Mode::Off) &&
               CanUseOrdinarySt2(pipeline, width, height);
    }

    bool CanUseOrdinarySt2(const Pipeline &pipeline, UINT width, UINT height) const
    {
        const auto &s = pipeline.Settings();
        const auto &graph = pipeline.GetPasses();
        if (s.vrrtMode != 3 || !s.cachedEmitterBvh || !NextSignalPass(graph, s) ||
            !CanUsePreparedOutputs(graph, s) || !width || !height)
            return false;
        const UINT maxSamples = UINT(std::clamp(s.vrrtMaxSpp, 1, 16));
        const float target = std::clamp(s.vrrtTargetSpp, 1.f / 16.f, float(maxSamples));
        // Allow for Gaussian publication even if the active scene changes this frame.
        return !VrrtPathCapacity::For(width, height, maxSamples,
                                      UINT(std::llround(double(width) * height * target)), VRRT_PATH_WORDS)
                    .batched;
    }

    void Initialize(RenderContext &ctx) override
    {
        auto *device = ctx.Gpu().device.Get();
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 native16{};
        D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_6};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &native16, sizeof(native16))) ||
            !native16.Native16BitShaderOpsSupported ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) ||
            shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_6)
            throw std::runtime_error(
                "CachedPT/SHARC requires native 16-bit operations and SM 6.6 root-buffer atomics.");
        ctx.Scene().RequireAccelerationStructures();
        cache_.Initialize(ctx);
        lighting_.InitializeLightingResources(ctx);
        D3D12_DESCRIPTOR_RANGE gbuffer{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE surface{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 10, 0, 0};
        D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4u, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE signals{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 13, 20, 0, 0};
        D3D12_DESCRIPTOR_RANGE motion{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 22, 0, 0};
        D3D12_DESCRIPTOR_RANGE probe{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, 0};
        D3D12_DESCRIPTOR_RANGE psrPreviousIdentity{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 41, 0, 0};
        D3D12_ROOT_PARAMETER roots[38]{};
        roots[0].ParameterType = roots[4].ParameterType = roots[12].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[0].DescriptorTable = {1, &gbuffer};
        roots[4].DescriptorTable = {1, &surface};
        roots[12].DescriptorTable = {1, &outputs};
        for (UINT i = 1; i <= 3; ++i)
        {
            roots[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[i].Descriptor = {i + 3, 0};
        }
        constexpr UINT registers[]{7, 8, 9, 11, 12};
        for (UINT i = 0; i < 5; ++i)
        {
            roots[5 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[5 + i].Descriptor = {registers[i], 0};
        }
        roots[10].ParameterType = roots[13].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[10].Descriptor = {0, 0};
        roots[13].Descriptor = {1, 0};
        roots[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        roots[11].Descriptor = {20, 0};
        RadianceCache::DescribeRootParameters(roots + 14);
        roots[19].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        roots[19].Descriptor = {21, 0};
        roots[20].ParameterType = roots[21].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[20].DescriptorTable = {1, &signals};
        roots[21].DescriptorTable = {1, &motion};
        roots[22].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[22].Descriptor = {2, 0};
        roots[23].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[23].DescriptorTable = {1, &probe};
        roots[24].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        roots[24].Descriptor = {23, 0};
        const D3D12_DESCRIPTOR_RANGE confidence{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 8, 0};
        RadianceHistoryConfidence::Describe(roots + 25, confidence);
        D3D12_DESCRIPTOR_RANGE mainIn{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 40, 0, 0};
        D3D12_DESCRIPTOR_RANGE mainOut{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 40, 0, 0};
        {
            roots[28].ParameterType = roots[29].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            roots[28].DescriptorTable = {1, &mainIn};
            roots[29].DescriptorTable = {1, &mainOut};
            roots[30].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            roots[30].Descriptor = {6, 0};
            roots[31].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            roots[31].Descriptor = {45, 0};
        }
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC signature{};
        signature.NumParameters = 28;
        signature.pParameters = roots;
        signature.NumStaticSamplers = 1;
        signature.pStaticSamplers = &sampler;
        signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        rootSig = ctx.CreateRootSignature(signature);
        {
            roots[32].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[32].Descriptor = {0, 3};
            roots[33].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            roots[33].Descriptor = {0, 3};
            roots[VrrtPathTasks::AuxiliaryTraceRoot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            roots[VrrtPathTasks::AuxiliaryTraceRoot].Descriptor = {1, 3};
            signature.NumParameters = VrrtPathTasks::AuxiliaryTraceRoot + 1;
            mappingRoot_ = ctx.CreateRootSignature(signature);
            roots[PsrTransformsRoot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[PsrTransformsRoot].Descriptor = {42, 0};
            roots[PsrIdentityRoot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            roots[PsrIdentityRoot].DescriptorTable = {1, &psrPreviousIdentity};
            signature.NumParameters = PsrIdentityRoot + 1;
            psrMappingRoot_ = ctx.CreateRootSignature(signature);
        }
    }

    void AllocatePhysicalOutputs(RenderContext &ctx)
    {
        if (diffuse_.Valid())
            return;
        TextureDesc raw{.format = DXGI_FORMAT_R32G32B32A32_FLOAT,
                        .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        diffuse_ = ctx.CreateTexture("CachedPT.Diffuse", raw);
        specular_ = ctx.CreateTexture("CachedPT.Specular", raw);
        diffuseGuide_ = ctx.CreateTexture("CachedPT.DiffuseGuide", raw);
        specularGuide_ = ctx.CreateTexture("CachedPT.SpecularGuide", raw);
    }

    void Execute(RenderContext &ctx) override
    {
        const auto &s = ctx.Settings();
        auto &acceleration = ctx.Scene().accelerationStructures;
        if (opacity::viewerMip2() && !ctx.scene->Empty())
        {
            const bool eligible = s.cachedL2 && s.cachedHistoryConfidence &&
                                  CanUseOrdinarySt2(ctx.Queue(), ctx.Width(), ctx.Height());
            if (s.vrrtOpacityMicromaps && eligible)
                acceleration.UpdateViewerOpacity(ctx.renderer->dxrCommandList.Get(), ctx.frameIndex, *ctx.scene,
                                                 ctx.Resources());
            else
                acceleration.RefreshViewerOpacity(*ctx.scene, ctx.Resources());
        }
        const auto mode = acceleration.ActiveOpacityMode(*ctx.scene);
        if (opacity::viewerMip2() && selectedMode_ != mode)
        {
            ++ctx.Settings().nrdResetEpoch;
            ctx.renderer->temporalResetPending = true;
            const char *name = mode == opacity::Mode::Mip2    ? "mip2"
                               : mode == opacity::Mode::Mixed ? "mixed"
                                                              : "off";
            printf("[OMM] viewer actual=%s scene=%s\n", name, ctx.scene->config.name.c_str());
        }
        auto &scene = frameLighting_;
        scene = lighting_.PrepareSecondaryLighting(ctx);
        if (s.cachedCompactEmitters)
            lighting_.PrepareCompactMeshLights(ctx);
        // Match NRD-Sample's gUnproject and gTanPixelAngularRadius for ray cones.
        const float tanHalfFovX = 1.f / XMVectorGetX(ctx.proj.r[0]);
        scene.sampling.y = 2.f / (XMVectorGetY(ctx.proj.r[1]) * ctx.Height());
        scene.sampling.w = std::tan(std::atan(tanHalfFovX) / ctx.Width());
        lightTlas_ = nullptr;
        pathInfo_ = {s.cachedMeshCandidates, 1u, s.rtgiFreezeSeed ? 0u : UINT(ctx.renderer->frameNumber),
                     s.rtgiSeed};
        if (s.cachedEmitterBvh && scene.meshLights.x && !HasDaylight(ctx))
            lightTlas_ = ctx.Scene().accelerationStructures.PrepareEmitterTlas(ctx.renderer->dxrCommandList.Get(),
                                                                               ctx.frameIndex);
        if (lightTlas_)
        {
            // The candidate budget falls back to a single BSDF draw without a usable light hierarchy.
            pathInfo_.y = 16;
            UpdateEmitterHeight(*ctx.scene);
        }
        SelectPipeline(ctx, mode);
        scene.transportFlags |= 32u;
        if (s.glassTransport)
            scene.transportFlags |= 0x10000u;
        if (!s.cachedAlphaTriangles || ctx.scene->NativeGeometryMayDiffer())
            scene.transportFlags |= 0x20000u;
        scene.misc.y = 1; // Primary and secondary NEE visibility use alpha-aware ray queries.
        const auto *pf = static_cast<const PerFrameData *>(ctx.cbPtr);
        const bool surfaceHistory = adaptiveConfidence_;
        const auto lightRevision = ctx.Scene().LightFrameRevision();
        const auto lightHistory = surfaceHistory ? ctx.Scene().LightFrameHistoryRevision() : lightRevision;
        uint64_t lightingEpoch = 1469598103934665603ull;
        const uint64_t revisions[]{ctx.scene->Identity(),
                                   ctx.scene->topologyVersion,
                                   ctx.scene->VisibilityContentRevision(),
                                   ctx.scene->materialVersion,
                                   MaterialTextureRevision(ctx),
                                   lightHistory,
                                   ctx.renderer->environmentVersion,
                                   uint64_t(s.nrdResetEpoch),
                                   uint64_t(s.rtgiSeed),
                                   uint64_t(s.cachedL1),
                                   uint64_t(s.cachedL2),
                                   uint64_t(s.cachedMeshCandidates),
                                   uint64_t(s.glassTransport),
                                   uint64_t(s.cachedEmitterMis),
                                   uint64_t(s.cachedEmitterBvh),
                                   uint64_t(std::bit_cast<uint32_t>(s.rtgiMaxRayT)),
                                   uint64_t(s.sampleOneSecondaryLightFamily)};
        for (uint64_t revision : revisions)
            lightingEpoch = (lightingEpoch ^ revision) * 1099511628211ull;
        // Screen history validates each reprojected hit. SHARC and confidence replay depend on world-space occupancy.
        const uint64_t visibilityRevision = ctx.scene->VisibilityRevision();
        // The old sample is comparable only if the analytic light and sky sun are
        // unchanged. Otherwise re-trace it using the existing confidence shader.
        const uint64_t skySunRevision = ctx.scene->sunMotion.Revision();
        const uint64_t samplingEpoch =
            ((lightingEpoch ^ lightRevision) * 1099511628211ull ^ skySunRevision) * 1099511628211ull;
        const uint64_t replayEpoch = (samplingEpoch ^ visibilityRevision) * 1099511628211ull;
        RadianceCache::FrameInfo frame;
        frame.viewProj = pf->viewProj;
        frame.inverseViewProj = pf->invViewProj;
        frame.cameraPosition = pf->cameraPos;
        frame.frameIndex = ctx.renderer->frameNumber;
        frame.historyEpoch = lightingEpoch;
        frame.illumination = samplingEpoch;
        frame.visibilityRevision = visibilityRevision;
        frame.l1Enabled = s.cachedL1;
        frame.l2Enabled = s.cachedL2;
        const bool splitLobes = pathInfo_.y > 1;
        frame.meshLightTraining = splitLobes;
        frame.retainOnRigidMotion = s.vrrtMode && s.vrrtSharcRetainOnMotion;
        cache_.BeginFrame(ctx, frame);
        if (frame.l2Enabled)
        {
            if (ctx.profiler)
                ctx.profiler->BeginSection(ctx.commandList, GpuSection::SharcTrain);
            ctx.SetComputePipeline(trainPso_.Get(), rootSig.Get());
            BindPrimarySurface(ctx);
            BindSceneLighting(ctx);
            cache_.Bind(ctx, 14);
            if (opacity::usesMicromaps(mode))
                BindOpacityScene(ctx);
            if (useConfidence_)
            {
                const RadianceHistoryConfidence::ReplayInputs inputs{
                    replayEpoch,           ctx.envMap->contentVersion,
                    shaderOptions_,        scene.transportFlags,
                    lightTlas_ != nullptr, scene.sampling.z,
                    scene.sampling.w,      s.output.MeshExposure(ctx.scene->acesInputScale)};
                confidence_.BindTraining(ctx, 25, *pf, scene.frameSeed, inputs);
            }
            const UINT width = useConfidence_ ? confidence_.Width() : (ctx.Width() + 4) / 5;
            const UINT height = useConfidence_ ? confidence_.Height() : (ctx.Height() + 4) / 5;
            ctx.Dispatch((width + 7) / 8, (height + 7) / 8);
            if (ctx.profiler)
                ctx.profiler->EndSection(ctx.commandList, GpuSection::SharcTrain);
            if (ctx.profiler)
                ctx.profiler->BeginSection(ctx.commandList, GpuSection::SharcResolve);
            cache_.Resolve(ctx);
            if (ctx.profiler)
                ctx.profiler->EndSection(ctx.commandList, GpuSection::SharcResolve);
            if (adaptiveConfidence_)
                confidence_.FilterForSampling(ctx, *pf);
            else if (useConfidence_)
                confidence_.FilterForDenoising(ctx, *pf);
        }
        if (!preparedOnly_)
        {
            AllocatePhysicalOutputs(ctx);
            ctx.rtgi.indirectDiffuse = diffuse_;
            ctx.rtgi.materialDiffuse = diffuseGuide_;
            ctx.reflection.radiance = specular_;
            ctx.reflection.nrdAux = specularGuide_;
        }
        ctx.rtgi.lightingRevision = lightingEpoch;
        ctx.rtgi.perSurfaceLightingChanges = surfaceHistory;
        // Whole-pixel missing observations have a consumer only on the prepared
        // REBLUR graph. Diagnostic and other denoisers keep Fast's fixed sample.
        const bool adaptive = s.vrrtMode == 3 && preparedOnly_ && fusedSignals_;
        mappingActive_ = adaptive;
        if (ctx.vrrtPsrActive && (!adaptive || s.vrrtInterobjectBounce != VrrtInterobjectBounce::On))
            throw std::runtime_error("PSR requires Fast-VRRT, ST2, REBLUR and full bounce. Use --vrrt-psr off.");
        if (!ctx.vrrtPsrActive && psrPreviousTransforms_.Valid())
        {
            ctx.Resources().Destroy(psrPreviousTransforms_);
            psrPreviousTransforms_ = {};
        }
        if ((reportedPsr_ != s.vrrtPsr || reportedPsrActive_ != ctx.vrrtPsrActive))
        {
            const char *requested = s.vrrtPsr == VrrtPsr::Strict   ? "strict"
                                    : s.vrrtPsr == VrrtPsr::Approx ? "approx"
                                                                   : "off";
            std::printf("[VRRT PSR] requested=%s actual=%s\n", requested,
                        ctx.vrrtPsrActive ? requested : "off (no eligible plane)");
            reportedPsr_ = s.vrrtPsr;
            reportedPsrActive_ = ctx.vrrtPsrActive;
        }
        if (s.vrrtInterobjectBounce == VrrtInterobjectBounce::Off && !adaptive)
            throw std::runtime_error("Bounce off requires prepared Fast-VRRT and active adaptive mapping");
        if (fusedSignals_)
        {
            if (preparedOnly_)
                fusedSignals_->PrepareCompactTrace(ctx);
            else
                fusedSignals_->PrepareCachedTrace(ctx);
            ctx.nrdSignals.remodulateInCompose =
                preparedOnly_ && s.cachedFuseCompose && s.cachedL1 && preparedCompose_->IsEnabled();
            ctx.nrdSignals.dualPathDistances = ctx.nrdSignals.remodulateInCompose && adaptive;
        }
        if (adaptive)
        {
            auto &sampler = variable_;
            if (ctx.profiler)
            {
                ctx.profiler->BeginSection(ctx.commandList, GpuSection::CachedTrace);
                ctx.profiler->BeginSection(ctx.commandList, GpuSection::VrrtBudget);
            }
            VrrtMappingScope total(ctx, L"VRRT/MappingTotal", GpuSection::MappingTotal);
            preparedDenoiser_->PreviousResolved(ctx, ctx.vrrtResolvedDiffuse, ctx.vrrtResolvedSpecular);
            sampler.Begin(ctx, samplingEpoch ^ (ctx.vrrtPsrActive ? uint64_t(s.vrrtPsr) << 55 : 0));
            const bool publishRays = s.cachedEmitterBvh && (pathInfo_.y == 1u || splitLobes);
            if (!publishRays || sampler.paths.plan.batched)
            {
                if (ctx.vrrtPsrActive)
                    throw std::runtime_error("PSR needs the packed primary estimator and full-frame ST2.");
                if (mode != opacity::Mode::Off)
                    throw std::runtime_error("Opacity micromapping requires ordinary non-batched ST2");
                if (s.vrrtInterobjectBounce == VrrtInterobjectBounce::Off)
                    throw std::runtime_error("Bounce off requires ordinary non-batched ST2");
            }
            const UINT key = shaderOptions_ & ~(0x800000u | 1u);
            const UINT options = splitLobes ? ((key & ~RoughPass) | GlossyPass) : key;
            if (publishRays)
            {
                sampler.paths.ReleaseProposals(ctx);
                if (sampler.paths.plan.batched)
                    TraceNativeBatches(ctx, sampler, options | PackedPath);
                else
                    TraceOrderedRays(ctx, sampler, options | PackedPath);
            }
            else
            {
                sampler.paths.PrepareProposals(ctx);
                if (s.cachedEmitterBvh)
                    TraceProposals(ctx, sampler, options | GuidedPath, L"shaders/vrrt/vrrt_guided_trace.hlsl",
                                   L"VRRT/TraceGuided");
                else
                    TraceProposals(ctx, sampler, options, L"shaders/vrrt/unpacked_trace.hlsl", L"VRRT/TracePath");
            }
            sampler.Finish(ctx);
            if (ctx.profiler)
            {
                ctx.profiler->EndSection(ctx.commandList, GpuSection::VrrtIntegration);
                ctx.profiler->EndSection(ctx.commandList, GpuSection::CachedTrace);
            }
            return;
        }
        if (ctx.profiler)
            ctx.profiler->BeginSection(ctx.commandList, GpuSection::CachedTrace);
        ctx.SetComputePipeline(pso.Get(), rootSig.Get());
        BindPrimarySurface(ctx);
        BindSceneLighting(ctx);
        cache_.Bind(ctx, 14);
        const GpuTexture outputs[]{diffuse_, specular_, diffuseGuide_, specularGuide_};
        if (!preparedOnly_)
            ctx.BindUavs(12, outputs);
        if (fusedSignals_)
            fusedSignals_->BindCachedTraceOutputs(ctx, 20);
        DispatchTraceGrid(ctx);
        if (splitLobes)
        {
            ctx.SetComputePipeline(glossyPso_.Get(), rootSig.Get());
            DispatchTraceGrid(ctx);
        }
        if (ctx.profiler)
            ctx.profiler->EndSection(ctx.commandList, GpuSection::CachedTrace);
    }

  private:
    // These constants are fields in the existing CACHED_PATH_OPTIONS shader ABI.
    static constexpr UINT PackedPath = 0x10000000u;
    static constexpr UINT GuidedPath = 0x40000000u;
    static constexpr UINT GlossyPass = 0x1000000u;
    static constexpr UINT NoSurfelProxy = 0x2000000u;
    static constexpr UINT RoughPass = 0x4000000u;

    void DispatchTraceGrid(RenderContext &ctx) const
    {
        if (shaderOptions_ & 0x800000u)
            ctx.Dispatch(2 * ((ctx.Width() + 15) / 16), 2 * ((ctx.Height() + 15) / 16));
        else
            ctx.Dispatch((ctx.Width() + 7) / 8, (ctx.Height() + 7) / 8);
    }

    static void BindPrimarySurface(RenderContext &ctx)
    {
        const auto &g = ctx.gbuffer;
        const GpuTexture inputs[]{g.depth, g.normal, g.material, g.albedo};
        ctx.BindTextures(0, inputs);
        ctx.BindTexture(4, g.PrimaryIdentity());
    }

    void BindSceneLighting(RenderContext &ctx)
    {
        const auto &s = ctx.Settings();
        const auto &scene = frameLighting_;
        ctx.BindBuffer(1, ctx.Resources().ImportBuffer(ctx.Scene().Tlas(), 1));
        ctx.BindBuffer(2, ctx.Scene().Instances());
        ctx.BindBuffer(3, ctx.Scene().Materials());
        lighting_.BindSecondaryLighting(ctx, 5);
        ctx.BindConstants(10, scene);
        struct CandidateParameters
        {
            XMUINT4 info;
            XMFLOAT4 height;
        };
        ctx.BindConstants(13, CandidateParameters{pathInfo_, emitterHeight_});
        if (s.cachedEmitterBvh)
            ctx.BindBuffer(24, ctx.Resources().ImportBuffer(lightTlas_ ? lightTlas_ : ctx.Scene().Tlas(), 1));
        if (s.cachedCompactEmitters)
            ctx.BindBuffer(19, lighting_.CompactMeshLightBuffer());
        const ResourceUse environment{ctx.envMap->res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false};
        ctx.UseNative({&environment, 1});
    }

    // Outside the height interval occupied by all emitters, rays pointing
    // farther away cannot intersect the light TLAS. Unknown bounds fail open.
    void UpdateEmitterHeight(const Scene &scene)
    {
        const std::array revision{scene.Identity(), scene.VisibilityRevision(), scene.topologyVersion,
                                  scene.materialVersion};
        if (emitterBoundsRevision_ == revision)
            return;
        emitterBoundsRevision_ = revision;
        emitterHeight_ = {-FLT_MAX, FLT_MAX, 0, 0};
        if (scene.NativeGeometryMayDiffer())
            return;
        float low = FLT_MAX, high = -FLT_MAX;
        for (size_t i = 0; i < scene.ObjectCount(); ++i)
        {
            const auto &object = scene.ObjectAt(i);
            const auto &material = scene.materials[object.materialIndex];
            if (!material.Emits() || material.dielectric.transmission > 0)
                continue;
            const auto &bounds = object.worldBounds;
            if (!bounds.Valid() || !object.geometry)
                return;
            const auto &local = object.geometry->bounds;
            const auto &m = object.mesh.modelMat;
            const float magnitude = (std::abs(local.center.x) + local.extents.x) * std::abs(m._12) +
                                    (std::abs(local.center.y) + local.extents.y) * std::abs(m._22) +
                                    (std::abs(local.center.z) + local.extents.z) * std::abs(m._32) +
                                    std::abs(m._42);
            const float pad = 64 * FLT_EPSILON * (1.f + magnitude);
            low = (std::min)(low, bounds.center.y - bounds.extents.y - pad);
            high = (std::max)(high, bounds.center.y + bounds.extents.y + pad);
        }
        if (low <= high)
            emitterHeight_ = {low, high, 0, 0};
    }

    bool HasDaylight(RenderContext &ctx) const
    {
        const auto &lights = ctx.Scene().LightFrame().lights;
        for (const GpuLight &light : lights)
            if (light.type == uint32_t(LightType::Directional) && light.direction.y < 0 && light.intensity > 0 &&
                (light.color.x > 0 || light.color.y > 0 || light.color.z > 0))
                return true;
        const auto &sun = frameLighting_.sunIrradiance;
        return frameLighting_.sunDirCosR.y > 0 && (sun.x > 0 || sun.y > 0 || sun.z > 0);
    }

    static uint64_t MaterialTextureRevision(RenderContext &ctx)
    {
        // Managed texture writes increment contentVersion without changing the
        // material version. Include source identity too, so replacement/deletion
        // invalidates both radiance caches and the NRD history fed back into L1.
        uint64_t revision = 1469598103934665603ull;
        const auto add = [&](uint64_t value) { revision = (revision ^ value) * 1099511628211ull; };
        add(ctx.scene->materials.size());
        for (const auto &material : ctx.scene->materials)
        {
            // Base color also supplies MASK alpha. AO is not used by this tracer.
            const TexHandle sources[]{material.basecolor, material.mr, material.normal, material.emissive};
            for (const TexHandle source : sources)
            {
                add(uint64_t(source.index) | (uint64_t(source.generation) << 32));
                const Texture *texture = ctx.Resources().TryGet(source);
                add(texture ? uint64_t(reinterpret_cast<uintptr_t>(texture->res.Get())) : 0);
                add(texture ? texture->contentVersion : 0);
            }
        }
        return revision;
    }

    NrdSignalPass *NextSignalPass(const Passes &graph, const RenderSettings &s) const
    {
        if (!NrdBridge::Compiled() || !s.cachedFuseSignals || !s.nrdFuseIndirectPrepare ||
            s.nrdMode != NrdMode::Reblur || !s.nrdDiffuse || !s.nrdSpecular || s.nrdSignalsEnabled ||
            s.nrdValidation || s.nrdDebugView != NrdDebugView::Off)
            return nullptr;
        auto items = graph.Items();
        auto here = std::find(items.begin(), items.end(), this);
        if (here == items.end() || ++here == items.end() || !(*here)->IsEnabled())
            return nullptr;
        return dynamic_cast<NrdSignalPass *>(*here);
    }

    bool CanUsePreparedOutputs(const Passes &graph, const RenderSettings &s) const
    {
        return !s.cachedPublishRawLighting && preparedGraph_ == &graph && graph.Revision() == preparedRevision_ &&
               preparedDenoiser_->IsEnabled() && !s.rtgiDiagnostics && !s.rtgiDebugMode && !s.reflectionDebugMode &&
               (!(s.vrrtMode) || (s.cachedFuseCompose && s.cachedL1 && preparedCompose_->IsEnabled()));
    }

    void SelectPipeline(RenderContext &ctx, opacity::Mode mode)
    {
        const auto &s = ctx.Settings();
        const auto &graph = ctx.Queue().GetPasses();
        fusedSignals_ = NextSignalPass(graph, s);
        preparedOnly_ = fusedSignals_ && CanUsePreparedOutputs(graph, s);
        const bool worldSpace = s.cachedShaderSpecialization && lighting_.AllInstanceTransformsIdentity() &&
                                !ctx.scene->NativeGeometryMayDiffer();
        const bool noAnalytic = s.cachedShaderSpecialization && frameLighting_.counts.y == 0;
        const bool noEnvironment =
            s.cachedShaderSpecialization && (frameLighting_.counts.z == 0 || (frameLighting_.transportFlags & 4u));
        const auto &tables = ctx.Scene().Tables();
        const bool splitLobes = pathInfo_.y > 1;
        const bool specializeLights = s.cachedShaderSpecialization && s.cachedEmitterBvh && splitLobes;
        const UINT emitterOptions = (splitLobes && s.cachedGroupLobes ? 0x800000u : 0u) |
                                    (specializeLights && tables.SameEmitterPower() ? 0x100000u : 0u) |
                                    (specializeLights && tables.AllEmittersOpaque() ? 0x200000u : 0u);
        const UINT options =
            emitterOptions | (splitLobes ? RoughPass : 0u) |
            (ctx.scene->materialCloud.count == 0 ? NoSurfelProxy : 0u) | (preparedOnly_ ? 0x80000u : 0u) |
            (worldSpace ? 0x10000u : 0u) | (noAnalytic ? 0x20000u : 0u) | (noEnvironment ? 0x40000u : 0u) |
            (fusedSignals_ ? 128u : 0u) | (s.cachedSingleMeshFast ? 2u : 0u) | (s.cachedCompactEmitters ? 4u : 0u) |
            (s.cachedShaderSpecialization && !s.cachedL1 ? 8u : 0u) |
            (s.cachedShaderSpecialization && !s.cachedL2 ? 16u : 0u) |
            (s.cachedEmitterBvh ? 256u : (s.cachedEmitterMis ? 32u : 0u))
#if ENABLE_NRD
            | 64u
#endif
            ;
        const bool confidence =
            NrdBridge::Compiled() && s.cachedL2 && s.cachedHistoryConfidence && s.nrdMode != NrdMode::Off;
        const bool adaptive = confidence && s.vrrtMode == 3 && preparedOnly_;
        const bool gradientWithoutShadow = adaptive && !s.vrrtGradientDynamicShadow;
        const auto emitter = adaptive && frameLighting_.meshLights.x ? vrrt::EmitterDefines(ctx, lighting_, mode)
                                                                     : std::wstring_view{};
        const std::wstring_view proposal = adaptive && mode == opacity::Mode::Mip2 && s.vrrtProposalAlphaMip0
                                               ? L";VRRT_PROPOSAL_ALPHA_MIP0=1"
                                               : L"";
        const bool mapped = s.vrrtMode == 3 && preparedOnly_;
        if (mode == selectedMode_ && emitter == emitterGeometry_ && proposal == proposalAlpha_ &&
            options == shaderOptions_ && confidence == useConfidence_ && adaptive == adaptiveConfidence_ &&
            gradientWithoutShadow == gradientWithoutShadow_ && (trainPso_.Get() != nullptr) == s.cachedL2 &&
            (mapped || pso))
            return;
        selectedMode_ = mode;
        emitterGeometry_ = emitter;
        proposalAlpha_ = proposal;
        adaptiveConfidence_ = adaptive;
        gradientWithoutShadow_ = gradientWithoutShadow;
        if (adaptive)
            std::printf("[VRRT Gradient] DynamicShadow requested=%s actual=%s\n",
                        s.vrrtGradientDynamicShadow ? "on" : "off", gradientWithoutShadow ? "off" : "on");
        useConfidence_ = confidence;
        if (mapped)
        {
            pso.Reset();
            glossyPso_.Reset();
        }
        else
        {
            pso = TracePipeline(ctx, options);
            glossyPso_ = splitLobes ? TracePipeline(ctx, (options & ~RoughPass) | GlossyPass) : nullptr;
        }
        if (s.cachedL2)
        {
            UINT key = options & (4u | 64u | 0x70000u);
            key |= options & (256u | 0x300000u);
            auto define = L"CACHED_PATH_OPTIONS=" + std::to_wstring(key);
            // Mip2 training keeps the original candidate loop on a two-state AS.
            define += adaptive && mode == opacity::Mode::Mip2 ? L";OMM_MIP0=1" : opacity::shaderSuffix(mode);
            define += emitterGeometry_;
            define += proposalAlpha_;
            if (gradientWithoutShadow)
                define += L";VRRT_SKIP_DYNAMIC_SHADOW=1";
            const wchar_t *entry = adaptive     ? L"CSTrainWithSamplingConfidence"
                                   : confidence ? L"CSTrainWithConfidence"
                                                : L"CSTrainRadianceCache";
            auto &training = trainVariants_[{mode, entry, define}];
            if (!training)
            {
                std::printf("[Train] mode=%u entry=%ls defines=%ls\n", unsigned(mode), entry, define.c_str());
                const wchar_t *trainingFile = L"shaders/cached_pathtrace.hlsl";
                auto *shader = ctx.Shader(trainingFile, entry, L"cs_6_6", define, vrrt::SharcFlags);
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = rootSig.Get();
                desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
                if (opacity::usesMicromaps(mode))
                    opacity::enable(desc, mode);
                training = ctx.CreateComputePipeline(desc);
                shader_cache::PipelineReceipt(entry, define, training.Get());
            }
            trainPso_ = training;
        }
        else
            trainPso_.Reset();
        shaderOptions_ = options;
    }
    Microsoft::WRL::ComPtr<ID3D12PipelineState> TracePipeline(RenderContext &ctx, UINT options)
    {
        auto &pipeline = variants_[options];
        if (!pipeline)
        {
            const auto define = L"CACHED_PATH_OPTIONS=" + std::to_wstring(options);
            auto *file = L"shaders/cached_pathtrace.hlsl";
            auto *shader = ctx.Shader(file, L"CSMain", L"cs_6_6", define, vrrt::SharcFlags);
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = rootSig.Get();
            d.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            pipeline = ctx.CreateComputePipeline(d);
        }
        return pipeline;
    }
    static constexpr UINT PsrTransformsRoot = VrrtPathTasks::AuxiliaryTraceRoot + 1;
    static constexpr UINT PsrIdentityRoot = PsrTransformsRoot + 1;
    ComPtr<ID3D12RootSignature> psrMappingRoot_;
    GpuBuffer psrPreviousTransforms_;
    VrrtPsr reportedPsr_ = VrrtPsr::Off;
    bool reportedPsrActive_ = false;

    struct ShaderKey
    {
        std::wstring_view file, entry;
        ID3D12RootSignature *root;
        UINT options;
        opacity::Mode mode;
        std::array<std::wstring_view, 6> defines;
        auto operator<=>(const ShaderKey &) const = default;
    };

    // All suffixes borrow string literals. A PSO hit performs no string construction.
    ID3D12PipelineState *FindShader(RenderContext &ctx, const ShaderKey &key)
    {
        auto &pipeline = mappedPipelines_[key];
        if (!pipeline)
        {
            auto definitions = L"CACHED_PATH_OPTIONS=" + std::to_wstring(key.options);
            definitions += opacity::shaderSuffix(key.mode);
            for (const auto part : key.defines)
                definitions += part;
            auto *blob = ctx.Shader(key.file.data(), key.entry.data(), L"cs_6_6", definitions, vrrt::SharcFlags);
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = key.root;
            d.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
            opacity::enable(d, key.mode);
            pipeline = ctx.CreateComputePipeline(d);
            pipeline->SetName(key.entry.data());
            shader_cache::PipelineReceipt(key.entry.data(), definitions, pipeline.Get());
        }
        return pipeline.Get();
    }

    void BindOpacityScene(RenderContext &ctx)
    {
        if (selectedMode_ == opacity::Mode::Off)
            return;
        if (auto *t = ctx.Scene().accelerationStructures.OpacityTlas())
            ctx.BindBuffer(1, ctx.Resources().ImportBuffer(t, 1));
        if (lightTlas_ && opacity::usesMicromaps(selectedMode_))
            if (auto *lights = ctx.Scene().accelerationStructures.OpacityLights())
                ctx.BindBuffer(24, ctx.Resources().ImportBuffer(lights, 1));
    }
    static void BeginIntegration(RenderContext &ctx)
    {
        if (ctx.profiler)
        {
            ctx.profiler->EndSection(ctx.commandList, GpuSection::VrrtBudget);
            ctx.profiler->BeginSection(ctx.commandList, GpuSection::VrrtIntegration);
        }
    }

    void UploadPsrTransforms(RenderContext &ctx)
    {
        const auto &previous = ctx.renderer->prevModelMats;
        if (previous.size() != ctx.scene->ObjectCount())
            throw std::runtime_error("PSR previous transforms do not match the scene instances.");
        if (!psrPreviousTransforms_.Valid())
            psrPreviousTransforms_ = ctx.CreateBuffer("VRRT.PSR.PreviousTransforms",
                                                      {.stride = sizeof(XMFLOAT4X4), .capacity = previous.size()});
        ctx.EnsureCapacity(psrPreviousTransforms_, previous.size());
        ctx.Upload(psrPreviousTransforms_, std::span(previous));
    }

    static const wchar_t *ReflectionDefines(const RenderContext &ctx)
    {
        if (mirror::UsesDiffuse(ctx))
            return L";VRRT_PSR=1;PSR_MIXED=1";
        return ctx.vrrtPsrActive ? L";VRRT_PSR=1" : L"";
    }

    void TraceOrderedRays(RenderContext &ctx, VrrtSampling &sampler, UINT options)
    {
        if (ctx.vrrtPsrActive)
            UploadPsrTransforms(ctx);
        auto &tasks = sampler.paths;
        tasks.PrepareOrder(ctx);
        sampler.Schedule(ctx);
        sampler.PublishOrderTiles(ctx, frameLighting_);
        BeginIntegration(ctx);
        sampler.PreparePathArgs(ctx);
        auto *root = ctx.vrrtPsrActive ? psrMappingRoot_.Get() : mappingRoot_.Get();
        {
            VrrtMappingScope trace(ctx, L"VRRT/TraceGI", GpuSection::MappingTrace);
            {
                const auto *orderLabel = ctx.vrrtPsrActive ? L"VRRT/ST2-D16" : L"VRRT/ST2-D64";
                VrrtMappingScope sort(ctx, orderLabel, GpuSection::MappingOrder);
                tasks.BuildOrder(ctx);
            }
            const auto *bounce = ctx.Settings().vrrtInterobjectBounce == VrrtInterobjectBounce::Off
                                     ? L";VRRT_NO_INTEROBJECT_BOUNCE=1"
                                     : L"";
            auto *gi = FindShader(ctx, {L"shaders/vrrt/st2_trace.hlsl",
                                        L"CSTracePath",
                                        root,
                                        options,
                                        selectedMode_,
                                        {vrrt::FreshSpecular, emitterGeometry_, proposalAlpha_, bounce,
                                         kFootprintQuery, ReflectionDefines(ctx)}});
            ctx.BeginComputeStage();
            ctx.SetComputePipeline(gi, root);
            if (ctx.vrrtPsrActive)
            {
                BindPrimarySurface(ctx);
                ctx.BindBuffer(PsrTransformsRoot, psrPreviousTransforms_);
                ctx.BindTexture(PsrIdentityRoot, sampler.PreviousPsrIdentity());
                fusedSignals_->BindCachedTraceOutputs(ctx, 20);
            }
            BindSceneLighting(ctx);
            cache_.Bind(ctx, 14);
            sampler.BindRayTasks(ctx);
            ctx.BindUav(VrrtPathTasks::OrderRoot, tasks.order);
            BindOpacityScene(ctx);
            VrrtMappingScope inner(ctx, L"VRRT/OrderedGI", GpuSection::MappingInner);
            tasks.DispatchPaths(ctx);
        }
        IntegratePublishedRays(ctx, sampler, root, options);
    }

    void TraceNativeBatches(RenderContext &ctx, VrrtSampling &sampler, UINT options)
    {
        auto &tasks = sampler.paths;
        tasks.DropOrder(ctx);
        sampler.Schedule(ctx);
        auto *root = mappingRoot_.Get();
        auto *gi = FindShader(ctx, {L"shaders/vrrt/vrrt_indirect_trace.hlsl",
                                    L"CSTracePath",
                                    root,
                                    options,
                                    opacity::Mode::Off,
                                    {vrrt::ReuseSpecular, kFootprintQuery}});
        do
        {
            sampler.PublishRayBatch(ctx, frameLighting_);
            if (!sampler.cb.workOrigin.x && !sampler.cb.workOrigin.y)
                BeginIntegration(ctx);
            sampler.PreparePathArgs(ctx);
            {
                VrrtMappingScope trace(ctx, L"VRRT/TraceGI", GpuSection::MappingTrace);
                ctx.BeginComputeStage();
                ctx.SetComputePipeline(gi, root);
                BindSceneLighting(ctx);
                cache_.Bind(ctx, 14);
                sampler.BindRayTasks(ctx);
                VrrtMappingScope inner(ctx, L"VRRT/NativeGI", GpuSection::MappingInner);
                tasks.DispatchPaths(ctx);
            }
            IntegratePublishedRays(ctx, sampler, root, options);
        } while (sampler.NextBatch());
    }

    void IntegratePublishedRays(RenderContext &ctx, VrrtSampling &sampler, ID3D12RootSignature *root, UINT options)
    {
        {
            VrrtMappingScope direct(ctx, L"VRRT/DirectLighting", GpuSection::MappingDirect);
            const auto *mirrorDirect = mirror::UsesDirect(ctx) ? L";MIRROR_DIRECT=1" : L"";
            auto *di = FindShader(ctx, {L"shaders/vrrt/vrrt_direct.hlsl",
                                        L"CSDirectPath",
                                        root,
                                        options,
                                        selectedMode_,
                                        {vrrt::FreshSpecular, emitterGeometry_, proposalAlpha_, mirrorDirect,
                                         ReflectionDefines(ctx)}});
            ctx.BeginComputeStage();
            ctx.SetComputePipeline(di, root);
            BindPrimarySurface(ctx);
            BindSceneLighting(ctx);
            sampler.BindRayTasks(ctx);
            if (mirror::UsesDirect(ctx))
                fusedSignals_->BindCachedTraceOutputs(ctx, 20);
            BindOpacityScene(ctx);
            sampler.paths.DispatchPaths(ctx);
        }
        VrrtMappingScope resolve(ctx, L"VRRT/Resolve", GpuSection::MappingResolve);
        BindResolve(ctx, sampler, root, options, L"shaders/vrrt/vrrt_indirect_trace.hlsl");
        if (mirror::UsesDiffuse(ctx))
            ctx.BindTexture(PsrIdentityRoot, sampler.PreviousPsrIdentity());
        sampler.paths.DispatchPixels(ctx);
    }

    void TraceProposals(RenderContext &ctx, VrrtSampling &sampler, UINT options, const wchar_t *file,
                        const wchar_t *marker)
    {
        auto &tasks = sampler.paths;
        sampler.Schedule(ctx);
        auto *root = mappingRoot_.Get();
        auto *tracePso =
            FindShader(ctx, {file, L"CSTracePath", root, options, opacity::Mode::Off, {vrrt::ReuseSpecular}});
        auto *di = FindShader(ctx, {L"shaders/vrrt/vrrt_direct.hlsl",
                                    L"CSDirectPath",
                                    root,
                                    options,
                                    selectedMode_,
                                    {vrrt::FreshSpecular, emitterGeometry_, proposalAlpha_}});
        do
        {
            sampler.PublishProposals(ctx);
            if (!sampler.cb.workOrigin.x && !sampler.cb.workOrigin.y)
                BeginIntegration(ctx);
            sampler.PreparePathArgs(ctx);
            {
                VrrtMappingScope trace(ctx, marker, GpuSection::MappingTrace);
                ctx.BeginComputeStage();
                ctx.SetComputePipeline(tracePso, root);
                BindPrimarySurface(ctx);
                BindSceneLighting(ctx);
                cache_.Bind(ctx, 14);
                fusedSignals_->BindTraceConstants(ctx, 22);
                sampler.BindRayTasks(ctx);
                tasks.BindProposalData(ctx);
                tasks.DispatchPaths(ctx);
            }
            {
                VrrtMappingScope direct(ctx, L"VRRT/DirectLighting", GpuSection::MappingDirect);
                ctx.BeginComputeStage();
                ctx.SetComputePipeline(di, root);
                BindPrimarySurface(ctx);
                BindSceneLighting(ctx);
                sampler.BindRayTasks(ctx);
                tasks.BindProposalData(ctx);
                tasks.DispatchPaths(ctx);
            }
            VrrtMappingScope resolve(ctx, L"VRRT/Resolve", GpuSection::MappingResolve);
            BindResolve(ctx, sampler, root, options, file);
            tasks.BindProposalData(ctx);
            tasks.DispatchPixels(ctx);
        } while (sampler.NextBatch());
    }

    void BindResolve(RenderContext &ctx, VrrtSampling &sampler, ID3D12RootSignature *root, UINT options,
                     const wchar_t *file)
    {
        const bool inspect = VrrtSampling::InspectSignals(ctx);
        const auto *entry = inspect ? L"CSResolvePathInspect" : L"CSResolvePath";
        auto *resolve = FindShader(
            ctx, {file, entry, root, options, opacity::Mode::Off, {vrrt::ReuseSpecular, ReflectionDefines(ctx)}});
        ctx.BeginComputeStage();
        ctx.SetComputePipeline(resolve, root);
        BindPrimarySurface(ctx);
        ctx.BindConstants(10, frameLighting_);
        if (mirror::UsesDiffuse(ctx))
            cache_.BindHistoryInputs(ctx, 14);
        fusedSignals_->BindCachedTraceOutputs(ctx, 20);
        sampler.BindPixelTasks(ctx);
        if (inspect)
            sampler.BindInspectionOutputs(ctx);
        else
            sampler.BindSequence(ctx);
    }

    VrrtSampling variable_;
    ComPtr<ID3D12RootSignature> mappingRoot_;
    std::map<ShaderKey, ComPtr<ID3D12PipelineState>> mappedPipelines_;
    const Passes *preparedGraph_ = nullptr;
    const NrdDenoiserPass *preparedDenoiser_ = nullptr;
    const RenderPass *preparedCompose_ = nullptr;
    uint64_t preparedRevision_ = 0;
    bool preparedOnly_ = false;
    NrdSignalPass *fusedSignals_ = nullptr;
    UINT shaderOptions_ = UINT_MAX;
    std::map<UINT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> variants_;
    opacity::Mode selectedMode_ = opacity::Mode::Off;
    std::wstring_view emitterGeometry_, proposalAlpha_;
    std::map<std::tuple<opacity::Mode, std::wstring, std::wstring>, Microsoft::WRL::ComPtr<ID3D12PipelineState>>
        trainVariants_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> trainPso_, glossyPso_;
    SecondaryLighting::Constants frameLighting_{};
    XMUINT4 pathInfo_{};
    ID3D12Resource *lightTlas_ = nullptr; // Owned by the scene's acceleration-structure manager.
    std::array<uint64_t, 4> emitterBoundsRevision_{};
    XMFLOAT4 emitterHeight_{-FLT_MAX, FLT_MAX, 0, 0};
    SecondaryLighting lighting_;
    RadianceCache cache_;
    RadianceHistoryConfidence confidence_;
    bool mappingActive_ = false;
    bool useConfidence_ = false, adaptiveConfidence_ = false;
    bool gradientWithoutShadow_ = false;
    GpuTexture diffuse_, specular_, diffuseGuide_, specularGuide_;
};

class CachedLightingComposePass final : public RenderPass
{
  public:
    const CachedPathTracingPass &Trace() const { return trace_; }
    explicit CachedLightingComposePass(CachedPathTracingPass &trace)
        : RenderPass("CachedPT.ComposeAndStore"), trace_(trace)
    {
    }
    int ProfileSlot() const override { return 5; }
    void Initialize(RenderContext &ctx) override
    {
        D3D12_DESCRIPTOR_RANGE inputs[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0}};
        UINT inputRanges = 1;
        if (ctx.DualRasterNormals())
            inputs[inputRanges++] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 9, 0, 6};
        D3D12_DESCRIPTOR_RANGE output{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE history{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0};
        D3D12_DESCRIPTOR_RANGE physical{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 2, 0, 0};
        D3D12_DESCRIPTOR_RANGE material{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 6, 0, 0};
        D3D12_DESCRIPTOR_RANGE psr{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 10, 0, 0};
        D3D12_ROOT_PARAMETER roots[8]{};
        roots[0].ParameterType = roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[0].DescriptorTable = {inputRanges, inputs};
        roots[1].DescriptorTable = {1, &output};
        roots[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[2].DescriptorTable = {1, &history};
        roots[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[3].Descriptor = {0, 0};
        roots[4].ParameterType = roots[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[4].DescriptorTable = {1, &physical};
        roots[5].DescriptorTable = {1, &material};
        D3D12_ROOT_SIGNATURE_DESC sig{};
        sig.NumParameters = 6;
        sig.pParameters = roots;
        rootSig = ctx.CreateRootSignature(sig);
        roots[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[6].DescriptorTable = {1, &psr};
        roots[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        roots[7].Constants = {1, 0, 1};
        sig.NumParameters = 8;
        psrRoot_ = ctx.CreateRootSignature(sig);
        auto *shader = ctx.Shader(L"shaders/cached_lighting_compose.hlsl", L"CSCompose", L"cs_6_6");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        pso = ctx.CreateComputePipeline(desc);
        auto *store = ctx.Shader(L"shaders/radiance_cache_store.hlsl", L"CSStore", L"cs_6_6");
        desc.CS = {store->GetBufferPointer(), store->GetBufferSize()};
        storePipeline_ = ctx.CreateComputePipeline(desc);
#if ENABLE_NRD
        auto *prepared =
            ctx.Shader(L"shaders/radiance_cache_store.hlsl", L"CSStorePrepared", L"cs_6_6", L"CACHED_REMODULATE=1");
        desc.CS = {prepared->GetBufferPointer(), prepared->GetBufferSize()};
        preparedPipeline_ = ctx.CreateComputePipeline(desc);
#endif
        output_ =
            ctx.CreateTexture("CachedPT.Composed", TextureDesc{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                               .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                                                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET});
    }
    void Execute(RenderContext &ctx) override
    {
        const bool denoisedDiffuse = ctx.nrd.available && ctx.nrd.diffuse.Valid();
        const bool denoisedSpecular = ctx.nrd.available && ctx.nrd.specular.Valid();
        const auto diffuse = denoisedDiffuse ? ctx.nrd.diffuse : ctx.rtgi.indirectDiffuse;
        const auto specular = denoisedSpecular ? ctx.nrd.specular : ctx.reflection.radiance;
        // This diffuse signal already includes primary direct + indirect radiance.
        // Only a denoised result can become L1; raw/no-NRD mode never feeds it back.
        const bool store = ctx.Settings().cachedL1 && denoisedDiffuse && denoisedSpecular;
        const bool prepared = ctx.nrd.filteredDiffuse.Valid();
        if (prepared && ctx.nrdSignals.dualPathDistances && !dualDistancePipeline_)
        {
            auto *cs = ctx.Shader(L"shaders/radiance_cache_store.hlsl", L"CSStorePrepared", L"cs_6_6",
                                  L"CACHED_REMODULATE=2");
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = rootSig.Get();
            desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            dualDistancePipeline_ = ctx.CreateComputePipeline(desc);
        }
        const UINT psrView = UINT(ctx.Settings().vrrtPsrView);
        const bool blur = prepared && ctx.vrrtPsrActive && !psrView && !ctx.mirrorFaces.empty();
        const bool mixed = mirror::UsesDiffuse(ctx);
        auto &psrVariant = psrView ? psrDebugPipeline_ : blur ? mirrorPso_[mixed] : psrPipeline_[mixed];
        if (ctx.vrrtPsrActive && !psrVariant)
        {
            std::wstring defines =
                psrView ? L"CACHED_REMODULATE=2;VRRT_PSR=1;VRRT_PSR_VIEW=1" : L"CACHED_REMODULATE=2;VRRT_PSR=1";
            if (mixed)
                defines += L";PSR_MIXED=1";
            if (mirror::UsesDirect(ctx))
                defines += L";MIRROR_DIRECT=1";
            if (blur)
            {
                defines += L";MIRROR_FILTER=1";
            }
            auto *cs =
                ctx.Shader(L"shaders/radiance_cache_store.hlsl", L"CSStorePrepared", L"cs_6_6", defines.c_str());
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = psrRoot_.Get();
            desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            psrVariant = ctx.CreateComputePipeline(desc);
        }
        auto *compose = ctx.vrrtPsrActive                  ? psrVariant.Get()
                        : ctx.nrdSignals.dualPathDistances ? dualDistancePipeline_.Get()
                                                           : preparedPipeline_.Get();
        auto *pipeline = prepared ? compose : store ? storePipeline_.Get() : pso.Get();
        auto physicalD = diffuse, physicalS = specular;
        ctx.SetComputePipeline(pipeline, ctx.vrrtPsrActive ? psrRoot_.Get() : rootSig.Get());
        if (store)
            trace_.Cache().BindHistoryOutputs(ctx, 2, trace_.FrameLighting().sunDirCosR);
        GpuTexture inputs[7]{ctx.color,
                             ctx.gbuffer.depth,
                             prepared ? ctx.nrd.filteredDiffuse : diffuse,
                             prepared ? ctx.nrd.filteredSpecular : specular,
                             ctx.gbuffer.emission,
                             ctx.gbuffer.normal};
        UINT inputCount = 6;
        if (ctx.DualRasterNormals())
            inputs[inputCount++] = ctx.gbuffer.material;
        ctx.BindTextures(0, {inputs, inputCount});
        ctx.BindUav(1, output_);
        if (prepared)
        {
            const GpuTexture lighting[]{diffuse, specular};
            const GpuTexture material[]{ctx.gbuffer.albedo, ctx.gbuffer.material, ctx.nrdSignals.packedPath};
            ctx.BindUavs(4, lighting);
            ctx.BindTextures(5, material);
            if (ctx.vrrtPsrActive)
            {
                GpuTexture mirrorInputs[]{ctx.nrdSignals.albedoMetalness, ctx.nrdSignals.prepared.normalRoughness,
                                          ctx.vrrtNrdCount, ctx.nrdSignals.motion, ctx.nrdSignals.prepared.viewZ};
                UINT count = psrView ? 5u : 2u;
                if (mixed)
                {
                    mirrorInputs[2] = ctx.mirrorDiffuse;
                    count = 3;
                }
                if (mirror::UsesDirect(ctx))
                {
                    mirrorInputs[3] = ctx.mirrorDirect;
                    count = 4;
                }
                if (blur)
                {
                    ctx.BindConstants(7, std::array{mirror::Scale(ctx)});
                }
                ctx.BindTextures(6, std::span(mirrorInputs, count));
                if (psrView)
                    ctx.BindConstants(7, std::array{psrView});
            }
        }
        ctx.Dispatch((ctx.Width() + 7) / 8, (ctx.Height() + 7) / 8);
        if (ctx.sppCapture && ctx.sppCapture->audit)
        {
            ctx.sppCapture->Texture(ctx, "raster-motion", ctx.gbuffer.motion);
            ctx.sppCapture->Texture(ctx, "nrd-motion", ctx.nrdSignals.motion);
            if (mixed)
            {
                ctx.sppCapture->Texture(ctx, "psr-p0-diffuse", ctx.mirrorDiffuse);
                ctx.sppCapture->Texture(ctx, "physical-d", physicalD);
            }
            if (blur)
                ctx.sppCapture->Texture(ctx, "source", output_);
            if (ctx.vrrtPsrActive)
            {
                ctx.sppCapture->Texture(ctx, "p1", ctx.nrdSignals.albedoMetalness);
                ctx.sppCapture->Texture(ctx, "virtualZ", ctx.nrdSignals.prepared.viewZ);
            }
            ctx.sppCapture->Texture(ctx, "albedo", ctx.gbuffer.albedo);
        }
        if (blur)
            filter_.Run(ctx, output_, physicalD, physicalS);
        else
            filter_.Release(ctx);
        if (ctx.sppCapture && ctx.sppCapture->audit)
        {
            if (mixed)
                ctx.sppCapture->Texture(ctx, "physical-s", physicalS);
            ctx.sppCapture->Texture(ctx, "linear", output_);
        }
        if (store)
            trace_.Cache().CommitHistory(physicalD, physicalS);
        ctx.SetColor(output_, ColorDomain::SceneLinear);
        ctx.opaqueLighting = {physicalD, physicalS};
    }

  private:
    ComPtr<ID3D12RootSignature> psrRoot_;
    mirror::Filter filter_;
    ComPtr<ID3D12PipelineState> mirrorPso_[2];
    Microsoft::WRL::ComPtr<ID3D12PipelineState> storePipeline_, preparedPipeline_, dualDistancePipeline_,
        psrPipeline_[2], psrDebugPipeline_;
    CachedPathTracingPass &trace_;
    GpuTexture output_;
};
