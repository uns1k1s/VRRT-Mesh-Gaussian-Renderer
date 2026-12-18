#ifndef RTGI_PRIMARY_HLSLI
#define RTGI_PRIMARY_HLSLI
#if VRRT_GBUFFER_PRIMARY && defined(VRRT_DIAGNOSTIC_TRIANGLE_PRIMARY)
#error The triangle oracle requires the pre-packing G runtime with original primitive and barycentrics.
#endif
#include "camera_depth.hlsli"
#include "vrrt/raster_identity.hlsli"

#include "vrrt/gbuffer_normal.hlsli"
#if VRRT_GBUFFER_PRIMARY
#include "vrrt/raster_primary.hlsli"
#endif

bool RtgiPrimarySurface(uint2 pixel, out RtgiSurface surface, out SurfaceFootprint footprint)
{
    surface = (RtgiSurface)0;
    footprint = (SurfaceFootprint)0;
    const float depth = RtgiDepth.Load(int3(pixel, 0));
#if VRRT_REVERSED_Z
    if (!CameraSurfaceValid(depth, RtgiRasterSurface.Load(int3(pixel, 0)).x))
#else
    if (depth >= 1)
#endif
        return false;
#if VRRT_GBUFFER_PRIMARY
    const uint packedIdentity = RtgiRasterSurface.Load(int3(pixel, 0));
    const uint payload = packedIdentity >> 16;
    const bool gaussian = RasterSurfaceType(RtgiMaterial[pixel]) == RASTER_SURFACE_GAUSSIAN;
    const uint4 identity =
        gaussian ? uint4(0xffffffffu, RasterOwner(packedIdentity), payload, 0) : uint4(payload, 0, 0, 0);
#else
    const uint4 identity = RtgiRasterSurface.Load(int3(pixel, 0));
#endif
    if (identity.x == 0xffffffffu)
    {
        const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
        const float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
        surface.position = world.xyz / world.w;
        surface.spawnPoint = surface.localPosition = surface.position;
        surface.view = normalize(RtgiCameraPos.xyz - surface.position);
#if VRRT_DUAL_NORMAL
        surface.geometricNormal = surface.shadingNormal =
            normalize(DecodeRasterNs(RtgiNormal.Load(int3(pixel, 0))));
#else
        surface.geometricNormal = surface.shadingNormal = normalize(RtgiNormal[pixel].xyz);
#endif
        surface.originError = 1e-5 + .5 * f16tof32(identity.z);
        surface.albedo = RtgiAlbedo[pixel].rgb;
        const float4 material = RtgiMaterial[pixel];
        surface.roughness = material.g;
        surface.metallic = material.b;
        surface.flags = RTGI_SURFACE_VALID;
        surface.instanceIndex = surface.key.instance = identity.y;
        surface.key.scene = RtgiSceneIdentity;
        surface.key.materialRevision = RtgiMaterialRevision;
        surface.key.objectPosition = surface.position;
        footprint = CameraSurfaceFootprint(uv, RtgiTexSize, surface.position, surface.geometricNormal,
                                           RtgiCameraPos.xyz, RtgiInvViewProj);
        return all(isfinite(surface.position)) && all(isfinite(surface.shadingNormal));
    }
    if (identity.x == 0 || identity.x > RtgiCounts.w)
        return false;
#if VRRT_GBUFFER_PRIMARY
    // All ordinary VRRT P0 entry points use raster inputs.

    return VrrtRasterMeshPrimary(pixel, depth, identity.xy, surface, footprint);
#else
    const uint instanceIndex = identity.x - 1u;
    const InstanceGpuData inst = RtgiInstances[instanceIndex];
    RtgiVertex a, b, c;
    if (inst.materialIndex >= RtgiMisc.x || !RtgiLoadTriangle(inst, identity.y, a, b, c))
        return false;
    const RtgiInstanceTransform transform = RtgiTransforms[instanceIndex];
    const float2 bary = asfloat(identity.zw);
#if RTGI_IDENTITY_INSTANCES
    const float3x4 model = RtgiIdentityTransform, inverseModel = RtgiIdentityTransform;
#else
    const float3x4 model = (float3x4)transform.model, inverseModel = (float3x4)transform.inverseModel;
#endif
    if (!RtgiTrianglePoint(a.position, b.position, c.position, bary, model, inverseModel, surface.localPosition,
                           surface.position, surface.spawnPoint, surface.geometricNormal, surface.originError))
        return false;
#if VRRT_DUAL_NORMAL
    const float3 N = DecodeRasterNs(RtgiNormal.Load(int3(pixel, 0)));
#else
    const float3 N = RtgiNormal.Load(int3(pixel, 0)).xyz;
#endif
    const float normalLengthSq = dot(N, N);
    if (!isfinite(normalLengthSq) || normalLengthSq < 1e-12f)
        return false;
    surface.shadingNormal = N * rsqrt(normalLengthSq);
    surface.view = normalize(RtgiCameraPos.xyz - surface.position);
    surface.flags = RTGI_SURFACE_VALID;
    if (dot(surface.geometricNormal, surface.view) < 0)
    {
        surface.geometricNormal = -surface.geometricNormal;
        surface.flags |= RTGI_SURFACE_BACKFACE;
    }
    const float4 material = RtgiMaterial.Load(int3(pixel, 0));
    surface.albedo = RtgiAlbedo.Load(int3(pixel, 0)).rgb;
    surface.roughness = saturate(material.g);
    surface.metallic = saturate(material.b);
    surface.instanceIndex = instanceIndex;
    surface.primitiveIndex = identity.y;
    surface.materialIndex = inst.materialIndex;
    surface.barycentrics = bary;
    surface.key = RtgiMakeSurfaceKey(surface, transform, RtgiSceneIdentity, RtgiMaterialRevision);
    const float2 uv = (float2(pixel) + .5f) / RtgiTexSize;
    footprint = CameraSurfaceFootprint(uv, RtgiTexSize, surface.position, surface.geometricNormal,
                                       RtgiCameraPos.xyz, RtgiInvViewProj);
    return all(isfinite(surface.position)) && all(isfinite(surface.albedo));
#endif
}

#endif
