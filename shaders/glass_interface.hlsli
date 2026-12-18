#ifndef MAIN3_GLASS_INTERFACE_HLSLI
#define MAIN3_GLASS_INTERFACE_HLSLI
#include "glass_boundary.hlsli"

// Masks match AccelerationStructureManager. The primary glass query stops at
// raster depth. Subsequent segments can hit both sides of any dielectric.
static const uint GLASS_AND_OPAQUE = 5u;
static const uint GLASS_MAX_EVENTS = 16u;

bool GlassIntersect(float3 origin, float3 direction, float limit, uint mask, RayFootprint footprint,
                    inout RayQuery<RAY_FLAG_NONE> query)
{
    RayDesc ray = {origin, 0.0, direction, limit};

    query.TraceRayInline(RtgiTLAS, RAY_FLAG_NONE, mask, ray);
#if OMM_BINARY
    // Only opaque triangles and native two-state OMM are reachable in this variant.
    query.Proceed();
#else
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            RtgiAlphaAcceptedTraversal(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                                       query.CandidateTriangleBarycentrics(), RTGI_CANDIDATE_TO_WORLD(query),
                                       origin, direction, query.CandidateTriangleRayT(), footprint))
            query.CommitNonOpaqueTriangleHit();
    }
#endif
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

bool GlassTrace(float3 origin, float3 direction, float limit, uint mask, RayFootprint footprint,
                out RtgiSurface hit, out float distance)
{
    hit = (RtgiSurface)0;
    distance = 0;
    RayQuery<RAY_FLAG_NONE> query;
    if (!GlassIntersect(origin, direction, limit, mask, footprint, query))
        return false;
    distance = query.CommittedRayT();
    const uint instance = query.CommittedInstanceID();
    if (!RtgiReconstructTriangle(instance, query.CommittedPrimitiveIndex(), query.CommittedTriangleBarycentrics(),
                                 RTGI_COMMITTED_TO_WORLD(query), RTGI_COMMITTED_FROM_WORLD(query), origin,
                                 direction, distance, footprint, RtgiCounts.w, RtgiMisc.x, hit))
        return false;
    if (RtgiInstances[instance].glassBoundarySrv & GLASS_PAIRED_INSTANCE)
        hit.flags |= GLASS_PAIRED_SHELL;
    return true;
}

float GlassFresnel(float eta, float cosI)
{
    float sinT2 = eta * eta * saturate(1 - cosI * cosI);
    if (sinT2 >= 1)
        return 1;
    float cosT = sqrt(1 - sinT2);
    float rs = (eta * cosI - cosT) / max(eta * cosI + cosT, 1e-8);
    float rp = (cosI - eta * cosT) / max(cosI + eta * cosT, 1e-8);
    return .5 * (rs * rs + rp * rp);
}

static const uint AIR = 0xffffffffu;
#if GLASS_SINGLE_VOLUME
// Bits 0..2 count authored volumes. Bit 3 tracks the interior of a generated shell.
typedef uint GlassMedia;
static const GlassMedia GLASS_EMPTY_MEDIA = 0u;
#else
typedef uint4 GlassMedia;
static const GlassMedia GLASS_EMPTY_MEDIA = AIR;
static const uint PAIRED_MEDIUM = 1u << 31;
// A four-layer stack covers the overlapping bottle/glass, liquid and ice in
// Bistro. Material priority decides which medium occupies an overlap.
uint GlassDominantMedium(uint4 media)
{
    if (all(media.yzw == AIR))
        return media.x == AIR ? AIR : media.x & ~PAIRED_MEDIUM;
    uint best = AIR;
    uint priority = 0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        if (media[i] == AIR)
            continue;
        uint material = media[i] & ~PAIRED_MEDIUM;
        uint rank = RtgiMaterials[material].volumePriority;
        if (rank >= priority)
        {
            best = material;
            priority = rank;
        }
    }
    return best;
}

uint4 GlassReplaceMedium(uint4 media, uint previous, uint next)
{
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        if (media[i] == previous)
        {
            media[i] = next;
            break;
        }
    }
    return media;
}
#endif

struct GlassStep
{
    float fresnel;
#if !GLASS_FULL_TRANSMISSION
    float transmission;
#endif
    float3 reflected, refracted;
    GlassMedia nextMedia;
    uint nextMedium;
};

