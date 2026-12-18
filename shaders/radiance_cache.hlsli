#ifndef MAIN3_RADIANCE_CACHE_HLSLI
#define MAIN3_RADIANCE_CACHE_HLSLI

#ifndef CACHED_PATH_OPTIONS
#define CACHED_PATH_OPTIONS 0
#endif

// Matches RadianceCache::Capacity. A constant also makes the hash bucket modulus
// a constant divisor for the driver compiler; all SHARC consumers use this value.
static const uint RADIANCE_CACHE_CAPACITY = 1u << 22;

// Project-owned integration of the unmodified official NVIDIA SHARC headers.
// This software contains source code provided by NVIDIA Corporation.
// All includers require SM 6.6 and DXC -enable-16bit-types. The three buffers
// remain UAVs during query/update; Resolve is a separate, ordered dispatch.
#define SHARC_UPDATE 1
#define SHARC_QUERY 1
#define SHARC_ENABLE_CACHE_RESAMPLING 1
#define SHARC_RESAMPLING_DEPTH_MIN 1
#define SHARC_PROPAGATION_DEPTH 4
#define SHARC_MATERIAL_DEMODULATION 1
#define SHARC_SEPARATE_EMISSIVE 1
#define SHARC_ENABLE_SH_ENCODING (0 != 0)
#define SHARC_ENABLE_RESPONSIVE_LIGHTING (0 != 0)
#define HASH_GRID_USE_NORMALS 1
#include "../external/SHARC/include/SharcCommon.h"

Texture2D<float4> RcHistoryDiffuse : register(t0, space7);
Texture2D<float> RcHistorySignedDepth : register(t1, space7);
Texture2D<float4> RcHistorySpecular : register(t2, space7);
RWStructuredBuffer<uint64_t> RcHash : register(u0, space7);
RWStructuredBuffer<SharcAccumulationData> RcAccumulation : register(u1, space7);
RWStructuredBuffer<SharcPackedData> RcResolved : register(u2, space7);
cbuffer RadianceCacheCB : register(b0, space7)
{
    float4x4 RcPreviousViewProj;
    float4x4 RcCurrentViewProj;
    float4 RcCamera;
    float4 RcPreviousCamera;
    uint4 RcInfo;     // width, height, frame index, valid previous L1 image
    uint4 RcControls; // capacity, enable mask (L1=1,L2=2), reserved
    float4 RcGrid;    // scene scale, radiance quantization scale, global L1 confidence, reserved
    uint4 RcResolve;  // history window, stale frames, responsive frames, reserved
};

bool RadianceCacheFinite(float3 value)
{
    return all(isfinite(value));
}

SharcParameters RadianceCacheParameters()
{
    SharcParameters parameters;
    parameters.hashGridParameters.cameraPosition = RcCamera.xyz;
    parameters.hashGridParameters.sceneScale = RcGrid.x;
    parameters.hashGridParameters.logarithmBase = SHARC_GRID_LOGARITHM_BASE;
    parameters.hashGridParameters.levelBias = SHARC_GRID_LEVEL_BIAS;
    parameters.hashGridData.capacity = RADIANCE_CACHE_CAPACITY;
    parameters.hashGridData.hashEntriesBuffer = RcHash;
    parameters.radianceScale = RcGrid.y;
    parameters.accumulationBuffer = RcAccumulation;
    parameters.resolvedBuffer = RcResolved;
    return parameters;
}

// History RGB stores physical reflected radiance. NEE samples emission.
// The signed view depth uses the sample's depth / 8 encoding in its own R16.
float4 RadianceCacheQueryL1(float3 position, float3 normal, float roughness, float curvature, uint2 originPixel,
                            float3 orientationAxis)
{
#if (CACHED_PATH_OPTIONS & 8)
    return 0;
#else
    if ((RcControls.y & 1u) == 0 || RcInfo.w == 0)
        return 0;
    float4 clip = mul(RcPreviousViewProj, float4(position, 1));
    if (clip.w <= 0)
        return 0;
    float2 uv = clip.xy / clip.w * float2(.5, -.5) + .5;
    if (any(uv < 0) || any(uv >= 1))
        return 0;

    uint2 texel = uint2(uv * RcInfo.xy);
    float signedDepth = RcHistorySignedDepth[texel];
    float depth = abs(signedDepth) * 8;
    float relativeError = abs(clip.w - depth) / max(clip.w, depth);
    float confidence = saturate((.01 - relativeError) * 200);
    confidence *= float(dot(normal, orientationAxis) * signedDepth > 0);
    float2 edge = saturate(uv * 10) * saturate((1 - uv) * 10);
    confidence *= edge.x * edge.y;

    float4 curr = mul(RcCurrentViewProj, float4(position, 1));
    float2 currUv = curr.xy / max(curr.w, 1e-8) * float2(.5, -.5) + .5;
    float displacement = length(currUv * RcInfo.xy - (float2(originPixel) + .5));
    confidence *= saturate((displacement - 1) * .5) * RcGrid.z;
    if (confidence <= 0)
        return 0;

    float geometryConfidence = saturate(confidence / .001);
    float3 diff = clamp(RcHistoryDiffuse[texel].rgb, 0, 65504) * geometryConfidence;
    float3 spec = clamp(RcHistorySpecular[texel].rgb, 0, 65504) * geometryConfidence;
    float specConfidence = (1 - exp2(-200 * roughness * roughness)) * sqrt(roughness);
    specConfidence = lerp(specConfidence, 1, saturate(sqrt(abs(curvature)) / 2.5));
    const float3 luma = float3(.2126, .7152, .0722);
    float specFraction = dot(spec, luma) / max(dot(diff + spec, luma), 1e-6);
    confidence *= lerp(1, specConfidence, specFraction);
    return float4((diff + spec * specConfidence) * saturate(confidence / .05), confidence);
#endif
}

SharcHitData RadianceCacheHit(float3 position, float3 normal, float3 view, float3 materialFactor)
{
    SharcHitData hit;
    hit.positionWorld = position;
#if SHARC_ENABLE_SH_ENCODING
    hit.radianceDirectionWorld = normalize(view);
    hit.radianceDirectionWeight = 0;
#endif
    hit.normalWorld = normal;
    hit.materialDemodulation = max(materialFactor, 1e-5);
    // Explicit mesh NEE supplies emitter radiance. Supplying it again on BSDF
    // hits would double count that same emitter at the preceding vertex.
    hit.emissive = 0;
    return hit;
}

bool RadianceCacheQueryL2(float3 position, float3 normal, float3 view, float3 materialFactor, out float3 radiance)
{
    radiance = 0;
#if (CACHED_PATH_OPTIONS & 16)
    return false;
#else
    if ((RcControls.y & 2u) == 0)
        return false;
    SharcHitData hit = RadianceCacheHit(position, normal, view, materialFactor);
    return SharcGetCachedRadiance(RadianceCacheParameters(), hit, radiance, false);
#endif
}
#endif
