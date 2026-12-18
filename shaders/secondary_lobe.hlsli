#ifndef SECONDARY_LOBE_HLSLI
#define SECONDARY_LOBE_HLSLI
struct SecondaryLobeSample
{
    bool specular;
    float weight;
};

// One shared trial determines the lobe and its inverse selection probability.
SecondaryLobeSample SampleSecondaryLobe(uint2 pixel, float3 albedo, float metallic)
{
    const bool singleRay = (RtgiTransportFlags & 32u) != 0;
    if (!singleRay && (RtgiTransportFlags & 8u) == 0)
    {
        const SecondaryLobeSample full = {true, 1};
        return full;
    }
    const float3 luma = float3(.2126, .7152, .0722);
    const float d = dot(albedo, luma) * (1 - metallic);
    const float s = lerp(.04, dot(albedo, luma), metallic);
    const float floorP = singleRay ? .25f : .2f;
    const float p = d <= 0 ? 1 : clamp(s / max(s + d, 1e-8f), floorP, 1 - floorP);
    float pick = RtgiUnit(pixel, RtgiFrameSeed, 0, 31);
    if (singleRay)
    {
        // Every 2x2 mixed-material quad offers both lobes. Rotate the four
        // Bayer strata per frame so each pixel samples its own probability.
        const uint rank = (((pixel.x ^ pixel.y) & 1u) << 1) | (pixel.y & 1u);
        const uint phase = RtgiFrameSeed & 3u;
        pick = (float((rank + phase) & 3u) + pick) * .25f;
    }
    const bool chooseSpecular = pick < p;
    const SecondaryLobeSample sample = {chooseSpecular, rcp(chooseSpecular ? p : 1 - p)};
    return sample;
}
#endif
