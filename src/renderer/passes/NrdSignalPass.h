#pragma once
#include "../RenderOptions.h"
#include "SecondaryLighting.h"
#include "MirrorRegion.h"
#include "../denoising/NrdBridge.h"
#include <bit>

// Signal generation only. This pass has no NRD/ReLAX/SHARC dependency.
class NrdSignalPass final : public RenderPass
{
  public:
    explicit NrdSignalPass(const SecondaryLighting &lighting) : RenderPass("NRD.Signals"), lighting_(lighting) {}
    const SecondaryLighting &Lighting() const { return lighting_; }

    struct Constants
    {
        DirectX::XMUINT4 info;
        DirectX::XMFLOAT4 params;
        DirectX::XMFLOAT4X4 viewProj, previousViewProj, previousInverse;
        DirectX::XMFLOAT4 motionJitter;
    };
    void Execute(RenderContext &ctx) override
    {
        if (recordedFrame_ == ctx.renderer->frameNumber)
            return;
        const auto &s = ctx.Settings();
        const bool runtime = s.nrdMode != NrdMode::Off && NrdBridge::Compiled();
        const bool rawDiffuse = ctx.rtgi.indirectDiffuse.Valid();
        const bool rawSpecular = ctx.reflection.radiance.Valid();
        if (!s.nrdSignalsEnabled && !(runtime && ((s.nrdDiffuse && rawDiffuse) || (s.nrdSpecular && rawSpecular))))
        {
            ReleaseSignals(ctx);
            return;
        }
        if (rawDiffuse)
            ctx.Require(ctx.rtgi.materialDiffuse, "FastVRRT diffuse path guide");
        if (rawSpecular)
            ctx.Require(ctx.reflection.nrdAux, "FastVRRT specular path guide");

        EnsureFullTargets(ctx);
        EnsurePackLayout(ctx);
        const bool fuse = runtime && s.nrdFuseIndirectPrepare && s.nrdMode == NrdMode::Reblur && s.nrdDiffuse &&
                          s.nrdSpecular && rawDiffuse && rawSpecular;
        if (fuse)
            EnsurePrepared(ctx, DXGI_FORMAT_R32G32B32A32_FLOAT);
        else
            ReleasePrepared(ctx);
        if (ctx.profiler)
            ctx.profiler->BeginSection(ctx.commandList, GpuSection::NrdSignals);
        const auto constants = FullConstants(ctx);
        const auto *pf = static_cast<const PerFrameData *>(ctx.cbPtr);
        SecondaryLighting::Constants scene{};
        scene.invViewProj = pf->invViewProj;
        scene.cameraPos = pf->cameraPos;
        scene.sunDirCosR = ctx.renderer->envSunDirCosR;
        scene.sunIrradiance = ctx.renderer->envSunIrradiance;
        scene.texSize = {float(ctx.Width()), float(ctx.Height())};
        scene.counts.w = ctx.Scene().Tables().InstanceCount();
        scene.misc.x = ctx.Scene().Tables().MaterialCount();
        scene.sampling.z = s.rtgiMaxRayT;
        if (fuse)
            SetPackShader(ctx, fusedPso_, L"CSPackReblur", L"NRD_RUNTIME=1");
        else if (runtime)
            SetPackShader(ctx, sdkPso_, L"CSPack", L"NRD_RUNTIME=1");
        else
            SetPackShader(ctx, pso, L"CSPack", L"");
        const bool provenance = s.nrdSignalsEnabled || !runtime;
        const bool pathGuide = rawDiffuse && ctx.rtgi.materialDiffuse.Valid();
        const GpuTexture inputs[]{ctx.gbuffer.depth, ctx.gbuffer.normal, ctx.gbuffer.material, ctx.gbuffer.albedo};
        ctx.BindTextures(0, inputs);
        ctx.BindBuffer(1, ctx.Resources().ImportBuffer(ctx.Scene().Tlas(), 1));
        ctx.BindBuffer(2, ctx.Scene().Instances());
        ctx.BindBuffer(3, ctx.Scene().Materials());
        ctx.BindBuffer(4, lighting_.InstanceTransformBuffer());
        ctx.BindTexture(5, ctx.gbuffer.PrimaryIdentity());
        ctx.BindConstants(6, scene);
        const GpuTexture raw[]{rawDiffuse ? ctx.rtgi.indirectDiffuse : fallback_,
                               rawSpecular ? ctx.reflection.radiance : fallback_,
                               ctx.gbuffer.motion,
                               provenance && rawDiffuse && ctx.rtgi.hitDistance.Valid() ? ctx.rtgi.hitDistance
                                                                                        : fallback_,
                               ctx.reflection.nrdAux.Valid() ? ctx.reflection.nrdAux : fallback_,
                               pathGuide ? ctx.rtgi.materialDiffuse : fallback_};
        ctx.BindTextures(7, raw);
        const GpuTexture output[]{diffuse_,
                                  specular_,
                                  normal_,
                                  viewZ_,
                                  material_,
                                  motion_,
                                  distances_,
                                  flags_,
                                  reservedDistance_,
                                  prepared_.diffuse,
                                  prepared_.specular,
                                  prepared_.normalRoughness,
                                  prepared_.viewZ};
        ctx.BindUavs(8, std::span(output, fuse ? 13u : 9u));
        ctx.BindConstants(9, constants);
        ctx.Dispatch((ctx.Width() + 7) / 8, (ctx.Height() + 7) / 8);
        PublishFull(ctx, constants);
        if (ctx.profiler)
            ctx.profiler->EndSection(ctx.commandList, GpuSection::NrdSignals);
    }

