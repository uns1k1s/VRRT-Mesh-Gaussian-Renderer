// renderer/passes/GaussianPass.h
#pragma once
#include "../core/Renderer.h"
#include "../resources/GpuResources.h"
#include "../pipeline/RenderPass.h"
#include "../pipeline/ShaderData.h"
#include "../gpu/GpuPrefixScan.h"
#include "../gpu/GpuRadixSort.h"
#include "MaterialSurfelGBuffer.h"
#include "../gpu/GpuProfiler.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

// Scene preparation uploads cloud inputs. The pass owns projection, tile and sort scratch.
// An exclusive scan allocates key ranges before radix sorting and per-tile blending.

class GaussianPass : public RenderPass
{
  public:
    void Initialize(RenderContext &context) override
    {
        materialGBuffer_ = {};
        materialProject_.Reset();
        InvalidateOrder();
        auto &r = *context.renderer;
        auto &scene = r.GetScene();
        auto *preprocessShader = context.Shader(L"shaders/preprocess.hlsl", L"preprocess_gaussians", L"cs_6_0");
        Setup(&r.dev, r.width, r.height, scene.GaussianCapacity(), preprocessShader);

        // Decoupled look-back exclusive scan.
        ID3DBlob *csDLBInit =
            context.Shader(L"shaders/gpu/ChainedScanDecoupledLookback.hlsl", L"InitChainedScan", L"cs_6_0");
        ID3DBlob *csDLB = context.Shader(L"shaders/gpu/ChainedScanDecoupledLookback.hlsl",
                                         L"ChainedScanDecoupledLookbackExclusive", L"cs_6_0");
        SetupPrefixScan(csDLBInit, csDLB);

        ID3DBlob *csPrepareSort =
            context.Shader(L"shaders/gpu/PrepareSortFrame.hlsl", L"PrepareSortFrame", L"cs_6_0");
        SetupSortPrepare(csPrepareSort);

        ID3DBlob *csGenerateKeys = context.Shader(L"shaders/gpu/GenerateKeys.hlsl", L"GenerateKeys", L"cs_6_0");
        SetupGenerateKeys(csGenerateKeys);

        ID3DBlob *csSortInit = context.Shader(L"shaders/gpu/sort/SweepCommon.hlsl", L"InitSweep", L"cs_6_0");
        ID3DBlob *csSortGlobal =
            context.Shader(L"shaders/gpu/sort/SweepCommon.hlsl", L"GlobalHistogram", L"cs_6_0");
        ID3DBlob *csSortScan = context.Shader(L"shaders/gpu/sort/SweepCommon.hlsl", L"Scan", L"cs_6_0");
        ID3DBlob *csSortBinning = context.Shader(L"shaders/gpu/sort/OneSweep.hlsl", L"DigitBinningPass", L"cs_6_0");
        ID3DBlob *csSortArgs =
            context.Shader(L"shaders/gpu/sort/PrepareOneSweepArgs.hlsl", L"PrepareOneSweepArgs", L"cs_6_0");
        SetupRadixSort(csSortInit, csSortGlobal, csSortScan, csSortBinning, csSortArgs);

        ID3DBlob *csClearTile = context.Shader(L"shaders/gpu/TileRanges.hlsl", L"ClearTileRanges", L"cs_6_0");
        ID3DBlob *csFindTile = context.Shader(L"shaders/gpu/TileRanges.hlsl", L"FindTileRanges", L"cs_6_0");
        SetupTileRanges(csClearTile, csFindTile);

        ID3DBlob *csTileSplatter = context.Shader(L"shaders/gpu/TileSplatter.hlsl", L"TileSplatter", L"cs_6_0");
        SetupTileSplatter(csTileSplatter);

        // The shared-memory variant reuses the splat root signature.
        ID3DBlob *csTileSplatterShared =
            context.Shader(L"shaders/gpu/TileSplatter.hlsl", L"TileSplatterShared", L"cs_6_0");
        SetupTileSplatterShared(csTileSplatterShared);

        ID3DBlob *csTileSplatterSharedDepth =
            context.Shader(L"shaders/gpu/TileSplatter.hlsl", L"TileSplatterSharedDepth", L"cs_6_0");
        SetupTileSplatterSharedDepth(csTileSplatterSharedDepth);
    }

    void RefreshViewport(UINT width, UINT height)
    {
        if (width == screenWidth && height == screenHeight)
            return;
        InvalidateOrder();
        screenWidth = width;
        screenHeight = height;
        padWidth = (width + 15) / 16 * 16;
        padHeight = (height + 15) / 16 * 16;
        numTilesX = padWidth / 16;
        numTilesY = padHeight / 16;
        numTiles = numTilesX * numTilesY;
        bTileRanges = MakeUav(UINT64(numTiles) * 2, 4);
        verificationLayoutDirty_ = true;
    }

    int ProfileSlot() const override { return 6; }

    bool VerificationComplete() const { return verificationRan; }
    UINT VerificationFailures() const { return verificationFailures; }

    // Keep fixed and screen-sized resources across cloud reloads.
    void Setup(Device *device, UINT width, UINT height, UINT gaussianCount, ID3DBlob *csPreprocess = nullptr)
    {
        dev = device;
        n = (UINT64)gaussianCount;
        screenWidth = width;
        screenHeight = height;

        // Round up so the final tile can cover a partial row or column.
        padWidth = (width + 15) / 16 * 16;
        padHeight = (height + 15) / 16 * 16;
        numTilesX = padWidth / 16;
        numTilesY = padHeight / 16;
        numTiles = numTilesX * numTilesY;

        bSortMeta = MakeUav(4, 4); // sortMeta[0..3] = total, overflow, valid, capacity
        bGenerateArgs = MakeUav(3, 4);
        bTileFindCmd = MakeUav(7, 4);

        // Asynchronous metadata readback lets capacity tracking lag behind the GPU.
        for (UINT i = 0; i < kSortMetaSlots; ++i)
        {
            sortMetaSlots[i].readback =
                dev->CreateCommonBuffer(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            sortMetaSlots[i].fenceValue = 0;
            sortMetaSlots[i].inFlight = false;
        }
        bTileRanges = MakeUav((UINT64)numTiles * 2, 4); // tile_ranges : (start,end)

        // Store accumulated color and transmittance together for compositing.
        for (int i = 0; i < 2; i++)
        {
            // Use per-pass names so separate instances never share device-managed textures.

            const std::string name =
                "GaussianPass." + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".bImg" + std::to_string(i);
            bImg[i] = dev->CreateViewportTexture(name, width, height, kImgFormat,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            imgUav[i] = (int)dev->CreateTextureUAV(*bImg[i], kImgFormat);
            dev->CreateSRV(*bImg[i], kImgFormat, 1);
        }
        imgWriteIdx = 0;

        // Reserve the contiguous six-slot UAV table once. Reloads overwrite it in place.
        uavTableBase = dev->srvSlots.AllocRange(6);

        {
            D3D12_DESCRIPTOR_RANGE ranges[2] = {};
            ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[0].NumDescriptors = 5;
            ranges[0].BaseShaderRegister = 0;
            ranges[0].OffsetInDescriptorsFromTableStart = 0;
            ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[1].NumDescriptors = 6;
            ranges[1].BaseShaderRegister = 0;
            ranges[1].OffsetInDescriptorsFromTableStart = 0;

            D3D12_ROOT_PARAMETER rp[3] = {};
            rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp[0].Descriptor = {0, 0}; // b0
            rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[1].DescriptorTable = {1, &ranges[0]};
            rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[2].DescriptorTable = {1, &ranges[1]};
            rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rs = {};
            rs.NumParameters = 3;
            rs.pParameters = rp;
            rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

            ID3DBlob *sig = nullptr;
            ID3DBlob *err = nullptr;
            D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
            ::CreateRootSignature(NativeDevice(dev->device), 0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                  IID_PPV_ARGS(&computeRootSig));
        }

        // Preprocess PSO; later stages have their own setup methods below.
        if (csPreprocess)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = computeRootSig.Get();
            d.CS = {csPreprocess->GetBufferPointer(), csPreprocess->GetBufferSize()};
            d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
            HRESULT hr = NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoPreprocess));
            if (FAILED(hr))
            {
                printf("GaussianPass: CreateComputePipelineState(preprocess) failed (0x%08lX)\n",
                       (unsigned long)hr);
                fflush(stdout);
            }
        }
        else
        {
            printf("GaussianPass: 没有 preprocess 的 CS blob，跳过 PSO（在 Renderer 里编译后传进来）\n");
        }

