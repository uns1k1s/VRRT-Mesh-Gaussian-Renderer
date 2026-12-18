#pragma once
#include "NrdSignalPass.h"

class NrdDenoiserPass final : public RenderPass
{
  public:
    NrdDenoiserPass() : RenderPass("NRD.Denoise") {}
    int ProfileSlot() const override { return 17; }

    bool PreviousResolved(RenderContext &ctx, GpuTexture &diffuse, GpuTexture &specular) const
    {
        diffuse = {};
        specular = {};
        if (!configuration_.minimal || lastFrame_ == UINT64_MAX || lastFrame_ + 1 != ctx.renderer->frameNumber ||
            ctx.scene != resolvedScene_ || epoch_ != ctx.Settings().nrdResetEpoch || width_ != ctx.Width() ||
            height_ != ctx.Height() || ctx.Settings().nrdMode != NrdMode::Reblur || !resolvedD_.resource ||
            !resolvedS_.resource || resolvedD_ != RasterTextureStamp::Read(sdk_.spatialSupportDiffuse) ||
            resolvedS_ != RasterTextureStamp::Read(sdk_.spatialSupportSpecular))
            return false;
        diffuse = sdk_.spatialSupportDiffuse;
        specular = sdk_.spatialSupportSpecular;
        return true;
    }
    void Shutdown(RenderContext &ctx)
    {
        bridge_->Destroy();
        if (fusedInputs_)
        {
            // The signal producer owns the prepared targets and their lifetime.
            sdk_.packedDiffuse = {};
            sdk_.packedSpecular = {};
            sdk_.normalRoughness = {};
            sdk_.viewZ = {};
        }
        fusedInputs_ = false;
        for (auto *texture : {&sdk_.diffuse, &sdk_.specular, &sdk_.packedDiffuse, &sdk_.packedSpecular,
                              &sdk_.normalRoughness, &sdk_.viewZ, &sdk_.validation, &sdk_.spatialSupportDiffuse,
                              &sdk_.spatialSupportSpecular, &diffuse_, &specular_, &debug_})
        {
            if (texture->Valid())
                ctx.Resources().Destroy(*texture);
            *texture = {};
        }
        width_ = height_ = 0;
        lastFrame_ = UINT64_MAX;
        resolvedScene_ = nullptr;
        resolvedD_ = {};
        resolvedS_ = {};
        configuration_ = {};
    }

