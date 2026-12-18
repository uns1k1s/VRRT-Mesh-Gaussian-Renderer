// Local signal generation; no NRD source or denoiser is included.
// One-bounce P0 -> P1 diffuse GI, optionally including directly visible environment.
Texture2D<float> RtgiDepth : register(t0);
Texture2D<float4> RtgiNormal : register(t1);
Texture2D<float4> RtgiMaterial : register(t2);
Texture2D<float4> RtgiAlbedo : register(t3);
#if VRRT_GBUFFER_PRIMARY
Texture2D<uint> RtgiRasterSurface : register(t10);
#else
Texture2D<uint4> RtgiRasterSurface : register(t10);
#endif
SamplerState RtgiSampler : register(s0);

#define RTGI_CB_REGISTER b0
#include "rtgi_constants.hlsli"

#define RTGI_LAMBERTIAN_REFERENCE (RtgiSampling.y != 0)
#define RTGI_DEBUG_SURFACE RtgiMisc.z
#include "rtgi_hit.hlsli"
#include "rtgi_lighting.hlsli"
#include "rtgi_rng.hlsli"

#include "rtgi_primary.hlsli"
#ifdef NRD_RUNTIME
#include "NRD.hlsli"
#endif
Texture2D<float4> NrdRawDiffuse : register(t24);
Texture2D<float4> NrdRawSpecular : register(t25);
Texture2D<float4> NrdMotion : register(t26);
Texture2D<float4> NrdGeometricDistance : register(t27);
Texture2D<float4> NrdReflectionAux : register(t28);
Texture2D<float4> NrdDiffuseGuide : register(t29);
#include "nrd_signal_outputs.hlsli"
float NrdLobeDistance(RtgiSurface surface, float3 direction, SurfaceFootprint footprint, out bool miss)
{
    miss = false;
    if (!(RtgiProjectedCosine(surface.geometricNormal, surface.shadingNormal, surface.view, direction) > 0))
        return 0;
    RayQuery<RAY_FLAG_NONE> query;
#if VRRT_GBUFFER_PRIMARY
    const float3 origin = VrrtSpawnOrigin(surface, direction);
#else
    const float3 origin = RtgiSpawnOrigin(surface);
#endif
    RtgiQueryClosest(origin, direction, 0, NrdParams.x, ParallelFootprint(footprint), RtgiTLAS, query);
    miss = query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
    if (miss)
        return 65504.;
    return min(65504., length(origin + direction * query.CommittedRayT() - surface.position));
}
struct PhysicalSignal
{
    float4 diffuse, specular, normal, material;
    float viewZ;
    uint flags;
};

