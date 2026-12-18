// Directional resampling from NVIDIA NRD-Sample's GenerateRayAndUpdateThroughput.
// A candidate ray sees only emitters. The chosen ray then traverses the full
// opaque scene, so walls can still occlude a candidate selected through them.
RaytracingAccelerationStructure CachedLightTlas : register(t23);

// NRD-Sample's MathLib Rng::Hash. Advance a per-path stream for the candidate
// loop; the independent RTGI dimensions before and after it stay addressable.
float CachedCandidateRandom(inout uint state)
{
    state ^= state >> 16;
    state *= 0x7feb352du;
    state ^= state >> 15;
    state *= 0x846ca68bu;
    state ^= state >> 16;
    return asfloat((state >> 9) | 0x3f800000u) - 1;
}

float CachedEmitterIntensity(float3 origin, float3 direction, RayFootprint footprint)
{
    RayDesc ray = {origin, 0, direction, RtgiSampling.z};
#ifdef VRRT_EVALUATE
    VrrtQueries.z++;
#endif
#if (CACHED_PATH_OPTIONS & 0x200000)
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH>
        query;

    query.TraceRayInline(CachedLightTlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 2, ray);
    query.Proceed();
#else
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;

    query.TraceRayInline(CachedLightTlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 2, ray);
#if OMM_BINARY
    // Only opaque triangles and native two-state OMM are reachable in this variant.
    query.Proceed();
#else
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            RtgiAlphaAcceptedTraversal(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                                       query.CandidateTriangleBarycentrics(), RTGI_CANDIDATE_TO_WORLD(query),
                                       origin, direction, query.CandidateTriangleRayT(), footprint))
            query.CommitNonOpaqueTriangleHit();
    }
#endif
#endif
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return 0;
#if (CACHED_PATH_OPTIONS & 0x100000)
    // The common factor cancels out of both weighted selection and throughput.
    return 1;
#else
    const uint material = RtgiInstances[query.CommittedInstanceID()].materialIndex;
    return dot(RtgiMaterials[material].emissiveRadiance, float3(.2126, .7152, .0722));
#endif
}

#include "cached_emitter_sample.hlsli"

// Both the camera path and SHARC update use the same sample and throughput.
// Keep the winning local ray: evaluating the VNDF again would repeat the draw.
BSDFSample CachedEmitterDirection(RtgiSurface surface, uint2 pixel, uint seed, float2 firstRandom, bool specular,
                                  SurfaceFootprint footprint RTGI_DIFF_PARAM(out float3, halfVector))
{
    const float roughness = surface.roughness;
    const float curve = (1 - exp2(-200 * roughness * roughness)) * sqrt(roughness);
    const uint count = max(1u, uint(CachedPathInfo.y * (specular ? curve : 1)));
    const float3x3 basis = ml::Geometry::GetBasis(surface.shadingNormal);
    const float3 view = mul(basis, surface.view);
#if !VRRT_GBUFFER_PRIMARY
    const float3 origin = RtgiSpawnOrigin(surface);
#endif
    RayFootprint cone = ParallelFootprint(footprint);
#if RTGI_SIMPLE_CONE
    SetMaterialRayCone(cone, specular ? roughness : 1);
#elif RTGI_MATERIAL_CONES
    SetMaterialRayCone(cone, surface.mip, specular ? roughness : 1);
#endif
    uint rng = max(RtgiRandomWord(pixel, seed, 0, 80), 1u);
    float3 chosen = 0;
    float intensitySum = 0, chosenIntensity = 1;
    const float trim = 0.95; // NRD-Sample PT_SPEC_LOBE_ENERGY, matched by the PDF below.
    [loop] for (uint i = 0; i < count; ++i)
    {
        float2 u = firstRandom;
        if (i)
        {
            u.x = CachedCandidateRandom(rng);
            u.y = CachedCandidateRandom(rng);
        }
        float3 local = CachedEmitterLocalDirection(u, roughness, view, specular, trim);
        if (i == 0)
            chosen = local;
        if (count == 1)
            break;
        float3 direction = mul(local, basis);
        if (local.z <= 0 || !RtgiReflectionDomain(surface, direction))
            continue;
#if VRRT_GBUFFER_PRIMARY
        // Each light-only proposal has its own outgoing direction. P1 and
        // SHARC surfaces have no P0 flag and retain their triangle origin.
        const float3 origin = VrrtSpawnOrigin(surface, direction);
#endif
        if ((origin.y < CachedEmitterHeight.x && direction.y <= 0) ||
            (origin.y > CachedEmitterHeight.y && direction.y >= 0))
            continue;
        float intensity = CachedEmitterIntensity(origin, direction, cone);
        intensitySum += intensity;
        if (intensity > 0 && CachedCandidateRandom(rng) * intensitySum < intensity)
        {
            chosen = local;
            chosenIntensity = intensity;
        }
    }

    BSDFSample sample = CachedEvaluateEmitterSample(surface, basis, view, chosen, specular RTGI_DIFF_ARG(halfVector));
    if (intensitySum > 0 && (sample.flags & RTGI_SAMPLE_VALID))
        sample.value *= min(intensitySum / (chosenIntensity * count), 8.0);
    return sample;
}
