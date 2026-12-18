// Local-direction BSDF evaluation shared by direct and emitter-guided draws.
BSDFSample sample = (BSDFSample)0;
sample.lobeType = specular ? RTGI_LOBE_SPECULAR : RTGI_LOBE_DIFFUSE;
sample.direction = mul(chosen, basis);
#if RTGI_LEGACY_FOOTPRINT
halfVector = surface.shadingNormal;
#endif
if (chosen.z <= 0 || view.z <= 0)
    return sample;

float3 albedo, f0;
ml::BRDF::ConvertBaseColorMetalnessToAlbedoRf0(surface.albedo, surface.metallic, albedo, f0);
const float3 h = normalize(view + chosen);
const float voH = abs(dot(view, h));
if (specular)
{
#if RTGI_LEGACY_FOOTPRINT
    halfVector = mul(h, basis);
#endif
    const float d = ml::BRDF::DistributionTerm_GGX(roughness, saturate(h.z));
    const float g = ml::BRDF::GeometryTermMod(roughness, chosen.z, view.z, voH, saturate(h.z));
    const float pdf = ml::ImportanceSampling::VNDF::GetPDF(view, saturate(h.z), roughness) / trim;
    sample.value = ml::BRDF::FresnelTerm(f0, voH) * (d * g * chosen.z * ml::Math::PositiveRcp(pdf));
    sample.value *= GetSpecularEnergyCompensation(surface.albedo, surface.metallic, roughness, view.z, voH);
}
else
    sample.value = albedo * (RTGI_PI * ml::BRDF::DiffuseTerm_Burley(roughness, chosen.z, view.z, voH));
sample.flags = RTGI_SAMPLE_VALID;
return sample;
