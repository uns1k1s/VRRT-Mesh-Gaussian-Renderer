Texture2D<uint> Request : register(t0);
StructuredBuffer<uint> Decision : register(t16);
ByteAddressBuffer Stbn : register(t19);
RWTexture2D<uint> Count : register(u0);
RWStructuredBuffer<uint> Counters : register(u17);
groupshared uint tileTotal;
#include "path_publish.hlsli"

[numthreads(32, VRRT_PUBLISH_HEIGHT, 1)]
void CSPublish(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane == 0)
        tileTotal = 0;
    GroupMemoryBarrierWithGroupSync();
#if VRRT_BATCH
    const uint2 p = WorkOrigin + id.xy;
    const uint packed = all(id.xy < WorkExtent) ? Request[p] : 255;
#else
    const uint2 p = id.xy;
    const uint packed = all(p < Size) ? Request[p] : 255;
#endif
    const uint b = packed & 255u;
    uint count = 0;
    if (b < 80)
    {
        float rate = Rate(b);
        uint mode = Decision[0];
        float cutoff = asfloat(Decision[1 + Ring(p / uint2(32, 16))]);
        rate = mode == 1 ? min(rate, cutoff) : mode == 2 ? max(rate, cutoff) : rate;

        // One STBN byte per pixel. Use separate random low bits inside each bin
        // so fractional rates below 1/256 still have support.
        uint address = (((FrameIndex + Seed + StbnOffset) & 63u) * 128 + (p.y & 127u)) * 128 + (p.x & 127u);
        uint value = (Stbn.Load(address & ~3u) >> ((address & 3u) * 8)) & 255u;
        uint h = (p.x + p.y * Size.x) ^ ((FrameIndex + Seed) * 0x9e3779b9u);
        h ^= h >> 16;
        h *= 0x7feb352du;
        h ^= h >> 15;
        float u = ((value << 16) + (h & 65535u)) * (1. / 16777216.);
        count = min(MaxSamples, uint(rate) + uint(u < frac(rate)));
    }
    PublishPaths(p, lane, count);
#if VRRT_BATCH
    if (any(id.xy >= WorkExtent))
        return;
#endif
    if (any(p >= Size))
        return;
    Count[p] = count;
}
