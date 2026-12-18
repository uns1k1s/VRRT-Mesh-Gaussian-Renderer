float3 VrrtDirectMesh(uint2 pixel, bool specular, VrrtRayAnchor anchor, VrrtShadingFrame frame,
                      VrrtLobeMaterial material, SurfaceFootprint footprint)
{
    const uint seed = VrrtSampleSeed;
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    uint shadowRays;
    float3 diffuse;
    const float3 light =
        VrrtEvaluateMeshLightSplit(anchor, frame, material, VrrtEmitterWord(pixel, 0xb19553u, 48),
                                   float2(RtgiUnit(pixel, seed, 0, 49), RtgiUnit(pixel, seed, 0, 50)), footprint,
                                   shadowRays, diffuse, R7GroupRandom(pixel, seed, 0, 48));
    const float3 value = specular ? max(light - diffuse, 0) : diffuse;
    return value;
#elif CACHED_PRIMARY_EMITTER_MIS
    return VrrtPrimaryMeshLighting(anchor, frame, material, pixel, seed, max(CachedPathInfo.x, 1u), footprint,
                                   specular);
#elif !CACHED_BSDF_EMITTERS
    const VrrtLighting mesh =
        VrrtMeshLighting(anchor, frame, material, pixel, seed, max(CachedPathInfo.x, 1u), footprint);
    return specular ? mesh.specular : mesh.diffuse;
#else
    return 0;
#endif
}

float3 VrrtDirect(uint2 pixel, bool specular, VrrtRayAnchor anchor, VrrtShadingFrame frame,
                  VrrtLobeMaterial material, SurfaceFootprint footprint)
{
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    const bool connectMesh = !specular || material.roughness > .3;
    const bool meshActive = connectMesh && RtgiMeshInfo.x != 0;
#elif CACHED_BSDF_EMITTERS
    const bool meshActive = false;
#else
    const bool meshActive = RtgiMeshInfo.x != 0;
#endif
    const bool analyticActive = !RTGI_NO_ANALYTIC_LIGHTS && RtgiCounts.y != 0;
    VrrtP0.z = uint(analyticActive) | (uint(meshActive) << 1);
    VrrtP0.w = uint(meshActive && analyticActive);
    uint before = VrrtQueries.y;
    const uint seed = VrrtSampleSeed;
    const uint word = RtgiRandomWord(pixel, seed, 0, 18);
    const float2 area = float2(RtgiUnit(pixel, seed, 0, 19), RtgiUnit(pixel, seed, 0, 20));
#if VRRT_PACKED_PATH && (VRRT_DIRECT_STAGE || VRRT_PSR)
    const VrrtAnalyticSample light = VrrtSampleLight(anchor, frame, word, area, footprint);
    float3 value = specular ? VrrtSpecularLight(frame, material, light) : VrrtDiffuseLight(frame, material, light);
#else
    const VrrtLightSplit direct = VrrtEvaluateLight(anchor, frame, material, word, area, footprint);
    float3 value = specular ? max(direct.value - direct.diffuse, 0) : direct.diffuse;
#endif
    VrrtP0.x = VrrtQueries.y - before;
    before = VrrtQueries.y;
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    if (connectMesh)
#endif
        value += VrrtDirectMesh(pixel, specular, anchor, frame, material, footprint);
    VrrtP0.y = VrrtQueries.y - before;
    return value;
}
