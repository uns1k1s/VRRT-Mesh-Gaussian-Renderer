#ifndef RTGI_SURFACE_HLSLI
#define RTGI_SURFACE_HLSLI

#include "vrrt/lod_contract.hlsli"

struct RtgiSurfaceKey
{
    uint64_t scene, geometry, materialRevision, transformRevision;
    uint instance, generation, primitive, material;
    float2 barycentrics;
    float3 objectPosition;
};
struct RtgiSurface
{
#if RTGI_MATERIAL_CONES && !RTGI_SIMPLE_CONE
    float mip;
#endif
#ifdef RTGI_CACHE_CURVATURE
    float curvature;
#endif
    float3 position;
    float3 spawnPoint;
    float3 localPosition;
    float3 geometricNormal;
    float originError;
    float3 shadingNormal;
    float3 view;
    float2 barycentrics;
    float2 uv;
    float3 albedo;
    float3 emission;
    float metallic;
    float roughness;
    uint instanceIndex;
    uint primitiveIndex;
    uint materialIndex;
    uint flags;
    RtgiSurfaceKey key;
};
static const uint RTGI_SURFACE_VALID = 1u;
static const uint RTGI_SURFACE_BACKFACE = 2u;
static const uint RTGI_SURFACE_NUMERIC = 4u;
#if VRRT_GBUFFER_PRIMARY
// Only an ordinary raster P0 owns the camera-relative spawnPoint/bias pair.
// Triangle hits, emitters, Gaussian proxies and Glass never set this bit.
// Glass boundary classification owns bits 8 and 16 in the shared flags field.
static const uint RTGI_SURFACE_GBUFFER_PRIMARY = 32u;
#endif

float3 RtgiSpawnOrigin(RtgiSurface surface)
{
    precise float3 offset = mad(surface.originError, surface.geometricNormal, surface.spawnPoint);
    return offset;
}

#if VRRT_GBUFFER_PRIMARY
float3 VrrtPrimaryBiasNormal(RtgiSurface surface)
{
    // Raster P0 orients the winding normal toward the camera before any ray is spawned.
    return surface.geometricNormal;
}

float3 VrrtSpawnOriginForCosine(RtgiSurface surface, float normalCosine)
{
    if (!(surface.flags & RTGI_SURFACE_GBUFFER_PRIMARY))
        return RtgiSpawnOrigin(surface);
    // The metre-scale first trial uses 0.1 mm for both absolute and minimum
    // normal bias. spawnPoint contains P+b*V, originError contains b. Only this
    // direction-dependent normal term is applied here, once per actual ray.
    const float minimum = 1.0e-4f;
    const float normalBias = lerp(max(minimum, surface.originError), minimum, saturate(normalCosine));
    precise float3 origin = mad(normalBias, VrrtPrimaryBiasNormal(surface), surface.spawnPoint);
    return origin;
}

float3 VrrtSpawnOrigin(RtgiSurface surface, float3 direction)
{
    return VrrtSpawnOriginForCosine(surface, dot(VrrtPrimaryBiasNormal(surface), direction));
}
#endif

#endif
