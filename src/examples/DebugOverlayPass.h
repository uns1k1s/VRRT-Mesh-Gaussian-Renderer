#pragma once
#include "../renderer/pipeline/Pipeline.h"
#include "../renderer/passes/CachedPathTracingPass.h"
class DebugOverlayPass : public RenderPass
{
  public:
    DebugOverlayPass() : RenderPass("Debug.Views") {}
    void Initialize(RenderContext &) override
    {
        pso.Reset();
        rootSig.Reset();
        guide_ = {};
    }
    void Execute(RenderContext &context) override
    {
        const auto view = context.Settings().nrdDebugView;
        if (context.fastHistoryInspection.Valid())
        {
            context.SetColor(context.fastHistoryInspection, ColorDomain::DisplayLinear);
            return;
        }
        const auto &denoised = context.nrd;
        const bool rasterGuide = view == NrdDebugView::Normal || view == NrdDebugView::Roughness ||
                                 view == NrdDebugView::ViewZ || view == NrdDebugView::Motion;
        if (guide_.Valid() && (denoised.available || !rasterGuide))
        {
            context.Resources().Destroy(guide_);
            guide_ = {};
        }
        if (view != NrdDebugView::Off && view != NrdDebugView::FinalHdr)
        {
            if (denoised.available)
            {
                context.SetColor(denoised.debug, ColorDomain::SceneLinear);
                return;
            }
            if (IsRawInspectionView(view) && DrawRawView(context, view))
                return;
        }
    }

  private:
    bool DrawRawView(RenderContext &ctx, NrdDebugView view)
    {
        using V = NrdDebugView;
        if (view == V::RawDiffuse || view == V::RawSpecular)
        {
            const auto &raw = view == V::RawDiffuse ? ctx.rtgi.indirectDiffuse : ctx.reflection.radiance;
            if (!raw.Valid())
                return false;
            ctx.SetColor(raw, ColorDomain::SceneLinear);
            return true;
        }
        const auto &gb = ctx.gbuffer;
        const auto &source = view == V::Normal      ? gb.normal
                             : view == V::Roughness ? gb.material
                             : view == V::Motion    ? gb.motion
                                                    : gb.depth;
        if (!source.Valid() || !gb.depth.Valid())
            return false;
        if (!pso)
        {
            D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0},
                uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0};
            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[0].DescriptorTable = {1, &srv};
            params[1].DescriptorTable = {1, &uav};
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rootSig = ctx.CreateRootSignature({3, params});
            auto *shader = ctx.Shader(L"shaders/gbuffer_inspect.hlsl", L"main", L"cs_6_0");
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = rootSig.Get();
            desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            pso = ctx.CreateComputePipeline(desc);
        }
        if (!guide_.Valid())
            guide_ = ctx.CreateTexture("Debug.GBuffer",
                                       TextureDesc{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                   .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS});
        const auto &frame = *static_cast<const PerFrameData *>(ctx.cbPtr);
        struct Constants
        {
            UINT width, height, channel, nrdMotion;
            DirectX::XMFLOAT2 jitter, projection;
        };
        const UINT channel = view == V::Normal ? 0 : view == V::Roughness ? 1 : view == V::ViewZ ? 2 : 3;
        const Constants constants{ctx.Width(),
                                  ctx.Height(),
                                  channel,
                                  gb.nrdMotion,
                                  {(ctx.previousPixelJitter.x - ctx.pixelJitter.x) / ctx.Width(),
                                   (ctx.previousPixelJitter.y - ctx.pixelJitter.y) / ctx.Height()},
                                  {frame.proj._33, frame.proj._43}};
        const GpuTexture inputs[]{source, gb.depth};
        ctx.SetComputePipeline(pso.Get(), rootSig.Get());
        ctx.BindTextures(0, inputs);
        ctx.BindUav(1, guide_);
        ctx.BindConstants(2, constants);
        ctx.Dispatch((ctx.Width() + 7) / 8, (ctx.Height() + 7) / 8);
        ctx.SetColor(guide_, ColorDomain::SceneLinear);
        return true;
    }
    GpuTexture guide_;
};
