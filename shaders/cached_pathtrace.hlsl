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

#ifndef CACHED_PATH_OPTIONS
#define CACHED_PATH_OPTIONS 0
#endif
// Bit mask: 1 diagnostics, 2 single-mesh fast path, 4 compact emitters,
// 8 compile out L1, 16 compile out L2 query and update, 32 primary emitter MIS.
#ifndef CACHED_PATH_STATS
#define CACHED_PATH_STATS (CACHED_PATH_OPTIONS & 1)
#endif
#ifndef CACHED_SINGLE_MESH_FAST
#define CACHED_SINGLE_MESH_FAST (CACHED_PATH_OPTIONS & 2)
#endif
#ifndef CACHED_COMPACT_LIGHTS
#define CACHED_COMPACT_LIGHTS (CACHED_PATH_OPTIONS & 4)
#endif
#ifndef CACHED_PRIMARY_EMITTER_MIS
#define CACHED_PRIMARY_EMITTER_MIS (CACHED_PATH_OPTIONS & 32)
#endif

// Optional independent replay writes a single sink. Its outputs never feed the
// actual frame, the L1 image or SHARC training.
#define CACHED_PREPARED_ONLY (CACHED_PATH_OPTIONS & 0x80000)
#define CACHED_BSDF_EMITTERS (CACHED_PATH_OPTIONS & 256)

// Diagnostic guide.x stores this bit mask as an ordinary integer-valued float.
// Guide.yz store P1 roughness/metallic; guide.w always retains the physical hit distance.
static const uint CACHED_STAT_PRIMARY_VALID = 1u << 0;
static const uint CACHED_STAT_CHOSEN_SPECULAR = 1u << 1;
static const uint CACHED_STAT_P1_HIT = 1u << 2;
static const uint CACHED_STAT_ELIGIBLE = 1u << 3;
static const uint CACHED_STAT_L1_ATTEMPT = 1u << 5;
static const uint CACHED_STAT_L1_HIT = 1u << 6;
static const uint CACHED_STAT_L2_ATTEMPT = 1u << 7;
static const uint CACHED_STAT_L2_HIT = 1u << 8;
static const uint CACHED_STAT_FULL_P1 = 1u << 9;

#define RTGI_CB_REGISTER b0
#include "rtgi_constants.hlsli"
#ifdef VRRT_EVALUATE
// Per invocation, including light selection, secondary shading and cache queries.
static uint VrrtSampleSeed, VrrtSequence;
static bool VrrtSharpPrimary;
static uint VrrtRoute;
static uint4 VrrtP0;
static uint4 VrrtQueries;

#define RtgiFrameSeed VrrtSampleSeed
#endif
#define RTGI_CACHE_CURVATURE 1
#define RTGI_MATERIAL_CONES CACHED_BSDF_EMITTERS
#define RTGI_IDENTITY_INSTANCES (CACHED_PATH_OPTIONS & 0x10000)
#define RTGI_NO_ANALYTIC_LIGHTS (CACHED_PATH_OPTIONS & 0x20000)
#define RTGI_NO_ENVIRONMENT (CACHED_PATH_OPTIONS & 0x40000)
#define RTGI_NO_SURFEL_PROXY (CACHED_PATH_OPTIONS & 0x2000000)
#define CACHED_REFINE_GLOSSY (CACHED_PATH_OPTIONS & 0x1000000)
#define CACHED_ROUGH_PASS (CACHED_PATH_OPTIONS & 0x4000000)
#define RTGI_OPAQUE_MASK ((RtgiTransportFlags & 0x10000u) ? 1u : 0xffu)
#include "rtgi_hit.hlsli"
#include "rtgi_lighting.hlsli"
#include "rtgi_rng.hlsli"
#include "rtgi_primary.hlsli"
void RtgiAddStat(uint index, uint value) {}
#include "rtgi_secondary.hlsli"
#include "radiance_cache.hlsli"

#if RTGI_MATERIAL_CONES || VRRT_GBUFFER_PRIMARY
float CachedPixelWorldSize(float3 position)
{
    return abs(mul(RcCurrentViewProj, float4(position, 1)).w) * RtgiSampling.y;
}
#endif

cbuffer CachedPathConstants : register(b1)
{
    uint4 CachedPathInfo; // mesh NEE candidates, BSDF direction candidates, sampling frame, user seed
    float2 CachedEmitterHeight;
};
#ifdef VRRT_EVALUATE
uint4 VrrtPathInfo()
{
    return uint4(CachedPathInfo.xy, VrrtSequence, CachedPathInfo.w);
}
#define CachedPathInfo VrrtPathInfo()
#endif

