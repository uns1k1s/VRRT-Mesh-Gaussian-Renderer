bool VrrtLoadDirectPrimary(uint2 pixel, out VrrtRayAnchor anchor, out VrrtShadingFrame frame,
                           out VrrtLobeMaterial material, out SurfaceFootprint footprint)
{
    const int3 coordinate = int3(pixel, 0);
    const float depth = RtgiDepth.Load(coordinate);
    const float4 rasterMaterial = RtgiMaterial.Load(coordinate);
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    footprint = (SurfaceFootprint)0;

    if (RasterSurfaceType(rasterMaterial) == RASTER_SURFACE_GAUSSIAN)
    {
        anchor = (VrrtRayAnchor)0;
        const float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
        anchor.position = world.xyz / world.w;
        anchor.spawnPoint = anchor.position;
        anchor.originError = 1e-5 + .5 * f16tof32(RtgiRasterSurface.Load(coordinate) >> 16);
        frame.view = normalize(RtgiCameraPos.xyz - anchor.position);
        frame.geometricNormal = frame.shadingNormal = normalize(DecodeRasterNs(RtgiNormal.Load(coordinate)));
        material.albedo = RtgiAlbedo.Load(coordinate).rgb;
        material.roughness = rasterMaterial.g;
        material.metallic = rasterMaterial.b;
        if (!all(isfinite(anchor.position)) || !all(isfinite(frame.shadingNormal)))
            return false;
    }
    else if (!VrrtLoadRasterMesh(pixel, depth, rasterMaterial, anchor, frame, material))
    {
        return false;
    }

    footprint = CameraSurfaceFootprint(uv, RtgiTexSize, anchor.position, frame.geometricNormal, RtgiCameraPos.xyz,
                                       RtgiInvViewProj);
    return true;
}
