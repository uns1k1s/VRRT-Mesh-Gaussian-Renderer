#ifndef CACHED_EMITTER_MIS_HLSLI
#define CACHED_EMITTER_MIS_HLSLI

// P0 mesh NEE shares the BSDF ray. P1 lighting has no matching
// continuation ray and must not use these MIS weights. No extra trace is issued.
// MASK emitters remain NEE-only. MASK occluders still inherit the existing
// parallel-vs-reflection footprint approximation of the two visibility paths.

float CachedEmitterPowerWeight(float pdf, float otherPdf)
{
    if (!(pdf > 0))
        return 0;
    if (!(otherPdf > 0))
        return 1;
    const float scale = max(pdf, otherPdf);
    const float a = pdf / scale, b = otherPdf / scale;
    return a * a / (a * a + b * b);
}

// Density conditional on the already selected lobe; the common 1 / lobe-PMF
// is applied by CSMain to both estimators. Match CachedSampleSpecular's actual
// VNDF alpha, not EvaluateBSDFPdf's mixed-lobe density or its roughness floor.
float CachedEmitterBsdfPdf(RtgiSurface surface, float3 direction, bool specularPath)
{
    if (!RtgiReflectionDomain(surface, direction))
        return 0;
    if (!specularPath)
        return EvaluateDiffusePdf(surface.shadingNormal, direction);
    const float3 h = surface.view + direction;
    if (!(dot(h, h) > 1e-20f))
        return 0;
    const float noH = saturate(dot(surface.shadingNormal, normalize(h)));
    const float noV = dot(surface.shadingNormal, surface.view);
    const float alpha = clamp(surface.roughness * surface.roughness, 1e-4f, 1);
    const float a2 = alpha * alpha, n2 = noH * noH;
    const float d = (1 - n2) + n2 * a2;
    const float distribution = a2 / (RTGI_PI * d * d);
    const float pdf = G1_GGX(noV, alpha) * distribution / (4 * noV);
    return isfinite(pdf) && pdf > 0 ? pdf : 0;
}

float3 CachedPrimaryMeshLighting(RtgiSurface surface, uint2 pixel, uint seed, uint candidates,
                                 SurfaceFootprint footprint, bool specularPath)
{
    if (RtgiMeshInfo.x == 0 || candidates == 0)
        return 0;
    float weightSum = 0;
    float3 selectedValue = 0, selectedEndpoint = 0;
#if VRRT_GBUFFER_PRIMARY
    float selectedConnectionCosine = 0;
#endif
    [loop] for (uint i = 0; i < candidates; ++i)
    {
        const uint channel = 48u + i * 4u;
        float3 endpoint, diffuse;
        RtgiMeshCandidateDensity density;
        const float3 total = RtgiMeshCandidateWithDensity(
            surface, RtgiRandomWord(pixel, seed, 0, channel),
            float2(RtgiUnit(pixel, seed, 0, channel + 1), RtgiUnit(pixel, seed, 0, channel + 2)), footprint,
            endpoint, diffuse, density, R7GroupRandom(pixel, seed, 0, channel));
        float3 value = specularPath ? max(total - diffuse, 0) : diffuse;
        if (density.bsdfSupported && any(value > 0))
        {
            const float pB = CachedEmitterBsdfPdf(surface, density.direction, specularPath);
            // Equivalent to power(M * pLight, pBsdf), without multiplying a
            // possibly large solid-angle density by M before squaring it.
            value *= CachedEmitterPowerWeight(density.pdfSolidAngle, pB / candidates);
        }
        // RIS estimates the mean of these M already-MIS-weighted candidates;
        // it is unnecessary to estimate the marginal density of the winner.
        const float weight = dot(value, float3(.2126, .7152, .0722));
        weightSum += weight;
        if (weight > 0 && RtgiUnit(pixel, seed, 0, channel + 3) * weightSum < weight)
        {
            selectedValue = value / weight;
            selectedEndpoint = endpoint;
#if VRRT_GBUFFER_PRIMARY
            selectedConnectionCosine = dot(VrrtPrimaryBiasNormal(surface), density.direction);
#endif
        }
    }
    uint shadowRays;
#if VRRT_GBUFFER_PRIMARY
    if (weightSum <= 0 ||
        !RtgiMeshVisible(surface, selectedEndpoint, footprint, shadowRays, selectedConnectionCosine))
        return 0;
#else
    if (weightSum <= 0 || !RtgiMeshVisible(surface, selectedEndpoint, footprint, shadowRays))
        return 0;
#endif
    return selectedValue * (weightSum / candidates);
}

