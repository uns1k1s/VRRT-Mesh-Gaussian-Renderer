// Words [0,1] contain total and dispatch stride after argument generation.
// [2,2+pixels) holds per-pixel offsets, followed by the contiguous tasks.
RWStructuredBuffer<uint> Mapping : register(u18);
groupshared uint groupBase;
#ifdef VRRT_ST2
RWStructuredBuffer<uint2> publishTiles : register(u21);
#endif
#include "prepare_variant.hlsli"
#if VRRT_PUBLISH_RAY_INPUTS
#if VRRT_PSR
#include "psr_layout.hlsli"
#endif
#endif
// One packed interval end and source index per input lane. Wave spans follow
// reservation order even when the hardware waves reach their atomic out of order.
groupshared uint waveEnds[VRRT_PUBLISH_THREADS / 4];
groupshared uint laneIntervals[VRRT_PUBLISH_THREADS];
#if VRRT_PUBLISH_RAY_INPUTS
#include "shared_inputs.hlsli"
#endif

#if VRRT_PSR
groupshared uint psrFlags[VRRT_PUBLISH_THREADS];
#endif
void PublishPaths(uint2 p, uint lane, uint count)
{
#if VRRT_PSR
    const bool candidate = all(p < Size) && PsrRasterPlane(RtgiMaterial.Load(int3(p, 0)));
    const bool guide = candidate && count == 0;
    psrFlags[lane] = (candidate ? PsrCandidate : 0) | (guide ? PsrGuideOnly : 0);
    count += uint(guide);
#endif
    uint prefix = WavePrefixSum(count);
    uint waveSize = WaveActiveSum(count), waveBase = 0;
    const uint width = WaveGetLaneCount();
    uint reservation = 0;
    // Low 16 bits count paths (at most 8192). The high half numbers active waves.
    if (WaveIsFirstLane() && waveSize)
        InterlockedAdd(tileTotal, waveSize | 65536u, reservation);
    reservation = WaveReadLaneFirst(reservation);
    waveBase = reservation & 65535u;
    const uint span = reservation >> 16;
    if (waveSize)
    {
        laneIntervals[span * width + WaveGetLaneIndex()] = ((waveBase + prefix + count) << 9) | lane;
        if (WaveIsFirstLane())
        {
            waveEnds[span] = waveBase + waveSize;
        }
    }
#if VRRT_PUBLISH_RAY_INPUTS
    if (count != 0)
    {
#if VRRT_PSR
        // The fallback estimator keeps the original ordinal, RNG and packed direction.
        if (!guide)
#endif
        {
            VrrtPixelSamplingInputs input;
            input.probability = PrimaryPreparePixel(p, input);
            VrrtStorePixelSamplingInputs(lane, input);
        }
    }
#endif
    GroupMemoryBarrierWithGroupSync();
    const uint groupPaths = tileTotal & 65535u;
    if (lane == 0 && groupPaths)
    {
#if VRRT_BATCH
        InterlockedAdd(Mapping[0], groupPaths, groupBase);
        InterlockedAdd(Counters[2], groupPaths);
#else
        InterlockedAdd(Counters[2], groupPaths, groupBase);
#endif
    }
    GroupMemoryBarrierWithGroupSync();
#ifdef VRRT_ST2
    // Non-batch only. Lane zero is the top-left pixel even on edge tiles.
    if (!lane)
    {
        uint tile = (p.y / 8) * ((Size.x + 31) / 32) + p.x / 32;
        if (groupPaths)
            publishTiles[tile] = uint2(groupBase, groupPaths);
        else
            publishTiles[tile] = uint2(0, 0);
    }
#endif
    uint offset = groupBase + waveBase + prefix;
    uint pixel = p.y * Size.x + p.x;
    uint localPixel = pixel, pixels = Size.x * Size.y;
#if VRRT_BATCH
    uint2 local = p - WorkOrigin;
    localPixel = local.y * WorkExtent.x + local.x;
    pixels = WorkExtent.x * WorkExtent.y;
#endif
    if (count)
        Mapping[2 + localPixel] = offset;
    const uint2 tileOrigin = p - uint2(lane & 31u, lane >> 5);
    const uint spans = tileTotal >> 16;
    // All barriers are complete, including for all-zero lanes and partial tiles.
    // Search the published wave spans, then the ordered lanes in that span.
    for (uint order = lane; order < groupPaths; order += VRRT_PUBLISH_THREADS)
    {
        uint lo = 0, hi = spans;
        while (lo < hi)
        {
            const uint mid = (lo + hi) >> 1;
            if (waveEnds[mid] <= order)
                lo = mid + 1;
            else
                hi = mid;
        }
        const uint ownerSpan = lo;
        const uint spanBegin = ownerSpan * width;
        uint sourceLane = 0;
        for (uint step = width >> 1; step; step >>= 1)
            if ((laneIntervals[spanBegin + sourceLane + step - 1] >> 9) <= order)
                sourceLane += step;
        const uint packed = laneIntervals[spanBegin + sourceLane];
        const uint source = packed & 511u;
        uint start = ownerSpan ? waveEnds[ownerSpan - 1] : 0;
        if (sourceLane)
            start = laneIntervals[spanBegin + sourceLane - 1] >> 9;
        const uint ordinal = order - start;
        const uint2 sourcePixel = tileOrigin + uint2(source & 31u, source >> 5);
        const uint slot = groupBase + order;
        Mapping[2 + pixels + slot] = (sourcePixel.y * Size.x + sourcePixel.x) | (ordinal << 28);
#if VRRT_PUBLISH_RAY_INPUTS
#if VRRT_PSR
        const uint flags = psrFlags[source];
        bool prepared = false;
        if (!(flags & PsrGuideOnly))
            prepared = VrrtPrepareSharedPath(sourcePixel, ordinal, slot, VrrtReadPixelSamplingInputs(source));
        else
            PreparedRayPlanes[slot] = 0;
        if (flags & PsrCandidate)
        {
            const float2 uv = (sourcePixel + .5) / RtgiTexSize;
            const float4 h =
                mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), RtgiDepth[sourcePixel], 1));
            const float3 ng = DecodeRasterNg(RtgiNormal[sourcePixel]);
            const uint direction = EncodeVrrtDirection(reflect(normalize(h.xyz / h.w - RtgiCameraPos.xyz), ng));
            const uint bin = ((direction >> 30) << 2) | ((direction >> 14) & 3);
            PreparedRayPlanes[slot].y |= flags | (bin << 8);
        }
#else
        VrrtPixelSamplingInputs input = VrrtReadPixelSamplingInputs(source);
        const bool prepared = VrrtPrepareSharedPath(sourcePixel, ordinal, slot, input);
#endif
#endif
    }
}
