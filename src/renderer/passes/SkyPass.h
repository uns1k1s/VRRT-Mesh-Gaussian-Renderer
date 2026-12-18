#pragma once
#include "../core/Renderer.h"
#include "../resources/GpuResources.h"
#include "../pipeline/RenderPass.h"
#include "../pipeline/ShaderData.h"

class SkyPass : public RenderPass
{
  public:
    void TrustAdjacentGeometry(Passes &passes, RenderPass &geometry)
    {
        const auto items = passes.Items();
        auto it = std::find(items.begin(), items.end(), this);
        if (it == items.end() || ++it == items.end() || *it != &geometry)
            throw std::logic_error("Sky and Geometry must be adjacent");
        queue_ = &passes;
        revision_ = passes.Revision();
        geometry_ = &geometry;
    }

    void Initialize(RenderContext &context) override
    {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 2;
        range.BaseShaderRegister = 6;
        D3D12_ROOT_PARAMETER parameters[3]{};
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[2].Constants = {2, 0, sizeof(SkyDisplay) / sizeof(UINT)};
        parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[0].Descriptor.ShaderRegister = 0;
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable = {1, &range};
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 3;
        desc.pParameters = parameters;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        rootSig = context.CreateRootSignature(desc);
        Setup(context, context.Shader(L"shaders/sky_vs.hlsl", L"VSMain", L"vs_6_0"),
              context.Shader(L"shaders/sky_ps.hlsl", L"PSMain", L"ps_6_0"));
    }

    int ProfileSlot() const override { return 1; }

    void Setup(RenderContext &context, ID3DBlob *vs, ID3DBlob *ps)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC sky_desc = {};
        // sky_desc
        sky_desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        sky_desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        sky_desc.BlendState.AlphaToCoverageEnable = 0;
        sky_desc.BlendState.IndependentBlendEnable = 0;
        sky_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        // depth_desc
        sky_desc.DepthStencilState.DepthEnable = 1;
        sky_desc.DepthStencilState.DepthFunc =
            context.ReversedCameraDepth() ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
        sky_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        sky_desc.DepthStencilState.StencilEnable = FALSE;
        sky_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        sky_desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        sky_desc.InputLayout = {nullptr, 0};
        sky_desc.SampleDesc = {1, 0};
        sky_desc.NumRenderTargets = 1;
        sky_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        sky_desc.pRootSignature = rootSig.Get();

        // raterizer_desc
        sky_desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        sky_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        sky_desc.RasterizerState.DepthClipEnable = TRUE;
        sky_desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sky_desc.SampleMask = UINT_MAX;

        pso = context.CreateGraphicsPipeline(sky_desc);
        sky_desc.DepthStencilState.DepthEnable = FALSE;
        sky_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        sky_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        colorPso_ = context.CreateGraphicsPipeline(sky_desc);
    }

    void Execute(RenderContext &ctx) override
    {
        auto color = ctx.Resources().ImportTexture(*ctx.sceneColorHDR);
        auto depth = ctx.Resources().ImportTexture(*ctx.depth);
        const bool geometryOwnsDepth = ctx.Settings().reuseStationaryGeometry &&
                                       queue_ == &ctx.Queue().GetPasses() && queue_->Revision() == revision_ &&
                                       geometry_->IsEnabled();
        ctx.SetPipeline(geometryOwnsDepth ? colorPso_.Get() : pso.Get(), rootSig.Get());
        ctx.SetRenderTarget(color, geometryOwnsDepth ? GpuTexture{} : depth);
        if (!geometryOwnsDepth)
            ctx.ClearDepth(depth, ctx.CameraDepthClear());
        ctx.ClearRenderTarget(color, std::array<float, 4>{0.f, 0.f, 0.f, 1.f});
        ctx.BindConstants(0, *static_cast<const PerFrameData *>(ctx.cbPtr));
        auto &r = *ctx.renderer;
        const auto base = ctx.Resources().ImportTexture(*ctx.envMap);
        const GpuTexture inputs[] = {
            base, r.rm.Alive(r.hSkySunRows) ? ctx.Resources().ImportTexture(r.rm.Get(r.hSkySunRows)) : base};
        ctx.BindTextures(1, inputs);
        const auto &orbit = r.GetScene().sunMotion;
        const auto &m = r.skyToSource;
        ctx.BindConstants(2, SkyDisplay{r.skySunRowsUV,
                                        orbit.skyYaw / XM_2PI,
                                        orbit.skyScale,
                                        orbit.elevationDelta,
                                        orbit.sunScale,
                                        {m._11, m._12, m._13, 0},
                                        {m._21, m._22, m._23, 0},
                                        {m._31, m._32, m._33, 0}});
        ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.Draw(3);
        ctx.SetColor(color);
    }

  private:
    struct SkyDisplay
    {
        XMFLOAT4 rows;
        float turn;
        XMFLOAT3 skyScale;
        float elevationDelta;
        XMFLOAT3 sunScale;
        XMFLOAT4 inverseX, inverseY, inverseZ;
    };
    static_assert(sizeof(SkyDisplay) == 24 * sizeof(UINT));
    Passes *queue_ = nullptr;
    uint64_t revision_ = 0;
    RenderPass *geometry_ = nullptr;
    ComPtr<ID3D12PipelineState> colorPso_;
};
