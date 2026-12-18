#ifndef VRRT_RASTER_PRIMARY_HLSLI
#define VRRT_RASTER_PRIMARY_HLSLI
#include "gbuffer_normal.hlsli"

// Only ordinary VRRT Mesh starts use this approximation. The inputs are from
// the same jittered rasterization that wrote depth and the visible material.
bool VrrtRasterMeshSurface(uint2 pixel, float depth, uint2 identity, out RtgiSurface surface)
{
    surface = (RtgiSurface)0;
    float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    float4 encodedNormal = RtgiNormal.Load(int3(pixel, 0));
    float3 normal = DecodeRasterNs(encodedNormal);
    float normalSq = dot(normal, normal);
    if (!(world.w > 0) || !all(isfinite(world)) || !isfinite(normalSq) || normalSq < 1e-12)
        return false;
    float viewZ = rcp(world.w);
    surface.position = world.xyz * viewZ;
    float3 toEye = RtgiCameraPos.xyz - surface.position;
    float distanceSq = dot(toEye, toEye);
    if (!(distanceSq > 0) || !isfinite(distanceSq))
        return false;
    float inverseDistance = rsqrt(distanceSq);
    surface.view = toEye * inverseDistance;
    surface.shadingNormal = normal * rsqrt(normalSq);
#if VRRT_DUAL_NORMAL
    float3 geometricNormal = DecodeRasterNg(encodedNormal);
    float ngSq = dot(geometricNormal, geometricNormal);
    // An invalid Mesh Ng is observable as an invalid P0, never replaced with Ns.
    if (!(ngSq > 0) || !isfinite(ngSq))
        return false;
    bool facingAway = dot(geometricNormal, surface.view) < 0;
    surface.geometricNormal = facingAway ? -geometricNormal : geometricNormal;
#else
    bool facingAway = dot(surface.shadingNormal, surface.view) < 0;
    surface.geometricNormal = facingAway ? -surface.shadingNormal : surface.shadingNormal;
#endif
    surface.flags = RTGI_SURFACE_VALID | (facingAway ? RTGI_SURFACE_BACKFACE : 0);
#if VRRT_GBUFFER_PRIMARY
    surface.flags |= RTGI_SURFACE_GBUFFER_PRIMARY;
#endif
    surface.instanceIndex = identity.x - 1u;
    surface.primitiveIndex = identity.y;
    float4 material = RtgiMaterial.Load(int3(pixel, 0));
    surface.albedo = RtgiAlbedo.Load(int3(pixel, 0)).rgb;
    surface.roughness = saturate(material.g);
    surface.metallic = saturate(material.b);

#if VRRT_GBUFFER_PRIMARY
    // Project first trial: 0.1 mm absolute bias, no upper clamp. Physical P/V
    // and footprint remain unshifted; each actual ray adds its own normal term.
    const float absoluteBias = 1.0e-4f;
    const float bias = max((distanceSq * inverseDistance) * 1.0e-4f, absoluteBias);
    surface.spawnPoint = mad(bias, surface.view, surface.position);
    surface.originError = bias;
#else
    // Along a perspective ray |dP/dd| = distance * |d(w)/dd| / w.
    // Bound the depth error in metres; RtgiSpawnOrigin adds the normal term once.
    float3 magnitude = abs(surface.position);
    float worldUlp = max(magnitude.x, max(magnitude.y, magnitude.z)) * 1.1920929e-7;
    float depthError = (distanceSq * inverseDistance * abs(RtgiInvViewProj[3][2]) * viewZ) * 5.9604645e-8;
    float depthBias = clamp(depthError + worldUlp, .00005, .0015);
    surface.spawnPoint = mad(depthBias, surface.view, surface.position);
    surface.originError = clamp(worldUlp + .00002, .00002, .00025);
#endif
    return all(isfinite(surface.albedo));
}

bool VrrtRasterMeshPrimary(uint2 pixel, float depth, uint2 identity, out RtgiSurface surface,
                           out SurfaceFootprint footprint)
{
    footprint = (SurfaceFootprint)0;
    if (!VrrtRasterMeshSurface(pixel, depth, identity, surface))
        return false;
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    footprint = CameraSurfaceFootprint(uv, RtgiTexSize, surface.position, surface.geometricNormal,
                                       RtgiCameraPos.xyz, RtgiInvViewProj);
    return true;
}
#endif
