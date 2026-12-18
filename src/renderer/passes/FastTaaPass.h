#pragma once
#include "../pipeline/RenderPass.h"
#include "../core/Renderer.h"
#include "VrrtMappingScope.h"

// Camera jitter, motion dilation, display mapping and temporal reconstruction
// follow NRD-Sample. Gaussian composition can already supply display-linear RGB.
class FastTaaPass final : public RenderPass
{
  public:
    FastTaaPass() : RenderPass("Fast.TAA") {}

    void Initialize(RenderContext &ctx) override
    {
        D3D12_DESCRIPTOR_RANGE input{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE output{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &input};
        params[1].DescriptorTable = {1, &output};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[2].Descriptor = {0, 0};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        D3D12_ROOT_SIGNATURE_DESC signature{3, params, 1, &sampler};
        rootSig = ctx.CreateRootSignature(signature);
        auto *shader = ctx.Shader(L"shaders/fast_taa.hlsl", L"main", L"cs_6_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        pso = ctx.CreateComputePipeline(desc);
        history_ = {};
        lastFrame_ = UINT64_MAX;
    }

    void Execute(RenderContext &ctx) override
    {
        if (!ctx.Settings().fastTaa || (ctx.vrrtPsrActive && ctx.Settings().vrrtPsrView != VrrtPsrView::Off))
            return;
        VrrtMappingScope timer(ctx, L"Reflection/TAA", GpuSection::TemporalAA);
        if (!history_[0].Valid())
        {
            const TextureDesc desc{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                   .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                   .contents = ResourceContents::Preserve};
            history_[0] = ctx.CreateTexture("TAA.History0", desc);
            history_[1] = ctx.CreateTexture("TAA.History1", desc);
        }

        const auto &frame = *static_cast<const PerFrameData *>(ctx.cbPtr);
        const auto &output = ctx.Settings().output;
        const auto number = ctx.renderer->frameNumber;
        const auto w = ctx.Width(), h = ctx.Height();
        const bool hasGlass = ctx.glassMotion.Valid() && ctx.glassDepth.Valid();
        const bool display = ctx.colorDomain == ColorDomain::DisplayLinear;
        const float exposure = output.MeshExposure(ctx.scene->acesInputScale);
        const uint32_t curve = output.toneMapping ? uint32_t(output.toneMapper) : 0;
        const bool reset = lastFrame_ == UINT64_MAX || lastFrame_ + 1 != number ||
                           (ctx.nrdSignals.motion.Valid() && ctx.nrdSignals.reset) ||
                           !history_[1 - (number & 1)].ContentsValid() || lastWidth_ != w || lastHeight_ != h ||
                           previousCurve_ != curve || previousExposure_ != exposure ||
                           previousDisplay_ != display || previousSplat_ != ctx.splatHistory;

        struct Constants
        {
            DirectX::XMFLOAT2 size, invSize, jitterDelta, depthProjection;
            uint32_t hasGlass, reset, display, curve;
            float exposure, mixRate;
            uint32_t rasterNrdMotion, splatHistory;
            DirectX::XMFLOAT4X4 invViewProj, previousViewProj;
            DirectX::XMFLOAT4 camera;
            DirectX::XMFLOAT2 jitter;
        };
        const Constants constants{.size = {float(w), float(h)},
                                  .invSize = {1.f / w, 1.f / h},
                                  .jitterDelta = {ctx.previousPixelJitter.x - ctx.pixelJitter.x,
                                                  ctx.previousPixelJitter.y - ctx.pixelJitter.y},
                                  .depthProjection = {frame.proj._33, frame.proj._43},
                                  .hasGlass = hasGlass,
                                  .reset = reset,
                                  .display = display,
                                  .curve = curve,
                                  .exposure = exposure,
                                  .mixRate = 1.f / (1.f + .5f * ctx.adaptiveHistoryFrames),
                                  .rasterNrdMotion = ctx.gbuffer.nrdMotion,
                                  .splatHistory = ctx.splatHistory,
                                  .invViewProj = frame.invViewProj,
                                  .previousViewProj = frame.prevViewProj,
                                  .camera = frame.cameraPos,
                                  .jitter = ctx.pixelJitter};
        const auto index = number & 1;
        const GpuTexture inputs[]{ctx.Color(),
                                  ctx.gbuffer.motion,
                                  ctx.gbuffer.depth,
                                  hasGlass ? ctx.glassMotion : ctx.gbuffer.motion,
                                  hasGlass ? ctx.glassDepth : ctx.gbuffer.depth,
                                  history_[1 - index]};
        ctx.SetComputePipeline(pso.Get(), rootSig.Get());
        ctx.BindTextures(0, inputs);
        ctx.BindUav(1, history_[index]);
        ctx.BindConstants(2, constants);
        ctx.Dispatch((w + 15) / 16, (h + 15) / 16);
        ctx.SetColor(history_[index], ColorDomain::DisplayLinear);
        lastFrame_ = number;
        lastWidth_ = w;
        lastHeight_ = h;
        previousCurve_ = curve;
        previousExposure_ = exposure;
        previousDisplay_ = display;
        previousSplat_ = ctx.splatHistory;
    }

  private:
    std::array<GpuTexture, 2> history_{};
    uint64_t lastFrame_ = UINT64_MAX;
    UINT lastWidth_ = 0, lastHeight_ = 0, previousCurve_ = 0;
    float previousExposure_ = 0;
    bool previousDisplay_ = false, previousSplat_ = false;
};
