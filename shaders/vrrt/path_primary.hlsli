#ifndef VRRT_PATH_PRIMARY_HLSLI
#define VRRT_PATH_PRIMARY_HLSLI

#include "path_raster.hlsli"

bool VrrtLoadProposalPrimary(uint2 pixel, out VrrtRayAnchor anchor, out VrrtShadingFrame frame,
                             out VrrtLobeMaterial material, out SurfaceFootprint footprint)
{
    anchor = (VrrtRayAnchor)0;
    frame = (VrrtShadingFrame)0;
    material = (VrrtLobeMaterial)0;
    footprint = (SurfaceFootprint)0;
    const float depth = RtgiDepth.Load(int3(pixel, 0));
    const float4 rasterMaterial = RtgiMaterial.Load(int3(pixel, 0));
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    {
        const uint identity = RtgiRasterSurface.Load(int3(pixel, 0));
        if (!CameraSurfaceValid(depth, identity))
            return false;
        const uint payload = identity >> 16;
        if (RasterSurfaceType(rasterMaterial) == RASTER_SURFACE_GAUSSIAN)
        {
            const float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
            anchor.position = world.xyz / world.w;
            anchor.spawnPoint = anchor.position;
            anchor.originError = 1e-5 + .5 * f16tof32(payload);
            frame.view = normalize(RtgiCameraPos.xyz - anchor.position);
            frame.geometricNormal = frame.shadingNormal =
                normalize(DecodeRasterNs(RtgiNormal.Load(int3(pixel, 0))));
            material.albedo = RtgiAlbedo.Load(int3(pixel, 0)).rgb;
            material.roughness = rasterMaterial.g;
            material.metallic = rasterMaterial.b;
            footprint = CameraSurfaceFootprint(uv, RtgiTexSize, anchor.position, frame.geometricNormal,
                                               RtgiCameraPos.xyz, RtgiInvViewProj);
            return all(isfinite(anchor.position)) && all(isfinite(frame.shadingNormal));
        }
        if (payload == 0 || payload > RtgiCounts.w)
            return false;
    }
    if (!VrrtLoadRasterMesh(pixel, depth, rasterMaterial, anchor, frame, material))
        return false;
    footprint = CameraSurfaceFootprint(uv, RtgiTexSize, anchor.position, frame.geometricNormal, RtgiCameraPos.xyz,
                                       RtgiInvViewProj);
    return true;
}
#endif
