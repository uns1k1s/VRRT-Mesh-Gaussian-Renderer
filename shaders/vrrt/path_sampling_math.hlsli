#ifndef VRRT_PATH_SAMPLING_MATH_HLSLI
#define VRRT_PATH_SAMPLING_MATH_HLSLI

#include "../rtgi_bsdf.hlsli"
#define ML_NAMESPACE
#include "../vendor/MathLib/ml.hlsli"
#undef ML_NAMESPACE
#include "../cached_energy.hlsli"

float VrrtCosine(VrrtShadingFrame frame, float3 direction)
{
    return RtgiProjectedCosine(frame.geometricNormal, frame.shadingNormal, frame.view, direction);
}

bool VrrtReflectionDomain(VrrtShadingFrame frame, float3 direction)
{
    return VrrtCosine(frame, direction) > 0;
}

static const float VrrtVndfTrim = 0.95;

float3 VrrtLocalDirection(float2 random, float roughness, float3 view, bool specular)
{
    return specular ? reflect(-view, ml::ImportanceSampling::VNDF::GetRay(random, roughness, view, VrrtVndfTrim))
                    : ml::ImportanceSampling::Cosine::GetRay(random);
}

float VrrtDiffuseProbability(VrrtShadingFrame frame, VrrtLobeMaterial material)
{
    float3 albedo, f0;
    ml::BRDF::ConvertBaseColorMetalnessToAlbedoRf0(material.albedo, material.metallic, albedo, f0);
    const float noV = abs(dot(frame.shadingNormal, frame.view));
    const float3 fresnel = ml::BRDF::EnvironmentTerm_Rtg(f0, noV, material.roughness);
    const float diffuse = ml::Color::Luminance(albedo * (1 - fresnel));
    const float specular = ml::Color::Luminance(fresnel);
    const float p = diffuse / max(diffuse + specular, 1e-6);
    return p < .005 ? 0 : clamp(p, .25, .75);
}

bool VrrtSpecularTrial(uint2 pixel, uint sequence, float diffuseProbability)
{
    const float stratum = ml::Sequence::Bayer4x4(pixel, sequence);
    const float jitter = ml::Sequence::Weyl1D(rsqrt(7.0), sequence);
    return frac(stratum + jitter) >= diffuseProbability;
}

BSDFSample VrrtEvaluateLocalSample(VrrtLobeMaterial material, float3x3 basis, float3 view, float3 chosen,
                                   bool specular)
{
    const float roughness = material.roughness;
    // Shared local-direction evaluation. The emitter loop supplies its actual
    // selection weights; the single-candidate Publish supplies constant ones.
    BSDFSample sample = (BSDFSample)0;
    sample.lobeType = specular ? RTGI_LOBE_SPECULAR : RTGI_LOBE_DIFFUSE;
    sample.direction = mul(chosen, basis);
    if (chosen.z <= 0 || view.z <= 0)
        return sample;

    float3 albedo, f0;
    ml::BRDF::ConvertBaseColorMetalnessToAlbedoRf0(material.albedo, material.metallic, albedo, f0);
    const float3 h = normalize(view + chosen);
    const float voH = abs(dot(view, h));
    if (specular)
    {
        const float d = ml::BRDF::DistributionTerm_GGX(roughness, saturate(h.z));
        const float g = ml::BRDF::GeometryTermMod(roughness, chosen.z, view.z, voH, saturate(h.z));
        const float pdf = ml::ImportanceSampling::VNDF::GetPDF(view, saturate(h.z), roughness) / VrrtVndfTrim;
        sample.value = ml::BRDF::FresnelTerm(f0, voH) * (d * g * chosen.z * ml::Math::PositiveRcp(pdf));
        sample.value *= GetSpecularEnergyCompensation(material.albedo, material.metallic, roughness, view.z, voH);
    }
    else
        sample.value = albedo * (RTGI_PI * ml::BRDF::DiffuseTerm_Burley(roughness, chosen.z, view.z, voH));
    sample.flags = RTGI_SAMPLE_VALID;
    return sample;
}

#endif
