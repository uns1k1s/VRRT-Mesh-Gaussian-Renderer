#include "hit_geometry.hlsli"

struct GITracePolicy
{
    float cacheInput;
    uint flags;
};
struct GIResult
{
    float3 Li;
    float hitT;
};

// Analytic-only and environment-only scenes have no legacy Glossy PSO bit.
#if CACHED_REFINE_GLOSSY || (VRRT_FRESH_SPECULAR && VRRT_SHARC_EXACT)
float3 RefineGlossy(uint2 pixel, uint seed, VrrtRayAnchor anchor, VrrtShadingFrame frame,
#if VRRT_SHARC_EXACT
                    float pathRoughness,
#endif
                    VrrtLobeMaterial material, SurfaceFootprint footprint)
{
    float3 direct = VrrtEvaluateLight(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 18),
                                      float2(RtgiUnit(pixel, seed, 0, 19), RtgiUnit(pixel, seed, 0, 20)), footprint)
                        .value;

    float3 meshDiffuse;
    uint shadowRays;
    // Both lobes at P1. The returned full BSDF already includes cosine / p_omega.
#if !CACHED_REFINE_GLOSSY
    shadowRays = 0;
    if (RtgiMeshInfo.x)
#endif
        direct += VrrtEvaluateMeshLightSplit(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 48),
                                             float2(RtgiUnit(pixel, seed, 0, 49), RtgiUnit(pixel, seed, 0, 50)),
                                             footprint, shadowRays, meshDiffuse, R7GroupRandom(pixel, seed, 0, 48));

    const float pd = VrrtDiffuseProbability(frame, material);
    const bool glossy = RtgiUnit(pixel, seed, 0, 26) >= pd;
    const BSDFSample bounce = VrrtSingleDirection(
        frame, material, float2(RtgiUnit(pixel, seed, 0, 27), RtgiUnit(pixel, seed, 0, 28)), glossy);
    if (!(bounce.flags & RTGI_SAMPLE_VALID) || !VrrtReflectionDomain(frame, bounce.direction))
        return direct;
    const float3 weight = bounce.value / (glossy ? 1 - pd : pd);
    RayFootprint ray = ParallelFootprint(footprint);
    SetMaterialRayCone(ray, glossy ? material.roughness : 1);
    const float3 origin = VrrtOffsetRayDirection(anchor, frame.geometricNormal, bounce.direction);
    VrrtHitRef hit;
    VrrtRayAnchor next;
    VrrtShadingFrame nextFrame;
    VrrtLobeMaterial nextMaterial;
    float3 emission;
    float curvature;
    uint materialId;
    float2 uv;
    float3 outgoing = 0;
    if (VrrtIntersect(origin, bounce.direction, ray, hit, next, nextFrame, nextMaterial, emission, curvature,
                      materialId, uv))
    {
        // Explicit NEE owns direct emission from registered triangles. The BRDF
        // ray still owns reflected P2 lighting, environment misses and emitters
        // absent from the proposal. Query membership only on emissive hits.
        if (any(emission > 0)
#if !CACHED_REFINE_GLOSSY
            && RtgiMeshInfo.x
#endif
        )
        {
            const float pdfLight =
                VrrtEmitterHitLightPdf(anchor.position, hit, next.position, nextFrame.geometricNormal);
            if (pdfLight > 0 && isfinite(pdfLight))
            {
                emission = 0;
            }
        }

        outgoing = emission + VrrtHitOutgoing(next, nextFrame, nextMaterial, curvature,
#if VRRT_SHARC_EXACT
                                              pathRoughness + (glossy ? material.roughness : 1.f),
#endif
                                              pixel, hit.distance, AdvanceMaterialRayCone(ray, hit.distance));
    }
    else if (hit.distance == 0 && RtgiCounts.z && !(RtgiTransportFlags & 4u))
        outgoing = RtgiEnvironmentRadiance(bounce.direction);

    return direct + weight * outgoing;
}
#endif

