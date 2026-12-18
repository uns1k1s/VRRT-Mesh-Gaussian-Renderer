#ifndef RTGI_BSDF_HLSLI
#define RTGI_BSDF_HLSLI

#ifndef RTGI_LAMBERTIAN_REFERENCE
#define RTGI_LAMBERTIAN_REFERENCE false
#endif

// The valid reflection domain is the intersection of the two oriented hemispheres.
float RtgiProjectedCosine(float3 Ng, float3 Ns, float3 V, float3 L)
{
    const float ngV = dot(Ng, V), nsV = dot(Ns, V), ngL = dot(Ng, L), nsL = dot(Ns, L);
    if (!(ngV > 0 && nsV > 0 && ngL > 0 && nsL > 0))
        return 0;
    return nsL;
}

#include "pbr_brdf.hlsli"

static const float RTGI_PI = 3.14159265358979323846f;
static const uint RTGI_LOBE_DIFFUSE = 0u;
static const uint RTGI_LOBE_SPECULAR = 1u;
static const uint RTGI_SAMPLE_VALID = 1u;
static const uint RTGI_SAMPLE_BELOW_SURFACE = 2u;
static const uint RTGI_SAMPLE_NUMERIC = 4u;

struct BSDFSample
{
    float3 direction;
    float3 value;
    float pdf;
    uint lobeType;
    uint flags;
};

// z=N, T=normalize(cross(up,N)), B=cross(N,T); up=Z unless |N.z|>=.999, then X.
void BuildRtgiFrame(float3 N, out float3 T, out float3 B)
{
    const float3 up = abs(N.z) < .999f ? float3(0, 0, 1) : float3(1, 0, 0);
    T = normalize(cross(up, N));
    B = cross(N, T);
}

// BRDF only: (1-F)(1-metallic)*albedo/pi. No incident cosine or PDF factor.
float3 EvaluateDiffuseBRDF(float3 albedo, float metallic, float3 fresnel)
{
    if (RTGI_LAMBERTIAN_REFERENCE)
        return albedo / RTGI_PI;
    return (1.0f - fresnel) * (1.0f - metallic) * albedo / RTGI_PI;
}

float EvaluateDiffusePdf(float3 N, float3 L)
{
    const float NoL = dot(N, L);
    return NoL > 0.0f ? NoL / RTGI_PI : 0.0f;
}

// Full cosine estimator. value=fd*NoL/pdf; for cosine sampling this equals
// (1-F_Schlick(V*H,F0))*(1-metallic)*albedo, with H=normalize(V+direction).
BSDFSample SampleDiffuseCosine(float3 N, float3 V, float2 randomSample, float3 albedo, float metallic, float3 F0)
{
    BSDFSample result = (BSDFSample)0;
    result.lobeType = RTGI_LOBE_DIFFUSE;

    const float u1 = randomSample.x;
    const float u2 = randomSample.y;
    const float r = sqrt(u1);
    const float phi = 2.0f * RTGI_PI * u2;
    const float3 local = float3(r * cos(phi), r * sin(phi), sqrt(max(0.0f, 1.0f - u1)));

    float3 T, B;
    BuildRtgiFrame(N, T, B);
    const float3 direction = normalize(T * local.x + B * local.y + N * local.z);
    if (!all(isfinite(direction)))
    {
        result.flags = RTGI_SAMPLE_NUMERIC;
        return result;
    }

    const float NoL = dot(N, direction);
    if (!(NoL > 0.0f))
    {
        result.flags = RTGI_SAMPLE_BELOW_SURFACE;
        return result;
    }

    const float3 H = normalize(V + direction);
    const float VoH = clamp(dot(V, H), 0.0f, 1.0f);
    const float3 F = F_Schlick(VoH, F0);
    const float3 fd = EvaluateDiffuseBRDF(albedo, metallic, F);
    const float pdf = EvaluateDiffusePdf(N, direction);
    if (!(pdf > 0.0f) || !isfinite(pdf))
    {
        result.flags = RTGI_SAMPLE_NUMERIC;
        return result;
    }

    const float3 value = fd * NoL / pdf;
    if (!all(isfinite(value)))
    {
        result.flags = RTGI_SAMPLE_NUMERIC;
        return result;
    }

    result.direction = direction;
    result.value = value;
    result.pdf = pdf;
    result.flags = RTGI_SAMPLE_VALID;
    return result;
}

// Heitz 2018 VNDF sampling, shared verbatim with the existing Reflection path.
float3 SampleGGXVNDF(float3 Ve, float alphaX, float alphaY, float u1, float u2)
{
    const float3 Vh = normalize(float3(alphaX * Ve.x, alphaY * Ve.y, Ve.z));
    const float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    const float3 T1 = lensq > 0 ? float3(-Vh.y, Vh.x, 0) * rsqrt(lensq) : float3(1, 0, 0);
    const float3 T2 = cross(Vh, T1);
    const float r = sqrt(u1), phi = 2 * RTGI_PI * u2;
    float t1 = r * cos(phi), t2 = r * sin(phi);
    const float s = .5f * (1 + Vh.z);
    t2 = (1 - s) * sqrt(max(0, 1 - t1 * t1)) + s * t2;
    const float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0, 1 - t1 * t1 - t2 * t2)) * Vh;
    return normalize(float3(alphaX * Nh.x, alphaY * Nh.y, max(0, Nh.z)));
}

