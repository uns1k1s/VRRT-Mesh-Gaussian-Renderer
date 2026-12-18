#ifndef VRRT_COMMON
#define VRRT_COMMON
#include "../camera_depth.hlsli"
#include "prepare_variant.hlsli"
cbuffer VrrtConstants : register(b6)
{
    uint2 Size, Tiles;
    uint FrameIndex, ResetHistory, MaxSamples, Budget;
    float2 DepthAB, PreviousDepthAB;
    float2 UnjitterMotion, Padding;
    uint NrdMotion, RingCount, Seed, StbnOffset;
    uint DebugView, ReplayComparable, VrrtConfidenceMode, HistorySource;
    uint TileBuckets, ActiveBudget;
    float TargetSpp;
    uint VrrtReserved;
    uint2 WorkOrigin, WorkExtent; // The full frame uses origin zero and extent Size.
    uint PathCapacity;
};
uint VrrtResetSequence()
{
    return FrameIndex;
}
// The water fill still considers every rate. Only these requested rates can
// occur in a tile: 1/16, 1/8, 1/4, 1/2 and integer rates 1..MaxSamples.
uint RequestedBucket(uint slot)
{
    return slot < 4 ? 64u - (16u >> slot) : 60u + slot;
}
uint FeasibleBudget(uint eligible)
{
    uint limit = min(Budget, eligible * MaxSamples);
    if (!ActiveBudget)
        return limit;
    // Round the exact product of an integer and the FP32 UI value. At 1440p
    // even a power-of-two fraction can lose its half bit in a float product.
    uint bits = asuint(TargetSpp), shift = 150u - (bits >> 23);
    if (shift >= 57u)
        return 0;
    uint m = (bits & 0x7fffffu) | 0x800000u;
    uint a = eligible & 65535u, b = eligible >> 16, c = m & 65535u, d = m >> 16;
    uint ac = a * c, cross = b * c + (ac >> 16);
    uint middle = (cross & 65535u) + a * d;
    uint lo = (middle << 16) | (ac & 65535u), hi = b * d + (cross >> 16) + (middle >> 16);
    uint whole, halfBit;
    if (shift < 32u)
    {
        whole = (hi << (32u - shift)) | (lo >> shift);
        halfBit = lo >> (shift - 1u);
    }
    else if (shift == 32u)
    {
        whole = hi;
        halfBit = lo >> 31;
    }
    else
    {
        whole = hi >> (shift - 32u);
        halfBit = hi >> (shift - 33u);
    }
    return min(limit, whole + (halfBit & 1u));
}
uint Ring(uint2 t)
{
    uint2 d = min(t, Tiles - 1 - t);
    return min(d.x, d.y);
}
float Rate(int b)
{
    return b >= 64 ? b - 63 : rcp(float(64 - b));
}
float LinearZ(float d, float2 ab)
{
    return ab.y / (d - ab.x);
}
uint MaterialClass(float4 mr, uint4 id)
{
    uint2 rm = (uint2)round(saturate(mr.gb) * 255);
    return rm.x | (rm.y << 8) | ((id.x == 0xffffffffu ? 1u : 0u) << 16);
}
#endif
