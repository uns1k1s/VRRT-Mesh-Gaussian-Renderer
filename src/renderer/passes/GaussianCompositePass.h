// renderer/passes/GaussianCompositePass.h
#pragma once
#include "../core/Renderer.h"
#include "../resources/GpuResources.h"
#include "../pipeline/RenderPass.h"
#include "../pipeline/ShaderData.h"

// Composite premultiplied color and transmittance into a separate target to avoid SRV/RTV aliasing.
// Photo-trained clouds produce display-linear output. Only linear HDR still needs exposure and tone mapping.

class GaussianCompositePass : public RenderPass
{
  public:
    void Initialize(RenderContext &context) override
    {
        Setup(context, context.Shader(L"shaders/gaussian_composite.hlsl", L"VSFullscreen", L"vs_6_0"),
              context.Shader(L"shaders/gaussian_composite.hlsl", L"PSMain", L"ps_6_0"));
    }

    int ProfileSlot() const override { return 7; }

    void Setup(RenderContext &context, ID3DBlob *vs, ID3DBlob *ps)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        desc.BlendState.AlphaToCoverageEnable = 0;
        desc.BlendState.IndependentBlendEnable = 0;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.InputLayout = {nullptr, 0};
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc = {1, 0};
        desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

        // Independent descriptor tables let either input move without requiring adjacent slots.
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0; // t0 = sceneColorHDR
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 1; // t1 = gaussian (C,T)

        D3D12_ROOT_PARAMETER root_params[3] = {};
        root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[0].DescriptorTable = {1, &ranges[0]};
        root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[1].DescriptorTable = {1, &ranges[1]};
        root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        root_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root_params[2].Constants = {0, 0, 5};
        root_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rtsig_desc = {};
        rtsig_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        rtsig_desc.NumParameters = 3;
        rtsig_desc.pParameters = root_params;
        rtsig_desc.NumStaticSamplers = 0;
        rtsig_desc.pStaticSamplers = nullptr;

        rootSig = context.CreateRootSignature(rtsig_desc);
        desc.pRootSignature = rootSig.Get();
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.SampleMask = UINT_MAX;

        pso = context.CreateGraphicsPipeline(desc);
    }

    void Execute(RenderContext &ctx) override
    {
        if (!ctx.gaussian.Valid())
            return;
        const auto input = ctx.Color();
        if (ctx.colorDomain != ColorDomain::SceneLinear)
            throw std::logic_error("Gaussian composite requires scene-linear background");
        const bool display = ctx.Settings().gaussianColorMode == GaussianColorMode::DisplayReferred;
        const auto output = ctx.Resources().ImportTexture(*ctx.sceneColorHDR2);
        ctx.SetPipeline(pso.Get(), rootSig.Get());
        ctx.SetRenderTarget(output);
        ctx.BindTexture(0, input);
        ctx.BindTexture(1, ctx.gaussian);
        struct Constants
        {
            uint32_t display, tone;
            float exposure, meshExposure;
            uint32_t splatHistory;
        };
        const auto &settings = ctx.Settings().output;
        ctx.BindConstants(2, Constants{display ? 1u : 0u, settings.toneMapping ? uint32_t(settings.toneMapper) : 0u,
                                       settings.exposure, settings.MeshExposure(ctx.scene->acesInputScale),
                                       ctx.splatHistory});
        ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.Draw(3);
        ctx.SetColor(output, display ? ColorDomain::DisplayLinear : ColorDomain::SceneLinear);
    }
};
