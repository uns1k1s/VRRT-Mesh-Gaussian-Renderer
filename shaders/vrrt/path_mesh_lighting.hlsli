struct VrrtLighting
{
    float3 diffuse;
    float3 specular;
};

struct VrrtMeshSelection
{
    VrrtLighting result;
    float weightSum;
    float3 endpoint;
    float cosine;
};

void VrrtConsiderEmitter(inout VrrtMeshSelection selection, VrrtRayAnchor anchor, VrrtShadingFrame frame,
                         VrrtLobeMaterial material, uint2 pixel, uint seed, SurfaceFootprint footprint,
                         uint channel, uint word)
{
    const float2 random = float2(RtgiUnit(pixel, seed, 0, channel + 1), RtgiUnit(pixel, seed, 0, channel + 2));
    float3 endpoint, diffuse;
    float connectionCosine;
    const float3 total = VrrtMeshCandidate(anchor, frame, material, word, random, footprint, endpoint, diffuse,
                                           connectionCosine, R7GroupRandom(pixel, seed, 0, channel));
    const float weight = dot(total, float3(.2126, .7152, .0722));
    selection.weightSum += weight;
    if (weight > 0 && RtgiUnit(pixel, seed, 0, channel + 3) * selection.weightSum < weight)
    {
        selection.result.diffuse = diffuse / weight;
        selection.result.specular = max(total - diffuse, 0) / weight;
        selection.endpoint = endpoint;
        selection.cosine = connectionCosine;
    }
}

VrrtLighting VrrtVisibleEmitter(VrrtMeshSelection selection, VrrtRayAnchor anchor, VrrtShadingFrame frame,
                                SurfaceFootprint footprint, uint candidates)
{
    uint shadowRays;
    if (selection.weightSum <= 0 ||
        !VrrtMeshVisible(anchor, frame, selection.endpoint, footprint, shadowRays, selection.cosine))
        return (VrrtLighting)0;
    const float scale = selection.weightSum / candidates;
    selection.result.diffuse *= scale;
    selection.result.specular *= scale;
    return selection.result;
}

VrrtLighting VrrtMeshLighting(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint2 pixel,
                              uint seed, uint candidates, SurfaceFootprint footprint)
{
    if (!RtgiMeshInfo.x || !candidates)
        return (VrrtLighting)0;
    VrrtMeshSelection selection = (VrrtMeshSelection)0;
    [loop] for (uint i = 0; i < candidates; ++i)
    {
        const uint channel = 48u + i * 4u;
        VrrtConsiderEmitter(selection, anchor, frame, material, pixel, seed, footprint, channel,
                            RtgiRandomWord(pixel, seed, 0, channel));
    }
    return VrrtVisibleEmitter(selection, anchor, frame, footprint, candidates);
}

#if CACHED_REFINE_GLOSSY && !VRRT_PACKED_PATH
VrrtLighting VrrtGlossyMeshLighting(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                                    uint2 pixel, uint seed, SurfaceFootprint footprint, float primaryRoughness)
{
    if (!RtgiMeshInfo.x)
        return (VrrtLighting)0;
    VrrtMeshSelection selection = (VrrtMeshSelection)0;
    [loop] for (uint i = 0; i < 4; ++i)
    {
        const uint channel = 48u + i * 4u;
        const uint word = primaryRoughness < .12
                              ? (i << 30) | (VrrtEmitterWord(pixel, 0x721f52u, channel) >> 2)
                              : RtgiRandomWord(pixel, seed, 0, channel);
        VrrtConsiderEmitter(selection, anchor, frame, material, pixel, seed, footprint, channel, word);
    }
    return VrrtVisibleEmitter(selection, anchor, frame, footprint, 4);
}
#endif