RWTexture2D<float4> CachedDiffuse : register(u0);
RWTexture2D<float4> CachedSpecular : register(u1);
RWTexture2D<float4> CachedDiffuseGuide : register(u2);
RWTexture2D<float4> CachedSpecularGuide : register(u3);

struct CachedLighting
{
    float3 diffuse;
    float3 specular;
};

uint CachedEmitterWord(uint2 pixel, uint scrambleSeed, uint channel)
{
    // Scramble the base-2 sequence per pixel to spread light choices across frames.
    return RtgiRandomWord(pixel, scrambleSeed ^ CachedPathInfo.w, 0, channel) ^ reversebits(CachedPathInfo.z);
}

CachedLighting CachedMeshLighting(RtgiSurface surface, uint2 pixel, uint seed, uint candidates,
                                  SurfaceFootprint footprint)
{
    CachedLighting result = (CachedLighting)0;
    if (RtgiMeshInfo.x == 0 || candidates == 0)
        return result;
    float weightSum = 0;
    float3 selectedEndpoint = 0;
#if VRRT_GBUFFER_PRIMARY
    float selectedConnectionCosine = 0;
#endif
    [loop] for (uint i = 0; i < candidates; ++i)
    {
        const uint channel = 48u + i * 4u;
        float3 endpoint, diffuse;
#if VRRT_GBUFFER_PRIMARY
        float connectionCosine;
#endif
        uint word = RtgiRandomWord(pixel, seed, 0, channel);
#if CACHED_REFINE_GLOSSY
        if (candidates == 4
#ifdef VRRT_EVALUATE
            && VrrtSharpPrimary
#endif
        )
            word = (i << 30) | (CachedEmitterWord(pixel, 0x721f52u, channel) >> 2);
#endif
        const float3 total = RtgiMeshCandidate(
            surface, word, float2(RtgiUnit(pixel, seed, 0, channel + 1), RtgiUnit(pixel, seed, 0, channel + 2)),
            footprint, endpoint, diffuse
#if VRRT_GBUFFER_PRIMARY
            ,
            connectionCosine
#endif
        );
        const float weight = dot(total, float3(.2126, .7152, .0722));
        weightSum += weight;
        if (weight > 0 && RtgiUnit(pixel, seed, 0, channel + 3) * weightSum < weight)
        {
            result.diffuse = diffuse / weight;
            result.specular = max(total - diffuse, 0) / weight;
            selectedEndpoint = endpoint;
#if VRRT_GBUFFER_PRIMARY
            selectedConnectionCosine = connectionCosine;
#endif
        }
    }
    uint shadowRays;
#if VRRT_GBUFFER_PRIMARY
    if (weightSum <= 0 ||
        !RtgiMeshVisible(surface, selectedEndpoint, footprint, shadowRays, selectedConnectionCosine))
#else
    if (weightSum <= 0 || !RtgiMeshVisible(surface, selectedEndpoint, footprint, shadowRays))
#endif
        return (CachedLighting)0;
    const float normalization = weightSum / candidates;
    result.diffuse *= normalization;
    result.specular *= normalization;
    return result;
}

#if CACHED_PRIMARY_EMITTER_MIS
#include "cached_emitter_mis.hlsli"
#endif

