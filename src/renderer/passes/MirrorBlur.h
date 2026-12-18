#pragma once
#include "MirrorRegion.h"
#include "VrrtMappingScope.h"
#include "../diagnostics/VrrtSppFrame.h"

namespace mirror
{
inline float Scale(RenderContext &ctx)
{
    return radius * (ctx.Height() / 1440.f) * (1.f / (.155f * .155f));
}

class Filter
{
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> stages_[2][4], mixedCompose_[2];
    GpuTexture grid_, scratch_;
    void Initialize(RenderContext &ctx)
    {
        D3D12_DESCRIPTOR_RANGE ranges[6]{};
        D3D12_ROOT_PARAMETER roots[7]{};
        for (UINT i = 0; i < 6; ++i)
        {
            ranges[i] = {i == 1 || i == 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1,
                         i < 4 ? i / 2 : i - 2, 0, 0};
            roots[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            roots[i].DescriptorTable = {1, &ranges[i]};
        }
        roots[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        roots[6].Constants = {0, 0, 7};
        D3D12_STATIC_SAMPLER_DESC clamp{};
        clamp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        clamp.AddressU = clamp.AddressV = clamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        clamp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        root_ = ctx.CreateRootSignature({7, roots, 1, &clamp});
    }

    void PrepareStages(RenderContext &ctx)
    {
        const bool isolate = ctx.mirrorFaces.size() > 1;
        const bool mixed = UsesDiffuse(ctx);
        if (mixed ? bool(mixedCompose_[isolate]) : bool(stages_[isolate][3]))
            return;
        const wchar_t *entries[]{L"Down", L"Horizontal", L"Vertical", L"Reconstruct"};
        auto defs = L"MIRROR_GRID=" + std::to_wstring(stride) + L";MIRROR_DIRECT=" + std::to_wstring(analytic);
        if (isolate)
            defs += L";MIRROR_ISOLATE=1";
        for (unsigned i = 0; i < 4; ++i)
        {
            auto &pipeline = i == 3 && mixed ? mixedCompose_[isolate] : stages_[isolate][i];
            if (pipeline)
                continue;
            if (i == 3 && mixed)
                defs += L";PSR_MIXED=1";
            auto *s = ctx.Shader(L"shaders/vrrt/mirror_blur.hlsl", entries[i], L"cs_6_6", defs.c_str());
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = root_.Get();
            desc.CS = {s->GetBufferPointer(), s->GetBufferSize()};
            pipeline = ctx.CreateComputePipeline(desc);
        }
    }

  public:
    void Release(RenderContext &ctx)
    {
        if (!grid_.Valid())
            return;
        ctx.Resources().Destroy(grid_);
        ctx.Resources().Destroy(scratch_);
        grid_ = {};
        scratch_ = {};
    }

    void Run(RenderContext &ctx, GpuTexture scene, GpuTexture diffuse, GpuTexture specular)
    {
        if (!root_)
            Initialize(ctx);
        PrepareStages(ctx);
        if (!grid_.Valid())
        {
            TextureDesc desc{.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, .divisor = stride};
            grid_ = ctx.CreateTexture("Reflection.Grid", desc);
            scratch_ = ctx.CreateTexture("Reflection.Scratch", desc);
        }
        if (ctx.mirrorFaces.size() == 1)
            return RunFace(ctx, ctx.mirrorFaces.front(), scene, diffuse, specular);
        // Each face reuses the grid. A single timestamp pair covers all dispatches.
        VrrtMappingScope total(ctx, L"Reflection/AllFaces", GpuSection::MirrorFilter0);
        for (const auto &face : ctx.mirrorFaces)
            RunFace(ctx, face, scene, diffuse, specular);
    }

  private:
    void RunFace(RenderContext &ctx, const RenderContext::MirrorFace &face, GpuTexture scene, GpuTexture diffuse,
                 GpuTexture specular)
    {
        const bool isolate = ctx.mirrorFaces.size() > 1;
        const bool mixed = UsesDiffuse(ctx);
        const auto r = face.rect;
        const UINT left = r.left / stride, top = r.top / stride;
        const UINT right = (r.right + stride - 1) / stride, bottom = (r.bottom + stride - 1) / stride;
        const std::array<UINT, 7> rect{left, top, right, bottom, ctx.Width(), ctx.Height(), face.owner};
        const GpuTexture src[]{scene, grid_, scratch_, grid_};
        const GpuTexture dst[]{grid_, scratch_, grid_, scene};
        const wchar_t *labels[]{L"Reflection/Down", L"Reflection/X", L"Reflection/Y", L"Reflection/Compose"};
        for (UINT i = 0; i < 4; ++i)
        {
            VrrtMappingScope scope(ctx, labels[i],
                                   isolate ? GpuSection::Count : GpuSection(UINT(GpuSection::MirrorFilter0) + i));
            ctx.BeginComputeStage();
            auto &pipeline = i == 3 && mixed ? mixedCompose_[isolate] : stages_[isolate][i];
            ctx.SetComputePipeline(pipeline.Get(), root_.Get());
            ctx.BindConstants(6, rect);
            ctx.BindTexture(0, src[i]);
            ctx.BindUav(1, dst[i]);
            if (isolate || (i == 3 && mixed))
                ctx.BindTexture(4, ctx.gbuffer.PrimaryIdentity());
            if (i == 1 || i == 2)
                ctx.BindTexture(2, scene);
            if (i == 3)
            {
                if (analytic)
                    ctx.BindTexture(2, ctx.mirrorDirect);
                if (mixed)
                    ctx.BindTexture(5, diffuse);
                ctx.BindUav(3, specular);
            }
            const UINT factor = i == 3 ? stride : 1;
            ctx.Dispatch(((right - left) * factor + 7) / 8, ((bottom - top) * factor + 7) / 8);
        }
    }
};
}