    void PrepareCachedTrace(RenderContext &ctx)
    {
        EnsureFullTargets(ctx);
        EnsurePrepared(ctx, DXGI_FORMAT_R32G32B32A32_FLOAT);
        traceConstants_ = FullConstants(ctx);
        PublishFull(ctx, traceConstants_);
    }

    void PrepareCompactTrace(RenderContext &ctx)
    {
        // u20..u24 must still have typed descriptors, even when REBLUR consumes only u29..u32.
        EnsureTargets(ctx,
                      TextureDesc{.format = DXGI_FORMAT_R32G32B32A32_FLOAT, .flags = Uav, .width = 1, .height = 1},
                      DXGI_FORMAT_R16G16B16A16_FLOAT);
        EnsurePrepared(ctx, DXGI_FORMAT_R16G16B16A16_FLOAT);
        traceConstants_ = AdvanceHistory(ctx);
        traceConstants_.info.y = traceConstants_.info.z = 1;
        traceConstants_.info.w |= 4096u | 8192u;
        ctx.nrdSignals = {.motion = OutputMotion(ctx, traceConstants_),
                          .reset = traceConstants_.params.w == 0,
                          .prepared = prepared_,
                          .packedPath = flags_};
        if (ctx.vrrtPsrActive)
            ctx.nrdSignals.albedoMetalness = psrMaterial_;
        recordedFrame_ = ctx.renderer->frameNumber;
    }

    void BindTraceConstants(RenderContext &ctx, UINT slot) const { ctx.BindConstants(slot, traceConstants_); }

    void BindCachedTraceOutputs(RenderContext &ctx, UINT first)
    {
        auto auxiliary = distances_;
        auto rawDiffuse = diffuse_;
        if (mirror::UsesDirect(ctx))
            auxiliary = ctx.mirrorDirect;
        // Packed REBLUR writes u29/30. Its unused u20 can carry P0 independently.
        if (mirror::UsesDiffuse(ctx))
            rawDiffuse = ctx.mirrorDiffuse;
        const GpuTexture output[]{rawDiffuse,
                                  specular_,
                                  normal_,
                                  viewZ_,
                                  ctx.vrrtPsrActive ? psrMaterial_ : material_,
                                  motion_,
                                  auxiliary,
                                  flags_,
                                  reservedDistance_,
                                  prepared_.diffuse,
                                  prepared_.specular,
                                  prepared_.normalRoughness,
                                  prepared_.viewZ};
        ctx.BindUavs(first, output);
        ctx.BindTexture(first + 1, ctx.gbuffer.motion);
        BindTraceConstants(ctx, first + 2);
    }

  private:
    GpuTexture directGloss_, mirrorDiffuse_;
    static constexpr auto Uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    static void Drop(RenderContext &ctx, GpuTexture &t)
    {
        if (t.Valid())
            ctx.Resources().Destroy(t);
        t = {};
    }

    static void EnsureTexture(RenderContext &ctx, GpuTexture &texture, const char *name, const TextureDesc &desc)
    {
        if (texture.Valid())
        {
            if (texture->width == (desc.width ? desc.width : ctx.Width()) &&
                texture->height == (desc.height ? desc.height : ctx.Height()) &&
                texture->res->GetDesc().Format == desc.format)
                return;
            Drop(ctx, texture);
        }
        texture = ctx.CreateTexture(name, desc);
    }