CachedLighting CachedShadeSecondary(RtgiSurface surface, uint2 pixel, uint seed, SurfaceFootprint footprint)
{
#if CACHED_BSDF_EMITTERS
    // A BSDF continuation or its cached history accounts for emission and sky.
    const RtgiDirectResult direct =
        RtgiEvaluateLight(surface, RtgiRandomWord(pixel, seed, 0, 2),
                          float2(RtgiUnit(pixel, seed, 0, 3), RtgiUnit(pixel, seed, 0, 4)), footprint);
    CachedLighting lighting = {direct.diffuse, max(direct.value - direct.diffuse, 0)};
    return lighting;
#else
    const float3 familyWeights = RtgiSecondaryFamilyWeights(pixel, seed, 0);
    CachedLighting result = (CachedLighting)0;
    if (familyWeights.x > 0)
    {
        const RtgiDirectResult direct =
            RtgiEvaluateLight(surface, RtgiRandomWord(pixel, seed, 0, 2),
                              float2(RtgiUnit(pixel, seed, 0, 3), RtgiUnit(pixel, seed, 0, 4)), footprint);
        result.diffuse += direct.diffuse * familyWeights.x;
        result.specular += max(direct.value - direct.diffuse, 0) * familyWeights.x;
    }
    if (familyWeights.y > 0)
    {
        const RtgiEnvironmentResult environment = RtgiEvaluateEnvironment(
            surface, RtgiRandomWord(pixel, seed, 0, 5),
            float2(RtgiUnit(pixel, seed, 0, 9), RtgiUnit(pixel, seed, 0, 10)),
            float3(RtgiUnit(pixel, seed, 0, 6), RtgiUnit(pixel, seed, 0, 7), RtgiUnit(pixel, seed, 0, 8)),
            footprint);
        result.diffuse += environment.diffuse * familyWeights.y;
        result.specular += max(environment.value - environment.diffuse, 0) * familyWeights.y;
    }
    if (familyWeights.z > 0)
    {
#if CACHED_SINGLE_MESH_FAST
        CachedLighting mesh;
        uint shadowRays;
        const float3 total =
            RtgiEvaluateMeshLightSplit(surface, RtgiRandomWord(pixel, seed, 0, 48),
                                       float2(RtgiUnit(pixel, seed, 0, 49), RtgiUnit(pixel, seed, 0, 50)),
                                       footprint, shadowRays, mesh.diffuse);
        mesh.specular = max(total - mesh.diffuse, 0);
#else
        const CachedLighting mesh = CachedMeshLighting(surface, pixel, seed, 1, footprint);
#endif
        result.diffuse += mesh.diffuse * familyWeights.z;
        result.specular += mesh.specular * familyWeights.z;
    }
    return result;
#endif
}

#include "radiance_cache_query.hlsli"
float3 CachedSecondaryOutgoing(RtgiSurface surface, uint2 pixel, float hitDistance, float coneSpread,
                               SurfaceFootprint footprint, inout uint diagnosticFlags)
{
    const uint seed = RtgiFrameSeed ^ 0x721fd3a5u;
    const float3 axis =
        dot(RtgiSunDirCosR.xyz, RtgiSunDirCosR.xyz) > .1 ? RtgiSunDirCosR.xyz : float3(.31, .83, .46);
    float4 history = RadianceCacheQueryL1(surface.position, surface.shadingNormal, surface.roughness,
                                          surface.curvature, pixel, axis);
    float random = RtgiUnit(pixel, seed, 0, 37);
#if CACHED_PATH_STATS
    diagnosticFlags |= CACHED_STAT_ELIGIBLE;
    diagnosticFlags |= (RcControls.y & 1u) ? CACHED_STAT_L1_ATTEMPT : 0;
#endif
#if !(CACHED_PATH_OPTIONS & 16)
    if (random >= history.a && (RcControls.y & 2u) != 0)
    {
        diagnosticFlags |= CACHED_STAT_L2_ATTEMPT;
        float3 radiance;
        if (CachedQueryWorldRadiance(surface, pixel, seed, hitDistance, coneSpread, radiance))
        {
            diagnosticFlags |= CACHED_STAT_L2_HIT;
#ifdef VRRT_EVALUATE
            VrrtRoute = 3;
#endif
            return radiance;
        }
    }
#endif
    // The sample uses independent draws for SHARC lookup and fresh lighting.
    if (RtgiUnit(pixel, seed, 0, 40) < history.a)
    {
        diagnosticFlags |= CACHED_STAT_L1_HIT;
#ifdef VRRT_EVALUATE
        VrrtRoute = 2;
#endif
        return history.rgb;
    }
    diagnosticFlags |= CACHED_STAT_FULL_P1;
#ifdef VRRT_EVALUATE
    VrrtRoute = 4;

#endif
    const CachedLighting fresh = CachedShadeSecondary(surface, pixel, seed, footprint);
    // Last bounce follows the sample's conservative fallback for low confidence.
    return max(history.rgb, fresh.diffuse + fresh.specular);
}

