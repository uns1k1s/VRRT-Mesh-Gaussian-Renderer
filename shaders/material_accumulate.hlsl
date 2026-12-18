// MaterialRefGS primary visibility. Sorted tile lists are produced by GaussianPass.
#include "material_surfel_filter.hlsli"
static const uint kBatch = 64;
#include "camera_depth.hlsli"

StructuredBuffer<uint> tiles : register(t0);
StructuredBuffer<uint> sorted : register(t1);
StructuredBuffer<float4> centers : register(t2); // xyz, metallic
StructuredBuffer<float4> colors : register(t3);  // linear albedo, roughness
StructuredBuffer<float> axes : register(t4);     // two padded reciprocal tangent axes
StructuredBuffer<float> opacities : register(t5);
StructuredBuffer<float4> projected : register(t6);
cbuffer Camera : register(b0)
{
    float4x4 inverseViewProjection, viewProjection, previousViewProjection;
    float4 eye;
    uint2 extent;
    uint tileColumns;
    uint objectId;
};
RWTexture2D<float4> baseRoughOut : register(u0);
RWTexture2D<float4> normalMetalOut : register(u1);
RWTexture2D<uint2> depthCoverageOut : register(u2);
RWTexture2D<uint> ownerOut : register(u3);
groupshared float preparedRadius[kBatch];
struct TileSurfel
{
    float4 inverseU, inverseV; // xyz inverse tangent, w dot(tangent,center-eye)
    float4 plane;              // camera-facing normal, plane numerator
    float4 projectedOpacityZ;
    float4 albedoRoughness;
    float metallic;
    uint owner;
};
groupshared TileSurfel batch[kBatch];
groupshared uint votes[2];
groupshared uint footprints[kBatch];
groupshared float3 shadingNormals[kBatch];
float3 DecodeNormal(uint value)
{
    uint bits = value - 1;
    float2 xy = float2(bits & 2047, bits >> 11) * (2.0 / 2047) - 1;
    float z = 1 - abs(xy.x) - abs(xy.y);
    xy -= float2(xy.x >= 0 ? 1 : -1, xy.y >= 0 ? 1 : -1) * max(-z, 0);
    return normalize(float3(xy, z));
}

struct SurfelPixel
{
    uint2 coord;
    float2 xy;
    float3 ray;
    uint footprint;
    float transmittance, depthSum, metal;
    float4 baseRough;
    float3 normalSum;
    float largestWeight, inverseRadiusSquared;
    uint owner;
    bool done;
};

SurfelPixel BeginPixel(uint3 group, uint lane)
{
    SurfelPixel pixel = (SurfelPixel)0;
    // Consecutive groups of 32 pixels cover 8x4 instead of 16x2.
    pixel.coord = group.xy * 16 + uint2((lane & 7) + ((lane >> 5) & 1) * 8, ((lane >> 3) & 3) + (lane >> 6) * 4);
    pixel.xy = float2(pixel.coord) + .5;
    const float2 uv = pixel.xy / extent;
    const float4 farPoint =
        mul(inverseViewProjection, float4(uv * float2(2, -2) + float2(-1, 1), CameraFarDeviceZ, 1));
    // One unit along this ray is one unit of camera Z.
    pixel.ray = (farPoint.xyz / farPoint.w - eye.xyz) * farPoint.w;
    pixel.transmittance = 1;
    pixel.done = any(pixel.coord >= extent);
    pixel.footprint = WaveActiveBitOr(1u << (((pixel.coord.x & 15) >> 3) + 2 * ((pixel.coord.y & 15) >> 2)));
    return pixel;
}

TileSurfel PrepareSurfel(uint3 group, uint lane, uint id)
{
    TileSurfel t;
    uint a = 8 * id;
    float4 c = centers[id];
    float3 delta = c.xyz - eye.xyz;
    float3 u = float3(axes[a], axes[a + 1], axes[a + 2]), v = float3(axes[a + 4], axes[a + 5], axes[a + 6]);
    t.inverseU = float4(u, dot(u, delta));
    t.inverseV = float4(v, dot(v, delta));
    t.owner = asuint(axes[a + 3]);
    t.albedoRoughness = colors[id];
    t.metallic = c.w;
    preparedRadius[lane] = min(dot(u, u), dot(v, v));
    float3 n = normalize(cross(u, v));
    if (dot(n, delta) > 0)
        n = -n;
    t.plane = float4(n, dot(n, delta));
    float4 p = projected[id];
    float2 lo = p.xy - p.zw - group.xy * 16, hi = p.xy + p.zw - group.xy * 16;
    uint cols = (lo.x <= 7.51 ? 0x55 : 0) | (hi.x >= 8.49 ? 0xaa : 0);
    uint rows = (lo.y <= 3.51 ? 3 : 0) | ((hi.y >= 4.49 && lo.y <= 7.51) ? 12 : 0) |
                ((hi.y >= 8.49 && lo.y <= 11.51) ? 48 : 0) | (hi.y >= 12.49 ? 192 : 0);
    footprints[lane] = cols & rows;
    float centerZ = mul(viewProjection, float4(c.xyz, 1)).w;
    t.projectedOpacityZ = float4(p.xy, opacities[id], centerZ);
    return t;
}

// Visit each 32-wide block in sort order even on other wave sizes.
uint CandidateMask(uint footprint, uint block, uint count)
{
    uint width = min(32u, count - block);
    if (WaveGetLaneCount() != 32)
        return 0xffffffffu >> (32 - width);
    uint k = WaveGetLaneIndex();
    bool overlap = (footprints[block + min(k, width - 1)] & footprint) != 0;
    return WaveActiveBallot(k < width && overlap).x;
}