GIResult ShadeCommittedGI(uint2 pixel, uint sampleSeed, float3 origin, float3 direction, RayFootprint ray,
                          GITracePolicy policy, bool committed, VrrtHitRef hit, float3x4 model,
                          float3x4 inverseModel)
{
    GIResult result = (GIResult)0;

    result.hitT = hit.distance > 0 ? min(hit.distance, 65504.f) : 65504.f;
    if (!committed)
    {
        VrrtRoute = 1;
        if (RtgiCounts.z && !(RtgiTransportFlags & 4u))
            result.Li = RtgiEnvironmentRadiance(direction);
        return result;
    }

    PathHitGeometry geometry;
    VrrtShadingFrame frame;
    if (!LoadCacheGeometry(hit, model, inverseModel, origin, direction, ray, geometry, frame))
    {
        VrrtRoute = 1;
        return result;
    }
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    if (!(policy.flags & PathMeshDirect))
#endif
        result.Li = LoadHitEmission(geometry);
#if VRRT_NO_INTEROBJECT_BOUNCE
    return result;
#else

    SurfaceFootprint footprint = AdvanceMaterialRayCone(ray, hit.distance);
#if CACHED_REFINE_GLOSSY
    if (VRRT_FRESH_SPECULAR == 0 && (policy.flags & PathRefine) && geometry.roughness > .25 && RtgiMeshInfo.x)
    {
        VrrtRayAnchor anchor;
        if (!LoadSpawn(geometry, hit.barycentrics, model, inverseModel, anchor))
            return result;
        VrrtLobeMaterial material = LoadShadingMaterial(geometry, hit.barycentrics);
        result.Li += RefineGlossy(pixel, sampleSeed ^ 0x0f4a7c15u, anchor, frame,
#if VRRT_SHARC_EXACT
                                  policy.cacheInput,
#endif
                                  material, footprint);
        return result;
    }
#endif
    const uint cacheSeed = sampleSeed ^ 0x721fd3a5u;
    const float3 axis =
        dot(RtgiSunDirCosR.xyz, RtgiSunDirCosR.xyz) > .1 ? RtgiSunDirCosR.xyz : float3(.31, .83, .46);
#if VRRT_FRESH_SPECULAR && VRRT_SHARC_EXACT
    // Publish classified the physical P0 once. PSR replacement constructs its own policy.
    const uint freshSpecular = PathSpecular | PathMaterialFreshP1;
    const bool reuseP1 = (policy.flags & freshSpecular) != freshSpecular;
#else
    const bool reuseP1 = true;
#endif
    float4 history = 0;
    if (reuseP1)
    {
        history = RadianceCacheQueryL1(geometry.position, frame.shadingNormal, geometry.roughness,
                                       geometry.curvature, pixel, axis);
    }
    const bool acceptHistory = RtgiUnit(pixel, cacheSeed, 0, 40) < history.a;
    bool attemptWorld = false;
#if !(CACHED_PATH_OPTIONS & 16)
    attemptWorld = reuseP1 && RtgiUnit(pixel, cacheSeed, 0, 37) >= history.a && (RcControls.y & 2u);
#endif

    if (!attemptWorld && acceptHistory)
    {
        VrrtRoute = 2;
        result.Li += history.rgb;
        return result;
    }
#if !(CACHED_PATH_OPTIONS & 16)
    float3 cached;
    // SHARC hashes position/Ng and tests the sample count before applying its
    // factor. Unit demodulation and zero emissive return the decoded voxel RGB.
#if VRRT_SHARC_EXACT
    const float3 position = geometry.position;
    const float3 normal = frame.geometricNormal;
    bool eligible = attemptWorld;
    if (attemptWorld)
        eligible = VrrtSharcEligible(hit.distance, policy.cacheInput, VrrtSharcVoxelSize(position));
    const bool foundWorld = eligible && RadianceCacheQueryL2(position, normal, frame.view, 1.0.xxx, cached);

    if (foundWorld)
#else
    if (attemptWorld && VrrtLookupWorldRadiance(geometry.position, frame.geometricNormal, frame.view, 1.0.xxx,
                                                pixel, cacheSeed, hit.distance, policy.cacheInput, cached))
#endif
    {
        const VrrtLobeMaterial material = LoadShadingMaterial(geometry, hit.barycentrics);
        VrrtRoute = 3;

        result.Li += cached * max(VrrtWorldMaterialFactor(frame, material), 1e-5);
        return result;
    }
#endif
    if (acceptHistory)
    {
        VrrtRoute = 2;
        result.Li += history.rgb;
        return result;
    }
    VrrtRayAnchor anchor;
    if (!LoadSpawn(geometry, hit.barycentrics, model, inverseModel, anchor))
        return result;
    const VrrtLobeMaterial material = LoadShadingMaterial(geometry, hit.barycentrics);
    VrrtRoute = 4;
#if VRRT_FRESH_SPECULAR && VRRT_SHARC_EXACT
    if (!reuseP1)
    {
        result.Li +=
            RefineGlossy(pixel, sampleSeed ^ 0x0f4a7c15u, anchor, frame, policy.cacheInput, material, footprint);
        return result;
    }
#endif
    float3 fresh = VrrtShadeHit(anchor, frame, material, pixel, cacheSeed, footprint);

    result.Li += max(history.rgb, fresh);
    return result;
#endif
}

