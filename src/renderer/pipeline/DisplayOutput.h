#pragma once
#include "../resources/GpuResources.h"
#include "Pipeline.h"
#include <cstdio>

// Framework-owned HDR display conversion, invoked after the ordered queue.
class DisplayOutput
{
  public:
    void Setup(ID3D12Device *dev, ID3DBlob *vs, ID3DBlob *ps, ID3DBlob *withoutTone)
    {
        D3D12_DESCRIPTOR_RANGE srvRange = {};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // t0 = SceneColorHDR2
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        D3D12_ROOT_PARAMETER params[2] = {param, {}};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0, 0, 2};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 0;
        rsDesc.pStaticSamplers = nullptr;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        if (FAILED(hr))
        {
            printf("DisplayOutput: 根签名序列化失败 (0x%08lX)\n", (unsigned long)hr);
            throw std::runtime_error("Display output initialization failed");
        }
        hr = ::CreateRootSignature(NativeDevice(dev), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                   IID_PPV_ARGS(&rootSig));
        if (FAILED(hr))
        {
            printf("DisplayOutput: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            rootSig.Reset();
            throw std::runtime_error("Display output initialization failed");
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.BlendState.AlphaToCoverageEnable = 0;
        d.BlendState.IndependentBlendEnable = 0;
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.StencilEnable = FALSE;
        d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        d.InputLayout = {nullptr, 0};
        d.SampleDesc = {1, 0};
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; // The shader encodes gamma for this non-sRGB target.
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.SampleMask = UINT_MAX;
        d.pRootSignature = rootSig.Get();
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

        hr = NativeDevice(dev)->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr))
            throw std::runtime_error("Display PSO creation failed");
        d.PS = {withoutTone->GetBufferPointer(), withoutTone->GetBufferSize()};
        if (FAILED(NativeDevice(dev)->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&withoutTone_))))
            throw std::runtime_error("Display bypass PSO creation failed");
    }

    void Present(RenderContext &ctx, const GpuTexture &source, const GpuTexture &target, float exposure)
    {
        const bool palette = ctx.colorDomain == ColorDomain::DisplayPalette;
        const bool linear = ctx.colorDomain == ColorDomain::SceneLinear;
        const bool toneMapping = linear && ctx.Settings().output.toneMapping;
        if (!linear)
            exposure = 1.f; // Gaussian presentation and diagnostic palettes already own their display values.
        ctx.SetPipeline(toneMapping ? pso.Get() : withoutTone_.Get(), rootSig.Get());
        ctx.SetRenderTarget(target);
        ctx.BindTexture(0, source);
        struct Constants
        {
            float exposure;
            uint32_t curve;
        };
        ctx.BindConstants(1, Constants{exposure, palette ? 0u : uint32_t(ctx.Settings().output.toneMapper)});
        ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.Draw(3);
    }

  private:
    ComPtr<ID3D12PipelineState> withoutTone_;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> pso;
};