        RebuildCountDependentResources();

        verificationLayoutDirty_ = true;

        printf("GaussianPass::Setup: N=%llu, 屏幕 %ux%u → tile %llux%llu (%llu 个), "
               "rects=%llu\n",
               (unsigned long long)n, width, height, (unsigned long long)numTilesX, (unsigned long long)numTilesY,
               (unsigned long long)numTiles, (unsigned long long)(n * 4));
    }

    // The renderer drains the queue and resets the list before a cloud reload.
    // Replace count-dependent buffers and descriptors before recording new draws.
    uint32_t LastSortPairCount() const { return lastSortPairCount_; }
    uint64_t LastSortFence() const { return lastSortFence_; }
    UINT64 CloudCount() const { return n; }
    void RebuildForCount(uint32_t count)
    {
        if (!dev)
        {
            printf("[reload] GaussianPass 尚未 Setup，忽略本次 .ply 热重载\n");
            return;
        }

        const UINT64 oldN = n;
        n = count;
        InvalidateOrder();
        // Keep the previous high-water mark to avoid another overflow on reload.
        if (keyCapacity < kInitialKeyCapacity)
            keyCapacity = kInitialKeyCapacity;

        printf("[reload] GaussianPass::RebuildForCloud: count %llu → %llu（keyCapacity 沿用 %u，不缩容）\n",
               (unsigned long long)oldN, (unsigned long long)n, keyCapacity);

        RebuildCountDependentResources();

        // DLB scans per-Gaussian tile counts; cloud reload changes its capacity.
        if (scanInitCs && scanExclusiveCs)
            SetupPrefixScan(scanInitCs, scanExclusiveCs);

        if (sortInitCs && sortGlobalCs && sortScanCs && sortBinningCs && sortArgsCs)
            SetupRadixSort(sortInitCs, sortGlobalCs, sortScanCs, sortBinningCs, sortArgsCs);

        verificationLayoutDirty_ = true;
        ResetRuntimeState();

        printf("[reload] GaussianPass 重建完成：n=%llu, keyCapacity=%u, "
               "DLB maxScanCount=%llu, tileRanges=%llu B\n",
               (unsigned long long)n, keyCapacity, (unsigned long long)MaxScanCount(),
               (unsigned long long)(numTiles * 2 * 4));
        fflush(stdout);
    }

  private:
    // Reuse descriptor slots whenever cloud size or sort capacity changes.
    void RebuildCountDependentResources()
    {
        bColors = MakeUav(n, 16);
        bPos2d = MakeUav(n, 16);
        bConics = MakeUav(n, 16);
        bDepths = MakeUav(n, 4);
        bRects = MakeUav(n * 4, 4);

        // The scan reads and writes a complete uint4 even for a partial final group.
        const UINT64 scanCount = MaxScanCount();
        bTilesCovered = MakeUav(scanCount, 4);
        bCumCovered = MakeUav(scanCount, 4);

        // Key/value input and ping-pong buffers are shared with OneSweep.
        bSortKeys = MakeUav(keyCapacity, 4);
        bSortValues = MakeUav(keyCapacity, 4);
        bNextKeys = MakeUav(keyCapacity, 4);
        bNextVals = MakeUav(keyCapacity, 4);

        WriteCloudUavTable();

        // Measure allocated bytes independently of the shader capacity constant.
        {
            const UINT64 sortBytes = bSortKeys->GetDesc().Width;
            printf("[GaussianPass] 物理容量：keyCapacity=%u → 实测 sortKeys/Values/NextKeys/NextVals 各 %llu "
                   "字节"
                   "（= %llu 个 uint，%.0f KB）\n",
                   keyCapacity, (unsigned long long)sortBytes, (unsigned long long)(sortBytes / 4),
                   (double)sortBytes / 1024.0);
        }
    }

    void WriteCloudUavTable()
    {
        auto write = [&](UINT slot, ID3D12Resource *res, UINT numElements, UINT stride)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
            d.Format = DXGI_FORMAT_UNKNOWN;
            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = 0;
            d.Buffer.NumElements = numElements;
            d.Buffer.StructureByteStride = stride;
            d.Buffer.CounterOffsetInBytes = 0;
            d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            CreateUav(NativeDevice(dev->device), res, nullptr, &d, dev->srvSlots.Cpu(slot));
        };
        // Empty clouds skip dispatch, but D3D12 still requires a nonzero UAV element count.
        const UINT nElem = (UINT)std::max<UINT64>(n, 1);
        const UINT rectElem = (UINT)std::max<UINT64>(n * 4, 1);
        write(uavTableBase + 0, bColors.Get(), nElem, 16);      // u0 colors
        write(uavTableBase + 1, bPos2d.Get(), nElem, 16);       // u1 pos_2d
        write(uavTableBase + 2, bConics.Get(), nElem, 16);      // u2 conics
        write(uavTableBase + 3, bDepths.Get(), nElem, 4);       // u3 depths
        write(uavTableBase + 4, bTilesCovered.Get(), nElem, 4); // u4 tiles_covered
        write(uavTableBase + 5, bRects.Get(), rectElem, 4);     // u5 rects
    }

    // Discard pending captures and resize requests from the previous cloud.
    void ResetRuntimeState()
    {
        lastSortPairCount_ = 0;
        lastSortFence_ = 0;
        InvalidateOrder();
        imgCopyRecorded = false;
        imgCopyRecordedShared = false;
        depthCopyRecorded = false;
        splatSkipLogged = false;
        splatDepthLogged = false;
        sortMetaCopyRecorded = false;
        sortMetaPendingSlot = 0;
        sortMetaSlotIdx = 0;
        pendingRequiredKeys = 0;
        for (UINT i = 0; i < kSortMetaSlots; ++i)
        {
            sortMetaSlots[i].fenceValue = 0;
            sortMetaSlots[i].inFlight = false;
        }
    }

    // Keep one aligned placeholder for an empty cloud; Execute skips its scan.
    uint64_t MaxScanCount() const { return std::max<uint64_t>(4, (n + 3) / 4 * 4); }

  public:
    void Execute(RenderContext &context) override
    {
        auto &scene = *context.scene;
        if (!scene.GaussianCapacity())
        {
            InvalidateOrder();
            return;
        }
        TickCapacity(context.renderer->fence.Get(), context.renderer->fenceValue);
        RefreshViewport(context.Width(), context.Height());
        if (context.renderer->config.verifyGaussian && verificationLayoutDirty_)
            PrepareVerification();
        const bool display = !scene.gaussians.empty() && scene.gaussians[0].count;
        if (!scene.materialCloud.count)
            InvalidateOrder();
        if (scene.materialCloud.count)
            ExecuteCloud(context, scene.materialCloud);
        if (display)
            ExecuteCloud(context, scene.gaussians[0]);
    }
    void ExecuteCloud(RenderContext &ctx, GaussianCloud &cloud)
    {
        ctx.Require(ctx.gbuffer.depth, "GBuffer.depth");
        ctx.depth = &ctx.gbuffer.depth.Get();
        if (!cloud.count || cloud.srvPos < 0)
        {
            InvalidateOrder();
            return;
        }
        const auto cb = ProjectionInputs(ctx, cloud);
        // RGB uses the same scratch later in the frame. Only a sole material cloud owns it.
        const bool exclusive = cloud.materialSurfels && !ctx.renderer->config.verifyGaussian &&
                               (ctx.scene->gaussians.empty() || !ctx.scene->gaussians.front().count);
        // RebuildMaterialCloud increments the revision after every upload, including
        // in-place edits. Allocation changes and other scratch users invalidate the epoch.
        const std::array<ID3D12Resource *, 3> inputs{cloud.bufPos.Get(), cloud.bufCov3d.Get(),
                                                     cloud.bufOpacity.Get()};
        const bool sameOrder =
            inputs == orderInputs_ && exclusive && orderRecorded_ && orderScene_ == ctx.scene->Identity() &&
            orderRevision_ == ctx.scene->materialCloudRevision && !memcmp(&lastCB, &cb, sizeof(cb));
        if (sameOrder && orderConfirmed_)
        {
            DrawMaterial(ctx, cloud);
            return;
        }
        if (!sameOrder)
            InvalidateOrder();
        if (exclusive)
        {
            orderInputs_ = inputs;
            orderScene_ = ctx.scene->Identity();
            orderRevision_ = ctx.scene->materialCloudRevision;
        }
        // The scan/sort kernels use raw buffers and their own internal barriers.
        // Declare the complete native scope directly, without descriptor reverse lookup.
        ResourceUse uses[] = {{ctx.depth->res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false},
                              {cloud.bufPos.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false},
                              {cloud.bufCov3d.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false},
                              {cloud.bufShDC.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false},
                              {cloud.bufShRest.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false},
                              {cloud.bufOpacity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false},
                              {GetOutputTexture()->res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bSortMeta.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bGenerateArgs.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bTileFindCmd.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bColors.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bPos2d.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bConics.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bDepths.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bTilesCovered.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bRects.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bTileRanges.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bCumCovered.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bSortKeys.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bSortValues.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bNextKeys.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true},
                              {bNextVals.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true}};
        ctx.UseNative(uses);
        ctx.cl = ctx.Native();
        {
            cl = ctx.cl;

            auto *prof = ctx.profiler;

            // Frames can queue faster than the CPU sees the previous metadata fence.
            // Until confirmed, record a rebuild guarded by the previous GPU result.
            // PrepareSortFrame writes {0, columns*32} at byte 8, nonzero only for a
            // valid, nonempty list. SetPredication snapshots it before any overwrite.
            // This preserves the exact producer an older fence is about to confirm.
            if (cloud.materialSurfels &&
                (!prepareRootSig || !psoPrepareSort || !generateRootSig || !psoGenerateKeys ||
                 !generateCommandSig || !tileRangeRootSig || !psoClearTileRanges || !psoFindTileRanges ||
                 !tileFindSig || !bTileRanges))
                throw std::runtime_error("Material surfel ordering pipeline is incomplete");
            if (sameOrder)
            {
                Transition(ctx.cl, bTileFindCmd.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_PREDICATION);
                ctx.Native()->SetPredication(bTileFindCmd.Get(), 8, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
                Transition(ctx.cl, bTileFindCmd.Get(), D3D12_RESOURCE_STATE_PREDICATION,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }

            if (cloud.materialSurfels && !materialProject_)
            {
                auto *cs =
                    ctx.TransientShader(L"shaders/material_project.hlsl", L"preprocess_gaussians", L"cs_6_0");
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = computeRootSig.Get();
                desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                CHECK_HR(
                    NativeDevice(dev->device)->CreateComputePipelineState(&desc, IID_PPV_ARGS(&materialProject_)));
            }
            SetPSO(cloud.materialSurfels ? materialProject_.Get() : psoPreprocess.Get());
            if (prof)
                prof->BeginSection(ctx.cl, GpuSection::GaussianPreprocess);
            DispatchPreprocess(ctx, cloud, cb);
            if (prof)
                prof->EndSection(ctx.cl, GpuSection::GaussianPreprocess);

            // The scan records its own initialization and ordering barrier.
            if (prof)
                prof->BeginSection(ctx.cl, GpuSection::GaussianDLB);
            scan.RecordExclusive(ctx.cl, bTilesCovered.Get(), bCumCovered.Get(), cloud.count);
            if (prof)
                prof->EndSection(ctx.cl, GpuSection::GaussianDLB);

            // Require both the argument producer and consumer to avoid executing stale indirect commands.
            const bool canGenerate =
                prepareRootSig && psoPrepareSort && generateRootSig && psoGenerateKeys && generateCommandSig;

            if (canGenerate)
            {
                if (prof)
                    prof->BeginSection(ctx.cl, GpuSection::GaussianGenerateKeys);
                DispatchPrepareSortFrame(ctx, cloud.count);

                if (ctx.renderer->config.verifyGaussian)
                    RecordCapture(ctx.cl, CAP_SORTMETA);

                Transition(ctx.cl, bGenerateArgs.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

                BindGenerateKeys(ctx, cloud);
                ctx.cl->ExecuteIndirect(generateCommandSig.Get(), 1, bGenerateArgs.Get(), 0, nullptr, 0);

                // Allow the next frame to write dispatch arguments.
                Transition(ctx.cl, bGenerateArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                UavBarrierAll(ctx.cl);
                if (prof)
                    prof->EndSection(ctx.cl, GpuSection::GaussianGenerateKeys);

                // Four radix passes return the sorted pairs to their original buffers.
                if (prof)
                    prof->BeginSection(ctx.cl, GpuSection::GaussianOneSweep);
                radixSort.RecordSort(ctx.cl, bSortKeys.Get(), bSortValues.Get(), bNextKeys.Get(), bNextVals.Get(),
                                     bSortMeta.Get());
                if (prof)
                    prof->EndSection(ctx.cl, GpuSection::GaussianOneSweep);

                if (ctx.renderer->config.verifyGaussian)
                {
                    RecordCapture(ctx.cl, CAP_SORTEDKEYS);
                    RecordCapture(ctx.cl, CAP_SORTEDVALS);
                }
            }

            if (tileRangeRootSig && psoClearTileRanges && psoFindTileRanges && tileFindSig && bTileRanges)
            {
                if (prof)
                    prof->BeginSection(ctx.cl, GpuSection::GaussianTileRanges);
                ctx.cl->SetComputeRootSignature(tileRangeRootSig.Get());
                const uint32_t trCb[4] = {(uint32_t)numTiles, 0, 0, 0};
                ctx.Native()->SetComputeRoot32BitConstants(0, 4, trCb, 0);
                ctx.cl->SetComputeRootUnorderedAccessView(1, bTileRanges->GetGPUVirtualAddress());
                ctx.cl->SetComputeRootUnorderedAccessView(2, bSortKeys->GetGPUVirtualAddress());

                ctx.cl->SetPipelineState(psoClearTileRanges.Get());
                ctx.cl->Dispatch((UINT)((numTiles + 31) / 32), 1, 1);
                UavBarrierAll(ctx.cl);

                // The indirect command supplies constants and dispatch dimensions. Bind the find PSO explicitly.
                ctx.cl->SetPipelineState(psoFindTileRanges.Get());
                Transition(ctx.cl, bTileFindCmd.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                ctx.cl->ExecuteIndirect(tileFindSig.Get(), 1, bTileFindCmd.Get(), 0, nullptr, 0);
                Transition(ctx.cl, bTileFindCmd.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                UavBarrierAll(ctx.cl);
                if (prof)
                    prof->EndSection(ctx.cl, GpuSection::GaussianTileRanges);

                if (ctx.renderer->config.verifyGaussian)
                    RecordCapture(ctx.cl, CAP_TILERANGES);
            }

            if (sameOrder)
                ctx.Native()->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
            // The two clouds share one feedback slot. Alternate only while both are active.
            const bool dual = ctx.scene->materialCloud.count && !ctx.scene->gaussians.empty() &&
                              ctx.scene->gaussians.front().count;
            const bool displayTurn = (ctx.renderer->frameNumber & 1) != 0;
            if (canGenerate && (!dual || displayTurn != cloud.materialSurfels))
                RecordSortMetaReadback(ctx.cl, exclusive ? orderEpoch_ : 0);
            orderRecorded_ = exclusive && sortMetaCopyRecorded;
            if (!orderRecorded_)
                InvalidateOrder();

            if (!(splatRootSig && psoTileSplatter) && !splatSkipLogged)
            {
                splatSkipLogged = true;
                printf("[Gaussian] **splat 未运行**：splatRootSig=%d psoTileSplatter=%d（检查 SetupTileSplatter "
                       "的报错行）\n",
                       splatRootSig ? 1 : 0, psoTileSplatter ? 1 : 0);
            }
            if (!cloud.materialSurfels && splatRootSig && psoTileSplatter)
            {
                // Exclude verification dispatches and readback from the splat timing.
                if (prof)
                    prof->BeginSection(ctx.cl, GpuSection::GaussianSplatter);
                // The graph owns the output transition. Capture scopes restore UAV state.
                uint32_t cbSplat[8] = {(uint32_t)screenWidth,
                                       (uint32_t)screenHeight,
                                       (uint32_t)numTilesX,
                                       (uint32_t)numTilesY,
                                       0,
                                       0,
                                       0,
                                       0};
                memcpy(&cbSplat[4], &splatConicScale, sizeof(float)); // conicScale
                cbSplat[5] = splatCheckInterval;                      // Zero disables tile-wide early termination.
                bool useDepthKernel = (psoTileSplatterSharedDepth != nullptr) && (ctx.depth != nullptr) &&
                                      (ctx.depth->srv >= 0) && (bDepths != nullptr);
                ctx.SetComputePipeline(useDepthKernel ? psoTileSplatterSharedDepth.Get() : psoTileSplatter.Get(),
                                       splatRootSig.Get());
                ctx.splatHistory = useDepthKernel && !ctx.renderer->config.verifyGaussian &&
                                   ctx.Settings().fastTaa &&
                                   ctx.Settings().gaussianColorMode == GaussianColorMode::DisplayReferred &&
                                   !ctx.scene->ObjectCount() && !ctx.scene->materialCloud.count;
                cbSplat[6] = ctx.splatHistory;
                ctx.BindConstants(0, cbSplat);
                ctx.BindUav(1, bImg[imgWriteIdx]);
                ID3D12Resource *splatBuffers[] = {bTileRanges.Get(), bSortValues.Get(), bPos2d.Get(), bConics.Get(),
                                                  bColors.Get()};
                for (UINT i = 0; i < 5; ++i)
                    ctx.BindUav(i + 2, ctx.Resources().ImportBuffer(splatBuffers[i]));
                if (useDepthKernel)
                {
                    // Graph declares depth as ALL_SHADER_RESOURCE.
                    uint32_t dcb[8] = {};
                    const float eps = 0.001f;
                    float overrideZ = 0.f;
                    if (depthScenario == 1)
                        overrideZ = 1e30f;
                    else if (depthScenario == 2)
                        overrideZ = 0.001f;
                    dcb[0] = depthTestEnabled ? 1u : 0u;
                    memcpy(&dcb[1], &eps, sizeof(float));
                    const float A = XMVectorGetZ(ctx.proj.r[2]); // f/(f-n)
                    const float B = XMVectorGetZ(ctx.proj.r[3]); // -f*n/(f-n)
                    memcpy(&dcb[2], &A, sizeof(float));
                    memcpy(&dcb[3], &B, sizeof(float));
                    memcpy(&dcb[4], &overrideZ, sizeof(float));
                    splatA = A;
                    splatB = B;
                    ctx.BindConstants(7, dcb);
                    ctx.BindTexture(8, ctx.gbuffer.depth);
                    ctx.BindUav(9, ctx.Resources().ImportBuffer(bDepths.Get()));
                }

                ctx.Dispatch((UINT)numTilesX, (UINT)numTilesY);
                if (prof)
                    prof->EndSection(ctx.cl, GpuSection::GaussianSplatter);
                // Only publish a splat recorded this frame.
                ctx.gaussianOutput = bImg[imgWriteIdx];
                ctx.gaussian = bImg[imgWriteIdx];
                if (!splatDepthLogged)
                {
                    splatDepthLogged = true;
                    printf("[GaussianDepth] 正式路径使用 %s（depth=%d, srv=%d, hasOpaque=%d, scenario=%d）\n",
                           useDepthKernel ? "TileSplatterSharedDepth（带 Mesh 遮挡）"
                                          : "TileSplatter（基础版，无遮挡）",
                           ctx.depth ? 1 : 0, ctx.depth ? ctx.depth->srv : -1, depthTestEnabled ? 1 : 0,
                           depthScenario);
                    fflush(stdout);
                }

                if (ctx.renderer->config.verifyGaussian)
                    RecordVerificationCommands(ctx, cbSplat);
            }
        }
        // Scratch writes return to UAV. Read-only inputs may retain a valid
        // superset state (for example SRV | COPY_SOURCE after temporal history).
        // Only report states explicitly restored by the native algorithm.
        const auto firstWrite = std::ranges::find(uses, true, &ResourceUse::write);
        ctx.FinishNative({firstWrite, std::end(uses)});
        ctx.cl = CommandListRef(&ctx.Commands());
        if (cloud.materialSurfels)
            DrawMaterial(ctx, cloud);
    }

    // The renderer calls this after the capture fence completes.
    bool HasPendingCapture() const
    {
        for (int i = 0; i < CAP_COUNT; ++i)
            if (caps[i].recorded && !caps[i].consumed)
                return true;
        return false;
    }

  private:
    void DrawMaterial(RenderContext &ctx, const GaussianCloud &cloud)
    {
        if (ctx.profiler)
            ctx.profiler->BeginSection(ctx.commandList, GpuSection::GaussianSplatter);
        materialGBuffer_.Draw(ctx, cloud, bTileRanges.Get(), bSortValues.Get(), bPos2d.Get());
        if (ctx.profiler)
            ctx.profiler->EndSection(ctx.commandList, GpuSection::GaussianSplatter);
    }
    MaterialSurfelGBuffer materialGBuffer_;
    // Each overwrite or reallocation of the shared projection/sort buffers retires
    // all earlier confirmations, even if the camera returned to the same position.
    void InvalidateOrder()
    {
        ++orderEpoch_;
        orderRecorded_ = orderConfirmed_ = false;
        confirmationFence_ = 0;
    }
    std::array<ID3D12Resource *, 3> orderInputs_{};
    uint64_t orderEpoch_ = 1, orderRevision_ = 0, orderScene_ = 0;
    uint64_t confirmationFence_ = 0;
    bool orderRecorded_ = false, orderConfirmed_ = false;
    ComPtr<ID3D12PipelineState> materialProject_;
    // Keep transmittance in floating point for the subsequent background blend.
    static constexpr DXGI_FORMAT kImgFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

    void RecordVerificationCommands(RenderContext &, const uint32_t (&)[8]);

    enum CaptureId
    {
        CAP_DEPTH,
        CAP_POS2D,
        CAP_CONICS,
        CAP_COLORS,
        CAP_SORTMETA,
        CAP_SORTEDKEYS,
        CAP_SORTEDVALS,
        CAP_TILERANGES,
        CAP_COUNT
    };
    struct CaptureSlot
    {
        const char *name = nullptr;
        ID3D12Resource *src = nullptr;
        UINT64 count = 0;
        UINT stride = 4;
        ComPtr<ID3D12Resource> readback;
        void *mappedPointer = nullptr;
        bool recorded = false;
        bool consumed = false;
    };
    CaptureSlot caps[CAP_COUNT];

    // Byte layout must match PreprocessCB in preprocess.hlsl.
    struct PreprocessCB
    {
        uint32_t num_gaussians;
        float focal_x, focal_y, cx, cy;
        uint32_t num_tiles_x, num_tiles_y, render_mode;
        float cam_pos[3];
        uint32_t firstGaussian;
        XMFLOAT4 view_row0, view_row1, view_row2;
    };
    static_assert(sizeof(PreprocessCB) == 96, "PreprocessCB 大小变了：HLSL 那边是 96 字节");
    static_assert(offsetof(PreprocessCB, view_row0) == 48, "view_row0 必须在字节偏移 48");

    PreprocessCB lastCB = {};

    void RecordCapture(ID3D12GraphicsCommandList *cmd, CaptureId id)
    {
        CaptureSlot &c = caps[id];
        if (c.recorded || !c.src || !c.readback)
            return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = c.src;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1, &b);

        cmd->CopyBufferRegion(c.readback.Get(), 0, c.src, 0, c.count * c.stride);

        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cmd->ResourceBarrier(1, &b);

        c.recorded = true;
    }

    void PrepareVerification()
    {
        const UINT64 pixels = UINT64(screenWidth) * screenHeight;
        auto readback = [&](UINT64 bytes)
        { return dev->CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST); };
        imgReadback = readback(pixels * 16);
        imgReadbackShared = readback(pixels * 16);
        imgReadbackDepth = readback(pixels * 16);
        depthReadback = readback(pixels * 4);
        imgCopyRecorded = imgCopyRecordedShared = depthCopyRecorded = false;
        auto add = [&](CaptureId id, const char *name, ID3D12Resource *src, UINT64 count, UINT stride)
        {
            CaptureSlot &c = caps[id];
            c.name = name;
            c.src = src;
            c.count = count;
            c.stride = stride;
            // Give empty clouds a one-element placeholder. D3D12 disallows zero-byte resources.
            c.readback = dev->CreateCommonBuffer((count ? count : 1) * stride, D3D12_HEAP_TYPE_READBACK,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
            c.recorded = false;
            c.consumed = false;
        };
        add(CAP_DEPTH, "depths", bDepths.Get(), n, 4);
        add(CAP_POS2D, "pos_2d", bPos2d.Get(), n, 16);
        add(CAP_CONICS, "conics", bConics.Get(), n, 16);
        add(CAP_COLORS, "colors", bColors.Get(), n, 16);
        add(CAP_SORTMETA, "sortMeta", bSortMeta.Get(), 4, 4);
        add(CAP_SORTEDKEYS, "sortedKeys", bSortKeys.Get(), keyCapacity, 4);
        add(CAP_SORTEDVALS, "sortedValues", bSortValues.Get(), keyCapacity, 4);
        add(CAP_TILERANGES, "tileRanges", bTileRanges.Get(), numTiles * 2, 4);
        verificationLayoutDirty_ = false;
    }

    // A buffer transition targets subresource zero.
    static void Transition(ID3D12GraphicsCommandList *cmd, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
                           D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        cmd->ResourceBarrier(1, &b);
    }
    static void UavBarrierAll(ID3D12GraphicsCommandList *cmd)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        cmd->ResourceBarrier(1, &b);
    }

    GpuPrefixScan scan;

    GpuRadixSort radixSort;

    // Retain shader blobs to recreate size-dependent scan and sort scratch on reload.
    ID3DBlob *scanInitCs = nullptr;
    ID3DBlob *scanExclusiveCs = nullptr;
    ID3DBlob *sortInitCs = nullptr;
    ID3DBlob *sortGlobalCs = nullptr;
    ID3DBlob *sortScanCs = nullptr;
    ID3DBlob *sortBinningCs = nullptr;
    ID3DBlob *sortArgsCs = nullptr;

    // The overflow threshold must match the physical capacity of both key/value buffers.
    static constexpr uint32_t kInitialKeyCapacity = 65536;
    uint32_t keyCapacity = kInitialKeyCapacity;
    ComPtr<ID3D12Resource> bSortMeta; // Total, overflow, valid, capacity.
    ComPtr<ID3D12Resource> bGenerateArgs;
    ComPtr<ID3D12RootSignature> prepareRootSig;
    ComPtr<ID3D12PipelineState> psoPrepareSort;
    ComPtr<ID3D12Resource> bTileFindCmd;

    ComPtr<ID3D12RootSignature> tileRangeRootSig;
    ComPtr<ID3D12PipelineState> psoClearTileRanges, psoFindTileRanges;
    ComPtr<ID3D12CommandSignature> tileFindSig; // Four 32-bit constants followed by Dispatch (28 bytes).

    ComPtr<ID3D12RootSignature> splatRootSig;
    ComPtr<ID3D12PipelineState> psoTileSplatter;
    ComPtr<ID3D12Resource> imgReadback;
    bool imgCopyRecorded = false;
    bool splatSkipLogged = false;

    ComPtr<ID3D12PipelineState> psoTileSplatterShared;
    ComPtr<ID3D12Resource> imgReadbackShared;
    bool imgCopyRecordedShared = false;

    ComPtr<ID3D12PipelineState> psoTileSplatterSharedDepth;
    ComPtr<ID3D12Resource> imgReadbackDepth;
    bool depthTestEnabled = true; // Disabling mesh occlusion should reproduce the shared-memory reference.
    int depthScenario = 0;        // Real depth, all splats in front, or all splats behind.
    ComPtr<ID3D12Resource> depthReadback;
    bool depthCopyRecorded = false;
    float splatA = 0.f, splatB = 0.f; // Same projection coefficients as the shader.
    bool verificationLayoutDirty_ = true;
    bool verificationRan = false;
    UINT verificationFailures = 0;
    bool splatDepthLogged = false;
    bool splatDisableLogged = false;
    // Cloud scale acts about the world origin. Conics store inverse covariance,
    // so a conic multiplier k scales the radius by 1 / sqrt(k).
    float splatConicScale = 1.0f;

    // Zero disables the synchronization needed to test early exit.
    uint32_t splatCheckInterval = 0;

  private:
    struct RetiredResource
    {
        ComPtr<ID3D12Resource> resource;
        uint64_t fenceValue = 0;
    };
    std::vector<RetiredResource> retiredResources;

    struct SortMetaSlot
    {
        uint64_t epoch = 0;
        ComPtr<ID3D12Resource> readback;
        uint64_t fenceValue = 0;
        bool inFlight = false;
        bool broken = false; // A failed map leaves the slot unavailable to the producer.
    };
    static constexpr UINT kSortMetaSlots = 3;
    SortMetaSlot sortMetaSlots[kSortMetaSlots];
    UINT sortMetaSlotIdx = 0;
    uint32_t lastSortPairCount_ = 0;
    uint64_t lastSortFence_ = 0;
    UINT sortMetaPendingSlot = 0;
    bool sortMetaCopyRecorded = false;
    uint32_t pendingRequiredKeys = 0;

    ComPtr<ID3D12RootSignature> generateRootSig;
    ComPtr<ID3D12PipelineState> psoGenerateKeys;
    ComPtr<ID3D12CommandSignature> generateCommandSig;

    const void *MapSlot(CaptureId id)
    {
        CaptureSlot &c = caps[id];
        if (!c.readback || !c.recorded)
            return nullptr;
        if (c.mappedPointer)
            return c.mappedPointer;
        void *mapped = nullptr;
        D3D12_RANGE r = {0, (SIZE_T)(c.count * c.stride)};
        HRESULT hr = c.readback->Map(0, &r, &mapped);
        if (FAILED(hr))
        {
            printf("ReadbackAndVerify: Map(%s) 失败 (0x%08lX)\n", c.name, (unsigned long)hr);
            return nullptr;
        }
        c.mappedPointer = mapped;
        return mapped;
    }
    void UnmapSlot(CaptureId id)
    {
        if (caps[id].readback && caps[id].mappedPointer)
        {
            D3D12_RANGE noWrite = {0, 0};
            caps[id].readback->Unmap(0, &noWrite);
            caps[id].mappedPointer = nullptr;
        }
        caps[id].consumed = true;
    }

    PreprocessCB ProjectionInputs(RenderContext &ctx, const GaussianCloud &cloud) const
    {
        PreprocessCB cb = {};

        // Take the columns of the mesh's row-vector view matrix. Gaussian camera space
        // negates Y and Z, including their translation terms.
        XMFLOAT4X4 vm;
        XMStoreFloat4x4(&vm, ctx.view);
        // Scale about the world origin and leave view translation unchanged.
        const float gs = cloud.materialSurfels ? 1.f : kDisplayGaussianScale;
        cb.view_row0 = XMFLOAT4(gs * vm.m[0][0], gs * vm.m[1][0], gs * vm.m[2][0], vm.m[3][0]);

        cb.view_row1 = XMFLOAT4(-gs * vm.m[0][1], -gs * vm.m[1][1], -gs * vm.m[2][1], -vm.m[3][1]);

        cb.view_row2 = XMFLOAT4(-gs * vm.m[0][2], -gs * vm.m[1][2], -gs * vm.m[2][2], -vm.m[3][2]);

        XMFLOAT4X4 iv;
        XMStoreFloat4x4(&iv, XMMatrixInverse(nullptr, ctx.view));
        // SH uses unscaled positions. Dividing the eye by cloud scale preserves
        // the direction of the scaled position relative to the eye.
        const float gsCam = (gs > 1e-6f) ? gs : 1.0f;
        cb.cam_pos[0] = iv.m[3][0] / gsCam;
        cb.cam_pos[1] = iv.m[3][1] / gsCam;
        cb.cam_pos[2] = iv.m[3][2] / gsCam;

        // Use the mesh projection so both paths share a focal length.
        XMFLOAT4X4 pm;
        XMStoreFloat4x4(&pm, ctx.proj);
        cb.num_gaussians = (uint32_t)cloud.count;
        cb.focal_x = Camera::FocalFromProj(ctx.proj, (float)screenWidth);
        cb.focal_y = pm.m[1][1] * (float)screenHeight * 0.5f;
        cb.cx = (float)screenWidth * 0.5f;
        cb.cy = (float)screenHeight * 0.5f;
        cb.num_tiles_x = numTilesX;
        cb.num_tiles_y = numTilesY;
        cb.render_mode = cloud.materialSurfels ? 2u : renderMode;
        return cb;
    }

    void DispatchPreprocess(RenderContext &ctx, GaussianCloud &cloud, const PreprocessCB &cb)
    {
        const UINT cbSlot = ctx.gaussianCbSlot + (&cloud == &ctx.scene->materialCloud);
        memcpy((char *)ctx.cbPtr + (size_t)kCbStride * cbSlot, &cb, sizeof(cb));

        cl->SetComputeRootSignature(computeRootSig.Get());
        cl->SetComputeRootConstantBufferView(0, ctx.cbGpu + (UINT64)kCbStride * cbSlot);
        cl->SetComputeRootDescriptorTable(1, ctx.srvSlots->Gpu((UINT)cloud.srvPos));
        cl->SetComputeRootDescriptorTable(2, ctx.srvSlots->Gpu(uavTableBase));

        const auto &parts = ctx.scene->displayCloudParts;
        const bool separate = !cloud.materialSurfels && ctx.scene->displayCloudsTransformed;
        if (separate)
        {
            const float gs = kDisplayGaussianScale;
            // Project each source in its own local frame, then sort and blend all
            // sources together. This also rotates covariances and SH view directions.
            for (const auto &part : parts)
            {
                if (!part.count)
                    continue;
                auto block = cb;
                const auto localView = XMLoadFloat4x4(&part.placement) * ctx.view;
                const auto columns = XMMatrixTranspose(localView);
                const auto axesScale = XMVectorSet(gs, gs, gs, 1);
                XMStoreFloat4(&block.view_row0, columns.r[0] * axesScale);
                XMStoreFloat4(&block.view_row1, -columns.r[1] * axesScale);
                XMStoreFloat4(&block.view_row2, -columns.r[2] * axesScale);
                const auto eye = XMMatrixInverse(nullptr, localView).r[3] / gs;
                block.cam_pos[0] = XMVectorGetX(eye);
                block.cam_pos[1] = XMVectorGetY(eye);
                block.cam_pos[2] = XMVectorGetZ(eye);
                block.firstGaussian = part.first;
                block.num_gaussians = part.first + part.count;
                cl->SetComputeRootConstantBufferView(
                    0, ctx.Resources().Constants(std::as_bytes(std::span(&block, 1))));
                cl->Dispatch((part.count + 255) / 256, 1, 1);
            }
        }
        else
            cl->Dispatch((cloud.count + 255) / 256, 1, 1);

        // GenerateKeys consumes these writes as UAV loads.
        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = nullptr;
        cl->ResourceBarrier(1, &uav);

        lastCB = cb;
        if (ctx.renderer->config.verifyGaussian)
        {
            RecordCapture(cl, CAP_DEPTH);
            RecordCapture(cl, CAP_POS2D);
            RecordCapture(cl, CAP_CONICS);
            RecordCapture(cl, CAP_COLORS);
        }
    }

    void SetPSO(ID3D12PipelineState *p)
    {
        if (p)
            cl->SetPipelineState(p);
    }

    // Count and stride are separate. Match the element stride in HLSL.
    ComPtr<ID3D12Resource> MakeUav(UINT64 elements, UINT stride)
    {
        const UINT64 bytes = (elements ? elements : 1) * stride;
        return dev->CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }

    ID3D12GraphicsCommandList *cl = nullptr;
    Device *dev = nullptr;

    UINT64 n = 0;
    UINT screenWidth = 0, screenHeight = 0;
    UINT padWidth = 0, padHeight = 0;
    UINT numTilesX = 0, numTilesY = 0;
    UINT64 numTiles = 0;

    ComPtr<ID3D12Resource> bColors, bPos2d, bConics, bDepths, bTilesCovered, bRects;

    ComPtr<ID3D12Resource> bTileRanges;

    ComPtr<ID3D12Resource> bCumCovered;

    GpuTexture bImg[2];
    int imgUav[2] = {-1, -1};
    int imgWriteIdx = 0;

    ComPtr<ID3D12Resource> bSortKeys, bSortValues, bNextKeys, bNextVals;

    ComPtr<ID3D12RootSignature> computeRootSig;
    UINT uavTableBase = 0; // Base of the contiguous six-slot UAV table.
    UINT renderMode = 0;

    ComPtr<ID3D12PipelineState> psoPreprocess;

  public:
    Texture *GetOutputTexture() { return bImg[imgWriteIdx]; }

    // Project through the mesh view-projection matrix for an independent reference.
    void ReadbackAndVerify();

    // Call before recording any work that uses these buffers. Retire against the latest
    // submitted fence on the single direct queue. A separate compute queue would
    // require explicit cross-queue synchronization.
  public:
    void TickCapacity(ID3D12Fence *fence, uint64_t lastSubmittedFenceValue)
    {
        if (!fence)
            return;
        const uint64_t completed = fence->GetCompletedValue();

        PollSortReadbacks(completed);

        ReleaseRetiredResources(completed);
        scan.ReleaseRetired(completed);
        radixSort.ReleaseRetired(completed);

        if (pendingRequiredKeys > keyCapacity)
        {
            const uint32_t target = GrowCapacity(keyCapacity, pendingRequiredKeys);
            EnsureSortCapacity(target, lastSubmittedFenceValue);
            pendingRequiredKeys = 0;
        }
    }

    // Associate copies with the signal for their actual submission.
    void MarkSortMetaSubmitted(uint64_t signaledFenceValue)
    {
        if (!sortMetaCopyRecorded)
            return;
        SortMetaSlot &s = sortMetaSlots[sortMetaPendingSlot];
        s.fenceValue = signaledFenceValue;
        s.inFlight = true;
        sortMetaCopyRecorded = false;
    }

  private:
    static uint32_t GrowCapacity(uint32_t current, uint32_t required)
    {
        uint64_t cap = std::max<uint64_t>((uint64_t)current, 1024ull);
        while (cap < (uint64_t)required)
            cap *= 2;
        if (cap > (uint64_t)UINT32_MAX)
            throw std::runtime_error("Key capacity overflow");
        return static_cast<uint32_t>(cap);
    }

    void PollSortReadbacks(uint64_t completed)
    {
        for (UINT i = 0; i < kSortMetaSlots; ++i)
        {
            SortMetaSlot &s = sortMetaSlots[i];
            if (!s.inFlight || !s.readback || s.broken || completed < s.fenceValue)
                continue;

            void *mapped = nullptr;
            D3D12_RANGE r = {0, 16};
            const HRESULT hr = s.readback->Map(0, &r, &mapped);
            if (FAILED(hr) || !mapped)
            {
                // Keep a failed slot in flight so it cannot be overwritten.
                if (s.epoch == orderEpoch_)
                    InvalidateOrder();
                s.broken = true;
                printf("[容量] sortMeta 槽 %u Map 失败 (0x%08lX) → 标记为坏槽，停止复用\n", i, (unsigned long)hr);
                continue;
            }

            const uint32_t *m = (const uint32_t *)mapped;
            const uint32_t total = m[0], overflow = m[1], valid = m[2];
            if (s.epoch == orderEpoch_ && s.fenceValue > confirmationFence_)
            {
                confirmationFence_ = s.fenceValue;
                orderConfirmed_ =
                    valid == 1 && !overflow && total > 0 && total <= keyCapacity && m[3] == keyCapacity;
                if (!orderConfirmed_)
                    InvalidateOrder();
            }
            if (s.fenceValue > lastSortFence_)
            {
                lastSortPairCount_ = total;
                lastSortFence_ = s.fenceValue;
            }
            if (!valid && total > keyCapacity && total > pendingRequiredKeys)
            {
                pendingRequiredKeys = total;
                printf("[容量] 观测到 totalKeys=%u > keyCapacity=%u（overflow=%u）→ 排队扩容\n", total, keyCapacity,
                       overflow);
            }

            D3D12_RANGE w = {0, 0};
            s.readback->Unmap(0, &w);
            s.inFlight = false;
        }
    }

    void ReleaseRetiredResources(uint64_t completed)
    {
        for (auto it = retiredResources.begin(); it != retiredResources.end();)
        {
            if (completed >= it->fenceValue)
                it = retiredResources.erase(it);
            else
                ++it;
        }
    }

    // Grow key/value and OneSweep scratch, then refresh verification captures.
    void EnsureSortCapacity(uint32_t newCapacity, uint64_t retireFenceValue)
    {
        if (newCapacity <= keyCapacity)
            return;
        InvalidateOrder();

        printf("[容量] 扩容 %u → %u（每缓冲 %.0f KB）\n", keyCapacity, newCapacity,
               (double)newCapacity * 4.0 / 1024.0);

        auto retire = [&](ComPtr<ID3D12Resource> &r)
        {
            if (r)
            {
                retiredResources.push_back({r, retireFenceValue});
                r.Reset();
            }
        };
        retire(bSortKeys);
        retire(bSortValues);
        retire(bNextKeys);
        retire(bNextVals);

        keyCapacity = newCapacity;

        bSortKeys = MakeUav(keyCapacity, 4);
        bSortValues = MakeUav(keyCapacity, 4);
        bNextKeys = MakeUav(keyCapacity, 4);
        bNextVals = MakeUav(keyCapacity, 4);

        // OneSweep owns histogram scratch. Per-Gaussian DLB capacity is unchanged.
        radixSort.EnsureCapacity(*dev, keyCapacity, retireFenceValue);

        // Capture sources change when the key buffers grow. Rebind after
        // the previous verification frame has drained on the direct queue.
        verificationLayoutDirty_ = true;
        printf("[容量] keyCapacity=%u, Gaussian scan capacity=%llu\n", keyCapacity,
               (unsigned long long)MaxScanCount());
    }

    void RecordSortMetaReadback(ID3D12GraphicsCommandList *cmd, uint64_t epoch)
    {
        if (sortMetaCopyRecorded || !bSortMeta)
            return;

        for (UINT attempt = 0; attempt < kSortMetaSlots; ++attempt)
        {
            const UINT idx = (sortMetaSlotIdx + attempt) % kSortMetaSlots;
            SortMetaSlot &s = sortMetaSlots[idx];

            if (!s.readback || s.inFlight || s.broken)
                continue;

            Transition(cmd, bSortMeta.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->CopyBufferRegion(s.readback.Get(), 0, bSortMeta.Get(), 0, 16);
            Transition(cmd, bSortMeta.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            s.epoch = epoch;
            sortMetaPendingSlot = idx;
            sortMetaCopyRecorded = true;
            sortMetaSlotIdx = (idx + 1) % kSortMetaSlots;
            return;
        }

        // Skip this capture when all slots are busy.
    }

  public:
    void SetupTileRanges(ID3DBlob *csClear, ID3DBlob *csFind)
    {
        if (!csClear || !csFind)
        {
            printf("SetupTileRanges: 缺 CS blob，跳过（⑥ 不启用）\n");
            return;
        }

        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4; // numTiles, numKeys, dispatchOffset, keysPerRow
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (UINT i = 1; i < 3; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[i].Descriptor.ShaderRegister = i - 1; // u0 tileRanges, u1 sortedKeys
            params[i].Descriptor.RegisterSpace = 0;
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 3;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errBlob);
        if (FAILED(hr))
        {
            printf("SetupTileRanges: 根签名序列化失败 (0x%08lX)\n", (unsigned long)hr);
            return;
        }
        hr = ::CreateRootSignature(NativeDevice(dev->device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&tileRangeRootSig));
        if (FAILED(hr))
        {
            printf("SetupTileRanges: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            tileRangeRootSig.Reset();
            return;
        }

        auto makePso = [&](ID3DBlob *blob, ComPtr<ID3D12PipelineState> &pipeline, const char *what)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = tileRangeRootSig.Get();
            d.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
            d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
            HRESULT r = NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&pipeline));
            if (FAILED(r))
                printf("SetupTileRanges: %s PSO 失败 (0x%08lX)\n", what, (unsigned long)r);
        };
        makePso(csClear, psoClearTileRanges, "ClearTileRanges");
        makePso(csFind, psoFindTileRanges, "FindTileRanges");

        D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};
        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[0].Constant.RootParameterIndex = 0;
        args[0].Constant.DestOffsetIn32BitValues = 0;
        args[0].Constant.Num32BitValuesToSet = 4;
        args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

        D3D12_COMMAND_SIGNATURE_DESC sigDesc = {};
        sigDesc.ByteStride = 28;
        sigDesc.NumArgumentDescs = 2;
        sigDesc.pArgumentDescs = args;
        hr = dev->device->CreateCommandSignature(&sigDesc, tileRangeRootSig.Get(), IID_PPV_ARGS(&tileFindSig));
        if (FAILED(hr))
            printf("SetupTileRanges: CreateCommandSignature 失败 (0x%08lX)\n", (unsigned long)hr);

        printf("GaussianPass::SetupTileRanges: OK（numTiles=%llu, clearGroups=%u）\n", (unsigned long long)numTiles,
               (UINT)((numTiles + 31) / 32));
    }

    void SetupTileSplatter(ID3DBlob *csSplat)
    {
        if (!csSplat)
        {
            printf("SetupTileSplatter: 缺 CS blob，跳过（⑦ 不启用）\n");
            return;
        }

        D3D12_DESCRIPTOR_RANGE uavRange = {};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER params[10] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 8; // width, height, numTilesX, numTilesY, conicScale, pad×3
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // Texture UAVs require a descriptor table.
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // Keep the input buffers in UAV state and read through root UAVs.
        for (UINT i = 2; i < 7; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[i].Descriptor.ShaderRegister = i - 1; // u1..u5
            params[i].Descriptor.RegisterSpace = 0;
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        // Depth-aware splats also use mesh visibility, depth epsilon and projection coefficients.
        params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[7].Constants.ShaderRegister = 1;
        params[7].Constants.RegisterSpace = 0;
        params[7].Constants.Num32BitValues = 8; // b1: {hasOpaqueMesh, eps, A, B, override, pad*3}
        params[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        static D3D12_DESCRIPTOR_RANGE depthRange = {};
        depthRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        depthRange.NumDescriptors = 1;
        depthRange.BaseShaderRegister = 0;
        depthRange.RegisterSpace = 0;
        depthRange.OffsetInDescriptorsFromTableStart = 0;
        params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[8].DescriptorTable.NumDescriptorRanges = 1;
        params[8].DescriptorTable.pDescriptorRanges = &depthRange;
        params[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // root9 = Root UAV @ u6 = bDepths
        params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[9].Descriptor.ShaderRegister = 6;
        params[9].Descriptor.RegisterSpace = 0;
        params[9].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 10;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errBlob);
        if (FAILED(hr))
        {
            printf("SetupTileSplatter: 根签名序列化失败 (0x%08lX)\n", (unsigned long)hr);
            return;
        }
        hr = ::CreateRootSignature(NativeDevice(dev->device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&splatRootSig));
        if (FAILED(hr))
        {
            printf("SetupTileSplatter: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            splatRootSig.Reset();
            return;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = splatRootSig.Get();
        d.CS = {csSplat->GetBufferPointer(), csSplat->GetBufferSize()};
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        hr = NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoTileSplatter));
        if (FAILED(hr))
            printf("SetupTileSplatter: PSO 失败 (0x%08lX)\n", (unsigned long)hr);

        printf("GaussianPass::SetupTileSplatter: OK（Dispatch(%llu, %llu, 1), imgUAV=%d/%d, format=%s）\n",
               (unsigned long long)numTilesX, (unsigned long long)numTilesY, imgUav[0], imgUav[1],
               (kImgFormat == DXGI_FORMAT_R32G32B32A32_FLOAT) ? "RGBA32F" : "其它");
    }

    void SetupTileSplatterShared(ID3DBlob *csShared)
    {
        if (!csShared)
        {
            printf("SetupTileSplatterShared: 缺 CS blob，跳过（⑦-B 不启用）\n");
            return;
        }
        if (!splatRootSig)
        {
            printf("SetupTileSplatterShared: splatRootSig 不存在，跳过\n");
            return;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = splatRootSig.Get();
        d.CS = {csShared->GetBufferPointer(), csShared->GetBufferSize()};
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        HRESULT hr =
            NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoTileSplatterShared));
        if (FAILED(hr))
        {
            printf("SetupTileSplatterShared: PSO 失败 (0x%08lX)\n", (unsigned long)hr);
            return;
        }

        printf("GaussianPass::SetupTileSplatterShared: OK（groupshared 批大小 32）\n");
    }

    void SetupTileSplatterSharedDepth(ID3DBlob *csDepth)
    {
        if (!csDepth)
        {
            printf("SetupTileSplatterSharedDepth: 缺 CS blob，跳过（⑦-C 不启用）\n");
            return;
        }
        if (!splatRootSig)
        {
            printf("SetupTileSplatterSharedDepth: splatRootSig 不存在，跳过\n");
            return;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = splatRootSig.Get();
        d.CS = {csDepth->GetBufferPointer(), csDepth->GetBufferSize()};
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        HRESULT hr =
            NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoTileSplatterSharedDepth));
        if (FAILED(hr))
        {
            printf("SetupTileSplatterSharedDepth: PSO 失败 (0x%08lX)\n", (unsigned long)hr);
            return;
        }

        printf("GaussianPass::SetupTileSplatterSharedDepth: OK（深度约定：正向线性相机深度）\n");
    }

    void SetupPrefixScan(ID3DBlob *initCs, ID3DBlob *exclusiveCs)
    {
        // Retain shader blobs for rebuilding scan scratch when a cloud reload changes the count.
        scanInitCs = initCs;
        scanExclusiveCs = exclusiveCs;

        // Only tiles_covered is scanned here; OneSweep owns its histogram scan.
        const uint64_t maxScanCount = MaxScanCount();

        if (maxScanCount > UINT32_MAX)
            throw std::runtime_error("Scan capacity exceeds uint32");

        printf("GaussianPass::SetupPrefixScan: maxScanCount=%llu\n", (unsigned long long)maxScanCount);

        scan.Setup(*dev, initCs, exclusiveCs, static_cast<uint32_t>(maxScanCount));
    }

    void SetupSortPrepare(ID3DBlob *csPrepare)
    {
        if (!csPrepare)
        {
            printf("SetupSortPrepare: 没有 PrepareSortFrame 的 CS blob，跳过（③ 不启用）\n");
            return;
        }

        D3D12_ROOT_PARAMETER params[6] = {};

        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        for (UINT i = 1; i < 6; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[i].Descriptor.ShaderRegister = i - 1;
            params[i].Descriptor.RegisterSpace = 0;
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 6;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errBlob);
        if (FAILED(hr))
        {
            printf("SetupSortPrepare: 根签名序列化失败 (0x%08lX)\n%s\n", (unsigned long)hr,
                   errBlob ? (const char *)errBlob->GetBufferPointer() : "");
            prepareRootSig.Reset();
            return;
        }
        hr = ::CreateRootSignature(NativeDevice(dev->device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&prepareRootSig));
        if (FAILED(hr))
        {
            printf("SetupSortPrepare: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            prepareRootSig.Reset();
            return;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = prepareRootSig.Get();
        d.CS = {csPrepare->GetBufferPointer(), csPrepare->GetBufferSize()};
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        hr = NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoPrepareSort));
        if (FAILED(hr))
        {
            printf("SetupSortPrepare: CreateComputePipelineState 失败 (0x%08lX)"
                   "——shader 与根签名不匹配，PrepareSort 禁用（不会 Dispatch）\n",
                   (unsigned long)hr);
            psoPrepareSort.Reset();
            return;
        }
        printf("GaussianPass::SetupSortPrepare: OK（keyCapacity = %u）\n", keyCapacity);
    }

    // OneSweep owns independent scratch. Share the partition size with RendererSortConfig.hlsl.
    void SetupRadixSort(ID3DBlob *csInit, ID3DBlob *csGlobalHist, ID3DBlob *csScan, ID3DBlob *csDigitBinning,
                        ID3DBlob *csPrepareArgs)
    {
        sortInitCs = csInit;
        sortGlobalCs = csGlobalHist;
        sortScanCs = csScan;
        sortBinningCs = csDigitBinning;
        sortArgsCs = csPrepareArgs;
        radixSort.Setup(*dev, keyCapacity, csInit, csGlobalHist, csScan, csDigitBinning, csPrepareArgs);
    }

    void SetupGenerateKeys(ID3DBlob *csGenerateKeys)
    {
        if (!csGenerateKeys)
        {
            printf("SetupGenerateKeys: 没有 GenerateKeys 的 CS blob，跳过（④ 不启用）\n");
            return;
        }

        D3D12_ROOT_PARAMETER params[8] = {};

        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 5; // count, tiles, capacity, material depth scale and origin
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        for (UINT i = 1; i < 8; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[i].Descriptor.ShaderRegister = i - 1; // u0..u6
            params[i].Descriptor.RegisterSpace = 0;
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 8;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errBlob);
        if (FAILED(hr))
        {
            printf("SetupGenerateKeys: 根签名序列化失败 (0x%08lX)\n%s\n", (unsigned long)hr,
                   errBlob ? (const char *)errBlob->GetBufferPointer() : "");
            generateRootSig.Reset();
            return;
        }
        hr = ::CreateRootSignature(NativeDevice(dev->device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&generateRootSig));
        if (FAILED(hr))
        {
            printf("SetupGenerateKeys: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            generateRootSig.Reset();
            return;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = generateRootSig.Get();
        d.CS = {csGenerateKeys->GetBufferPointer(), csGenerateKeys->GetBufferSize()};
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        hr = NativeDevice(dev->device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&psoGenerateKeys));
        if (FAILED(hr))
        {
            printf("SetupGenerateKeys: CreateComputePipelineState 失败 (0x%08lX)"
                   "——shader 与根签名不匹配，④ 禁用（不会 ExecuteIndirect）\n",
                   (unsigned long)hr);
            psoGenerateKeys.Reset();
            return;
        }

        // bGenerateArgs contains a single 12-byte dispatch command.
        D3D12_INDIRECT_ARGUMENT_DESC arg = {};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

        D3D12_COMMAND_SIGNATURE_DESC desc = {};
        desc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        desc.NumArgumentDescs = 1;
        desc.pArgumentDescs = &arg;

        hr = dev->device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&generateCommandSig));
        if (FAILED(hr))
        {
            printf("SetupGenerateKeys: CreateCommandSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            generateCommandSig.Reset();
            return;
        }
        printf("GaussianPass::SetupGenerateKeys: OK（CommandSignature 12 字节 stride）\n");
    }

    void BindGenerateKeys(RenderContext &ctx, const GaussianCloud &cloud)
    {
        ID3D12GraphicsCommandList *cmd = ctx.cl;
        // Standard PLY projection rejects z <= 0.2. Use the full 16 bits inside the
        // visible depth range so small camera translations preserve layer order.
        float minZ = .2f;
        float maxZ = (std::max)(ctx.scene->cam.farZ, .21f);
        if (cloud.materialSurfels)
        {
            // Sort front-to-back across the surfel centers actually uploaded. On a
            // small object the scene far plane can be thousands of object widths away.
            DirectX::BoundingBox viewBounds;
            cloud.materialCenterBounds.Transform(viewBounds, ctx.view);
            minZ = (std::max)(.001f, viewBounds.Center.z - viewBounds.Extents.z);
            maxZ = (std::max)(minZ, viewBounds.Center.z + viewBounds.Extents.z);
        }
        const uint32_t depthBegin = std::bit_cast<uint32_t>(minZ);
        const uint32_t depthEnd = std::bit_cast<uint32_t>(maxZ);
        const float depthScale = 65535.f / float((std::max)(depthEnd - depthBegin, 1u));
        const uint32_t constants[] = {cloud.count, static_cast<uint32_t>(numTilesX), keyCapacity,
                                      std::bit_cast<uint32_t>(depthScale), depthBegin};
        cmd->SetComputeRootSignature(generateRootSig.Get());
        cmd->SetPipelineState(psoGenerateKeys.Get());
        cmd->SetComputeRoot32BitConstants(0, UINT(std::size(constants)), constants, 0);
        cmd->SetComputeRootUnorderedAccessView(1, bCumCovered->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(2, bTilesCovered->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(3, bRects->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(4, bDepths->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(5, bSortMeta->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(6, bSortKeys->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(7, bSortValues->GetGPUVirtualAddress());
    }

    void DispatchPrepareSortFrame(RenderContext &ctx, uint32_t count)
    {
        if (!prepareRootSig || !psoPrepareSort)
            return;

        ID3D12GraphicsCommandList *cmd = ctx.cl;

        const uint32_t constants[4] = {count, keyCapacity, static_cast<uint32_t>(numTiles), 0};

        cmd->SetComputeRootSignature(prepareRootSig.Get());
        cmd->SetPipelineState(psoPrepareSort.Get());
        cmd->SetComputeRoot32BitConstants(0, 4, constants, 0);

        cmd->SetComputeRootUnorderedAccessView(1, bCumCovered->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(2, bTilesCovered->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(3, bSortMeta->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(4, bGenerateArgs->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(5, bTileFindCmd->GetGPUVirtualAddress()); // u4

        cmd->Dispatch(1, 1, 1);

        // The scan barrier covers the input counts. Publish both metadata and indirect arguments after dispatch.
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = nullptr;
        cmd->ResourceBarrier(1, &barrier);
    }
};
