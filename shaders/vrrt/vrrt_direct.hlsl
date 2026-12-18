#define VRRT_DIRECT_STAGE 1
#include "path_trace_bindings.hlsli"
#if !CACHED_BSDF_EMITTERS && !CACHED_PRIMARY_EMITTER_MIS
#include "path_mesh_lighting.hlsli"
#endif
#include "path_direct_lighting.hlsli"
#include "direct_primary.hlsli"

float3 IntegrateSample(float3 direct, float3 indirectRadiance, float3 indirectWeight, float q)
{
    return (direct + indirectWeight * indirectRadiance) * q;
}

#if VRRT_PACKED_PATH
float3 EvaluateIndirectWeight(uint2 pixel, uint packed, VrrtShadingFrame frame, VrrtLobeMaterial material,
                              bool specular)
{
    if (packed <= VRRT_DIRECTION_INVALID)
        return 0;
    const float3x3 basis = ml::Geometry::GetBasis(frame.shadingNormal);
    const float3 view = mul(basis, frame.view);
    const float3 chosen = mul(basis, DecodeVrrtDirection(packed));
    return VrrtEvaluateLocalSample(material, basis, view, chosen, specular).value;
}
#endif

[numthreads(64, 1, 1)]
void CSDirectPath(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 pixel;
    uint ordinal, resultIndex, guide;
    if (!VrrtMappedTask(group, lane, pixel, ordinal, resultIndex, guide))
        return;
#if VRRT_PACKED_PATH
    const uint a = VrrtTraceAuxiliaryIndex(resultIndex);
    const uint b = a + PathCapacity;
    const uint2 task = RayPlanes[a].xy;
#if VRRT_PSR
    if (task.y & (PsrCompleted | PsrGuideOnly))
    {
#if MIRROR_DIRECT || PSR_MIXED
        // P1 already includes reflected mesh lights. Only analytic specular
        // belongs outside the image. Both P0 lobes share one visibility test.
        if (task.y & PsrGuideOnly)
        {
#if MIRROR_DIRECT
            NrdDistancesOut[pixel] = 0;
#endif
            return;
        }
#if PSR_MIXED
        const bool mixed = RtgiMaterial[pixel].b < 1;
#else
        const bool mixed = false;
#endif
#if MIRROR_DIRECT
        if (!mixed && ordinal != 0)
            return;
#else
        if (!mixed)
            return;
#endif
        VrrtQueries = VrrtP0 = 0;
        VrrtRoute = 0;
        VrrtRayAnchor p;
        VrrtShadingFrame f;
        VrrtLobeMaterial m;
        SurfaceFootprint fp;
        float3 light = 0;
        if (VrrtLoadDirectPrimary(pixel, p, f, m, fp))
        {
            VrrtSequence = SequenceAt(pixel) + ordinal;
            VrrtSampleSeed = CachedPathInfo.w ^ VrrtSequence;
            const uint word = RtgiRandomWord(pixel, VrrtSampleSeed, 0, 18);
            const float2 area = float2(RtgiUnit(pixel, VrrtSampleSeed, 0, 19), RtgiUnit(pixel, VrrtSampleSeed, 0, 20));
#if PSR_MIXED
            if (mixed)
            {
                float3 diffuseLight;
                if (ordinal == 0)
                {
                    const VrrtLightSplit di = VrrtEvaluateLight(p, f, m, word, area, fp);
                    light = max(di.value - di.diffuse, 0);
                    diffuseLight = di.diffuse;
                }
                else
                    diffuseLight = VrrtDiffuseLight(f, m, VrrtSampleLight(p, f, word, area, fp));
                const float3 direct = diffuseLight + VrrtDirectMesh(pixel, false, p, f, m, fp);
                const float3 diffuse = asfloat(RayPlanes[a].xzw) + direct;
                RayPlanes[a].xzw = asuint(all(isfinite(diffuse)) ? diffuse : 0);
            }
            else
#endif
                light = VrrtSpecularLight(f, m, VrrtSampleLight(p, f, word, area, fp));
        }
#if MIRROR_DIRECT
        if (ordinal == 0)
            NrdDistancesOut[pixel] = float4(clamp(light, 0, 64512), 0);
#endif
#endif
        return;
    }
#endif
    if (!(task.y & PathValidPrimary))
    {
        RayPlanes[b] = uint4(0, 0, 0, PathInvalidTrial);
        return;
    }
#else
    if (VrrtSelector(guide) == 0x7fc00001u)
        return;
#endif

    VrrtQueries = VrrtP0 = 0;
    VrrtRoute = 0;
    VrrtRayAnchor anchor;
    VrrtShadingFrame frame;
    VrrtLobeMaterial material;
    SurfaceFootprint footprint;
    const bool valid = VrrtLoadDirectPrimary(pixel, anchor, frame, material, footprint);
    if (!valid)
    {
#if VRRT_PACKED_PATH
        RayPlanes[b] = uint4(0, 0, 0, PathInvalidTrial);
#else
        const uint rayIndex = VrrtTraceAuxiliaryIndex(resultIndex);
        RayPlanes[rayIndex] = RayPlanes[rayIndex + PathCapacity] = 0;
#endif
#if !VRRT_PACKED_PATH
        IntegrationData.Store4(resultIndex * 16, 0);
#endif
        return;
    }
    VrrtSequence = SequenceAt(pixel) + ordinal;
    VrrtSampleSeed = CachedPathInfo.w ^ VrrtSequence;
#if VRRT_PACKED_PATH
    const bool specular = (task.y & PathSpecular) != 0;
#else
    const bool specular = (VrrtSelector(resultIndex) >> 31) != 0;
#endif
    const float3 direct =
        VrrtDirect(pixel, specular, anchor, frame, material, footprint);
#if MIRROR_DIRECT && VRRT_PSR
    // Repair replaces only the reflected lobe. Never copy the sampled P0
    // diffuse into the substitute specular image.
    if (ordinal == 0 && (task.y & PsrCandidate) && PsrBlurPlane(RtgiMaterial[pixel]))
    {
        float3 light = direct;
        if (!specular)
        {
            const uint word = RtgiRandomWord(pixel, VrrtSampleSeed, 0, 18);
            const float2 area = float2(RtgiUnit(pixel, VrrtSampleSeed, 0, 19), RtgiUnit(pixel, VrrtSampleSeed, 0, 20));
            light = VrrtSpecularLight(frame, material, VrrtSampleLight(anchor, frame, word, area, footprint));
        }
        NrdDistancesOut[pixel] = float4(clamp(light, 0, 64512), 0);
    }
#endif
#if VRRT_PACKED_PATH
    const uint4 gi = RayPlanes[b];
    const float pd = VrrtDiffuseProbability(frame, material);
    const float probability = specular ? 1 - pd : pd;
    const float q = probability > 0 ? rcp(probability) : 0;
    const float3 wi = EvaluateIndirectWeight(pixel, task.x, frame, material, specular);
    const float3 rgb = IntegrateSample(direct, asfloat(gi.xyz), wi, q);
    const uint hitT = gi.w;
    RayPlanes[b] = uint4(asuint(all(isfinite(rgb)) ? rgb : 0), hitT | (uint(specular) << 31));
#else
    const uint a = VrrtTraceAuxiliaryIndex(resultIndex);
    const uint b = a + PathCapacity;
    const uint4 gi = RayPlanes[a];
    const uint4 integration = IntegrationData.Load4(resultIndex * 16);
    float3 illumination = direct;
#if CACHED_PRIMARY_EMITTER_MIS
    illumination += asfloat(RayPlanes[b].xyz);
#endif
    float3 finalRGB =
        (illumination + asfloat(integration.xyz) * asfloat(gi.xyz)) * asfloat(integration.w & 0x7fffffffu);
    RayPlanes[b] = uint4(asuint(all(isfinite(finalRGB)) ? finalRGB : 0), gi.w | (integration.w & 0x80000000u));
#endif
}