GlassStep GlassScatter(RtgiSurface hit, GlassMedia media, float2 randomSample, uint currentMedium = AIR)
{
    MaterialGpuData mat = RtgiMaterials[hit.materialIndex];
    bool exiting = (hit.flags & RTGI_SURFACE_BACKFACE) != 0;
    const bool paired = (hit.flags & GLASS_PAIRED_SHELL) != 0;
    bool sheet = GLASS_ONLY_SHEETS || mat.thickness == 0;
    GlassStep step;
#if GLASS_ONLY_SHEETS
    // A collection of zero-thickness sheets leaves the ray in air at every crossing.
    step.nextMedia = GLASS_EMPTY_MEDIA;
    step.nextMedium = AIR;
    float n0 = 1, n1 = mat.ior;
#else
#if GLASS_SINGLE_VOLUME
    const uint depth = media & 7u;
    const uint nextDepth = exiting ? depth - min(depth, 1u) : min(depth + 1u, 4u);
    const uint crossed = paired ? (media ^ 8u) : ((media & 8u) | nextDepth);
    step.nextMedia = sheet ? media : crossed;
    uint from = currentMedium;
    const uint to = sheet ? currentMedium : (crossed ? hit.materialIndex : AIR);
#else
    const uint key = paired ? hit.materialIndex | PAIRED_MEDIUM : hit.materialIndex;
    if (paired)
        exiting = any(media == key);
    step.nextMedia = media;
    if (!sheet)
        step.nextMedia = GlassReplaceMedium(media, exiting ? key : AIR, exiting ? AIR : key);
    uint from = GlassDominantMedium(media), to = GlassDominantMedium(step.nextMedia);
#endif
    step.nextMedium = to;
    // A primary camera ray may start inside glass without a previous boundary.
    if (from == AIR && exiting && !sheet && !paired)
        from = hit.materialIndex;
    float n0 = from == AIR ? 1 : RtgiMaterials[from].ior;
    float n1 = sheet ? mat.ior : (to == AIR ? 1 : RtgiMaterials[to].ior);
#endif
    float eta = n0 / n1;
    float3 n = dot(hit.view, hit.shadingNormal) > 0 ? hit.shadingNormal : -hit.shadingNormal;
    float3 ng = dot(hit.view, hit.geometricNormal) > 0 ? hit.geometricNormal : -hit.geometricNormal;
    if (hit.roughness > .001 && n0 != n1)
    {
        float3 t, b;
        BuildRtgiFrame(n, t, b);
        float3 v = float3(dot(hit.view, t), dot(hit.view, b), saturate(dot(hit.view, n)));
        float a = max(.001, hit.roughness * hit.roughness);
        float3 m = SampleGGXVNDF(v, a, a, randomSample.x, randomSample.y);
        n = normalize(t * m.x + b * m.y + n * m.z);
    }
    // Use geometric normal if an interpolated normal sends a ray into the wrong medium.
    step.reflected = reflect(-hit.view, n);
    step.refracted = refract(-hit.view, n, eta);
    if (dot(step.reflected, ng) <= 0 || dot(step.refracted, ng) > 0)
    {
        n = ng;
        step.reflected = reflect(-hit.view, n);
        step.refracted = refract(-hit.view, n, eta);
    }
    step.fresnel = n0 == n1 ? 0 : GlassFresnel(eta, saturate(dot(n, hit.view)));
    if (sheet)
    {
        // Two parallel interfaces of a thin dielectric. Integrate internal reflections.
        step.fresnel = 2 * step.fresnel / (1 + step.fresnel);
        step.refracted = -hit.view;
    }
#if !GLASS_FULL_TRANSMISSION
    step.transmission = mat.transmission * (1 - hit.metallic);
    if (mat.flags & 32u)
    {
        Texture2D<float4> map = ResourceDescriptorHeap[NonUniformResourceIndex(mat.transmissionSrv)];
        step.transmission *= map.SampleLevel(RtgiSampler, hit.uv, 0).r;
    }
#endif
    return step;
}

float3 GlassSpawn(RtgiSurface hit, float3 direction)
{
    precise float offset = dot(direction, hit.geometricNormal) > 0 ? hit.originError : -hit.originError;
    return mad(offset, hit.geometricNormal, hit.spawnPoint);
}
#endif
