// One reflector per dispatch. RGB stores coverage-weighted incident radiance, A stores coverage.
// Do not reject P1 depth, primitive or color discontinuities inside the reflected image.
Texture2D<float4> Source : register(t0);
Texture2D<float4> Guide : register(t1);
#if MIRROR_ISOLATE || PSR_MIXED
#include "raster_identity.hlsli"
Texture2D<uint> Identity : register(t2);
#endif
#if PSR_MIXED
Texture2D<float4> Diffuse : register(t3);
#endif
RWTexture2D<float4> Output : register(u0);
RWTexture2D<float4> Physical : register(u1);
SamplerState LinearClamp : register(s0);
cbuffer Region : register(b0)
{
    uint2 Lo, Hi, Extent;
    uint Owner;
};

float Radius(uint2 p)
{
#if MIRROR_ISOLATE
    if (RasterOwner(Identity[p]) != Owner)
        return -1;
#endif
    return -2 - Guide[p].a;
}

[numthreads(8, 8, 1)]
void Down(uint2 tid : SV_DispatchThreadID)
{
    uint2 cell = Lo + tid;
    if (any(cell >= Hi))
        return;
    float4 sum = 0;
    [unroll] for (uint y = 0; y < MIRROR_GRID; y++)[unroll] for (uint x = 0; x < MIRROR_GRID; x++)
    {
        uint2 p = cell * MIRROR_GRID + uint2(x, y);
        if (all(p < Extent))
        {
#if MIRROR_ISOLATE
            if (RasterOwner(Identity[p]) != Owner)
                continue;
#endif
            float4 s = Source[p];
            if (s.w <= -2)
                sum += float4(s.xyz, 1);
        }
    }
    Output[cell] = sum / (MIRROR_GRID * MIRROR_GRID);
}

void FilterAxis(uint2 cell, int2 axis)
{
    if (any(cell >= Hi))
        return;
    float4 center = Source[cell];
    uint2 p = min(cell * MIRROR_GRID + MIRROR_GRID / 2, Extent - 1);
    float r = Radius(p);
    // A partially covered cell may have its center outside the face.
    if (r < 0 && center.a > 0)
    {
        [loop] for (uint i = 0; i < MIRROR_GRID * MIRROR_GRID && r < 0; i++)
        {
            uint2 q = cell * MIRROR_GRID + uint2(i % MIRROR_GRID, i / MIRROR_GRID);
            if (all(q < Extent))
                r = Radius(q);
        }
    }
    float step = MIRROR_GRID / max(r, 1);
    float4 sum = center;
    float weight = 1;
    int reach = int(r / MIRROR_GRID);
    [loop] for (int k = 1; k <= reach; k++)
    {
        float t = k * step;
        float w = exp2(-6.4921277 * t * t);
        int2 a = int2(cell) - axis * k, b = int2(cell) + axis * k;
        if (all(a >= int2(Lo)))
            sum += Source[a] * w;
        if (all(b < int2(Hi)))
            sum += Source[b] * w;
        weight += 2 * w;
    }
    Output[cell] = sum / weight;
}

[numthreads(8, 8, 1)]
void Horizontal(uint2 tid : SV_DispatchThreadID)
{ FilterAxis(Lo + tid, int2(1, 0)); }

[numthreads(8, 8, 1)]
void Vertical(uint2 tid : SV_DispatchThreadID)
{
    FilterAxis(Lo + tid, int2(0, 1));
}

#if PSR_MIXED
// A rejected P1 can leave a lone GGX pixel with no diffuse trials. Use only
// resolved P0 samples on this reflector. Do not credit borrowed samples to history.
float3 RepairDiffuse(uint2 p, float3 fallback)
{
    float4 sum = 0;
    [loop] for (int r = 1; r <= 3; ++r)
    {
        const int2 offsets[4] = {int2(-r, 0), int2(r, 0), int2(0, -r), int2(0, r)};
        [unroll] for (int i = 0; i < 4; ++i)
        {
            int2 q = int2(p) + offsets[i];
            if (any(q < 0) || any(q >= int2(Extent)))
                continue;
            float4 d = Diffuse[q];
            if (d.a < 0 && RasterOwner(Identity[q]) == Owner)
                sum += float4(d.rgb, 1);
        }
        if (sum.a >= 2)
            break;
    }
    return sum.a > 0 ? sum.rgb / sum.a : fallback;
}
#endif

[numthreads(8, 8, 1)]
void Reconstruct(uint2 tid : SV_DispatchThreadID)
{
    uint2 p = Lo * MIRROR_GRID + tid;
    if (any(p >= min(Hi * MIRROR_GRID, Extent)))
        return;
#if MIRROR_ISOLATE
    if (RasterOwner(Identity[p]) != Owner)
        return;
#endif
    float4 raw = Output[p];
    if (raw.a > -1.5)
        return;
    float2 coord = clamp((p + .5) / MIRROR_GRID, Lo + .5, Hi - .5);
    uint2 dims = (Extent + MIRROR_GRID - 1) / MIRROR_GRID;
    float4 s = Source.SampleLevel(LinearClamp, coord / dims, 0);
    float3 incoming = raw.rgb;
    if (s.a > 1e-5)
        incoming = lerp(raw.rgb, s.rgb / s.a, saturate((-raw.a - 2) / MIRROR_GRID));
    float4 spec = Physical[p];
    float3 color = spec.rgb * incoming;
    bool destination = raw.a == -1.5;
    if (destination)
        color = spec.rgb * s.rgb / max(s.a, 1.e-5);
#if MIRROR_DIRECT
    color += Guide[p].rgb;
#endif
    if (destination)
        color = lerp(raw.rgb, color, smoothstep(.70, .94, s.a));
    color = clamp(color, 0, 65504);
    Physical[p] = float4(color, spec.a);
#if PSR_MIXED
    float3 diffuse = Diffuse[p].rgb;
    if (destination)
        diffuse = RepairDiffuse(p, diffuse);
    color = min(color + diffuse, 65504);
#endif
    Output[p] = float4(color, 1);
}
