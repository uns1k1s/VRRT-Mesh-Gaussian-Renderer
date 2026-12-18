#pragma once
#include "../pipeline/RenderContext.h"
#include "VrrtPathCapacity.h"
#include "../../../shaders/vrrt/prepare_variant.hlsli"

class VrrtPathTasks
{
  public:
    static constexpr UINT AuxiliaryTraceRoot = 34;
    void Prepare(RenderContext &ctx, UINT maxSpp, UINT budget)
    {
        sortedFrame_ = false;
        plan = VrrtPathCapacity::For(ctx.Width(), ctx.Height(), maxSpp, budget, VRRT_PATH_WORDS,
                                     ctx.vrrtPsrActive ? UINT64(ctx.Width()) * ctx.Height() : 0);
        if (ctx.vrrtPsrActive && plan.batched)
            throw std::runtime_error("PSR needs non-batched ST2 capacity. Restart with --vrrt-psr off.");
        const UINT64 pixels = UINT64(plan.width) * plan.height;
        const UINT capacity = plan.slots;
        if (directory_.Valid() && pixels == pixels_ && capacity == capacity_)
            return;
        // The registry owns unique names. Retire the old generation before
        // registering its replacement; Destroy keeps in-flight GPU storage alive.
        for (auto *old : {&directory_, &data_, &auxiliary_})
        {
            if (old->Valid())
            {
                ctx.Resources().Destroy(*old);
                *old = {};
            }
        }
        GpuBuffer directory, auxiliary;
        try
        {
            directory = Allocate(ctx, "VRRT.PathDirectory", 4, 2 + pixels + capacity);
            static_assert(VRRT_PATH_WORDS == 8);
            auxiliary = Allocate(ctx, "VRRT.PathAuxiliary", 16, UINT64(capacity) * 2);
            if (!args_.Valid())
                args_ = Allocate(ctx, "VRRT.PathDispatchArgs", 4, 6);
            if (!indirect_)
            {
                D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
                D3D12_COMMAND_SIGNATURE_DESC sig{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument, 0};
                CHECK_HR(ctx.Gpu().device->CreateCommandSignature(&sig, nullptr, IID_PPV_ARGS(&indirect_)));
            }
        }
        catch (...)
        {
            if (directory.Valid())
                ctx.Resources().Destroy(directory);
            if (auxiliary.Valid())
                ctx.Resources().Destroy(auxiliary);
            throw;
        }
        directory_ = directory;
        auxiliary_ = auxiliary;
        pixels_ = pixels;
        capacity_ = capacity;
    }
    bool Ordered() const { return sortedFrame_; }
    static constexpr UINT OrderRoot = 33;
    GpuBuffer tiles, offsets, order;
    UINT lastWidth = 0, lastHeight = 0, lastSlots = 0;
    ComPtr<ID3D12RootSignature> sortRoot;
    ComPtr<ID3D12PipelineState> scan, bucket, psrDirectionBucket, psrBucket;
    UINT nx = 0, ny = 0;
    void DropOrder(RenderContext &ctx)
    {
        if (!lastSlots && !tiles.Valid() && !offsets.Valid() && !order.Valid())
            return;
        for (auto *b : {&tiles, &offsets, &order})
            if (b->Valid())
            {
                ctx.Resources().Destroy(*b);
                *b = {};
            }
        lastSlots = 0;
    }
    static GpuBuffer Allocate(RenderContext &ctx, const char *name, UINT stride, UINT64 count)
    {
        return ctx.CreateBuffer(
            name, {.stride = stride, .capacity = count, .unorderedAccess = true, .exactCapacity = true});
    }

    void PrepareProposals(RenderContext &ctx)
    {
        DropOrder(ctx);
        if (!data_.Valid())
            data_ = Allocate(ctx, "VRRT.PathGuideAndResults", 16, pixels_ + capacity_);
    }

    void ReleaseProposals(RenderContext &ctx)
    {
        if (data_.Valid())
        {
            ctx.Resources().Destroy(data_);
            data_ = {};
        }
    }

