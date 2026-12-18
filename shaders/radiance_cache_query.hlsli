#ifndef MAIN3_RADIANCE_CACHE_QUERY_HLSLI
#define MAIN3_RADIANCE_CACHE_QUERY_HLSLI

// The sample supplies NRD's combined diffuse/specular demodulation to SHARC.
// Nonnative builds can still run the path tracer without the optional NRD SDK.
#if (CACHED_PATH_OPTIONS & 64)
#include "NRD.hlsli"
#endif

float3 CachedMaterialFactor(RtgiSurface surface)
{
    float3 albedo = surface.albedo * (1 - surface.metallic);
    float3 rf0 = lerp(.04.xxx, surface.albedo, surface.metallic);
#if (CACHED_PATH_OPTIONS & 64)
    float3 diffuse, specular;
    NRD_MaterialFactors(surface.shadingNormal, surface.view, albedo, rf0, surface.roughness, diffuse, specular);
    return diffuse + specular;
#else
    return max(albedo + rf0, .04);
#endif
}

float CachedVoxelSize(float3 position)
{
    SharcParameters sharc = RadianceCacheParameters();
    uint level = HashGridGetLevel(position, sharc.hashGridParameters);
    return HashGridGetVoxelSize(level, sharc.hashGridParameters);
}

float3 CachedJitter(RtgiSurface surface, uint2 pixel, uint seed, float radius)
{
    radius *= sqrt(RtgiUnit(pixel, seed, 0, 38));
    float angle = 2 * RTGI_PI * RtgiUnit(pixel, seed, 0, 39);
    float3 tangent, bitangent;
    BuildRtgiFrame(surface.geometricNormal, tangent, bitangent);
    return radius * (cos(angle) * tangent + sin(angle) * bitangent);
}

bool CachedQueryWorldRadiance(RtgiSurface surface, uint2 pixel, uint seed, float hitDistance, float coneSpread,
                              out float3 radiance)
{
    float voxelSize = CachedVoxelSize(surface.position);
    float coneToVoxel = saturate(2 * hitDistance * coneSpread / voxelSize);
    float3 factor = CachedMaterialFactor(surface);
    if (coneToVoxel < 1)
    {
        float3 jitter = CachedJitter(surface, pixel, seed, 1.5 * voxelSize * (1 - coneToVoxel));
        if (RadianceCacheQueryL2(surface.position + jitter, surface.geometricNormal, surface.view, factor, radiance))
            return true;
    }
    return RadianceCacheQueryL2(surface.position, surface.geometricNormal, surface.view, factor, radiance);
}
#endif
