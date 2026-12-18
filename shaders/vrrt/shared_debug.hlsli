#include "common.hlsli"

#include "gbuffer_normal.hlsli"
Texture2D<uint> Request : register(t0);
Texture2D<uint> Count : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<uint> Lobes : register(t4);
Texture2D<float4> Diffuse : register(t5);
Texture2D<float4> Specular : register(t6);
#if VRRT_GBUFFER_PRIMARY
Texture2D<float4> DebugMaterial : register(t7);
#else
Texture2D<uint4> Surface : register(t7);
#endif
Texture2D<float4> SharedGradient : register(t8);
Texture2D<float4> NrdConfidence : register(t9);
Texture2D<uint> DebugOwner : register(t10);
StructuredBuffer<uint> Counters : register(t16);
RWTexture2D<float4> Result : register(u0);
#include "shared_gradient.hlsli"
#include "../gradient_heatmap.hlsli"
#include "spp_debug.hlsli"
[numthreads(8, 8, 1)]
void CSDebug(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= Size))
        return;
    uint bits = Request[p], bucket = bits & 255u;
    float3 color = 0;
    switch (DebugView)
    {
    case 1:
        color = .012;
        break; // No measured raw signal on this frame.
    case 2:
    {
        float2 g = ReceiverGradient(p, Motion[p], LinearZ(Depth[p], DepthAB));
        color = g.y > 0 ? GradientHeat(g.x) : .012;
        break;
    }
    case 4:
        color = countbits((bits >> 8) & 15) / 4.;
        break;
    case 5:
        color = float3(bucket != 255 && !(bits & 4096u), 0, 0);
        break;
    case 6:
    {
        uint2 size;
        NrdConfidence.GetDimensions(size.x, size.y);
        color = VrrtConfidenceMode ? NrdConfidence[min(uint2((p + .5) * size / Size), size - 1)].r : .012;
        break;
    }
    case 10:
        color = RequestedSppColor(bucket);
        break;
    case 11:
        color = CameraSurfaceValid(Depth[p], DebugOwner[p]) ? AllocatedSppColor(Count[p]) : 0;
        break;
    case 12:
        color = GradientHeat(float(Ring(p / uint2(32, 16))) / max(1u, RingCount - 1));
        break;
    case 13:
    {
        uint n = Lobes[p];
        color = float3((n & 255u) != 0, (n >> 8) != 0, 0);
        break;
    }
    case 14:
        color = float3(log2(1 + Diffuse[p].w), log2(1 + Specular[p].w), 0) / 10;
        break;
#if VRRT_GBUFFER_PRIMARY
    case 15:
        color = bucket == 255                                                    ? 0
                : RasterSurfaceType(DebugMaterial[p]) == RASTER_SURFACE_GAUSSIAN ? float3(.85, .2, .7)
                                                                                 : float3(.15, .6, .85);
        break;
#else
    case 15:
        color = bucket == 255 ? 0 : Surface[p].x == 0xffffffffu ? float3(.85, .2, .7) : float3(.15, .6, .85);
        break;
#endif
    case 17:
        color = Counters[3] ? float3(1, 0, 0) : GradientHeat(Counters[2] / max(float(Counters[1]), 1.));
        break;
    case 18:
        color = (bits & 8192u) != 0 ? float3(0, 1, 0) : 0;
        break;
    case 19:
        if (bucket != 255 && (bits & 32768u))
            color = float3(1, .55, .1);
        break;
    case 20:
        if (bucket != 255)
            color = float3(Counters[17] != 0, saturate(Counters[16] / 80.), bucket + 1 == Counters[16]);
        break;
    }
    Result[p] = float4(color, 1);
}
