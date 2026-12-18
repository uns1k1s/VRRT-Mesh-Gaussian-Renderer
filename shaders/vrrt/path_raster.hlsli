#ifndef VRRT_PATH_RASTER_HLSLI
#define VRRT_PATH_RASTER_HLSLI

#include "gbuffer_normal.hlsli"
#include "raster_identity.hlsli"
#if (VRRT_PUBLISH_RAY_INPUTS || (VRRT_DIRECT_STAGE && VRRT_PACKED_PATH))
#include "primary_normal.hlsli"
#define PACKED_PRIMARY_RASTER 1
#endif

bool VrrtLoadRasterMesh(uint2 pixel, float depth, float4 rasterMaterial, out VrrtRayAnchor anchor,
                        out VrrtShadingFrame frame, out VrrtLobeMaterial material)
{
    anchor = (VrrtRayAnchor)0;
    frame = (VrrtShadingFrame)0;
    material = (VrrtLobeMaterial)0;
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    const float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    const float4 packedNormal = RtgiNormal.Load(int3(pixel, 0));
    float3 normal = DecodeRasterNs(packedNormal);
#if PACKED_PRIMARY_RASTER && VRRT_PUBLISH_RAY_INPUTS
    const int2 grid = int2(packedNormal.xy * 65535.0 + .5) - 32768;
    if (abs(grid.x) + abs(grid.y) == 32767)
    {
        // Separate integer recovery prevents precise propagation into ordinary Oct decode.
        const uint2 q = uint2(packedNormal.xy * 65535.0 + .5);
        precise float2 oct = float2(q - 1u) * (2.0 / 65534.0) - 1.0;
        precise float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
        n.xy += RasterOctSign(n.xy) * -saturate(-n.z);
        precise float3 original = n * rsqrt(dot(n, n));
        normal = original;
    }
#endif
    const float normalSq = dot(normal, normal);
    if (!(world.w > 0) || !all(isfinite(world)) || !isfinite(normalSq) || normalSq < 1e-12)
        return false;
    anchor.position = world.xyz * rcp(world.w);
#if PACKED_PRIMARY_RASTER && VRRT_PUBLISH_RAY_INPUTS
    // Preserve the original Publish contraction for ordinary samples. The
    // equator needs the raster loader's separately rounded position.
    const float3 toEye = abs(normal.z) < 1.e-6 ? RtgiCameraPos.xyz - anchor.position
                                               : mad(-world.xyz, rcp(world.w), RtgiCameraPos.xyz);
#else
    const float3 toEye = RtgiCameraPos.xyz - anchor.position;
#endif
    const float distanceSq = dot(toEye, toEye);
    if (!(distanceSq > 0) || !isfinite(distanceSq))
        return false;
    const float inverseDistance = rsqrt(distanceSq);
    frame.view = toEye * inverseDistance;
    frame.shadingNormal = normal * rsqrt(normalSq);
    const float3 geometricNormal = DecodeRasterNg(packedNormal);
    const float ngSq = dot(geometricNormal, geometricNormal);
    if (!(ngSq > 0) || !isfinite(ngSq))
        return false;
    frame.geometricNormal = dot(geometricNormal, frame.view) < 0 ? -geometricNormal : geometricNormal;
#if PACKED_PRIMARY_RASTER
#if VRRT_DIRECT_STAGE
    // Classify with exactly the Publish view. Keep the original DI arithmetic
    // and geometric bias on untouched surfaces, including positive grazing Ns.
    const float3 samplingEye = abs(normal.z) < 1.e-6 ? RtgiCameraPos.xyz - anchor.position
                                                     : mad(-world.xyz, rcp(world.w), RtgiCameraPos.xyz);
    const float3 samplingView = samplingEye * rsqrt(dot(samplingEye, samplingEye));
    const float3 samplingNg = dot(geometricNormal, samplingView) < 0 ? -geometricNormal : geometricNormal;
    if (dot(frame.shadingNormal, samplingView) <= 0 && dot(samplingNg, samplingView) > 0)
    {
        frame.view = samplingView;
        frame.geometricNormal = samplingNg;
        frame.shadingNormal = PrimaryEffectiveNormal(frame.shadingNormal, samplingNg, samplingView);
    }
#else
    frame.shadingNormal = PrimaryEffectiveNormal(frame.shadingNormal, frame.geometricNormal, frame.view);
#endif
#endif
    material.albedo = RtgiAlbedo.Load(int3(pixel, 0)).rgb;
    material.roughness = saturate(rasterMaterial.g);
    material.metallic = saturate(rasterMaterial.b);
    const float bias = max((distanceSq * inverseDistance) * 1.0e-4f, 1.0e-4f);
    anchor.spawnPoint = mad(bias, frame.view, anchor.position);
    anchor.originError = bias;
    anchor.rasterMesh = true;
    return all(isfinite(material.albedo));
}

#endif
