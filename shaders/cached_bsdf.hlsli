// Adapted from NVIDIA NRD-Sample RaytracingShared.hlsli.
// Copyright NVIDIA Corporation. See THIRD_PARTY_NOTICES.md.
#define ML_NAMESPACE
#include "vendor/MathLib/ml.hlsli"
#undef ML_NAMESPACE

// NRD-Sample uses the directional reflectance here, so even a dielectric
// contributes more specular samples when viewed at a grazing angle.
float CachedDiffuseProbability(RtgiSurface surface)
{
    float3 albedo, f0;
    ml::BRDF::ConvertBaseColorMetalnessToAlbedoRf0(surface.albedo, surface.metallic, albedo, f0);
    const float noV = abs(dot(surface.shadingNormal, surface.view));
    const float3 fresnel = ml::BRDF::EnvironmentTerm_Rtg(f0, noV, surface.roughness);
    const float diffuse = ml::Color::Luminance(albedo * (1 - fresnel));
    const float specular = ml::Color::Luminance(fresnel);
    const float p = diffuse / max(diffuse + specular, 1e-6);
    return p < .005 ? 0 : clamp(p, .25, .75);
}

#include "cached_energy.hlsli"

#ifdef VRRT_EVALUATE
bool VrrtSpecularTrial(uint2 pixel, uint sequence, float diffuseProbability)
{
    const float stratum = ml::Sequence::Bayer4x4(pixel, sequence);
    const float jitter = ml::Sequence::Weyl1D(rsqrt(7.0), sequence);
    return frac(stratum + jitter) >= diffuseProbability;
}
#endif
