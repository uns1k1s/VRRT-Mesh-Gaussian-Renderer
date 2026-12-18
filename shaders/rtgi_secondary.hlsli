#include "secondary_lobe.hlsli"

float3 RtgiSecondaryFamilyWeights(uint2 pixel, uint frame, uint sampleIndex)
{
    // Each family already produces an estimate of its own radiance integral.
    // Choose a nonempty family, keeping the conditional light/direction draws per pixel.
    float3 weights = 1;
    if ((RtgiTransportFlags & 16u) != 0)
    {
        float3 mass = float3(RtgiCounts.y > 0 ? 4 : 0, RtgiCounts.z > 0 && (RtgiTransportFlags & 4u) == 0 ? 3 : 0,
                             RtgiMeshInfo.x > 0 ? 1 : 0);
        const float total = mass.x + mass.y + mass.z;
        const float pick = RtgiUnit(pixel / 4u, frame, sampleIndex, 33) * total;
        weights = 0;
        if (pick < mass.x)
            weights.x = total / mass.x;
        else if (pick < mass.x + mass.y)
            weights.y = total / mass.y;
        else if (mass.z > 0)
            weights.z = total / mass.z;
    }
    return weights;
}

RtgiDirectionalRadiance RtgiEvaluateP1(RtgiSurface secondary, uint2 pixel, uint frame, uint sampleIndex,
                                       float proposal, SurfaceFootprint footprint, out RtgiDirectResult direct,
                                       out RtgiEnvironmentResult environment)
{
#ifdef MATERIALREF_PATH
    // One path initially selects a diffuse or GGX lobe. Every later vertex
    // samples the full mixture and fetches the hit mesh's trained UV material.
    // BSDF escape estimates the environment; finite lights have their own NEE.
    direct = (RtgiDirectResult)0;
    environment = (RtgiEnvironmentResult)0;
    float3 radiance = 0, throughput = 1;
    RtgiSurface hit = secondary;
    [loop] for (uint segment = 1; segment < (RtgiTransportFlags >> 8); ++segment)
    {
        const uint seed = frame ^ (0x9e3779b9u * segment);
        if (RtgiCounts.y > 0)
        {
            RtgiDirectResult light = RtgiEvaluateLight(
                hit, RtgiRandomWord(pixel, seed, sampleIndex, 2),
                float2(RtgiUnit(pixel, seed, sampleIndex, 3), RtgiUnit(pixel, seed, sampleIndex, 4)), footprint);
            radiance += throughput * light.value;
            RtgiAddStat(5, light.shadowRays);
        }
        if (RtgiMeshInfo.x > 0)
        {
            uint rays;
            radiance += throughput * RtgiEvaluateMeshLight(hit, RtgiRandomWord(pixel, seed, sampleIndex, 11),
                                                           float2(RtgiUnit(pixel, seed, sampleIndex, 12),
                                                                  RtgiUnit(pixel, seed, sampleIndex, 13)),
                                                           footprint, rays);
            RtgiAddStat(5, rays);
        }
        const float3 u = float3(RtgiUnit(pixel, seed, sampleIndex, 6), RtgiUnit(pixel, seed, sampleIndex, 7),
                                RtgiUnit(pixel, seed, sampleIndex, 8));
        const BSDFSample bs = SampleBSDF(hit.shadingNormal, hit.view, u, hit.albedo, hit.metallic, hit.roughness);
        if (!(bs.flags & RTGI_SAMPLE_VALID) || !RtgiReflectionDomain(hit, bs.direction))
            break;
        throughput *= bs.value;
        const float3 origin = RtgiSpawnOrigin(hit);
        RtgiSurface next;
        float t;
        RayFootprint ray = ParallelFootprint(footprint);
#if RTGI_SIMPLE_CONE
        SetMaterialRayCone(ray, bs.lobeType == RTGI_LOBE_SPECULAR ? hit.roughness : 1);
#endif
        RtgiAddStat(5, 1);
        if (!RtgiTraceClosest(origin, bs.direction, 0, RtgiSampling.z, ray, RtgiCounts.w, RtgiMisc.x, RtgiTLAS,
                              next, t))
        {
            radiance += throughput * RtgiEnvironmentRadiance(bs.direction);
            break;
        }
#if RTGI_SIMPLE_CONE
        footprint = AdvanceMaterialRayCone(ray, t);
#else
        footprint.dx = NeighborHitOffset(origin, bs.direction, t, ray.originDx, ray.directionDx, next.position,
                                         next.geometricNormal);
        footprint.dy = NeighborHitOffset(origin, bs.direction, t, ray.originDy, ray.directionDy, next.position,
                                         next.geometricNormal);
#endif
        hit = next;
    }
    environment.value = radiance;
    return RtgiEvaluateOutgoing(secondary, direct, environment, 0, proposal);
#else
    const float3 weights = RtgiSecondaryFamilyWeights(pixel, frame, sampleIndex);
    const uint lightWord = RtgiRandomWord(pixel, frame, sampleIndex, 2);
    const float2 areaRandom =
        float2(RtgiUnit(pixel, frame, sampleIndex, 3), RtgiUnit(pixel, frame, sampleIndex, 4));
    direct = (RtgiDirectResult)0;
    if (weights.x > 0)
    {
        direct = RtgiEvaluateLight(secondary, lightWord, areaRandom, footprint);
        direct.value *= weights.x;
    }
    RtgiAddStat(3, direct.shadowRays);
    RtgiAddStat(5, direct.shadowRays);
    const uint environmentWord = RtgiRandomWord(pixel, frame, sampleIndex, 5);
    const float3 bsdfRandom = float3(RtgiUnit(pixel, frame, sampleIndex, 6), RtgiUnit(pixel, frame, sampleIndex, 7),
                                     RtgiUnit(pixel, frame, sampleIndex, 8));
    const float2 environmentCellRandom =
        float2(RtgiUnit(pixel, frame, sampleIndex, 9), RtgiUnit(pixel, frame, sampleIndex, 10));
    environment = (RtgiEnvironmentResult)0;
    if (weights.y > 0)
    {
        environment =
            RtgiEvaluateEnvironment(secondary, environmentWord, environmentCellRandom, bsdfRandom, footprint);
        environment.value *= weights.y;
    }
    RtgiAddStat(4, environment.rayCount);
    RtgiAddStat(5, environment.rayCount);
    float3 mesh = 0;
    if (weights.z > 0 && RtgiMeshInfo.x > 0)
    {
        uint shadowRays;
        const float2 random =
            float2(RtgiUnit(pixel, frame, sampleIndex, 12), RtgiUnit(pixel, frame, sampleIndex, 13));
        mesh = weights.z * RtgiEvaluateMeshLight(secondary, RtgiRandomWord(pixel, frame, sampleIndex, 11),
                                                 random, footprint, shadowRays);
        RtgiAddStat(3, shadowRays);
        RtgiAddStat(5, shadowRays);
    }
    return RtgiEvaluateOutgoing(secondary, direct, environment, mesh, proposal);
#endif
}