PhysicalSignal WritePhysicalSignal(uint2 p)
{
    RtgiSurface surface;
    SurfaceFootprint footprint;
    if (!RtgiPrimarySurface(p, surface, footprint))
    {
        NrdDiffuseOut[p] = 0;
        NrdSpecularOut[p] = 0;
        NrdNormalOut[p] = 0;
        NrdViewZOut[p] = 0;
        NrdMaterialOut[p] = 0;
        NrdFlagsOut[p] = 0;
        if (!HasRasterNrdMotion())
            NrdMotionOut[p] = 0;
        if ((NrdInfo.w & 1024) != 0)
            NrdDistancesOut[p] = 0;
        if ((NrdInfo.w & 2048) != 0)
            NrdDirectSpecularDistance[p] = 0;
        return (PhysicalSignal)0;
    }
    uint flags = 1u | NrdInfo.w;
    float diffDistance = 0, specDistance = 0;
    const float3 f0 = lerp(float3(.04, .04, .04), surface.albedo, surface.metallic);
    if (NrdInfo.y != 0 && any((1 - f0) * (1 - surface.metallic) * surface.albedo > 0))
    {
        if ((NrdInfo.w & 16384u) != 0)
        {
            diffDistance = NrdDiffuseGuide[p].w;
            flags |= 2u;
            if (diffDistance >= 65504.f)
                flags |= 128u;
        }
        else
        {
            const float2 u = float2(RtgiUnit(p, NrdInfo.x, 0, 40), RtgiUnit(p, NrdInfo.x, 0, 41));
            const BSDFSample sample =
                SampleDiffuseCosine(surface.shadingNormal, surface.view, u, surface.albedo, surface.metallic, f0);
            bool miss;
            diffDistance = NrdLobeDistance(surface, sample.direction, footprint, miss);
            flags |= 2u | 8u;
            if (miss)
                flags |= 128u;
        }
    }
    float3 specular = 0;
    const bool specActive = NrdInfo.z != 0 &&
                            (NrdParams.z > 1. || surface.roughness < (NrdParams.z != 0 ? 1. : NrdParams.y)) &&
                            ((NrdInfo.w & 2048) == 0 || (NrdInfo.w & 8192) != 0);
    if (specActive)
    {
        if ((NrdInfo.w & 512) != 0)
        {
            specDistance = NrdReflectionAux[p].w;
            flags |= 4u | 16u;
            if (specDistance >= 65504)
                flags |= 256u;
        }
        else
        {
#ifdef NRD_RUNTIME
            specDistance = NRD_FrontEnd_SpecHitDistAveraging_Begin();
            [loop] for (uint distanceSample = 0; distanceSample < (NrdParams.z != 0 ? 4u : 1u); ++distanceSample)
            {
#else
            const uint distanceSample = 0;
#endif
                float3 direction = reflect(-surface.view, surface.shadingNormal);
                if (NrdParams.z != 0)
                {
                    float3 T, B;
                    BuildRtgiFrame(surface.shadingNormal, T, B);
                    const float3 v = float3(dot(surface.view, T), dot(surface.view, B),
                                            dot(surface.view, surface.shadingNormal));
                    const float alpha = clamp(surface.roughness * surface.roughness, 1e-4, 1.);
                    const float3 h = SampleGGXVNDF(v, alpha, alpha, RtgiUnit(p, NrdInfo.x, distanceSample, 42),
                                                   RtgiUnit(p, NrdInfo.x, distanceSample, 43));
                    direction = normalize(
                        reflect(-surface.view, normalize(T * h.x + B * h.y + surface.shadingNormal * h.z)));
                }
                bool miss;
                const float distance = NrdLobeDistance(surface, direction, footprint, miss);
#ifdef NRD_RUNTIME
                NRD_FrontEnd_SpecHitDistAveraging_Add(specDistance, distance);
#else
            specDistance = distance;
#endif
                flags |= 4u | 16u;
                if (miss)
                    flags |= 256u;
#ifdef NRD_RUNTIME
            }
            NRD_FrontEnd_SpecHitDistAveraging_End(specDistance);
#endif
        }
        specular = (NrdInfo.w & 8192) != 0 ? NrdRawSpecular.Load(int3(p, 0)).rgb : 0;
        // Primary sun NEE is deterministic direct lighting, not a noisy
        // reflected path. Split it before NRD; preserve the quantized Raw sum.
        if ((NrdInfo.w & 512) != 0 && (NrdInfo.w & 65536u) == 0)
            specular -= min(specular, NrdReflectionAux[p].rgb);
        if (NrdParams.z == 0)
            specular *= F_Schlick(saturate(dot(surface.view, surface.shadingNormal)), f0);
    }
    // Direct NEE specular tracking must use a specular-lobe ray, not the
    // distance of a light selected primarily for its diffuse contribution.
    if ((NrdInfo.w & 2048) != 0)
    {
        float directSpecDistance = 0;
        if ((NrdInfo.w & 512) != 0 && NrdParams.z != 0 && (NrdParams.z > 1. || surface.roughness < 1.))
            directSpecDistance = NrdReflectionAux[p].w;
        else
        {
            float3 T, B;
            BuildRtgiFrame(surface.shadingNormal, T, B);
            const float3 v =
                float3(dot(surface.view, T), dot(surface.view, B), dot(surface.view, surface.shadingNormal));
            const float a = clamp(surface.roughness * surface.roughness, 1e-4, 1.);
            const float3 h = SampleGGXVNDF(v, a, a, RtgiUnit(p, NrdInfo.x, 0, 44), RtgiUnit(p, NrdInfo.x, 0, 45));
            const float3 direction =
                normalize(reflect(-surface.view, normalize(T * h.x + B * h.y + surface.shadingNormal * h.z)));
            bool miss;
            directSpecDistance = NrdLobeDistance(surface, direction, footprint, miss);
        }
        NrdDirectSpecularDistance[p] = directSpecDistance;
        flags |= 4u;
    }
    const float4 rawDiffuse = NrdInfo.y != 0 && (NrdInfo.w & 4096) != 0 ? NrdRawDiffuse.Load(int3(p, 0)) : 0;
    float3 diffuse = rawDiffuse.rgb;
    // A selected cached-path lobe can have NEE radiance even when its BSDF ray
    // points below the surface. Keep that RGB and its genuine zero hit distance.
    // NRD reconstructs the missing distance while retaining the input radiance.
    const bool legacySingleRay = (NrdInfo.w & 32768u) != 0 && (NrdInfo.w & 65536u) == 0;
    if (legacySingleRay && diffDistance == 0)
        diffuse = 0;
    else if (legacySingleRay && rawDiffuse.a > 0)
    {
        // The primary sun remains deterministic when diffuse traversal is skipped.
        const float3 F = F_Schlick(saturate(dot(surface.view, normalize(surface.view + RtgiSunDirCosR.xyz))), f0);
        const float3 primarySun =
            EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F) * rawDiffuse.a * RtgiSunIrradiance.rgb;
        diffuse = max(diffuse - primarySun, 0);
    }

    float4 clip = mul(NrdViewProj, float4(surface.position, 1));
    const PhysicalSignal signal = {float4(diffuse, diffDistance), float4(specular, specDistance),
        float4(surface.shadingNormal, specActive && NrdParams.z == 0 ? 0 : surface.roughness),
        float4(surface.albedo, surface.metallic), clip.w, flags};
    NrdDiffuseOut[p] = signal.diffuse;
    NrdSpecularOut[p] = signal.specular;
    NrdNormalOut[p] = signal.normal;
    NrdViewZOut[p] = signal.viewZ;
    NrdMaterialOut[p] = signal.material;
    if (!HasRasterNrdMotion())
        StoreNrdMotion(p, NrdMotion[p], clip.w);
    if ((NrdInfo.w & 1024) != 0)
        NrdDistancesOut[p] = float4(NrdInfo.y != 0 ? NrdGeometricDistance.Load(int3(p, 0)).x : 0, diffDistance,
                                    specDistance, surface.roughness);
    NrdFlagsOut[p] = flags;
    return signal;
}

[numthreads(8, 8, 1)]
void CSPack(uint2 p : SV_DispatchThreadID)
{
    if (all(p < uint2(RtgiTexSize)))
        WritePhysicalSignal(p);
}

#ifdef NRD_RUNTIME
[numthreads(8, 8, 1)]
void CSPackReblur(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= uint2(RtgiTexSize)))
        return;
    const PhysicalSignal signal = WritePhysicalSignal(p);
    if (!signal.flags)
    {
        PreparedDiffuse[p] = 0;
        PreparedSpecular[p] = 0;
        PreparedNormal[p] = NRD_FrontEnd_PackNormalAndRoughness(float3(0, 0, 1), 0, 0);
        PreparedViewZ[p] = 1e6;
        return;
    }
    PrepareReblur(p, signal.diffuse, signal.specular, signal.normal, signal.material, signal.viewZ, signal.flags);
}
#endif