BSDFSample CachedSampleSpecular(RtgiSurface surface, float2 random RTGI_DIFF_PARAM(out float3, halfVector))
{
    BSDFSample sample = (BSDFSample)0;
    sample.lobeType = RTGI_LOBE_SPECULAR;
    float3 tangent, bitangent;
    BuildRtgiFrame(surface.shadingNormal, tangent, bitangent);
    const float3 view =
        float3(dot(surface.view, tangent), dot(surface.view, bitangent), dot(surface.view, surface.shadingNormal));
    const float alpha = clamp(surface.roughness * surface.roughness, 1e-4, 1);
    const float3 h = SampleGGXVNDF(normalize(view), alpha, alpha, random.x, random.y);
#if !RTGI_LEGACY_FOOTPRINT
    float3 halfVector;
#endif
    halfVector = normalize(tangent * h.x + bitangent * h.y + surface.shadingNormal * h.z);
    sample.direction = normalize(reflect(-surface.view, halfVector));
    const float noV = dot(surface.shadingNormal, surface.view);
    const float noL = dot(surface.shadingNormal, sample.direction);
    if (!(noV > 0 && noL > 0) || !all(isfinite(sample.direction)))
        return sample;
    const float a2 = alpha * alpha;
    const float rootV = sqrt(a2 + (1 - a2) * noV * noV);
    const float rootL = sqrt(a2 + (1 - a2) * noL * noL);
    const float g1 = 2 * noV / max(noV + rootV, 1e-6);
    const float g2 = 2 * noV * noL / max(noL * rootV + noV * rootL, 1e-6);
    const float3 F0 = lerp(.04.xxx, surface.albedo, surface.metallic);
    sample.value = F_Schlick(saturate(dot(surface.view, halfVector)), F0) * g2 / max(g1, 1e-5);
#if CACHED_PRIMARY_EMITTER_MIS
    sample.pdf = CachedEmitterBsdfPdf(surface, sample.direction, true);
#endif
    sample.flags = RTGI_SAMPLE_VALID;
    return sample;
}

#if CACHED_BSDF_EMITTERS
#include "cached_emitter_bvh.hlsli"
#endif

#if CACHED_REFINE_GLOSSY
// A sharp reflection can resolve lighting changes within one SHARC cell.
// Sample the lamp on the reflected receiver, then use the cache one vertex
// farther along the path for indirect light. Both routes share the cache lookup.
bool CachedAdvanceGlossyReflection(inout RtgiSurface receiver, uint2 pixel, inout SurfaceFootprint footprint,
                                   inout float distance, inout float roughness, out float3 direct,
                                   out float3 throughput)
{
    const uint seed = RtgiFrameSeed ^ 0x0f4a7c15u;
    const CachedLighting mesh = CachedMeshLighting(receiver, pixel, seed, 4, footprint);
    direct = mesh.diffuse + mesh.specular +
             RtgiEvaluateLight(receiver, RtgiRandomWord(pixel, seed, 0, 18),
                               float2(RtgiUnit(pixel, seed, 0, 19), RtgiUnit(pixel, seed, 0, 20)), footprint)
                 .value;
    throughput = 0;
    const float diffuse = CachedDiffuseProbability(receiver);
    const bool glossy = RtgiUnit(pixel, seed, 0, 26) >= diffuse;
    RTGI_DIFF_LOCAL(float3, halfVector)
    const BSDFSample bounce = CachedSingleDirection(
        receiver, float2(RtgiUnit(pixel, seed, 0, 27), RtgiUnit(pixel, seed, 0, 28)), glossy RTGI_DIFF_ARG(halfVector));
    if (!(bounce.flags & RTGI_SAMPLE_VALID) || !RtgiReflectionDomain(receiver, bounce.direction))
        return false;

    throughput = bounce.value / (glossy ? 1 - diffuse : diffuse);
    roughness = glossy ? receiver.roughness : 1;
    RayFootprint ray = ParallelFootprint(footprint);
#if RTGI_SIMPLE_CONE
    SetMaterialRayCone(ray, roughness);
#elif RTGI_MATERIAL_CONES
    SetMaterialRayCone(ray, receiver.mip, roughness);
#endif
    const float3 origin = RtgiSpawnOrigin(receiver);
    if (!RtgiTraceClosest(origin, bounce.direction, 0, RtgiSampling.z, ray, RtgiCounts.w, RtgiMisc.x, RtgiTLAS,
                          receiver, distance))
    {
        if (distance == 0 && RtgiCounts.z && !(RtgiTransportFlags & 4u))
            direct += throughput * RtgiEnvironmentRadiance(bounce.direction);
        return false;
    }
#if RTGI_SIMPLE_CONE
    footprint = AdvanceMaterialRayCone(ray, distance);
#else
    footprint.dx = NeighborHitOffset(origin, bounce.direction, distance, ray.originDx, ray.directionDx,
                                     receiver.position, receiver.geometricNormal);
    footprint.dy = NeighborHitOffset(origin, bounce.direction, distance, ray.originDy, ray.directionDy,
                                     receiver.position, receiver.geometricNormal);
#endif
    // Lamp emission on this continuation was already integrated by mesh NEE.
    return true;
}
#endif
#include "radiance_cache_transport.hlsli"