float RtgiSpecularProbability(float3 albedo, float metallic, float3 F0)
{
    const float3 diffuse = (1 - F0) * (1 - metallic) * albedo;
    const float sum = dot(diffuse, float3(.2126, .7152, .0722)) + dot(F0, float3(.2126, .7152, .0722));
    return sum > 0 ? saturate(dot(F0, float3(.2126, .7152, .0722)) / sum) : 0;
}

float3 EvaluateSpecularBRDF(float3 N, float3 V, float3 L, float3 albedo, float metallic, float roughness, float3 F0)
{
    const float NoL = dot(N, L), NoV = dot(N, V);
    if (NoL <= 0 || NoV <= 0 || dot(V + L, V + L) <= 1e-20f)
        return 0;
    const float3 H = normalize(V + L);
    const float D = D_GGX(saturate(dot(N, H)), roughness);
    const float G = G_Smith(NoL, NoV, roughness);
    const float3 F = F_Schlick(saturate(dot(V, H)), F0);
    return D * G * F / max(4 * NoL * NoV, 1e-20f);
}

float3 EvaluateBSDF(float3 N, float3 V, float3 L, float3 albedo, float metallic, float roughness)
{
    if (dot(N, L) <= 0 || dot(N, V) <= 0 || dot(V + L, V + L) <= 1e-20f)
        return 0;
    if (RTGI_LAMBERTIAN_REFERENCE)
        return albedo / RTGI_PI;
    const float3 F0 = lerp(float3(.04, .04, .04), albedo, metallic);
    const float3 H = normalize(V + L);
    const float3 F = F_Schlick(saturate(dot(V, H)), F0);
    return EvaluateDiffuseBRDF(albedo, metallic, F) +
           EvaluateSpecularBRDF(N, V, L, albedo, metallic, roughness, F0);
}

float EvaluateBSDFPdf(float3 N, float3 V, float3 L, float3 albedo, float metallic, float roughness)
{
    if (RTGI_LAMBERTIAN_REFERENCE)
        return EvaluateDiffusePdf(N, L);
    const float NoL = dot(N, L), NoV = dot(N, V);
    if (NoL <= 0 || NoV <= 0 || dot(V + L, V + L) <= 1e-20f)
        return 0;
    const float3 F0 = lerp(float3(.04, .04, .04), albedo, metallic);
    const float pSpec = RtgiSpecularProbability(albedo, metallic, F0);
    const float3 H = normalize(V + L);
    const float VoH = dot(V, H);
    if (VoH <= 0)
        return 0;
    const float alpha = max(roughness * roughness, .002025f);
    const float specPdf = G1_GGX(NoV, alpha) * D_GGX(saturate(dot(N, H)), roughness) / max(4 * NoV, 1e-20f);
    const float pdf = (1 - pSpec) * EvaluateDiffusePdf(N, L) + pSpec * specPdf;
    return isfinite(pdf) && pdf > 0 ? pdf : 0;
}

BSDFSample SampleBSDF(float3 N, float3 V, float3 randomSample, float3 albedo, float metallic, float roughness)
{
    if (RTGI_LAMBERTIAN_REFERENCE)
        return SampleDiffuseCosine(N, V, randomSample.yz, albedo, 0, 0);
    const float3 F0 = lerp(float3(.04, .04, .04), albedo, metallic);
    const float pSpec = RtgiSpecularProbability(albedo, metallic, F0);
    BSDFSample result;
    if (randomSample.x < pSpec)
    {
        result = (BSDFSample)0;
        result.lobeType = RTGI_LOBE_SPECULAR;
        float3 T, B;
        BuildRtgiFrame(N, T, B);
        const float3 Ve = normalize(float3(dot(V, T), dot(V, B), dot(V, N)));
        const float alpha = max(roughness * roughness, .002025f);
        const float3 Ht = SampleGGXVNDF(Ve, alpha, alpha, randomSample.y, randomSample.z);
        const float3 H = normalize(T * Ht.x + B * Ht.y + N * Ht.z);
        result.direction = normalize(reflect(-V, H));
    }
    else
        result = SampleDiffuseCosine(N, V, randomSample.yz, albedo, metallic, F0);

    result.pdf = EvaluateBSDFPdf(N, V, result.direction, albedo, metallic, roughness);
    const float NoL = dot(N, result.direction);
    if (result.pdf <= 0 || NoL <= 0 || !all(isfinite(result.direction)) || !isfinite(result.pdf))
    {
        result.value = 0;
        result.pdf = 0;
        result.flags = RTGI_SAMPLE_BELOW_SURFACE;
        return result;
    }
    result.value = EvaluateBSDF(N, V, result.direction, albedo, metallic, roughness) * NoL / result.pdf;
    result.flags = all(isfinite(result.value)) ? RTGI_SAMPLE_VALID : RTGI_SAMPLE_NUMERIC;
    if (!all(isfinite(result.value)))
    {
        result.value = 0;
        result.pdf = 0;
    }
    return result;
}

#endif