float AccumulateHit(inout SurfelPixel pixel, uint j, float4 plane)
{
    float denom = dot(plane.xyz, pixel.ray);
    if (abs(denom) < 1e-7)
        return 0;
    float4 u = batch[j].inverseU, v = batch[j].inverseV, p = batch[j].projectedOpacityZ;
    float2 A = float2(dot(pixel.ray, u.xyz), dot(pixel.ray, v.xyz)), B = float2(u.w, v.w);
    float2 offset = pixel.xy - p.xy;
    float rho2 = kSurfelScreenInvVariance * dot(offset, offset);
    float z = plane.w / denom;
    float2 st = A * z - B;
    float rho3 = dot(st, st);
    float depth = rho3 <= rho2 ? z : p.w;
    if (depth <= 0)
        return 0;
    float alpha = min(.99, p.z * exp(-.5 * min(rho3, rho2)));
    if (alpha < kSurfelMinAlpha)
        return 0;
    float next = pixel.transmittance * (1 - alpha);
    if (next < 1e-4)
    {
        pixel.done = true;
        return 0;
    }
    const float w = pixel.transmittance * alpha;
    if (w > pixel.largestWeight)
    {
        pixel.largestWeight = w;
        pixel.owner = batch[j].owner;
        pixel.inverseRadiusSquared = preparedRadius[j];
    }
    pixel.metal += w * batch[j].metallic;
    pixel.baseRough += w * batch[j].albedoRoughness;
    pixel.depthSum += w * depth;
    pixel.transmittance = next;
    return w;
}

bool EndBatch(SurfelPixel pixel, uint slot)
{
    if (WaveActiveAnyTrue(!pixel.done) && WaveIsFirstLane())
        InterlockedOr(votes[slot], 1);
    GroupMemoryBarrierWithGroupSync();
    return votes[slot] != 0;
}

void StorePixel(SurfelPixel sampleData)
{
    const uint2 pixel = sampleData.coord;
    if (any(pixel >= extent))
        return;
    float coverage = 1 - sampleData.transmittance;
    bool valid = coverage >= .5 && dot(sampleData.normalSum, sampleData.normalSum) > 1e-12;
    // Albedo, roughness and metalness describe the covered surface. Coverage
    // is stored separately, including on the partially covered silhouette.
    const float invCoverage = valid ? rcp(coverage) : 0;
    baseRoughOut[pixel] = sampleData.baseRough * invCoverage;
    normalMetalOut[pixel] = valid ? float4(normalize(sampleData.normalSum), sampleData.metal * invCoverage) : 0;
    // View depth stays FP32. Coverage ultimately goes to R8, leaving room
    // for the dominant surfel's world-space radius in the same 64-bit texel.
    const float radius = rsqrt(max(sampleData.inverseRadiusSquared, 1e-20));
    depthCoverageOut[pixel] =
        valid ? uint2(asuint(sampleData.depthSum * invCoverage), f32tof16(coverage) | (f32tof16(min(radius, 65504.0)) << 16))
              : 0;
    ownerOut[pixel] = sampleData.owner;
}

[numthreads(16, 16, 1)]
void CSAccumulate(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    SurfelPixel pixel = BeginPixel(group, lane);
    const uint tile = group.y * tileColumns + group.x;
    const uint begin = tiles[tile * 2], end = tiles[tile * 2 + 1];
    for (uint first = begin; first < end; first += kBatch)
    {
        // Alternate vote slots so the next clear cannot race the previous read.
        uint slot = ((first - begin) / kBatch) & 1;
        if (lane == 0)
            votes[slot] = 0;
        uint count = min(end - first, kBatch);
        if (lane < count)
            batch[lane] = PrepareSurfel(group, lane, sorted[first + lane]);
        GroupMemoryBarrierWithGroupSync();
        for (uint block = 0; block < count; block += 32)
        {
            if (!WaveActiveAnyTrue(!pixel.done))
                break;
            uint mask = CandidateMask(pixel.footprint, block, count);
            [loop] while (mask && !pixel.done)
            {
                uint j = block + firstbitlow(mask);
                mask &= mask - 1;
                float4 plane = batch[j].plane;
                float weight = AccumulateHit(pixel, j, plane);
                if (weight != 0)
                    pixel.normalSum += weight * plane.xyz;
            }
        }
        if (!EndBatch(pixel, slot))
            break;
    }
    StorePixel(pixel);
}

[numthreads(16, 16, 1)]
void CSAccumulateNormals(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    SurfelPixel pixel = BeginPixel(group, lane);
    const uint tile = group.y * tileColumns + group.x;
    const uint begin = tiles[tile * 2], end = tiles[tile * 2 + 1];
    for (uint first = begin; first < end; first += kBatch)
    {
        uint slot = ((first - begin) / kBatch) & 1;
        if (lane == 0)
            votes[slot] = 0;
        uint count = min(end - first, kBatch);
        if (lane < count)
        {
            const uint id = sorted[first + lane];
            TileSurfel t = PrepareSurfel(group, lane, id);
            batch[lane] = t;
            uint packed = (uint)axes[8 * id + 7];
            float3 shading = packed ? DecodeNormal(packed) : t.plane.xyz;
            shadingNormals[lane] = dot(shading, t.plane.xyz) < 0 ? -shading : shading;
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint block = 0; block < count; block += 32)
        {
            if (!WaveActiveAnyTrue(!pixel.done))
                break;
            uint mask = CandidateMask(pixel.footprint, block, count);
            [loop] while (mask && !pixel.done)
            {
                uint j = block + firstbitlow(mask);
                mask &= mask - 1;
                float weight = AccumulateHit(pixel, j, batch[j].plane);
                if (weight != 0)
                    pixel.normalSum += weight * shadingNormals[j];
            }
        }
        if (!EndBatch(pixel, slot))
            break;
    }
    StorePixel(pixel);
}
