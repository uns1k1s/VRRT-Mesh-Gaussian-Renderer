#pragma once
#include "../pipeline/RenderPass.h"
#include "../pipeline/ShaderData.h"

class MaterialSurfelGBuffer
{
  public:
    void Draw(RenderContext &ctx, const GaussianCloud &cloud, ID3D12Resource *ranges, ID3D12Resource *sorted,
              ID3D12Resource *projected)
    {
        if (!computeRoot_)
            Initialize(ctx);
        auto &raster = raster_[ctx.gbuffer.nrdMotion];
        if (!raster)
            InitializeRaster(ctx, raster);
        const auto &frame = *static_cast<const PerFrameData *>(ctx.cbPtr);
        struct Constants
        {
            XMFLOAT4X4 inverse, current, previous;
            XMFLOAT4 eye;
            UINT width, height, tileColumns, objectId;
            XMFLOAT2 motionJitterUv;
        };
        const Constants c{frame.invViewProj,
                          frame.viewProj,
                          frame.prevViewProj,
                          frame.cameraPos,
                          ctx.Width(),
                          ctx.Height(),
                          (ctx.Width() + 15) / 16,
                          0xfffffffeu,
                          {(ctx.previousPixelJitter.x - ctx.pixelJitter.x) / ctx.Width(),
                           (ctx.previousPixelJitter.y - ctx.pixelJitter.y) / ctx.Height()}};
        if (cloud.hasShadingNormals && !withNormals_)
        {
            const auto cs =
                ctx.TransientShader(L"shaders/material_accumulate.hlsl", L"CSAccumulateNormals", L"cs_6_0");
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = computeRoot_.Get();
            d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            CHECK_HR(NativeDevice(ctx.Gpu().device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&withNormals_)));
        }
        ctx.SetComputePipeline(cloud.hasShadingNormals ? withNormals_.Get() : accumulate_.Get(),
                               computeRoot_.Get());
        ctx.BindConstants(0, c);
        ID3D12Resource *inputs[] = {ranges,
                                    sorted,
                                    cloud.bufPos.Get(),
                                    cloud.bufShDC.Get(),
                                    cloud.bufShRest.Get(),
                                    cloud.bufOpacity.Get(),
                                    projected};
        for (UINT i = 0; i < std::size(inputs); ++i)
            ctx.BindBuffer(i + 1, ctx.Resources().ImportBuffer(inputs[i]));
        ctx.BindUavs(8, cache_);
        ctx.Dispatch(c.tileColumns, (c.height + 15) / 16);
        const auto &g = ctx.gbuffer;
        std::array<GpuTexture, 8> targets;
        ctx.SetRenderTargets({targets.data(), g.RasterTargets(targets)}, g.depth);
        ctx.SetPipeline(raster.Get(), root_.Get());
        ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.BindConstants(0, c);
        ctx.BindTextures(1, cache_);
        ctx.Draw(3);
    }

  private:
    void Initialize(RenderContext &ctx)
    {
        D3D12_ROOT_PARAMETER params[9]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        for (UINT i = 1; i <= 7; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[i].Descriptor.ShaderRegister = i - 1;
        }
        D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0};
        params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[8].DescriptorTable = {1, &outputs};
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = UINT(std::size(params));
        desc.pParameters = params;
        computeRoot_ = ctx.CreateRootSignature(desc);
        const auto cs = ctx.TransientShader(L"shaders/material_accumulate.hlsl", L"CSAccumulate", L"cs_6_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = computeRoot_.Get();
        compute.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        CHECK_HR(NativeDevice(ctx.Gpu().device)->CreateComputePipelineState(&compute, IID_PPV_ARGS(&accumulate_)));
        D3D12_DESCRIPTOR_RANGE textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 1, 0};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &textures};
        desc.NumParameters = 2;
        root_ = ctx.CreateRootSignature(desc);
        TextureDesc td{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                       .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        cache_[0] = ctx.CreateTexture("Gaussian.Material.AlbedoRoughness", td);
        cache_[1] = ctx.CreateTexture("Gaussian.Material.NormalMetallic", td);
        td.format = DXGI_FORMAT_R32G32_UINT;
        cache_[2] = ctx.CreateTexture("Gaussian.Material.ViewZCoverage", td);
        td.format = DXGI_FORMAT_R32_UINT;
        cache_[3] = ctx.CreateTexture("Gaussian.Material.ObjectId", td);
    }
    void InitializeRaster(RenderContext &ctx, ComPtr<ID3D12PipelineState> &raster)
    {
        const auto vs = ctx.Shader(L"shaders/gaussian_composite.hlsl", L"VSFullscreen", L"vs_6_0");
        const auto ps = ctx.Shader(L"shaders/material_surfel.hlsl", L"PSMain", L"ps_6_0",
                                   ctx.gbuffer.nrdMotion ? L"SURFEL_NRD_MOTION=1" : nullptr);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.SampleMask = UINT_MAX;
        d.SampleDesc.Count = 1;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthFunc =
            ctx.ReversedCameraDepth() ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        const DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM,    DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       DXGI_FORMAT_R8G8B8A8_UNORM,    DXGI_FORMAT_R32G32B32A32_FLOAT,
                                       DXGI_FORMAT_R32_UINT,          DXGI_FORMAT_R32G32B32A32_UINT,
                                       DXGI_FORMAT_R16G16B16A16_FLOAT};
        d.NumRenderTargets = UINT(std::size(formats));
        std::copy(std::begin(formats), std::end(formats), d.RTVFormats);
        d.RTVFormats[1] = ctx.RasterNormalFormat();
        if (ctx.gbuffer.nrdMotion)
            d.RTVFormats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (ctx.VrrtGBufferPrimary())
        {
            d.RTVFormats[5] = d.RTVFormats[6];
            d.RTVFormats[6] = DXGI_FORMAT_UNKNOWN;
            --d.NumRenderTargets;
        }
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        CHECK_HR(NativeDevice(ctx.Gpu().device)->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&raster)));
    }
    ComPtr<ID3D12RootSignature> root_, computeRoot_;
    ComPtr<ID3D12PipelineState> raster_[2], accumulate_, withNormals_;
    std::array<GpuTexture, 4> cache_{};
};