#if (CACHED_PATH_OPTIONS & 128)
#define NRD_RUNTIME 1
#include "nrd_signal_outputs.hlsli"
Texture2D<float4> CachedMotion : register(t22);

// Feed both the public physical signals and the SDK from this invocation.
// The same surface, hit distances and lobe masks are used by CSPackReblur.
void ClearCachedNrd(uint2 p)
{
#if CACHED_PREPARED_ONLY
    NrdFlagsOut[p] = 0x7fc00000u; // invalid surface, outside the finite path-length domain
#else
    NrdDiffuseOut[p] = NrdSpecularOut[p] = NrdNormalOut[p] = NrdMaterialOut[p] = 0;
    NrdViewZOut[p] = 0;
    NrdFlagsOut[p] = 0;
#endif
    if (!HasRasterNrdMotion())
        NrdMotionOut[p] = 0;
    PreparedDiffuse[p] = PreparedSpecular[p] = 0;
    PreparedNormal[p] = NRD_FrontEnd_PackNormalAndRoughness(float3(0, 0, 1), 0, 0);
    PreparedViewZ[p] = 1e6;
}

void StoreCachedNrd(uint2 p, RtgiSurface surface, float3 value, float distance, bool specularPath)
{
    float3 f0 = lerp(.04.xxx, surface.albedo, surface.metallic);
    bool hasDiffuse = any((1 - f0) * (1 - surface.metallic) * surface.albedo > 0);
    float4 diffuse = float4(specularPath ? 0 : value, !specularPath && hasDiffuse ? distance : 0);
    float4 specular = float4(specularPath ? value : 0, specularPath ? distance : 0);
    float4 nr = float4(surface.shadingNormal, surface.roughness);
    float4 material = float4(surface.albedo, surface.metallic);
    float viewZ = mul(NrdViewProj, float4(surface.position, 1)).w;
    uint flags = 1u | 4u | 16u | NrdInfo.w;
    if (hasDiffuse)
        flags |= 2u;
    if (diffuse.w >= 65504)
        flags |= 128u;
    if (specular.w >= 65504)
        flags |= 256u;
#if CACHED_PREPARED_ONLY
    NrdFlagsOut[p] = asuint(specularPath ? specular.w : diffuse.w) | (specularPath ? 0x80000000u : 0u);
#else
    NrdDiffuseOut[p] = diffuse;
    NrdSpecularOut[p] = specular;
    NrdNormalOut[p] = nr;
    NrdViewZOut[p] = viewZ;
    NrdMaterialOut[p] = material;
    NrdFlagsOut[p] = flags;
#endif
    if (!HasRasterNrdMotion())
        StoreNrdMotion(p, CachedMotion[p], viewZ);
    PrepareReblur(p, diffuse, specular, nr, material, viewZ, flags);
}
#endif