    void ReleaseSignals(RenderContext &ctx)
    {
        for (auto *t : {&diffuse_, &specular_, &normal_, &viewZ_, &material_, &motion_, &distances_, &flags_,
                        &fallback_, &reservedDistance_, &psrMaterial_, &directGloss_, &mirrorDiffuse_})
            Drop(ctx, *t);
        ReleasePrepared(ctx);
        havePrevious_ = false;
    }

    void EnsurePackLayout(RenderContext &ctx)
    {
        if (!fallback_.Valid())
        {
            fallback_ =
                ctx.CreateTexture("NRD Input.Unused", {.format = DXGI_FORMAT_R32G32B32A32_FLOAT,
                                                       .flags = Uav | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                                       .width = 1,
                                                       .height = 1});
            // A missing geometric distance has zero provenance.
            ctx.ClearRenderTarget(fallback_, std::array<float, 4>{});
        }
        if (rootSig)
            return;
        D3D12_DESCRIPTOR_RANGE gbuffer{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE surface{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 10, 0, 0};
        D3D12_DESCRIPTOR_RANGE raw{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 24, 0, 0};
        D3D12_DESCRIPTOR_RANGE output{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 13, 20, 0, 0};
        D3D12_ROOT_PARAMETER roots[10]{};
        roots[0].ParameterType = roots[5].ParameterType = roots[7].ParameterType = roots[8].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[0].DescriptorTable = {1, &gbuffer};
        roots[5].DescriptorTable = {1, &surface};
        roots[7].DescriptorTable = {1, &raw};
        roots[8].DescriptorTable = {1, &output};
        for (UINT i = 1; i <= 4; ++i)
        {
            roots[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[i].Descriptor = {i == 4 ? 11 : i + 3, 0};
        }
        roots[6].ParameterType = roots[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[6].Descriptor = {0, 0};
        roots[9].Descriptor = {2, 0};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC sig{};
        sig.NumParameters = 10;
        sig.pParameters = roots;
        sig.NumStaticSamplers = 1;
        sig.pStaticSamplers = &sampler;
        sig.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        rootSig = ctx.CreateRootSignature(sig);
    }

    void SetPackShader(RenderContext &ctx, ComPtr<ID3D12PipelineState> &pipeline, const wchar_t *entry,
                       const wchar_t *definitions)
    {
        if (!pipeline)
        {
            auto *shader = ctx.Shader(L"shaders/nrd_signals.hlsl", entry, L"cs_6_6", definitions);
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = rootSig.Get();
            d.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            pipeline = ctx.CreateComputePipeline(d);
        }
        ctx.SetComputePipeline(pipeline.Get(), rootSig.Get());
    }

    DXGI_FORMAT MaterialGuideFormat(RenderContext &ctx) const
    {
        if (ctx.Settings().nrdCompactMaterialGuide && compactStoreSupported_ &&
            ctx.gbuffer.albedo->res->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
            ctx.gbuffer.material->res->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM)
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    }

    void EnsureFullTargets(RenderContext &ctx)
    {
        EnsureTargets(ctx, TextureDesc{.format = DXGI_FORMAT_R32G32B32A32_FLOAT, .flags = Uav},
                      DXGI_FORMAT_R32G32B32A32_FLOAT);
    }

    void EnsureTargets(RenderContext &ctx, TextureDesc raw, DXGI_FORMAT motionFormat)
    {
        const auto &s = ctx.Settings();
        if (!flags_.Valid())
        {
            ctx.Scene().RequireAccelerationStructures();
            D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{DXGI_FORMAT_R8G8B8A8_UNORM};
            compactStoreSupported_ =
                SUCCEEDED(ctx.Gpu().device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport,
                                                                sizeof(formatSupport))) &&
                (formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
                (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
            flags_ = ctx.CreateTexture("NRD Input.Flags", {.format = DXGI_FORMAT_R32_UINT, .flags = Uav});
            reservedDistance_ =
                ctx.CreateTexture("NRD Input.ReservedDistance",
                                  {.format = DXGI_FORMAT_R32_FLOAT, .flags = Uav, .width = 1, .height = 1});
        }
        if (motion_.Valid() && motion_->res->GetDesc().Format != motionFormat)
            havePrevious_ = false;
        EnsureTexture(ctx, motion_, "NRD Input.UvMotion", {.format = motionFormat, .flags = Uav});
        EnsureTexture(ctx, diffuse_, "NRD Input.RawDiffuse", raw);
        EnsureTexture(ctx, specular_, "NRD Input.RawSpecular", raw);
        EnsureTexture(ctx, normal_, "NRD Input.WorldNormalRoughness", raw);
        raw.format = DXGI_FORMAT_R32_FLOAT;
        EnsureTexture(ctx, viewZ_, "NRD Input.ViewZ", raw);
        raw.format = MaterialGuideFormat(ctx);
        EnsureTexture(ctx, material_, "NRD Input.AlbedoMetalness", raw);
        const bool provenance = s.nrdSignalsEnabled || s.nrdMode == NrdMode::Off || !NrdBridge::Compiled();
        EnsureTexture(ctx, distances_, "NRD Input.DistanceProvenance",
                      {.format = DXGI_FORMAT_R32G32B32A32_FLOAT,
                       .flags = Uav,
                       .width = provenance ? 0u : 1u,
                       .height = provenance ? 0u : 1u});

        if (mirror::UsesDirect(ctx))
            EnsureTexture(ctx, directGloss_, "Reflection.Analytic",
                          {.format = DXGI_FORMAT_R11G11B10_FLOAT, .flags = Uav});
        else
            Drop(ctx, directGloss_);
        ctx.mirrorDirect = directGloss_;
        if (mirror::UsesDiffuse(ctx))
            EnsureTexture(ctx, mirrorDiffuse_, "PSR.P0Diffuse",
                          {.format = DXGI_FORMAT_R16G16B16A16_FLOAT, .flags = Uav});
        else
            Drop(ctx, mirrorDiffuse_);
        ctx.mirrorDiffuse = mirrorDiffuse_;
        if (ctx.vrrtPsrActive)
            EnsureTexture(ctx, psrMaterial_, "VRRT.PSR.Material",
                          {.format = DXGI_FORMAT_R16G16B16A16_FLOAT, .flags = Uav});
        else
            Drop(ctx, psrMaterial_);
    }

    void EnsurePrepared(RenderContext &ctx, DXGI_FORMAT format)
    {
        const bool half = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        EnsureTexture(ctx, prepared_.diffuse, half ? "NRD Fused.Diffuse16" : "NRD Fused.PreparedDiffuse",
                      {.format = format, .flags = Uav});
        EnsureTexture(ctx, prepared_.specular, half ? "NRD Fused.Specular16" : "NRD Fused.PreparedSpecular",
                      {.format = format, .flags = Uav});
        EnsureTexture(ctx, prepared_.normalRoughness, "NRD Fused.NormalRoughness",
                      {.format = DXGI_FORMAT_R10G10B10A2_UNORM, .flags = Uav});
        EnsureTexture(ctx, prepared_.viewZ, "NRD Fused.ViewZ", {.format = DXGI_FORMAT_R32_FLOAT, .flags = Uav});
    }

    Constants AdvanceHistory(RenderContext &ctx)
    {
        const auto &s = ctx.Settings();
        const auto *pf = static_cast<const PerFrameData *>(ctx.cbPtr);
        const auto eye = DirectX::XMLoadFloat4(&pf->cameraPos),
                   forward = DirectX::XMMatrixInverse(nullptr, ctx.view).r[2];
        const bool cut =
            !havePrevious_ ||
            DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(eye - DirectX::XMLoadFloat4(&previousEye_))) > 4 ||
            DirectX::XMVectorGetX(DirectX::XMVector3Dot(forward, DirectX::XMLoadFloat3(&previousForward_))) <
                .93937f;
        uint64_t gaussianKey = ctx.scene->gaussians.size();
        for (const auto &cloud : ctx.scene->gaussians)
            gaussianKey = (gaussianKey ^ cloud.count ^ uint64_t(reinterpret_cast<uintptr_t>(cloud.bufPos.Get()))) *
                          1099511628211ull;
        // Rigid transforms already supply per-object previous positions in the
        // GBuffer motion texture. Restarting here would also erase static surfaces
        // every animation frame and disable those valid motion vectors.
        const std::array versions{
            ctx.scene->Identity(),
            ctx.scene->topologyVersion,
            ctx.scene->VisibilityContentRevision(),
            ctx.scene->materialVersion,
            (ctx.rtgi.perSurfaceLightingChanges ? uint64_t(0) : ctx.Scene().LightFrameRevision()),
            ctx.renderer->environmentVersion,
            uint64_t(ctx.vrrtPsrActive ? s.vrrtPsr : VrrtPsr::Off),
            (uint64_t(ctx.Width()) << 32) | ctx.Height(),
            uint64_t(ctx.gbuffer.nrdMotion),
            gaussianKey,
            ctx.rtgi.lightingRevision};
        const bool reset = !havePrevious_ || lastFrame_ + 1 != ctx.renderer->frameNumber || versions != versions_;
        constexpr unsigned kSingleRay = 32768u, kCachedLighting = 65536u;
        const Constants constants{{SecondaryLighting::RandomFrameSeed(s.rtgiSeed, ctx.renderer->frameNumber), 0, 0,
                                   (cut ? 32u : 0u) | (reset ? 64u : 0u) | kSingleRay | kCachedLighting |
                                       (ctx.gbuffer.nrdMotion ? 131072u : 0u)},
                                  {s.rtgiMaxRayT, 1.f, 2.f, havePrevious_ && !cut && !reset ? 1.f : 0.f},
                                  pf->viewProj,
                                  previousViewProj_,
                                  previousInverse_,
                                  {(ctx.previousPixelJitter.x - ctx.pixelJitter.x) / ctx.Width(),
                                   (ctx.previousPixelJitter.y - ctx.pixelJitter.y) / ctx.Height(), 0, 0}};
        previousEye_ = pf->cameraPos;
        DirectX::XMStoreFloat3(&previousForward_, forward);
        previousViewProj_ = pf->viewProj;
        previousInverse_ = pf->invViewProj;
        lastFrame_ = ctx.renderer->frameNumber;
        versions_ = versions;
        havePrevious_ = true;
        return constants;
    }

    Constants FullConstants(RenderContext &ctx)
    {
        auto constants = AdvanceHistory(ctx);
        const auto &s = ctx.Settings();
        const bool runtime = s.nrdMode != NrdMode::Off && NrdBridge::Compiled();
        const bool rawDiffuse = ctx.rtgi.indirectDiffuse.Valid();
        const bool rawSpecular = ctx.reflection.radiance.Valid();
        const bool provenance = s.nrdSignalsEnabled || !runtime;
        constants.info.y = rawDiffuse && (!runtime || s.nrdDiffuse || s.nrdSignalsEnabled);
        constants.info.z = rawSpecular && (!runtime || s.nrdSpecular || s.nrdSignalsEnabled);
        constants.info.w |= (ctx.reflection.nrdAux.Valid() ? 512u : 0u) | (provenance ? 1024u : 0u) |
                            (rawDiffuse ? 4096u : 0u) | (rawSpecular ? 8192u : 0u) |
                            (rawDiffuse && ctx.rtgi.materialDiffuse.Valid() ? 16384u : 0u);
        return constants;
    }

    GpuTexture OutputMotion(RenderContext &ctx, const Constants &constants) const
    {
        return ctx.gbuffer.nrdMotion && !ctx.vrrtPsrActive && constants.params.w != 0 ? ctx.gbuffer.motion
                                                                                      : motion_;
    }

    void PublishFull(RenderContext &ctx, const Constants &constants)
    {
        ctx.nrdSignals = {diffuse_,   specular_, normal_,
                          viewZ_,     material_, OutputMotion(ctx, constants),
                          distances_, flags_,    constants.params.w == 0,
                          prepared_};
        recordedFrame_ = ctx.renderer->frameNumber;
    }

    void ReleasePrepared(RenderContext &ctx)
    {
        for (auto *texture :
             {&prepared_.diffuse, &prepared_.specular, &prepared_.normalRoughness, &prepared_.viewZ})
            if (texture->Valid())
                ctx.Resources().Destroy(*texture);
        prepared_ = {};
    }

    uint64_t recordedFrame_ = UINT64_MAX;
    Constants traceConstants_{};
    NrdPreparedInputs prepared_;
    ComPtr<ID3D12PipelineState> fusedPso_;
    const SecondaryLighting &lighting_;
    GpuTexture diffuse_, specular_, normal_, viewZ_, material_, motion_, distances_, flags_, fallback_,
        psrMaterial_;
    bool compactStoreSupported_ = false;
    DirectX::XMFLOAT4 previousEye_{};
    DirectX::XMFLOAT3 previousForward_{};
    DirectX::XMFLOAT4X4 previousViewProj_{}, previousInverse_{};
    ComPtr<ID3D12PipelineState> sdkPso_;
    GpuTexture reservedDistance_;
    uint64_t lastFrame_ = UINT64_MAX;
    std::array<uint64_t, 11> versions_{};
    bool havePrevious_ = false;
};
