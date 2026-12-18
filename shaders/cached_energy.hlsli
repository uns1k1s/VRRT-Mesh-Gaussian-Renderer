#ifndef CACHED_ENERGY_HLSLI
#define CACHED_ENERGY_HLSLI

float GetGgxDirectionalAlbedo(float roughness, float NoV)
{
    float a = saturate(roughness * roughness);
    NoV = saturate(NoV);

    float P0 = 0.118279716 + NoV * (-0.0734542982 + NoV * (-1.23538709 + NoV * (2.68416424 + NoV * -1.53020219)));
    float P1 = 0.521229221 + NoV * (4.07235657 + NoV * (-9.42805642 + NoV * 6.1811558));
    float P2 = -1.09054096 + NoV * (3.11982197 + NoV * -3.06561452);
    float P3 = 3.69325704 + NoV * 3.16781228;
    float P4 = -1.61330299;
    float P = P0 + a * (P1 + a * (P2 + a * (P3 + a * P4)));

    float Q0 = NoV * (-1.03743405 + NoV * (-2.81118631 + NoV * (-0.951232433 + NoV * 3.30048115)));
    float Q1 = 1.03497508 + NoV * (11.8604721 + NoV * (-2.80723625 + NoV * -3.39815293));
    float Q2 = -2.94789186 + NoV * (-7.33046764 + NoV * 6.04505656);
    float Q3 = 3.98680103 + NoV * 3.76197424;
    float Q4 = -1.76042778;
    float Q = Q0 + a * (Q1 + a * (Q2 + a * (Q3 + a * Q4)));

    return saturate(1.0 - a * NoV * P * ml::Math::PositiveRcp(NoV * NoV + a * Q));
}

float3 GetSpecularEnergyCompensation(float3 baseColor, float metalness, float roughness, float NoV, float VoH)
{
    // Turquin's approximation: reuse the single-scattering lobe and its sampling PDF.
    // https://blog.selfshadow.com/publications/turquin/ms_comp_final.pdf
    float E = GetGgxDirectionalAlbedo(roughness, NoV);

    // Compensate the dielectric and metal endpoints before interpolating by metalness
    float3 Fdielectric = ml::BRDF::FresnelTerm(ML_RF0_DIELECTRICS.xxx, VoH);
    float3 Fmetal = ml::BRDF::FresnelTerm(baseColor, VoH);
    float3 Fms = lerp(Fdielectric * ML_RF0_DIELECTRICS, Fmetal * baseColor, metalness);

    float3 Rf0 = lerp(ML_RF0_DIELECTRICS, baseColor, metalness);
    float3 F = ml::BRDF::FresnelTerm(Rf0, VoH);

    return 1.0 + Fms * ml::Math::PositiveRcp(F) * (ml::Math::PositiveRcp(E) - 1.0);
}

#endif
