#ifndef PBR_BRDF_HLSLI
#define PBR_BRDF_HLSLI

// glTF metallic-roughness: perceptual r -> GGX alpha=r^2 exactly once.
// Keep the existing .045 roughness floor for finite raster highlights.
float D_GGX(float NoH, float roughness)
{
    float alpha = max(roughness * roughness, .002025f);
    float a2 = alpha * alpha;
    float n2 = NoH * NoH;
    // Equivalent to n2*(a2-1)+1; avoids cancellation near NoH=1.
    float d = (1.0f - n2) + n2 * a2;
    return a2 / (3.14159265359f * d * d);
}

float G1_GGX(float NoX, float alpha)
{
    float a2 = alpha * alpha;
    return 2.0f * NoX / max(NoX + sqrt(a2 + (1.0f - a2) * NoX * NoX), 1e-20f);
}

float G_Smith(float NoL, float NoV, float roughness)
{
    float alpha = max(roughness * roughness, .002025f);
    // Separable Smith GGX, also used by the existing BRDF integration LUT.
    return G1_GGX(NoL, alpha) * G1_GGX(NoV, alpha);
}

float3 F_Schlick(float VoH, float3 F0)
{
    return F0 + (1.0f - F0) * pow(1.0f - VoH, 5.0f);
}

float3 EvaluateDirectBrdf(float3 N, float3 V, float3 L, float3 albedo, float metallic, float roughness, float3 F0,
                          out float3 diffuse)
{
    const float NoL = max(dot(N, L), 0.0f);
    const float NoV = max(dot(N, V), 0.0f);
    const float3 H = normalize(V + L);
    const float NoH = max(dot(N, H), 0.0f);
    const float VoH = max(dot(V, H), 0.0f);
    const float3 F = F_Schlick(VoH, F0);
    const float D = D_GGX(NoH, roughness);
    const float G = G_Smith(NoL, NoV, roughness);
    const float3 specular = D * G * F / (4.0f * max(NoL, 1e-5f) * max(NoV, 1e-5f));
    const float3 kD = (1.0f - F) * (1.0f - metallic);
    diffuse = kD * albedo / 3.14159265359f;
    return (diffuse + specular) * NoL;
}

float3 DiffuseIblWeight(float3 F0, float metallic)
{
    // Lambert/SH approximation: glTF diffuse color=(1-F0)*(1-metal)*baseColor.
    // Independent of the directional light. This is not a hemisphere integration
    // of the full angular Fresnel diffuse BRDF or multi-scattering compensation.
    return (1.0f - F0) * (1.0f - metallic);
}
#endif
