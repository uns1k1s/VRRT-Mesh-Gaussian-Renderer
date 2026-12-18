// Guided and non-BSDF proposals generate their own primary sample. No published ray is consumed here.
[numthreads(64, 1, 1)]
void CSTracePath(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 pixel;
    uint ordinal, result, guide;
    if (!VrrtMappedTask(group, lane, pixel, ordinal, result, guide))
        return;
    const uint a = VrrtTraceAuxiliaryIndex(result);
    const uint b = a + PathCapacity;

    VrrtQueries = VrrtP0 = 0;
    VrrtRoute = 0;
    VrrtSequence = SequenceAt(pixel) + ordinal;
    VrrtSampleSeed = CachedPathInfo.w ^ VrrtSequence;

    VrrtRayAnchor anchor;
    VrrtShadingFrame frame;
    VrrtLobeMaterial material;
    SurfaceFootprint footprint;
    VrrtIncident incident = (VrrtIncident)0;
    const bool valid = VrrtLoadProposalPrimary(pixel, anchor, frame, material, footprint);
    if (!ordinal)
    {
        IntegrationData.Store4(
            guide * 16, valid ? asuint(float4(frame.shadingNormal, mul(NrdViewProj, float4(anchor.position, 1)).w))
                              : uint4(0, 0, 0, 0x7fc00001u));
    }
    if (!valid)
    {
        RayPlanes[a] = 0;
        return;
    }
#if CACHED_BSDF_EMITTERS
    const float pd = VrrtDiffuseProbability(frame, material);
    const bool specular = VrrtSpecularTrial(pixel, VrrtSequence, pd);
    const uint weight = VrrtSignedWeight(pd, specular);
#else
    const float pd = 0;
    const SecondaryLobeSample chosen = SampleSecondaryLobe(pixel, material.albedo, material.metallic);
    const bool specular = chosen.specular;
    const uint weight = asuint(chosen.weight) | (uint(specular) << 31);
#endif
    RayFootprint ray;
    float3 origin, direction, throughput;
    if (VrrtProposalRay(pixel, specular, anchor, frame, material, footprint, origin, direction, ray, throughput))
    {
        incident = VrrtTraceIncident(pixel, material.roughness, pd, specular, origin, direction, ray
#if CACHED_PRIMARY_EMITTER_MIS
                                     ,
                                     anchor, frame, material
#endif
        );
    }
    IntegrationData.Store4(result * 16, uint4(asuint(throughput), weight));
#if CACHED_PRIMARY_EMITTER_MIS
    RayPlanes[b].xyz = asuint(incident.emitter);
#endif
    RayPlanes[a] = asuint(float4(incident.radiance, incident.hitT));
}
