#ifndef VRRT_PATH_SAMPLING_HLSLI
#define VRRT_PATH_SAMPLING_HLSLI

#if CACHED_BSDF_EMITTERS
BSDFSample VrrtSingleDirection(VrrtShadingFrame frame, VrrtLobeMaterial material, float2 random, bool specular)
{
    const float3x3 basis = ml::Geometry::GetBasis(frame.shadingNormal);
    const float3 view = mul(basis, frame.view);
    return VrrtEvaluateLocalSample(material, basis, view,
                                   VrrtLocalDirection(random, material.roughness, view, specular), specular);
}
#if !VRRT_PACKED_PATH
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
    VrrtQueries.z++;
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
            VrrtAlphaAcceptedTraversal(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                                       query.CandidateTriangleBarycentrics(), VRRT_CANDIDATE_TRANSFORM(query),
                                       direction, query.CandidateTriangleRayT(), footprint))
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
BSDFSample VrrtEmitterGuidedDirection(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint2 pixel,
                               uint seed, float2 firstRandom, bool specular, SurfaceFootprint footprint)
{
    const float roughness = material.roughness;
    const float curve = (1 - exp2(-200 * roughness * roughness)) * sqrt(roughness);
    const uint count = max(1u, uint(CachedPathInfo.y * (specular ? curve : 1)));
    const float3x3 basis = ml::Geometry::GetBasis(frame.shadingNormal);
    const float3 view = mul(basis, frame.view);
    RayFootprint cone = ParallelFootprint(footprint);
    SetMaterialRayCone(cone, specular ? roughness : 1);
    uint rng = max(RtgiRandomWord(pixel, seed, 0, 80), 1u);
    float3 chosen = 0;
    float intensitySum = 0, chosenIntensity = 1;
    [loop] for (uint i = 0; i < count; ++i)
    {
        PathCount(PathStatProposalCandidate);
        float2 u = firstRandom;
        if (i)
        {
            u.x = CachedCandidateRandom(rng);
            u.y = CachedCandidateRandom(rng);
        }
        float3 local = VrrtLocalDirection(u, roughness, view, specular);
        if (i == 0)
            chosen = local;
        if (count == 1)
            break;
        float3 direction = mul(local, basis);
        if (local.z <= 0 || !VrrtReflectionDomain(frame, direction))
            continue;
        // Each light-only proposal has its own outgoing direction. P1 and
        // SHARC surfaces have no P0 flag and retain their triangle origin.
        const float3 origin = VrrtOffsetRayDirection(anchor, frame.geometricNormal, direction);
        if ((origin.y < CachedEmitterHeight.x && direction.y <= 0) ||
            (origin.y > CachedEmitterHeight.y && direction.y >= 0))
        {
            PathCount(PathStatHeightRejected);
            continue;
        }
        float intensity = CachedEmitterIntensity(origin, direction, cone);
        intensitySum += intensity;
        if (intensity > 0 && CachedCandidateRandom(rng) * intensitySum < intensity)
        {
            chosen = local;
            chosenIntensity = intensity;
        }
    }

    BSDFSample sample = VrrtEvaluateLocalSample(material, basis, view, chosen, specular);
    if (count > 1 && intensitySum == 0)
        PathCount(PathStatProposalFallback);
    if (intensitySum > 0 && (sample.flags & RTGI_SAMPLE_VALID))
        sample.value *= min(intensitySum / (chosenIntensity * count), 8.0);
    return sample;
}
#endif

#else
BSDFSample VrrtSampleSpecular(VrrtShadingFrame frame, VrrtLobeMaterial material, float2 random)
{
    BSDFSample sample = (BSDFSample)0;
    sample.lobeType = RTGI_LOBE_SPECULAR;
    float3 tangent, bitangent;
    BuildRtgiFrame(frame.shadingNormal, tangent, bitangent);
    const float3 view =
        float3(dot(frame.view, tangent), dot(frame.view, bitangent), dot(frame.view, frame.shadingNormal));
    const float alpha = clamp(material.roughness * material.roughness, 1e-4, 1);
    const float3 h = SampleGGXVNDF(normalize(view), alpha, alpha, random.x, random.y);
    float3 halfVector;
    halfVector = normalize(tangent * h.x + bitangent * h.y + frame.shadingNormal * h.z);
    sample.direction = normalize(reflect(-frame.view, halfVector));
    const float noV = dot(frame.shadingNormal, frame.view);
    const float noL = dot(frame.shadingNormal, sample.direction);
    if (!(noV > 0 && noL > 0) || !all(isfinite(sample.direction)))
        return sample;
    const float a2 = alpha * alpha;
    const float rootV = sqrt(a2 + (1 - a2) * noV * noV);
    const float rootL = sqrt(a2 + (1 - a2) * noL * noL);
    const float g1 = 2 * noV / max(noV + rootV, 1e-6);
    const float g2 = 2 * noV * noL / max(noL * rootV + noV * rootL, 1e-6);
    const float3 F0 = lerp(.04.xxx, material.albedo, material.metallic);
    sample.value = F_Schlick(saturate(dot(frame.view, halfVector)), F0) * g2 / max(g1, 1e-5);
#if CACHED_PRIMARY_EMITTER_MIS
    sample.pdf = VrrtEmitterBsdfPdf(frame, material, sample.direction, true);
#endif
    sample.flags = RTGI_SAMPLE_VALID;
    return sample;
}

#endif

#endif
