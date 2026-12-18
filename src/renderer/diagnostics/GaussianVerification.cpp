#include "../core/Renderer.h"
#include "../passes/GaussianPass.h"

// Opt-in validation only; no allocations or copies run in the default pipeline.
void GaussianPass::RecordVerificationCommands(RenderContext &ctx, const uint32_t (&cbSplat)[8])
{
    if (!imgCopyRecorded && imgReadback)
    {
        imgCopyRecorded = true;
        // Compare the unoccluded reference and shared kernels on the
        // auxiliary image. The production image keeps mesh occlusion.
        ctx.cl->SetComputeRootSignature(splatRootSig.Get());
        ctx.Native()->SetComputeRoot32BitConstants(0, 8, cbSplat, 0);
        ctx.cl->SetComputeRootDescriptorTable(1, ctx.srvSlots->Gpu(static_cast<UINT>(imgUav[1 - imgWriteIdx])));
        ID3D12Resource *inputs[] = {bTileRanges.Get(), bSortValues.Get(), bPos2d.Get(), bConics.Get(),
                                    bColors.Get()};
        for (UINT i = 0; i < 5; ++i)
            ctx.cl->SetComputeRootUnorderedAccessView(i + 2, inputs[i]->GetGPUVirtualAddress());
        ctx.cl->SetPipelineState(psoTileSplatter.Get());
        ctx.cl->Dispatch(static_cast<UINT>(numTilesX), static_cast<UINT>(numTilesY), 1);
        UavBarrierAll(ctx.cl);

        bImg[1 - imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = bImg[1 - imgWriteIdx]->res.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
        dstLoc.pResource = imgReadback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Footprint.Format = kImgFormat;
        dstLoc.PlacedFootprint.Footprint.Width = (UINT)screenWidth;
        dstLoc.PlacedFootprint.Footprint.Height = (UINT)screenHeight;
        dstLoc.PlacedFootprint.Footprint.Depth = 1;
        dstLoc.PlacedFootprint.Footprint.RowPitch = (UINT)(screenWidth * 16);
        ctx.cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        bImg[1 - imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        printf("[GaussianSplat] 已录制输出纹理读回（%s）\n",
               (kImgFormat == DXGI_FORMAT_R32G32B32A32_FLOAT) ? "RGBA32F" : "其它");

        // Replay the same sorted tile ranges to isolate the shared-memory path.
        if (psoTileSplatterShared && imgReadbackShared)
        {
            ctx.cl->SetComputeRootSignature(splatRootSig.Get());
            ctx.Native()->SetComputeRoot32BitConstants(0, 8, cbSplat, 0);
            ctx.cl->SetComputeRootDescriptorTable(1, ctx.srvSlots->Gpu((UINT)imgUav[1 - imgWriteIdx]));
            ctx.cl->SetComputeRootUnorderedAccessView(2, bTileRanges->GetGPUVirtualAddress());
            ctx.cl->SetComputeRootUnorderedAccessView(3, bSortValues->GetGPUVirtualAddress());
            ctx.cl->SetComputeRootUnorderedAccessView(4, bPos2d->GetGPUVirtualAddress());
            ctx.cl->SetComputeRootUnorderedAccessView(5, bConics->GetGPUVirtualAddress());
            ctx.cl->SetComputeRootUnorderedAccessView(6, bColors->GetGPUVirtualAddress());
            ctx.cl->SetPipelineState(psoTileSplatterShared.Get());
            ctx.cl->Dispatch((UINT)numTilesX, (UINT)numTilesY, 1);
            UavBarrierAll(ctx.cl);

            bImg[1 - imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION srcB = {};
            srcB.pResource = bImg[1 - imgWriteIdx]->res.Get();
            srcB.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcB.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dstB = {};
            dstB.pResource = imgReadbackShared.Get();
            dstB.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstB.PlacedFootprint.Footprint.Format = kImgFormat;
            dstB.PlacedFootprint.Footprint.Width = (UINT)screenWidth;
            dstB.PlacedFootprint.Footprint.Height = (UINT)screenHeight;
            dstB.PlacedFootprint.Footprint.Depth = 1;
            dstB.PlacedFootprint.Footprint.RowPitch = (UINT)(screenWidth * 16);
            ctx.cl->CopyTextureRegion(&dstB, 0, 0, 0, &srcB, nullptr);
            bImg[1 - imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            imgCopyRecordedShared = true;
            printf("[GaussianVerify] 已录制 groupshared 版本纹理读回\n");

            // The preceding copies preserve both outputs before this image is overwritten.
            if (psoTileSplatterSharedDepth && ctx.depth && ctx.depth->srv >= 0 && imgReadbackDepth)
            {
                // Graph declares depth as ALL_SHADER_RESOURCE.

                ctx.cl->SetComputeRootSignature(splatRootSig.Get());
                ctx.Native()->SetComputeRoot32BitConstants(0, 8, cbSplat, 0);
                uint32_t dcb[8] = {};
                const float eps = 0.001f;
                float overrideZ = 0.f;
                if (depthScenario == 1)
                    overrideZ = 1e30f;
                else if (depthScenario == 2)
                    overrideZ = 0.001f;
                dcb[0] = depthTestEnabled ? 1u : 0u;         // hasOpaqueMesh
                memcpy(&dcb[1], &eps, sizeof(float));        // depthEpsilon
                const float A = XMVectorGetZ(ctx.proj.r[2]); // f/(f-n)
                const float B = XMVectorGetZ(ctx.proj.r[3]); // -f*n/(f-n)
                splatA = A;
                splatB = B;
                memcpy(&dcb[2], &A, sizeof(float));
                memcpy(&dcb[3], &B, sizeof(float));
                memcpy(&dcb[4], &overrideZ, sizeof(float)); // meshDepthOverride
                ctx.Native()->SetComputeRoot32BitConstants(7, 8, dcb, 0);
                ctx.cl->SetComputeRootDescriptorTable(8, ctx.srvSlots->Gpu((UINT)ctx.depth->srv));
                ctx.cl->SetComputeRootUnorderedAccessView(9, bDepths->GetGPUVirtualAddress());

                ctx.cl->SetComputeRootDescriptorTable(1, ctx.srvSlots->Gpu((UINT)imgUav[imgWriteIdx]));
                ctx.cl->SetComputeRootUnorderedAccessView(2, bTileRanges->GetGPUVirtualAddress());
                ctx.cl->SetComputeRootUnorderedAccessView(3, bSortValues->GetGPUVirtualAddress());
                ctx.cl->SetComputeRootUnorderedAccessView(4, bPos2d->GetGPUVirtualAddress());
                ctx.cl->SetComputeRootUnorderedAccessView(5, bConics->GetGPUVirtualAddress());
                ctx.cl->SetComputeRootUnorderedAccessView(6, bColors->GetGPUVirtualAddress());

                ctx.cl->SetPipelineState(psoTileSplatterSharedDepth.Get());
                ctx.cl->Dispatch((UINT)numTilesX, (UINT)numTilesY, 1);
                UavBarrierAll(ctx.cl);

                bImg[imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION srcC = {};
                srcC.pResource = bImg[imgWriteIdx]->res.Get();
                srcC.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcC.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION dstC = {};
                dstC.pResource = imgReadbackDepth.Get();
                dstC.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dstC.PlacedFootprint.Footprint.Format = kImgFormat;
                dstC.PlacedFootprint.Footprint.Width = (UINT)screenWidth;
                dstC.PlacedFootprint.Footprint.Height = (UINT)screenHeight;
                dstC.PlacedFootprint.Footprint.Depth = 1;
                dstC.PlacedFootprint.Footprint.RowPitch = (UINT)(screenWidth * 16);
                ctx.cl->CopyTextureRegion(&dstC, 0, 0, 0, &srcC, nullptr);
                bImg[imgWriteIdx]->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                printf("[GaussianDepth] 已录制带 Mesh 遮挡版本读回（hasOpaqueMesh=%u, A=%.5f, B=%.5f）\n", dcb[0],
                       A, B);

                // CPU occlusion checks must use mesh depth from the same frame.
                if (!depthCopyRecorded && depthReadback)
                {
                    depthCopyRecorded = true;
                    ctx.depth->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION sD = {};
                    sD.pResource = ctx.depth->res.Get();
                    sD.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    sD.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION dD = {};
                    dD.pResource = depthReadback.Get();
                    dD.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    dD.PlacedFootprint.Footprint.Format = DXGI_FORMAT_D32_FLOAT;
                    dD.PlacedFootprint.Footprint.Width = (UINT)screenWidth;
                    dD.PlacedFootprint.Footprint.Height = (UINT)screenHeight;
                    dD.PlacedFootprint.Footprint.Depth = 1;
                    dD.PlacedFootprint.Footprint.RowPitch = (UINT)(screenWidth * 4);
                    ctx.cl->CopyTextureRegion(&dD, 0, 0, 0, &sD, nullptr);
                    ctx.depth->TransitionTo(ctx.cl, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
                    printf("[GaussianDepth] 已录制同帧 Mesh 深度读回（D32）\n");
                }
            }
        }
    }
}

void GaussianPass::ReadbackAndVerify()
{
    bool baseImageMapped = false;
    const uint32_t *meta = (const uint32_t *)MapSlot(CAP_SORTMETA);
    const uint32_t *sk = (const uint32_t *)MapSlot(CAP_SORTEDKEYS);
    const uint32_t *tr = (const uint32_t *)MapSlot(CAP_TILERANGES);

    if (!meta || !sk || !tr || meta[2] == 0)
    {
        printf("[GaussianTileRanges] 跳过（本帧未排序或缺数据）\n");
        for (int i = 0; i < CAP_COUNT; ++i)
            UnmapSlot((CaptureId)i);
        return;
    }
    verificationRan = true;
    const uint32_t K = meta[0];
    const uint32_t NT = (uint32_t)numTiles;

    // Ranges are half-open. Empty tiles retain (0, 0).
    std::vector<uint32_t> expStart(NT, 0), expEnd(NT, 0);
    int invalidTileIds = 0;
    for (uint32_t i = 0; i < K; ++i)
    {
        const uint32_t t = sk[i] >> 16;
        if (t >= NT)
        {
            invalidTileIds++;
            continue;
        }
        if (i == 0)
        {
            expStart[t] = 0;
        }
        else
        {
            const uint32_t pt = sk[i - 1] >> 16;
            if (t != pt)
            {
                if (pt < NT)
                    expEnd[pt] = i;
                expStart[t] = i;
            }
        }
        if (i == K - 1)
            expEnd[t] = K;
    }

    int rangeMismatch = 0;
    uint64_t sumLen = 0;
    for (uint32_t t = 0; t < NT; ++t)
    {
        if (tr[t * 2 + 0] != expStart[t] || tr[t * 2 + 1] != expEnd[t])
        {
            if (rangeMismatch < 3)
                printf("  [不符] tile %u: gpu=(%u,%u) exp=(%u,%u)\n", t, tr[t * 2 + 0], tr[t * 2 + 1], expStart[t],
                       expEnd[t]);
            rangeMismatch++;
        }
        const uint32_t s0 = tr[t * 2 + 0], e0 = tr[t * 2 + 1];
        sumLen += (e0 >= s0) ? (uint64_t)(e0 - s0) : 0;
    }

    printf("[GaussianTileRanges]\n");
    printf("numTiles           = %u\n", NT);
    printf("totalKeys          = %u\n", K);
    if (rangeMismatch || invalidTileIds)
        ++verificationFailures;
    printf("rangeMismatch      = %d\n", rangeMismatch);
    printf("invalidTileIds     = %d\n", invalidTileIds);
    printf("sum(end-start)     = %llu\n", (unsigned long long)sumLen);
    fflush(stdout);

    // Validate finite transmittance, transparent empty tiles and representative CPU samples.
    {
        const uint32_t *sv = (const uint32_t *)MapSlot(CAP_SORTEDVALS);
        const float *pos2d = (const float *)MapSlot(CAP_POS2D);
        const float *conics = (const float *)MapSlot(CAP_CONICS);
        const float *colors = (const float *)MapSlot(CAP_COLORS);
        const float *img = nullptr;
        D3D12_RANGE rr = {0, 0};
        if (imgReadback && SUCCEEDED(imgReadback->Map(0, &rr, (void **)&img)) && img && tr)
        {
            baseImageMapped = true;
            const UINT W = (UINT)screenWidth, H = (UINT)screenHeight;
            const UINT rowFloats = W * 4;

            int64_t nanCount = 0, tOutOfRange = 0;
            for (UINT y = 0; y < H; ++y)
            {
                const float *row = img + (size_t)y * rowFloats;
                for (UINT x = 0; x < W; ++x)
                {
                    const float *p = row + x * 4;
                    bool bad = false;
                    for (int c = 0; c < 4; ++c)
                        if (!(p[c] == p[c]))
                            bad = true; // NaN
                    if (bad)
                    {
                        nanCount++;
                        continue;
                    }
                    if (p[3] < 0.f || p[3] > 1.f)
                        tOutOfRange++;
                }
            }

            int64_t emptyTileBad = 0;
            for (UINT t = 0; t < (UINT)numTiles; ++t)
            {
                if (tr[t * 2 + 0] != tr[t * 2 + 1])
                    continue;
                const UINT tx = t % (UINT)numTilesX, ty = t / (UINT)numTilesX;
                for (UINT yy = 0; yy < 16; ++yy)
                {
                    for (UINT xx = 0; xx < 16; ++xx)
                    {
                        const UINT px_ = tx * 16 + xx, py_ = ty * 16 + yy;
                        if (px_ >= W || py_ >= H)
                            continue;
                        const float *p = img + (size_t)py_ * rowFloats + px_ * 4;
                        if (!(p[0] == 0.f && p[1] == 0.f && p[2] == 0.f && p[3] == 1.f))
                            emptyTileBad++;
                    }
                }
            }

            if (nanCount || tOutOfRange || emptyTileBad)
                ++verificationFailures;
            printf("[GaussianSplat]\n");
            printf("width              = %u\n", W);
            printf("height             = %u\n", H);
            printf("nanCount           = %lld\n", (long long)nanCount);
            printf("tOutOfRange        = %lld\n", (long long)tOutOfRange);
            printf("emptyTileBad       = %lld\n", (long long)emptyTileBad);

            if (sv && pos2d && conics && colors)
            {
                const UINT samplePx[4][2] = {{0, 0}, {640, 360}, {400, 200}, {1000, 600}};
                int okCount = 0;
                for (int s = 0; s < 4; ++s)
                {
                    const UINT px_ = samplePx[s][0], py_ = samplePx[s][1];
                    const UINT tileID = (py_ / 16) * (UINT)numTilesX + (px_ / 16);
                    const uint32_t sIdx = tr[tileID * 2 + 0], eIdx = tr[tileID * 2 + 1];
                    const float fx = (float)px_ + 0.5f, fy = (float)py_ + 0.5f;
                    float Cc[3] = {0.f, 0.f, 0.f}, Tc = 1.f;
                    for (uint32_t i = sIdx; i < eIdx; ++i)
                    {
                        const uint32_t gid = sv[i];
                        const float *p4 = pos2d + (size_t)gid * 4;
                        const float dx = fx - p4[0], dy = fy - p4[1];
                        const float *cc = conics + (size_t)gid * 4;
                        const float power = -0.5f * (cc[0] * dx * dx + 2.f * cc[1] * dx * dy + cc[2] * dy * dy);
                        if (power > 0.f)
                            continue;
                        const float *col = colors + (size_t)gid * 4;
                        const float alpha = fminf(0.99f, col[3] * expf(power));
                        if (alpha < (1.f / 255.f))
                            continue;
                        for (int c = 0; c < 3; ++c)
                            Cc[c] += Tc * alpha * col[c];
                        Tc *= (1.f - alpha);
                        if (Tc < 1e-4f)
                            break;
                    }
                    const float *g = img + (size_t)py_ * rowFloats + px_ * 4;
                    const float dC = fmaxf(fmaxf(fabsf(g[0] - Cc[0]), fabsf(g[1] - Cc[1])), fabsf(g[2] - Cc[2]));
                    const float dT = fabsf(g[3] - Tc);
                    if (dC < 1e-5f && dT < 1e-5f)
                        okCount++;
                    printf("  pixel(%u,%u) tile(%u,%u) range=[%u,%u): gpu=(%.6f,%.6f,%.6f,%.6f) "
                           "cpu=(%.6f,%.6f,%.6f,%.6f) dC=%.2e dT=%.2e %s\n",
                           px_, py_, px_ / 16, py_ / 16, sIdx, eIdx, g[0], g[1], g[2], g[3], Cc[0], Cc[1], Cc[2],
                           Tc, dC, dT, (dC < 1e-5f && dT < 1e-5f) ? "✓" : "<- 不一致");
                }
                if (okCount != 4)
                    ++verificationFailures;
                printf("cpuCompare         = %d/4 一致\n", okCount);
            }
            else
            {
                printf("cpuCompare         = 缺数据（pos2d/conics/colors 读回为空）\n");
            }
            // Keep the readback mapped for both image comparisons below.

            const float *img2 = nullptr;
            D3D12_RANGE r2 = {0, 0};
            if (imgReadbackShared && SUCCEEDED(imgReadbackShared->Map(0, &r2, (void **)&img2)) && img2)
            {
                const UINT WW = (UINT)screenWidth, HH = (UINT)screenHeight;
                const UINT rf = WW * 4;
                int64_t cmp = 0, colorMis = 0, transMis = 0, nan2 = 0, tBad2 = 0;
                float maxC = 0.f, maxT = 0.f;
                for (UINT y = 0; y < HH; ++y)
                {
                    for (UINT x = 0; x < WW; ++x)
                    {
                        const float *a = img + (size_t)y * rf + x * 4;
                        const float *b = img2 + (size_t)y * rf + x * 4;
                        bool nanB = false;
                        for (int c = 0; c < 4; ++c)
                            if (!(b[c] == b[c]))
                                nanB = true;
                        if (nanB)
                        {
                            nan2++;
                            continue;
                        }
                        if (b[3] < 0.f || b[3] > 1.f)
                            tBad2++;
                        float dc = 0.f;
                        for (int c = 0; c < 3; ++c)
                            dc = fmaxf(dc, fabsf(a[c] - b[c]));
                        const float dt = fabsf(a[3] - b[3]);
                        if (dc > maxC)
                            maxC = dc;
                        if (dt > maxT)
                            maxT = dt;
                        if (dc > 1e-5f)
                            colorMis++;
                        if (dt > 1e-5f)
                            transMis++;
                        cmp++;
                    }
                }

                // Exercise both partial and multi-batch tiles.
                int64_t emptyTiles = 0, longTiles = 0, partialTiles = 0;
                uint32_t maxLen = 0;
                for (UINT t = 0; t < (UINT)numTiles; ++t)
                {
                    const uint32_t a0 = tr[t * 2 + 0], a1 = tr[t * 2 + 1];
                    const uint32_t len = (a1 > a0) ? (a1 - a0) : 0;
                    if (len == 0)
                        emptyTiles++;
                    else
                    {
                        if (len > maxLen)
                            maxLen = len;
                        if (len > 32)
                            longTiles++;
                        if (len % 32 != 0)
                            partialTiles++;
                    }
                }

                printf("[GaussianSharedSplat]\n\n");
                printf("width               = %u\n", WW);
                printf("height              = %u\n\n", HH);
                printf("pixelsCompared      = %lld\n\n", (long long)cmp);
                printf("nanCount            = %lld\n", (long long)nan2);
                printf("tOutOfRange         = %lld\n\n", (long long)tBad2);
                printf("colorMismatch > 1e-5 = %lld\n", (long long)colorMis);
                printf("transMismatch > 1e-5 = %lld\n\n", (long long)transMis);
                printf("maxColorError       = %.3e\n", maxC);
                printf("maxTransError       = %.3e\n\n", maxT);
                if (colorMis || transMis || nan2 || tBad2)
                    ++verificationFailures;
                printf("[GaussianVerify] %s\n", (colorMis == 0 && transMis == 0) ? "PASS" : "FAIL");
                printf("  （边界：空 tile %lld 个；>32 Gaussian 的 tile %lld 个（最长 %u）；末尾不足 32 的 "
                       "tile %lld 个）\n",
                       (long long)emptyTiles, (long long)longTiles, maxLen, (long long)partialTiles);
                fflush(stdout);
                D3D12_RANGE w3 = {0, 0};
                imgReadbackShared->Unmap(0, &w3);
            }
            else
            {
                printf("[GaussianSharedSplat] 读回未就绪（imgReadbackShared Map 失败）\n");
            }

            const float *img3 = nullptr;
            D3D12_RANGE r3 = {0, 0};
            if (imgReadbackDepth && SUCCEEDED(imgReadbackDepth->Map(0, &r3, (void **)&img3)) && img3)
            {
                const UINT W3 = (UINT)screenWidth, H3 = (UINT)screenHeight;
                const UINT rf3 = W3 * 4;
                int64_t mism = 0, nan3 = 0, tBad3 = 0, expectBlackBad = 0;
                float maxErr3 = 0.f;
                for (UINT y = 0; y < H3; ++y)
                {
                    for (UINT x = 0; x < W3; ++x)
                    {
                        const float *a = img + (size_t)y * rf3 + x * 4;
                        const float *c = img3 + (size_t)y * rf3 + x * 4;
                        bool nanC = false;
                        for (int k = 0; k < 4; ++k)
                            if (!(c[k] == c[k]))
                                nanC = true;
                        if (nanC)
                        {
                            nan3++;
                            continue;
                        }
                        if (c[3] < 0.f || c[3] > 1.f)
                            tBad3++;
                        if (depthScenario == 2)
                        {
                            // All splats behind the mesh must leave zero radiance and unit transmittance.
                            if (!(c[0] == 0.f && c[1] == 0.f && c[2] == 0.f && c[3] == 1.f))
                                expectBlackBad++;
                        }
                        else
                        {
                            float e = 0.f;
                            for (int k = 0; k < 4; ++k)
                                e = fmaxf(e, fabsf(a[k] - c[k]));
                            if (e > maxErr3)
                                maxErr3 = e;
                            if (e > 1e-5f)
                                mism++;
                        }
                    }
                }
                printf("[GaussianDepthVerify]\n");
                printf("scenario            = %d（%s）\n", depthScenario,
                       depthScenario == 0 ? "真实 Mesh 深度"
                                          : (depthScenario == 1 ? "全部在 Mesh 前方" : "全部在 Mesh 后方"));
                printf("hasOpaqueMesh       = %d\n", depthTestEnabled ? 1 : 0);
                printf("nanCount            = %lld\n", (long long)nan3);
                printf("tOutOfRange         = %lld\n", (long long)tBad3);
                if (depthScenario == 2)
                    printf("expectBlackMismatch = %lld   （期望全屏 (0,0,0,1)）\n", (long long)expectBlackBad);
                else
                    printf("depthDifferenceFromUnoccluded = %lld   maxErr = %.3e（真实遮挡场景允许不同）\n",
                           (long long)mism, maxErr3);
                // Mixed visibility also needs the CPU reference and background checks below.

                int64_t blackBase = 0, blackC = 0, coveredByMesh = 0;
                for (UINT y = 0; y < H3; ++y)
                {
                    for (UINT x = 0; x < W3; ++x)
                    {
                        const float *a = img + (size_t)y * rf3 + x * 4;
                        const float *c = img3 + (size_t)y * rf3 + x * 4;
                        const bool ab = (a[0] == 0.f && a[1] == 0.f && a[2] == 0.f && a[3] == 1.f);
                        const bool cb = (c[0] == 0.f && c[1] == 0.f && c[2] == 0.f && c[3] == 1.f);
                        if (ab)
                            blackBase++;
                        if (cb)
                            blackC++;
                        if (!ab && cb)
                            coveredByMesh++;
                    }
                }
                printf("blackPixels(base)   = %lld\n", (long long)blackBase);
                printf("blackPixels(G1.6-C) = %lld\n", (long long)blackC);
                printf("coveredByMesh       = %lld   （原本可见 → 被遮挡的像素数）\n", (long long)coveredByMesh);
                printf("  （coveredByMesh 应≈Mesh 屏幕覆盖面积；≈全屏则遮挡过度）\n");
                fflush(stdout);

                {
                    const float *dtx = nullptr;
                    D3D12_RANGE rdd = {0, 0};
                    if (depthReadback && SUCCEEDED(depthReadback->Map(0, &rdd, (void **)&dtx)) && dtx)
                    {
                        const UINT sp[6][2] = {{0, 0}, {640, 360}, {400, 200}, {1000, 600}, {10, 10}, {1270, 710}};
                        printf("depthRaw:");
                        for (int s = 0; s < 6; ++s)
                            printf(" (%u,%u)=%.5f", sp[s][0], sp[s][1],
                                   dtx[(size_t)sp[s][1] * (size_t)screenWidth + sp[s][0]]);
                        printf("\n");
                        int64_t covered = 0;
                        float dmin = 1e30f, dmax = -1e30f;
                        for (UINT y = 0; y < H3; ++y)
                        {
                            for (UINT x = 0; x < W3; ++x)
                            {
                                const float v = dtx[(size_t)y * (size_t)screenWidth + x];
                                if (v < 1.0f)
                                    covered++;
                                if (v < dmin)
                                    dmin = v;
                                if (v > dmax)
                                    dmax = v;
                            }
                        }
                        printf("depthCoveredPixels  = %lld  （ndc<1 的像素数；应≈Mesh 屏幕覆盖）\n",
                               (long long)covered);
                        printf("depthRange          = [%.6f, %.6f]\n", dmin, dmax);

                        int cpuOk = 0;
                        int64_t bgOccluded = 0;
                        const uint32_t *svC = (const uint32_t *)MapSlot(CAP_SORTEDVALS);
                        const float *gDep = (const float *)MapSlot(CAP_DEPTH);
                        if (svC && gDep && pos2d && conics && colors)
                        {
                            const uint32_t sp4[4][2] = {{0, 0}, {640, 360}, {400, 200}, {1000, 600}};
                            int ok = 0;
                            const float eps = 0.001f;
                            for (int s = 0; s < 4; ++s)
                            {
                                const UINT px_ = sp4[s][0], py_ = sp4[s][1];
                                const UINT tileID = (py_ / 16) * (UINT)numTilesX + (px_ / 16);
                                const uint32_t sIdx = tr[tileID * 2 + 0], eIdx = tr[tileID * 2 + 1];
                                const float ndc = dtx[(size_t)py_ * (size_t)screenWidth + px_];
                                float meshZ = 1e30f;
                                if (ndc < 1.0f)
                                {
                                    const float denom = ndc - splatA;
                                    if (fabsf(denom) > 1e-8f)
                                    {
                                        const float z = splatB / denom;
                                        if (z > 0.f)
                                            meshZ = z;
                                    }
                                }
                                const float fx = (float)px_ + 0.5f, fy = (float)py_ + 0.5f;
                                float Cc[3] = {0.f, 0.f, 0.f}, Tc = 1.f;
                                int skipped = 0;
                                for (uint32_t i = sIdx; i < eIdx; ++i)
                                {
                                    const uint32_t gid = svC[i];
                                    if (-gDep[gid] > meshZ + eps)
                                    {
                                        skipped++;
                                        continue;
                                    }
                                    const float *p4 = pos2d + (size_t)gid * 4;
                                    const float dx = fx - p4[0], dy = fy - p4[1];
                                    const float *cc = conics + (size_t)gid * 4;
                                    const float power =
                                        -0.5f * (cc[0] * dx * dx + 2.f * cc[1] * dx * dy + cc[2] * dy * dy);
                                    if (power > 0.f)
                                        continue;
                                    const float *col = colors + (size_t)gid * 4;
                                    const float alpha = fminf(0.99f, col[3] * expf(power));
                                    if (alpha < (1.f / 255.f))
                                        continue;
                                    for (int c = 0; c < 3; ++c)
                                        Cc[c] += Tc * alpha * col[c];
                                    Tc *= (1.f - alpha);
                                    if (Tc < 1e-4f)
                                        break;
                                }
                                const float *g3 = img3 + (size_t)py_ * rf3 + px_ * 4;
                                float err = 0.f;
                                for (int c = 0; c < 3; ++c)
                                    err = fmaxf(err, fabsf(g3[c] - Cc[c]));
                                err = fmaxf(err, fabsf(g3[3] - Tc));
                                if (err < 1e-4f)
                                    ok++;
                                printf("  C-ref pixel(%u,%u) meshZ=%.4f skip=%d: gpu=(%.5f,%.5f,%.5f,%.5f) "
                                       "cpu=(%.5f,%.5f,%.5f,%.5f) err=%.2e %s\n",
                                       px_, py_, meshZ, skipped, g3[0], g3[1], g3[2], g3[3], Cc[0], Cc[1], Cc[2],
                                       Tc, err, (err < 1e-4f) ? "✓" : "<- 不一致");
                            }
                            printf("cpuCompareDepth     = %d/4 一致\n", ok);
                            cpuOk = ok;
                        }
                        else
                        {
                            printf("cpuCompareDepth     = 缺数据\n");
                        }

                        // A background sample has no mesh that could block a previously visible splat.
                        for (UINT y = 0; y < H3; ++y)
                        {
                            for (UINT x = 0; x < W3; ++x)
                            {
                                if (dtx[(size_t)y * (size_t)screenWidth + x] < 1.0f)
                                    continue;
                                const float *c = img3 + (size_t)y * rf3 + x * 4;
                                const float *base = img + (size_t)y * rf3 + x * 4;
                                const bool baseVisible =
                                    base[0] != 0 || base[1] != 0 || base[2] != 0 || base[3] != 1;
                                if (baseVisible && c[0] == 0.f && c[1] == 0.f && c[2] == 0.f && c[3] == 1.f)
                                    bgOccluded++;
                            }
                        }
                        printf("bgOccluded          = %lld  （背景像素被误遮挡，应为 0）\n", (long long)bgOccluded);

                        // Find a ray with splats on both sides of a mesh hit.
                        if (svC && gDep && pos2d && conics && colors)
                        {
                            const float epsM = 0.001f;
                            int bestPx = -1, bestPy = -1, bestFront = 0, bestBehind = 0;
                            for (UINT sy = 0; sy < H3 && bestPx < 0; sy += 8)
                            {
                                for (UINT sx = 0; sx < W3; sx += 8)
                                {
                                    if (dtx[(size_t)sy * (size_t)screenWidth + sx] >= 1.0f)
                                        continue;
                                    const float *c0 = img3 + (size_t)sy * rf3 + sx * 4;
                                    if (c0[0] == 0.f && c0[1] == 0.f && c0[2] == 0.f && c0[3] == 1.f)
                                        continue;
                                    const UINT tID = (sy / 16) * (UINT)numTilesX + (sx / 16);
                                    const uint32_t sI = tr[tID * 2 + 0], eI = tr[tID * 2 + 1];
                                    const float ndcM = dtx[(size_t)sy * (size_t)screenWidth + sx];
                                    float mZ = 1e30f;
                                    {
                                        const float dn = ndcM - splatA;
                                        if (fabsf(dn) > 1e-8f)
                                        {
                                            const float z = splatB / dn;
                                            if (z > 0.f)
                                                mZ = z;
                                        }
                                    }
                                    int front = 0, behind = 0;
                                    for (uint32_t i = sI; i < eI; ++i)
                                    {
                                        if (-gDep[svC[i]] > mZ + epsM)
                                            behind++;
                                        else
                                            front++;
                                    }
                                    if (front > 0 && behind > 0)
                                    {
                                        bestPx = (int)sx;
                                        bestPy = (int)sy;
                                        bestFront = front;
                                        bestBehind = behind;
                                        break;
                                    }
                                }
                            }
                            printf("[Depth Mixed Test]\n");
                            if (bestPx >= 0)
                            {
                                const UINT tID = (bestPy / 16) * (UINT)numTilesX + (bestPx / 16);
                                const uint32_t sI = tr[tID * 2 + 0], eI = tr[tID * 2 + 1];
                                const float ndcM = dtx[(size_t)bestPy * (size_t)screenWidth + bestPx];
                                float mZ = 1e30f;
                                {
                                    const float dn = ndcM - splatA;
                                    if (fabsf(dn) > 1e-8f)
                                    {
                                        const float z = splatB / dn;
                                        if (z > 0.f)
                                            mZ = z;
                                    }
                                }
                                const float fx = (float)bestPx + 0.5f, fy = (float)bestPy + 0.5f;
                                float Cc[3] = {0.f, 0.f, 0.f}, Tc = 1.f;
                                for (uint32_t i = sI; i < eI; ++i)
                                {
                                    const uint32_t gid = svC[i];
                                    if (-gDep[gid] > mZ + epsM)
                                        continue;
                                    const float *p4 = pos2d + (size_t)gid * 4;
                                    const float dx = fx - p4[0], dy = fy - p4[1];
                                    const float *cc = conics + (size_t)gid * 4;
                                    const float pw =
                                        -0.5f * (cc[0] * dx * dx + 2.f * cc[1] * dx * dy + cc[2] * dy * dy);
                                    if (pw > 0.f)
                                        continue;
                                    const float *col = colors + (size_t)gid * 4;
                                    const float al = fminf(0.99f, col[3] * expf(pw));
                                    if (al < (1.f / 255.f))
                                        continue;
                                    for (int c = 0; c < 3; ++c)
                                        Cc[c] += Tc * al * col[c];
                                    Tc *= (1.f - al);
                                    if (Tc < 1e-4f)
                                        break;
                                }
                                const float *g3m = img3 + (size_t)bestPy * rf3 + bestPx * 4;
                                float errM = 0.f;
                                for (int c = 0; c < 3; ++c)
                                    errM = fmaxf(errM, fabsf(g3m[c] - Cc[c]));
                                errM = fmaxf(errM, fabsf(g3m[3] - Tc));
                                printf("meshCovered         = 1\n");
                                printf("pixel               = (%d,%d) meshZ=%.4f\n", bestPx, bestPy, mZ);
                                printf("gaussianFrontCount  = %d\n", bestFront);
                                printf("gaussianBehindCount = %d\n", bestBehind);
                                printf("cpuGpuError         = %.3e\n", errM);
                                printf("  gpu=(%.5f,%.5f,%.5f,%.5f) cpu=(%.5f,%.5f,%.5f,%.5f)\n", g3m[0], g3m[1],
                                       g3m[2], g3m[3], Cc[0], Cc[1], Cc[2], Tc);
                            }
                            else
                            {
                                printf("meshCovered         = 0（没找到前后交织的像素）\n");
                                printf("gaussianFrontCount  = 0\n");
                                printf("gaussianBehindCount = 0\n");
                                printf("cpuGpuError         = n/a\n");
                            }
                            fflush(stdout);
                        }

                        bool pass = (nan3 == 0 && tBad3 == 0);
                        // Only pixels covered by geometry can become fully occluded.
                        const bool invariantOk = (coveredByMesh <= covered);
                        if (depthScenario == 0)
                            pass = pass && (cpuOk == 4) && (bgOccluded == 0) && invariantOk;
                        else if (depthScenario == 2)
                            pass = pass && (expectBlackBad == 0);
                        else
                            pass = pass && (mism == 0);
                        if (!pass)
                            ++verificationFailures;
                        printf("[GaussianDepth] %s（nan=%lld, tBad=%lld, cpuRef=%d/4, bgOccluded=%lld, "
                               "covered=%lld）\n",
                               pass ? "PASS" : "FAIL", (long long)nan3, (long long)tBad3, cpuOk,
                               (long long)bgOccluded, (long long)coveredByMesh);
                        printf("  invariant: occludedVisiblePixels(%lld) <= depthCovered(%lld) → %s（差 %lld "
                               "= 有 Mesh 但仍被前方 Gaussian 覆盖）\n",
                               (long long)coveredByMesh, (long long)covered, invariantOk ? "✓" : "**FAIL**",
                               (long long)(covered - coveredByMesh));
                        fflush(stdout);
                        fflush(stdout);
                        D3D12_RANGE wd = {0, 0};
                        depthReadback->Unmap(0, &wd);
                    }
                    else
                    {
                        ++verificationFailures;
                        printf("depthRaw            = Map 失败\n");
                    }
                }
                if (depthScenario == 0 && mism > 0)
                    printf("  （scenario=0 时与 ⑦-B 不同是**预期**的：遮挡生效；验收同时检查 nan/T、CPU "
                           "reference、背景和覆盖 invariant）\n");
                fflush(stdout);
                D3D12_RANGE w4 = {0, 0};
                imgReadbackDepth->Unmap(0, &w4);
            }
            else
            {
                ++verificationFailures;
                printf("[GaussianDepthVerify] 读回未就绪（imgReadbackDepth Map 失败）\n");
            }
        }
        else
        {
            ++verificationFailures;
            printf("[GaussianSplat] 读回未就绪（imgReadback Map 失败或缺数据）\n");
        }
        fflush(stdout);
    }

    for (int i = 0; i < CAP_COUNT; ++i)
        UnmapSlot((CaptureId)i);
    if (baseImageMapped)
    {
        D3D12_RANGE noWrite = {0, 0};
        imgReadback->Unmap(0, &noWrite);
    }
}