float CachedEmitterHitLightPdf(RtgiSurface receiver, RtgiSurface emitter)
{
    // RtgiPass builds this table in ascending (dense instance, primitive)
    // order. CDF construction and its directory do not reorder its entries.
    uint low = 0, high = RtgiMeshInfo.x;
    while (low < high)
    {
        const uint mid = low + (high - low) / 2;
        const RtgiMeshLightEntry entry = RtgiMeshLights[mid];
        if (entry.instance < emitter.instanceIndex ||
            (entry.instance == emitter.instanceIndex && entry.primitive < emitter.primitiveIndex))
            low = mid + 1;
        else
            high = mid;
    }
    if (low >= RtgiMeshInfo.x)
        return 0;
    const RtgiMeshLightEntry entry = RtgiMeshLights[low];
    if (entry.instance != emitter.instanceIndex || entry.primitive != emitter.primitiveIndex || !(entry.area > 0))
        return 0;
    const float3 delta = emitter.position - receiver.position;
    const float distanceSquared = dot(delta, delta);
    if (!(distanceSquared > 0))
        return 0;
    // RtgiTraceClosest already oriented double-sided emitter normals toward
    // this ray; single-sided back faces cannot be committed by that query.
    const float emitterCos = dot(emitter.geometricNormal, -delta * rsqrt(distanceSquared));
    const float pmf = entry.pmf;
    return emitterCos > 0 ? (pmf / entry.area) * distanceSquared / emitterCos : 0;
}

float3 CachedPrimaryEmitterHit(RtgiSurface primary, RtgiSurface hit, float3 direction, bool specularPath,
                               uint candidates)
{
    if (RtgiMisc.y == 2u)
        return 0; // The diagnostic NEE bypasses all occlusion.
    const MaterialGpuData mat = RtgiMaterials[hit.materialIndex];
    if (mat.alphaMode == 1u || !any(mat.emissiveRadiance > 0))
        return 0;
    const float pB = CachedEmitterBsdfPdf(primary, direction, specularPath);
    if (!(pB > 0))
        return 0;
    const float pL = CachedEmitterHitLightPdf(primary, hit);
    // A genuine emissive mesh absent from the proposal has pL=0 and full BSDF
    // weight. Analytic rect panels are raster-only and cannot enter this branch.
    const float mis = CachedEmitterPowerWeight(pB / max(candidates, 1u), pL);
    if (!(mis > 0))
        return 0;
    float3 radiance = mat.emissiveRadiance;
    if ((mat.flags & 16u) != 0u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.emissiveSrv)];
        radiance *= texture.SampleLevel(RtgiSampler, hit.uv, 0).rgb;
    }
    // Match mesh NEE's existing BRDF target. The correlated-G throughput in
    // CachedSampleSpecular is reserved for P1 reflected lighting, unchanged.
    const float3 f0 = lerp(.04.xxx, primary.albedo, primary.metallic);
    float3 f;
    if (specularPath)
        f = EvaluateSpecularBRDF(primary.shadingNormal, primary.view, direction, primary.albedo, primary.metallic,
                                 primary.roughness, f0);
    else
    {
        const float3 fresnel = F_Schlick(saturate(dot(primary.view, normalize(primary.view + direction))), f0);
        f = EvaluateDiffuseBRDF(primary.albedo, primary.metallic, fresnel);
    }
    const float3 value = f * radiance * (RtgiProjectedCosine(primary, direction) * mis / pB);
    return all(isfinite(value)) ? value : 0;
}

#endif
