#ifndef VRRT_PATH_EMITTER_MIS_HLSLI
#define VRRT_PATH_EMITTER_MIS_HLSLI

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
float VrrtEmitterBsdfPdf(VrrtShadingFrame frame, VrrtLobeMaterial material, float3 direction, bool specularPath)
{
    if (!VrrtReflectionDomain(frame, direction))
        return 0;
    if (!specularPath)
        return EvaluateDiffusePdf(frame.shadingNormal, direction);
    const float3 h = frame.view + direction;
    if (!(dot(h, h) > 1e-20f))
        return 0;
    const float noH = saturate(dot(frame.shadingNormal, normalize(h)));
    const float noV = dot(frame.shadingNormal, frame.view);
    const float alpha = clamp(material.roughness * material.roughness, 1e-4f, 1);
    const float a2 = alpha * alpha, n2 = noH * noH;
    const float d = (1 - n2) + n2 * a2;
    const float distribution = a2 / (RTGI_PI * d * d);
    const float pdf = G1_GGX(noV, alpha) * distribution / (4 * noV);
    return isfinite(pdf) && pdf > 0 ? pdf : 0;
}

float3 VrrtPrimaryMeshLighting(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint2 pixel,
                               uint seed, uint candidates, SurfaceFootprint footprint, bool specularPath)
{
    if (RtgiMeshInfo.x == 0 || candidates == 0)
        return 0;
    float weightSum = 0;
    float3 selectedValue = 0, selectedEndpoint = 0;
    float selectedConnectionCosine = 0;
    [loop] for (uint i = 0; i < candidates; ++i)
    {
        const uint channel = 48u + i * 4u;
        float3 endpoint, diffuse;
        VrrtMeshCandidateDensity density;
        const float3 total = VrrtMeshCandidateWithDensity(
            anchor, frame, material, RtgiRandomWord(pixel, seed, 0, channel),
            float2(RtgiUnit(pixel, seed, 0, channel + 1), RtgiUnit(pixel, seed, 0, channel + 2)), footprint,
            endpoint, diffuse, density, R7GroupRandom(pixel, seed, 0, channel));
        float3 value = specularPath ? max(total - diffuse, 0) : diffuse;
        if (density.bsdfSupported && any(value > 0))
        {
            const float pB = VrrtEmitterBsdfPdf(frame, material, density.direction, specularPath);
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
            selectedConnectionCosine = dot(frame.geometricNormal, density.direction);
        }
    }
    uint shadowRays;
    if (weightSum <= 0 ||
        !VrrtMeshVisible(anchor, frame, selectedEndpoint, footprint, shadowRays, selectedConnectionCosine))
        return 0;
    return selectedValue * (weightSum / candidates);
}

float3 VrrtPrimaryEmitterHit(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                             VrrtHitRef hit, float3 emitterPosition, float3 emitterNormal, uint materialIndex,
                             float2 uv, float3 direction, bool specularPath, uint candidates)
{
    if (RtgiMisc.y == 2u)
        return 0; // The diagnostic NEE bypasses all occlusion.
    const MaterialGpuData mat = RtgiMaterials[materialIndex];
    if (mat.alphaMode == 1u || !any(mat.emissiveRadiance > 0))
        return 0;
    const float pB = VrrtEmitterBsdfPdf(frame, material, direction, specularPath);
    if (!(pB > 0))
        return 0;
    const float pL = VrrtEmitterHitLightPdf(anchor.position, hit, emitterPosition, emitterNormal);
    // A genuine emissive mesh absent from the proposal has pL=0 and full BSDF
    // weight. Analytic rect panels are raster-only and cannot enter this branch.
    const float mis = CachedEmitterPowerWeight(pB / max(candidates, 1u), pL);
    if (!(mis > 0))
        return 0;
    float3 radiance = mat.emissiveRadiance;
    if ((mat.flags & 16u) != 0u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.emissiveSrv)];
        radiance *= texture.SampleLevel(RtgiSampler, uv, 0).rgb;
    }
    // Match mesh NEE's existing BRDF target. The correlated-G throughput in
    // CachedSampleSpecular is reserved for P1 reflected lighting, unchanged.
    const float3 f0 = lerp(.04.xxx, material.albedo, material.metallic);
    float3 f;
    if (specularPath)
        f = EvaluateSpecularBRDF(frame.shadingNormal, frame.view, direction, material.albedo, material.metallic,
                                 material.roughness, f0);
    else
    {
        const float3 fresnel = F_Schlick(saturate(dot(frame.view, normalize(frame.view + direction))), f0);
        f = EvaluateDiffuseBRDF(material.albedo, material.metallic, fresnel);
    }
    const float3 value = f * radiance * (VrrtCosine(frame, direction) * mis / pB);
    return all(isfinite(value)) ? value : 0;
}

#endif