    void Execute(RenderContext &ctx) override
    {
        const auto &s = ctx.Settings();
        const bool packedOnly = ctx.nrdSignals.packedPath.Valid();
        const bool diffuse = packedOnly || (s.nrdDiffuse && ctx.rtgi.indirectDiffuse.Valid());
        const bool specular = packedOnly || (s.nrdSpecular && ctx.reflection.radiance.Valid());
        if (s.nrdMode == NrdMode::Off || !NrdBridge::Compiled() || (!diffuse && !specular))
        {
            if (width_)
            {
                ctx.renderer->WaitIdle();
                Shutdown(ctx);
            }
            return;
        }

        const bool reblur = s.nrdMode == NrdMode::Reblur;
        const bool combined = diffuse && specular && reblur && s.nrdCombinedIndirect;
        const auto &preparedInputs = ctx.nrdSignals.prepared;
        const bool fuse = reblur && diffuse && specular && preparedInputs.diffuse.Valid();
        const bool minimal = reblur && ctx.vrrtNrdCount.Valid();
        const NrdConfiguration config{.mode = s.nrdMode,
                                      .diffuse = diffuse,
                                      .specular = specular,
                                      .combined = combined,
                                      .minimal = minimal,
                                      .validation = s.nrdValidation || s.nrdDebugView == NrdDebugView::Validation};
        const bool recreate = config != configuration_ || fusedInputs_ != fuse || width_ != ctx.Width() ||
                              height_ != ctx.Height() || !sdk_.packedDiffuse.Valid();
        if (recreate)
        {
            ctx.renderer->WaitIdle();
            Shutdown(ctx);
            if (!bridge_->Create(ctx, config))
                throw std::runtime_error("Official NRD instance creation failed");
            std::weak_ptr<NrdBridge> weak = bridge_;
            ctx.renderer->idleCleanup.emplace_back(
                [weak]
                {
                    if (auto bridge = weak.lock())
                        bridge->Destroy();
                });
            fusedInputs_ = fuse;
            configuration_ = config;
            Allocate(ctx);
            width_ = ctx.Width();
            height_ = ctx.Height();
        }
        if (fuse)
        {
            sdk_.packedDiffuse = preparedInputs.diffuse;
            sdk_.packedSpecular = preparedInputs.specular;
            sdk_.normalRoughness = preparedInputs.normalRoughness;
            sdk_.viewZ = preparedInputs.viewZ;
        }
        ctx.Require(packedOnly ? ctx.nrdSignals.packedPath : ctx.nrdSignals.diffuse, "NRD lighting signals");
        const bool debug = s.nrdDebugView != NrdDebugView::Off && s.nrdDebugView != NrdDebugView::FinalHdr;
        if (debug_->width != (debug ? width_ : 1) || debug_->height != (debug ? height_ : 1))
        {
            ctx.Resources().Destroy(debug_);
            debug_ = {};
            debug_ =
                ctx.CreateTexture(Name("Debug"), TextureDesc{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                             .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                             .width = debug ? width_ : 1,
                                                             .height = debug ? height_ : 1});
        }
        const bool reset = recreate || ctx.nrdSignals.reset || lastFrame_ + 1 != ctx.renderer->frameNumber ||
                           epoch_ != s.nrdResetEpoch || antialag_ != s.nrdAntilag || firefly_ != s.nrdAntiFirefly;
        antialag_ = s.nrdAntilag;
        firefly_ = s.nrdAntiFirefly;
        epoch_ = s.nrdResetEpoch;
        const auto *pf = static_cast<const PerFrameData *>(ctx.cbPtr);
        const uint32_t lobes = (diffuse ? 1u : 0u) | (specular ? 2u : 0u);
        const Constants constants{{width_, height_, uint32_t(config.mode), lobes},
                                  {3, .1f, 20, reset ? 1.f : 0.f},
                                  pf->cameraPos,
                                  pf->invViewProj,
                                  {uint32_t(s.nrdDebugView), 1u, std::bit_cast<uint32_t>(1.f), 0},
                                  previousEye_};
        previousEye_ = pf->cameraPos;
        GpuTexture inputs[]{
            ctx.nrdSignals.diffuse, ctx.nrdSignals.specular, ctx.nrdSignals.normalRoughness, ctx.nrdSignals.viewZ,
            ctx.nrdSignals.albedoMetalness, ctx.nrdSignals.motion, ctx.nrdSignals.flags,
            diffuse ? sdk_.diffuse : ctx.nrdSignals.diffuse, specular ? sdk_.specular : ctx.nrdSignals.specular,
            sdk_.validation, ctx.reflection.radiance.Valid() ? ctx.reflection.radiance : ctx.nrdSignals.specular,
            ctx.gbuffer.depth, ctx.reflection.nrdAux.Valid() ? ctx.reflection.nrdAux : ctx.nrdSignals.specular,
            ctx.gbuffer.material,
            // Keep the shader's reserved SRV slots populated with compatible views.
            ctx.nrdSignals.diffuse, ctx.nrdSignals.specular, ctx.nrdSignals.viewZ, ctx.nrdSignals.viewZ,
            ctx.nrdSignals.diffuse, ctx.nrdSignals.specular,
            diffuse ? ctx.rtgi.indirectDiffuse : ctx.nrdSignals.diffuse, ctx.nrdSignals.specular,
            ctx.nrdSignals.flags, ctx.nrdSignals.specular,
            ctx.gbuffer.objectId.Valid() ? ctx.gbuffer.objectId : ctx.nrdSignals.flags};
        if (!fuse)
        {
            Section timer(ctx, GpuSection::NrdPrepare);
            ctx.SetComputePipeline(prepare_.Get(), rootSig.Get());
            ctx.BindTextures(0, inputs);
            ctx.BindConstants(2, constants);
            const GpuTexture prepared[]{sdk_.packedDiffuse, sdk_.packedSpecular, sdk_.normalRoughness, sdk_.viewZ};
            ctx.BindUavs(1, prepared);
            ctx.Dispatch((width_ + 7) / 8, (height_ + 7) / 8);
        }
        bridge_->NewFrame(ctx, reset);
        if (combined)
        {
            Section timer(ctx, GpuSection::NrdIndirectCombined);
            bridge_->DenoiseCombined(ctx, sdk_);
        }
        else
        {
            if (diffuse)
            {
                Section timer(ctx, GpuSection::NrdDiffuse);
                bridge_->DenoiseDiffuse(ctx, sdk_);
            }
            if (specular)
            {
                Section timer(ctx, GpuSection::NrdSpecular);
                bridge_->DenoiseSpecular(ctx, sdk_);
            }
        }
        auto &published = ctx.nrd;
        published = {diffuse ? diffuse_ : GpuTexture{},
                     specular ? specular_ : GpuTexture{},
                     sdk_.validation,
                     debug_,
                     sdk_.packedDiffuse,
                     sdk_.packedSpecular,
                     sdk_.normalRoughness,
                     sdk_.viewZ,
                     reset,
                     true};
        lastFrame_ = ctx.renderer->frameNumber;
        if (minimal)
        {
            ctx.vrrtResolvedDiffuse = sdk_.spatialSupportDiffuse;
            ctx.vrrtResolvedSpecular = sdk_.spatialSupportSpecular;
            resolvedD_ = RasterTextureStamp::Read(ctx.vrrtResolvedDiffuse);
            resolvedS_ = RasterTextureStamp::Read(ctx.vrrtResolvedSpecular);
            resolvedScene_ = ctx.scene;
        }
        if (packedOnly && ctx.nrdSignals.remodulateInCompose)
        {
            published.filteredDiffuse = sdk_.diffuse;
            published.filteredSpecular = sdk_.specular;
            return;
        }
        Section timer(ctx, GpuSection::NrdRemodulate);
        if (packedOnly)
        {
            if (!cachedRemodulate_)
            {
                auto *cs = ctx.Shader(L"shaders/nrd_prepare.hlsl", L"CSRemodulateCached", L"cs_6_6");
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = rootSig.Get();
                desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                cachedRemodulate_ = ctx.CreateComputePipeline(desc);
            }
            std::fill(std::begin(inputs), std::end(inputs), ctx.gbuffer.albedo);
            inputs[2] = ctx.gbuffer.normal;
            inputs[4] = ctx.gbuffer.albedo;
            inputs[6] = ctx.nrdSignals.packedPath;
            inputs[7] = sdk_.diffuse;
            inputs[8] = sdk_.specular;
            inputs[11] = ctx.gbuffer.depth;
            inputs[13] = ctx.gbuffer.material;
        }
        ctx.SetComputePipeline(packedOnly ? cachedRemodulate_.Get() : remodulate_.Get(), rootSig.Get());
        ctx.BindTextures(0, inputs);
        ctx.BindConstants(2, constants);
        const GpuTexture output[]{diffuse_, specular_, debug_, sdk_.viewZ};
        ctx.BindUavs(1, output);
        ctx.Dispatch((width_ + 7) / 8, (height_ + 7) / 8);
    }