    void PrepareOrder(RenderContext &ctx)
    {
        if (lastWidth == ctx.Width() && lastHeight == ctx.Height() && lastSlots == plan.slots)
            return;
        DropOrder(ctx);
        nx = (ctx.Width() + 31) / 32;
        ny = (ctx.Height() + VRRT_PUBLISH_HEIGHT - 1) / VRRT_PUBLISH_HEIGHT;
        tiles = Allocate(ctx, "VRRT.PublishTiles", 8, nx * ny);
        offsets = Allocate(ctx, "VRRT.SuperOffsets", 4, ((nx + 1) / 2) * ((ny + 1) / 2));
        order = Allocate(ctx, "VRRT.GIOrder", 4, plan.slots);
        lastWidth = ctx.Width();
        lastHeight = ctx.Height();
        lastSlots = plan.slots;
        std::printf("[VRRT] ST2 size=%ux%u slots=%u orderBytes=%llu\n", lastWidth, lastHeight, lastSlots,
                    order.Native()->GetDesc().Width);
    }

    ComPtr<ID3D12PipelineState> OrderPipeline(RenderContext &ctx, const wchar_t *entry,
                                              const wchar_t *defines = L"")
    {
        auto *blob = ctx.Shader(L"shaders/vrrt/st2.hlsl", entry, L"cs_6_6", defines);
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = sortRoot.Get();
        desc.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
        return ctx.CreateComputePipeline(desc);
    }
    void BuildOrder(RenderContext &ctx)
    {
        if (!sortRoot)
        {
            D3D12_ROOT_PARAMETER r[5]{};
            for (UINT i = 0; i < 4; ++i)
            {
                r[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                r[i].Descriptor = {i, 0};
            }
            r[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            r[4].Constants = {0, 0, 2};
            D3D12_ROOT_SIGNATURE_DESC sig{5, r};
            sortRoot = ctx.CreateRootSignature(sig);
            scan = OrderPipeline(ctx, L"Scan");
        }
        const bool grouped = ctx.Settings().vrrtPsrGroup;
        auto &scatter = !ctx.vrrtPsrActive ? bucket : grouped ? psrBucket : psrDirectionBucket;
        if (!scatter)
        {
            const auto *defines = !ctx.vrrtPsrActive ? L"" : grouped ? L"VRRT_PSR_GROUP=2" : L"VRRT_PSR_GROUP=1";
            scatter = OrderPipeline(ctx, L"Bucket", defines);
        }
        const UINT params[] = {nx, ny};
        ctx.BeginComputeStage();
        ctx.SetComputePipeline(scan.Get(), sortRoot.Get());
        ctx.BindConstants(4, params);
        ctx.BindUav(0, tiles);
        ctx.BindUav(3, offsets);
        ctx.Dispatch(1);

        ctx.BeginComputeStage();
        ctx.SetComputePipeline(scatter.Get(), sortRoot.Get());
        ctx.BindConstants(4, params);
        ctx.BindUav(0, tiles);
        ctx.BindUav(1, auxiliary_);
        ctx.BindUav(2, order);
        ctx.BindUav(3, offsets);
        ctx.Dispatch((nx + 1) / 2, (ny + 1) / 2);
        sortedFrame_ = true;
    }
    void Release(RenderContext &ctx)
    {
        for (auto *b : {&directory_, &data_, &args_, &auxiliary_})
            if (b->Valid())
            {
                ctx.Resources().Destroy(*b);
                *b = {};
            }
        DropOrder(ctx);
        indirect_.Reset();
    }
    VrrtPathCapacity plan{};
    void BindPublish(RenderContext &ctx) const { ctx.BindUav(7, directory_); }
    void BindPreparation(RenderContext &ctx) const { ctx.BindUav(11, auxiliary_); }
    void BindArgs(RenderContext &ctx) const
    {
        ctx.BindUav(5, args_);
        BindPublish(ctx);
    }
    void BindTrace(RenderContext &ctx) const
    {
        ctx.BindBuffer(32, directory_);
        ctx.BindUav(AuxiliaryTraceRoot, auxiliary_);
    }
    void BindProposalData(RenderContext &ctx) const { ctx.BindUav(33, data_); }
    void DispatchPaths(RenderContext &ctx) const { ctx.DispatchIndirect(indirect_.Get(), args_, 0); }
    void DispatchPixels(RenderContext &ctx) const
    {
        ctx.DispatchIndirect(indirect_.Get(), args_, sizeof(D3D12_DISPATCH_ARGUMENTS));
    }
    const GpuBuffer &DispatchArgs() const { return args_; }

  private:
    bool sortedFrame_ = false;
    GpuBuffer directory_, data_, args_, auxiliary_;
    ComPtr<ID3D12CommandSignature> indirect_;
    UINT64 pixels_ = 0;
    UINT capacity_ = 0;
};