GIResult TraceGI(uint2 pixel, uint sampleSeed, float3 origin, float3 direction, float2 rayCone,
                 GITracePolicy policy)
{
    VrrtSampleSeed = sampleSeed;
    RayFootprint ray = {rayCone};
    VrrtHitRef hit;
    float3x4 model, inverseModel;
    const bool committed = VrrtClosest(origin, direction, ray, hit, model, inverseModel);
    return ShadeCommittedGI(pixel, sampleSeed, origin, direction, ray, policy, committed, hit, model, inverseModel);
}

#if VRRT_PSR
#include "psr_trace.hlsli"
#endif

[numthreads(64, 1, 1)]
void CSTracePath(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 pixel;
    uint ordinal, slot, guide;
    if (!VrrtMappedTask(group, lane, pixel, ordinal, slot, guide))
        return;
    const uint a = VrrtTraceAuxiliaryIndex(slot), b = a + PathCapacity;
    const uint4 task = RayPlanes[a];
#if VRRT_PSR
    if (task.y & PsrCandidate)
    {
        if (TracePsrTask(pixel, ordinal, task.y, a, b))
            return;
    }
#endif
    VrrtSequence = SequenceAt(pixel) + ordinal;
    VrrtSampleSeed = CachedPathInfo.w ^ VrrtSequence;
    VrrtQueries = 0;
    VrrtRoute = 0;
    GIResult result = (GIResult)0;
    if (task.x > VRRT_DIRECTION_INVALID)
    {
        const float4 geometry = asfloat(RayPlanes[b]);
        GITracePolicy policy = {geometry.w, task.y};
#if VRRT_NO_INTEROBJECT_BOUNCE
        // Full's downstream spawn propagates precise to the decoded ray.
        // Preserve that first-hit input when those consumers are compiled out.
        precise float3 direction = DecodeVrrtDirection(task.x);
        result = TraceGI(pixel, VrrtSampleSeed, geometry.xyz, direction, asfloat(task.zw), policy);
#else
        result =
            TraceGI(pixel, VrrtSampleSeed, geometry.xyz, DecodeVrrtDirection(task.x), asfloat(task.zw), policy);
#endif
    }
#if EMITTER_DIGEST
    RayPlanes[b] = emitterDigest;
#else

    RayPlanes[b] = asuint(float4(result.Li, result.hitT));
#endif
}