  private:
    ComPtr<ID3D12PipelineState> cachedRemodulate_;
    static std::string Name(const char *suffix) { return std::string("NRD.") + suffix; }
    struct Constants
    {
        DirectX::XMUINT4 info;
        DirectX::XMFLOAT4 hit, eye;
        DirectX::XMFLOAT4X4 inverse;
        DirectX::XMUINT4 debug;
        DirectX::XMFLOAT4 previousEye;
    };
    class Section
    {
      public:
        Section(RenderContext &ctx, GpuSection section) : ctx_(ctx), section_(section)
        {
            if (ctx_.profiler)
                ctx_.profiler->BeginSection(ctx_.commandList, section_);
        }
        ~Section()
        {
            if (ctx_.profiler)
                ctx_.profiler->EndSection(ctx_.commandList, section_);
        }

      private:
        RenderContext &ctx_;
        GpuSection section_;
    };
    void Allocate(RenderContext &ctx)
    {
#if ENABLE_NRD
        if (!prepare_)
        {
            D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 25, 0, 0, 0},
                uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 0, 0, 0};
            D3D12_ROOT_PARAMETER roots[3]{};
            roots[0].ParameterType = roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            roots[0].DescriptorTable = {1, &srv};
            roots[1].DescriptorTable = {1, &uav};
            roots[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            roots[2].Descriptor = {0, 0};
            D3D12_ROOT_SIGNATURE_DESC sig{};
            sig.NumParameters = 3;
            sig.pParameters = roots;
            rootSig = ctx.CreateRootSignature(sig);
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = rootSig.Get();
            auto create = [&](const wchar_t *entry)
            {
                auto *cs = ctx.Shader(L"shaders/nrd_prepare.hlsl", entry, L"cs_6_6");
                d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                return ctx.CreateComputePipeline(d);
            };
            prepare_ = create(L"CSPrepare");
            remodulate_ = create(L"CSRemodulate");
        }
        TextureDesc d{.format = DXGI_FORMAT_R32G32B32A32_FLOAT,
                      .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const bool diff = configuration_.diffuse;
        const bool spec = configuration_.specular;
        if (configuration_.minimal)
        {
            TextureDesc w{.format = DXGI_FORMAT_R8_UNORM,
                          .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          .contents = ResourceContents::Preserve};
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{w.format};
            if (FAILED(ctx.Gpu().device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support,
                                                             sizeof(support))) ||
                !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
                w.format = DXGI_FORMAT_R32_FLOAT;
            if (diff)
                sdk_.spatialSupportDiffuse = ctx.CreateTexture(Name("SpatialSupportDiffuse"), w);
            if (spec)
                sdk_.spatialSupportSpecular = ctx.CreateTexture(Name("SpatialSupportSpecular"), w);
        }
        if (!fusedInputs_)
        {
            d.width = d.height = diff ? 0 : 1;
            sdk_.packedDiffuse = ctx.CreateTexture(Name("PreparedDiffuse"), d);
            d.width = d.height = spec ? 0 : 1;
            sdk_.packedSpecular = ctx.CreateTexture(Name("PreparedSpecular"), d);
        }
        d.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.width = d.height = diff ? 0 : 1;
        sdk_.diffuse = ctx.CreateTexture(Name("FilteredDiffuse"), d);
        diffuse_ = ctx.CreateTexture(Name("PhysicalDiffuse"), d);
        d.width = d.height = spec ? 0 : 1;
        sdk_.specular = ctx.CreateTexture(Name("FilteredSpecular"), d);
        specular_ = ctx.CreateTexture(Name("PhysicalSpecular"), d);
        d.width = d.height = 1;
        debug_ = ctx.CreateTexture(Name("Debug"), d);
        d.width = d.height = 0;
        d.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!configuration_.validation)
            d.width = d.height = 1;
        sdk_.validation = ctx.CreateTexture(Name("Validation"), d);
        d.width = d.height = 0;
        if (!fusedInputs_)
        {
            d.format = DXGI_FORMAT_R10G10B10A2_UNORM;
            sdk_.normalRoughness = ctx.CreateTexture(Name("PackedNormal"), d);
            d.format = DXGI_FORMAT_R32_FLOAT;
            sdk_.viewZ = ctx.CreateTexture(Name("PositiveViewZ"), d);
        }
#else
        (void)ctx;
#endif
    }
    std::shared_ptr<NrdBridge> bridge_ = std::make_shared<NrdBridge>();
    NrdOutput sdk_;
    ComPtr<ID3D12PipelineState> prepare_, remodulate_;
    GpuTexture diffuse_, specular_, debug_;
    NrdConfiguration configuration_;
    uint32_t width_ = 0, height_ = 0, epoch_ = 0;
    uint64_t lastFrame_ = UINT64_MAX;
    bool antialag_ = false, firefly_ = false, fusedInputs_ = false;
    const Scene *resolvedScene_ = nullptr;
    RasterTextureStamp resolvedD_{}, resolvedS_{};
    DirectX::XMFLOAT4 previousEye_{};
};