#ifdef VRRT_EVALUATE
struct VrrtPath
{
    float3 radiance;
    float hitT;
    bool specular;
};
#if VRRT_MAPPED_TRACE
RWStructuredBuffer<uint4> PathData : register(u0, space3);
#endif
#if VRRT_MAPPED_TRACE && VRRT_GBUFFER_PRIMARY && CACHED_BSDF_EMITTERS
#include "vrrt/prepared_direction.hlsli"
#define VRRT_PREPARED_DIRECTION 1
StructuredBuffer<VrrtPreparedRay> PreparedRays : register(t1, space3);
#endif
VrrtPath EvaluateVrrtPath(uint2 pixel, RtgiSurface primary, SurfaceFootprint footprint, uint sequence
#if VRRT_PREPARED_DIRECTION
                          ,
                          uint preparedDirection = 0, uint pathDataIndex = 0, uint preparedRayIndex = 0
#endif
)
{
    VrrtSequence = sequence;
    VrrtSampleSeed = CachedPathInfo.w ^ sequence;
    VrrtSharpPrimary = primary.roughness < .12;
    VrrtRoute = 0;
    VrrtP0 = 0;
#else
[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
#if (CACHED_PATH_OPTIONS & 0x800000)
    // The four 8x8 groups covering a 16x16 tile process its even/odd
    // sublattices. A wave then shares the same primary Bayer stratum and
    // spends less time masking off diffuse or GGX lanes in the light loop.
    const uint2 pixel = (tid.xy & ~15u) + ((tid.xy & 7u) << 1) + ((tid.xy >> 3) & 1u);
#else
    const uint2 pixel = tid.xy;
#endif
    if (any(pixel >= uint2(RtgiTexSize)))
        return;
#if (CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS)
    // Both dispatches write the same targets, each pixel exactly once.
    // Keep the extra reflected bounce out of the ordinary surface shader.
    const bool sharp = RtgiMaterial.Load(int3(pixel, 0)).g < .12;
    if (sharp != bool(CACHED_REFINE_GLOSSY))
        return;
#endif
    RtgiSurface primary;
    SurfaceFootprint footprint;
    if (!RtgiPrimarySurface(pixel, primary, footprint))
    {
#if !CACHED_PREPARED_ONLY
        CachedDiffuse[pixel] = CachedSpecular[pixel] = CachedDiffuseGuide[pixel] = CachedSpecularGuide[pixel] = 0;
#endif
#if (CACHED_PATH_OPTIONS & 128)
        ClearCachedNrd(pixel);
#endif
        return;
    }
#endif
    uint diagnosticFlags = 0;
#if CACHED_PATH_STATS
    diagnosticFlags = CACHED_STAT_PRIMARY_VALID;
    float2 secondaryMaterial = 0;
#endif

#if CACHED_BSDF_EMITTERS
    const float diffuseProbability = CachedDiffuseProbability(primary);
    const uint frame = CachedPathInfo.z;
#ifdef VRRT_EVALUATE
    const bool specularPath = VrrtSpecularTrial(pixel, frame, diffuseProbability);
#else
    const float stratum = ml::Sequence::Bayer4x4(pixel, frame);
    const float jitter = ml::Sequence::Weyl1D(rsqrt(7.0), frame);
    const bool specularPath = frac(stratum + jitter) >= diffuseProbability;
#endif
    const float weight = rcp(specularPath ? 1 - diffuseProbability : diffuseProbability);
#else
    const SecondaryLobeSample chosen = SampleSecondaryLobe(pixel, primary.albedo, primary.metallic);
    const bool specularPath = chosen.specular;
    const float weight = chosen.weight;
#endif
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    const bool connectMesh = !specularPath || primary.roughness > .3;
#endif
#ifndef VRRT_EVALUATE
    // Folding these constants in source changes
    // DXC's optimized program for the glossy and rough permutations.
    bool sampleAnalytic = true, sampleMesh = true;
    float categoryWeight = 1;
#endif
#ifdef VRRT_EVALUATE
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    bool explicitMesh = connectMesh && RtgiMeshInfo.x != 0;
#elif CACHED_BSDF_EMITTERS
    bool explicitMesh = false;
#else
    bool explicitMesh = RtgiMeshInfo.x != 0;
#endif
    bool twoFamilies = explicitMesh && !RTGI_NO_ANALYTIC_LIGHTS && RtgiCounts.y != 0;
    VrrtP0.w = uint(twoFamilies);
#endif
    RtgiDirectResult direct = (RtgiDirectResult)0;
#ifdef VRRT_EVALUATE
    uint shadowBefore = VrrtQueries.y;
#endif
#ifndef VRRT_EVALUATE
    if (sampleAnalytic)
#endif
        direct = RtgiEvaluateLight(
            primary, RtgiRandomWord(pixel, RtgiFrameSeed, 0, 18),
            float2(RtgiUnit(pixel, RtgiFrameSeed, 0, 19), RtgiUnit(pixel, RtgiFrameSeed, 0, 20)), footprint);
#ifdef VRRT_EVALUATE
    VrrtP0.x = VrrtQueries.y - shadowBefore;
    shadowBefore = VrrtQueries.y;
    VrrtP0.z = uint(RtgiCounts.y && !RTGI_NO_ANALYTIC_LIGHTS);
#endif
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    // Light sampling works well for broad lobes. A narrow GGX lobe can instead
    // sample the actual reflected shape of a lamp with its continuation.
    CachedLighting mesh = (CachedLighting)0;
#ifdef VRRT_EVALUATE
    if (connectMesh)
#else
    if (connectMesh && sampleMesh)
#endif
    {
        uint shadowRays;
        const float3 light = RtgiEvaluateMeshLightSplit(
            primary, CachedEmitterWord(pixel, 0xb19553u, 48),
            float2(RtgiUnit(pixel, RtgiFrameSeed, 0, 49), RtgiUnit(pixel, RtgiFrameSeed, 0, 50)), footprint,
            shadowRays, mesh.diffuse);
        mesh.specular = max(light - mesh.diffuse, 0);
#ifdef VRRT_EVALUATE
        VrrtP0.z |= uint(RtgiMeshInfo.x != 0) << 1;
#endif
    }
#elif CACHED_BSDF_EMITTERS
    const CachedLighting mesh = (CachedLighting)0;
#elif CACHED_PRIMARY_EMITTER_MIS
const float3 mesh =
    CachedPrimaryMeshLighting(primary, pixel, RtgiFrameSeed, max(CachedPathInfo.x, 1u), footprint, specularPath);
#else
const CachedLighting mesh = CachedMeshLighting(primary, pixel, RtgiFrameSeed, max(CachedPathInfo.x, 1u), footprint);
#endif
    const float3 F0 = lerp(.04.xxx, primary.albedo, primary.metallic);
#ifdef VRRT_EVALUATE
    VrrtP0.y = VrrtQueries.y - shadowBefore;
    VrrtP0.z |= uint(explicitMesh) << 1;
#endif
#if CACHED_PATH_STATS
    diagnosticFlags |= specularPath ? CACHED_STAT_CHOSEN_SPECULAR : 0;
#endif
#if CACHED_PRIMARY_EMITTER_MIS
    float3 value = (specularPath ? max(direct.value - direct.diffuse, 0) : direct.diffuse) + mesh;
#else
    float3 value =
        specularPath ? max(direct.value - direct.diffuse, 0) + mesh.specular : direct.diffuse + mesh.diffuse;
#endif
#ifndef VRRT_EVALUATE
    value *= categoryWeight;
#endif
#if VRRT_PREPARED_DIRECTION
    BSDFSample sample = (BSDFSample)0;
    if (preparedDirection != VRRT_DIRECTION_UNPREPARED)
    {
        if (preparedDirection != VRRT_DIRECTION_INVALID)
        {
            sample.direction = DecodeVrrtDirection(preparedDirection);
            sample.flags = RTGI_SAMPLE_VALID;
        }
    }
    else
    {
#endif
        const float2 random = float2(RtgiUnit(pixel, RtgiFrameSeed, 0, 0), RtgiUnit(pixel, RtgiFrameSeed, 0, 1));
#if RTGI_LEGACY_FOOTPRINT
        float3 halfVector = primary.shadingNormal;
#endif
#if !VRRT_PREPARED_DIRECTION
        BSDFSample sample;
#endif
#if CACHED_BSDF_EMITTERS
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
        sample = CachedSingleDirection(primary, random, specularPath RTGI_DIFF_ARG(halfVector));
#else
        sample = CachedEmitterDirection(primary, pixel, RtgiFrameSeed, random, specularPath,
                                        footprint RTGI_DIFF_ARG(halfVector));
#endif
#else
    if (specularPath)
        sample = CachedSampleSpecular(primary, random RTGI_DIFF_ARG(halfVector));
    else
        sample =
            SampleDiffuseCosine(primary.shadingNormal, primary.view, random, primary.albedo, primary.metallic, F0);
#endif

#if VRRT_PREPARED_DIRECTION
    }
#endif
    float distance = 0;
#if VRRT_PREPARED_DIRECTION
    const bool hasPreparedRay = preparedDirection > VRRT_DIRECTION_INVALID;
    if ((sample.flags & RTGI_SAMPLE_VALID) != 0 &&
        (hasPreparedRay || RtgiReflectionDomain(primary, sample.direction)))
#else
    if ((sample.flags & RTGI_SAMPLE_VALID) != 0 && RtgiReflectionDomain(primary, sample.direction))
#endif
    {
#if VRRT_PREPARED_DIRECTION
        float3 origin;
        RayFootprint ray;
        if (hasPreparedRay)
        {
            origin = PreparedRays[preparedRayIndex].origin;
            ray.cone = float2(footprint.cone.x, PreparedRays[preparedRayIndex].indirectSpread);
        }
        else
        {
            origin = VrrtSpawnOrigin(primary, sample.direction);
            ray = ParallelFootprint(footprint);
            SetMaterialRayCone(ray, specularPath ? primary.roughness : 1);
        }
#else
#if VRRT_GBUFFER_PRIMARY
        const float3 origin = VrrtSpawnOrigin(primary, sample.direction);
#else
        const float3 origin = RtgiSpawnOrigin(primary);
#endif
        RayFootprint ray = ParallelFootprint(footprint);
#if RTGI_LEGACY_FOOTPRINT
        if (specularPath)
            ray = ReflectionFootprint(footprint, primary.position, RtgiCameraPos.xyz, halfVector, sample.direction);
#endif
#if RTGI_SIMPLE_CONE
        SetMaterialRayCone(ray, specularPath ? primary.roughness : 1);
#elif RTGI_MATERIAL_CONES
        SetMaterialRayCone(ray, primary.mip, specularPath ? primary.roughness : 1);
#endif
#endif
        RtgiSurface secondary;
        float hitT;
        const bool hit = RtgiTraceClosest(origin, sample.direction, 0, RtgiSampling.z, ray, RtgiCounts.w,
                                          RtgiMisc.x, RtgiTLAS, secondary, hitT);
        distance = hitT > 0 ? min(length(origin + hitT * sample.direction - primary.position), 65504.f) : 65504.f;
        float3 outgoing = 0;
        if (hit)
        {
#if CACHED_PRIMARY_EMITTER_MIS
            value += CachedPrimaryEmitterHit(primary, secondary, sample.direction, specularPath,
                                             max(CachedPathInfo.x, 1u));
#endif
#if CACHED_PATH_STATS
            diagnosticFlags |= CACHED_STAT_P1_HIT;
            secondaryMaterial = float2(secondary.roughness, secondary.metallic);
#endif
            SurfaceFootprint secondaryFootprint;
#if RTGI_SIMPLE_CONE
            secondaryFootprint = AdvanceMaterialRayCone(ray, hitT);
#else
            secondaryFootprint.dx = NeighborHitOffset(origin, sample.direction, hitT, ray.originDx, ray.directionDx,
                                                      secondary.position, secondary.geometricNormal);
            secondaryFootprint.dy = NeighborHitOffset(origin, sample.direction, hitT, ray.originDy, ray.directionDy,
                                                      secondary.position, secondary.geometricNormal);
#endif
            float roughness = specularPath ? primary.roughness : 1;
            float3 reflectedWeight = 1;
            bool readLighting = true;
#if CACHED_BSDF_EMITTERS
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
            outgoing = connectMesh ? 0 : secondary.emission;
#else
            outgoing = secondary.emission;
#endif
#endif
#if CACHED_REFINE_GLOSSY
            if (roughness < .12 && diffuseProbability < .5 && secondary.roughness > .25 && RtgiMeshInfo.x)
            {
                float3 incident;
                readLighting = CachedAdvanceGlossyReflection(secondary, pixel, secondaryFootprint, hitT, roughness,
                                                             incident, reflectedWeight);
                outgoing += incident;
            }
#endif
            if (readLighting)
            {
                const float r2 = roughness * roughness;
                outgoing += reflectedWeight * CachedSecondaryOutgoing(secondary, pixel, hitT, r2 / (1 + r2),
                                                                      secondaryFootprint, diagnosticFlags);
            }
        }
#ifdef VRRT_EVALUATE
        else
        {
            VrrtRoute = 1;
            if (hitT == 0 && RtgiCounts.z > 0 && (RtgiTransportFlags & 4u) == 0)
                outgoing = RtgiEnvironmentRadiance(sample.direction);
        }
#else
        else if (hitT == 0 && RtgiCounts.z > 0 && (RtgiTransportFlags & 4u) == 0)
            outgoing = RtgiEnvironmentRadiance(sample.direction);
#endif
#if VRRT_PREPARED_DIRECTION
        const float3 throughput = hasPreparedRay ? asfloat(PathData[pathDataIndex].yzw) : sample.value;
        value += throughput * outgoing;
#else
        value += sample.value * outgoing;
#endif
    }
    value *= weight;
    if (!all(isfinite(value)))
        value = 0;
#ifdef VRRT_EVALUATE
    VrrtPath result;
    result.radiance = value;
    result.hitT = distance;
    result.specular = specularPath;
    return result;
#else
#if !CACHED_PREPARED_ONLY
#if CACHED_PATH_STATS
    CachedDiffuseGuide[pixel] = float4(float(diagnosticFlags), secondaryMaterial, specularPath ? 0 : distance);
#else
    CachedDiffuseGuide[pixel] =
        float4((1 - F0) * (1 - primary.metallic) * primary.albedo, specularPath ? 0 : distance);
#endif
    CachedSpecularGuide[pixel] = float4(0, 0, 0, specularPath ? distance : 0);
    CachedDiffuse[pixel] = specularPath ? 0 : float4(value, 0);
    CachedSpecular[pixel] = specularPath ? float4(value, 1) : 0;
#endif
#if (CACHED_PATH_OPTIONS & 128)
    StoreCachedNrd(pixel, primary, value, distance, specularPath);
#endif
#endif
}
