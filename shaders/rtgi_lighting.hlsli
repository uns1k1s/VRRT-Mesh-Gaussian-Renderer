#ifndef RTGI_LIGHTING_HLSLI
#define RTGI_LIGHTING_HLSLI

#include "rtgi_bsdf.hlsli"

#ifndef RTGI_NO_ANALYTIC_LIGHTS
#define RTGI_NO_ANALYTIC_LIGHTS 0
#endif
#ifndef RTGI_NO_ENVIRONMENT
#define RTGI_NO_ENVIRONMENT 0
#endif

struct RtgiAnalyticLightEntry
{
    uint2 alias; // absolute split and alternate source index
    uint lightIndex;
    float pmf;
    uint kind; // 0..3 mirror LightType; 4=environment sun delta.
};
struct RtgiEnvironmentCdfEntry
{
    uint64_t cdfEnd;
    uint texelIndex;
    float pmf;
    float cellOmega;
};
struct RtgiDirectResult
{
    float3 value;
    float3 diffuse;
    float visibility;
    uint lightIndex;
    float3 brdf;
    float pdf;
    uint shadowRays;
};
struct RtgiEnvironmentResult
{
    float3 value;
    float3 diffuse;
    float visibility;
    float environmentPdf;
    float bsdfPdf;
    uint rayCount;
};
struct RtgiDirectionalRadiance
{
    RtgiSurfaceKey surface;
    float3 position, geometricNormal, shadingNormal, outgoing, estimate;
    float connectionPdfSolidAngle;
    uint64_t lightRevision, environmentRevision, visibilityRevision, topologyRevision;
};

RtgiDirectionalRadiance RtgiEvaluateOutgoing(RtgiSurface surface, RtgiDirectResult direct,
                                             RtgiEnvironmentResult environment, float3 meshLight,
                                             float connectionPdf)
{
    RtgiDirectionalRadiance result;
    result.surface = surface.key;
    result.position = surface.position;
    result.geometricNormal = surface.geometricNormal;
    result.shadingNormal = surface.shadingNormal;
    result.outgoing = surface.view;
    // P1's own emission belongs to the P0 direct path and is estimated there by NEE.
    result.estimate = direct.value + environment.value + meshLight;
    result.connectionPdfSolidAngle = connectionPdf; // P0 proposal; not a PDF for outgoing radiance.
    result.lightRevision = RtgiLightRevision;
    result.environmentRevision = RtgiEnvironmentRevision;
    result.visibilityRevision = RtgiVisibilityRevision;
    result.topologyRevision = RtgiTopologyRevision;
    return result;
}

#ifdef SCENE_REFLECTION_CONFIG
StructuredBuffer<GpuLight> RtgiLights : register(t13);
StructuredBuffer<RtgiAnalyticLightEntry> RtgiAnalyticLights : register(t14);
#else
RaytracingAccelerationStructure RtgiTLAS : register(t4);
StructuredBuffer<GpuLight> RtgiLights : register(t7);
StructuredBuffer<RtgiAnalyticLightEntry> RtgiAnalyticLights : register(t8);
#endif
StructuredBuffer<uint2> RtgiEnvironmentDirectory : register(t20);
StructuredBuffer<RtgiEnvironmentCdfEntry> RtgiEnvironmentCdf : register(t9);
struct RtgiMeshLightEntry
{
    uint2 alias;
    uint instance, primitive;
    float pmf, area;
};
StructuredBuffer<RtgiMeshLightEntry> RtgiMeshLights : register(t12);

#ifndef CACHED_COMPACT_LIGHTS
#define CACHED_COMPACT_LIGHTS 0
#endif
#if CACHED_COMPACT_LIGHTS
// Layout matches RtgiPass::CompactMeshLightEntry.
struct RtgiCompactMeshLightEntry
{
    float3 position0, position1, position2;
    float2 uv0, uv1, uv2;
    uint materialIndex;
    float3 normal;
    float inverseMinAltitude;
    float3 errorBase;
};
StructuredBuffer<RtgiCompactMeshLightEntry> RtgiCompactMeshLights : register(t21);
#if EMITTER_COMPACT
#include "compact_emitter.hlsli"
#endif

RtgiSurface RtgiWorldBakedEmitter(RtgiCompactMeshLightEntry tri, float2 bary)
{
    precise float3 edge1 = tri.position1 - tri.position0;
    precise float3 edge2 = tri.position2 - tri.position0;
    precise float3 position = tri.position0 + mad(bary.x, edge1, bary.y * edge2);
    // For the identity transform, both position-dependent error terms are
    // proportional to |position|. The CPU supplies the vertex and extent terms.
    const float3 error = tri.errorBase + (1.7881397695873602e-7f + 1.1920931797249068e-7f) * abs(position);
    const float margin = min(1.0f / 3.0f, length(error) * tri.inverseMinAltitude);
    RtgiSurface emitter = (RtgiSurface)0;
    emitter.position = position;
    emitter.geometricNormal = tri.normal;
    emitter.originError = dot(error, abs(tri.normal));
    emitter.spawnPoint = RtgiInsetTriangleSpawn(position, edge1, edge2, bary, margin);
    return emitter;
}
#endif

uint RtgiAliasColumn(uint word, uint count)
{
    return uint((uint64_t(word) * count) >> 32);
}

uint RtgiAliasSource(uint word, uint column, uint2 alias)
{
    return word < alias.x ? column : alias.y;
}

bool RtgiReflectionDomain(RtgiSurface surface, float3 L)
{
    return RtgiProjectedCosine(surface.geometricNormal, surface.shadingNormal, surface.view, L) > 0;
}

float RtgiProjectedCosine(RtgiSurface surface, float3 L)
{
    return RtgiProjectedCosine(surface.geometricNormal, surface.shadingNormal, surface.view, L);
}

#if CACHED_PRIMARY_EMITTER_MIS
struct RtgiMeshCandidateDensity
{
    float3 direction;
    float pdfSolidAngle;
    bool bsdfSupported;
};

float3 RtgiMeshCandidateWithDensity(RtgiSurface surface, uint word, float2 random, SurfaceFootprint footprint,
                                    out float3 endpoint, out float3 diffuse, out RtgiMeshCandidateDensity density,
                                    uint2 groupWord = uint2(0, 0))
#else
float3 RtgiMeshCandidate(RtgiSurface surface, uint word, float2 random, SurfaceFootprint footprint,
                         out float3 endpoint, out float3 diffuse
#if VRRT_GBUFFER_PRIMARY
                         ,
                         out float connectionCosine
#endif
                         ,
                         uint2 groupWord = uint2(0, 0))
#endif
{
    endpoint = 0;
    diffuse = 0;
#if VRRT_GBUFFER_PRIMARY && !CACHED_PRIMARY_EMITTER_MIS
    connectionCosine = 0;
#endif
#if CACHED_PRIMARY_EMITTER_MIS
    density = (RtgiMeshCandidateDensity)0;
#endif
    if (RtgiMeshInfo.x == 0)
        return 0;
    uint index = 0;
    if (RtgiMeshInfo.x > 1)
    {
        const uint column = RtgiAliasColumn(word, RtgiMeshInfo.x);
        index = RtgiAliasSource(word, column, RtgiMeshLights[column].alias);
    }
    CountProposalAlpha(ProposalAttempt);
    const RtgiMeshLightEntry entry = RtgiMeshLights[index];
    RtgiVertex a, b, c;
#if CACHED_COMPACT_LIGHTS
    const RtgiCompactMeshLightEntry compact = RtgiCompactMeshLights[index];
#if !EMITTER_COMPACT
    const MaterialGpuData mat = RtgiMaterials[compact.materialIndex];
#endif
    a.position = compact.position0;
    a.uv = compact.uv0;
    b.position = compact.position1;
    b.uv = compact.uv1;
    c.position = compact.position2;
    c.uv = compact.uv2;
#else
    const InstanceGpuData inst = RtgiInstances[entry.instance];
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
    if (!RtgiLoadTriangle(inst, entry.primitive, a, b, c))
        return 0;
#endif
    const float s = sqrt(random.x);
    const float2 bary = float2(s * (1 - random.y), s * random.y);
#if EMITTER_COMPACT
    RtgiSurface emitter = (RtgiSurface)0;
    const bool baked = EMITTER_BAKED || compact.inverseMinAltitude > 0;
    if (baked)
    {
        emitter.position = CompactPhysicalPoint(compact, bary);
        emitter.geometricNormal = compact.normal;
    }
#if !EMITTER_BAKED
    else
    {
        const RtgiInstanceTransform transform = RtgiTransforms[entry.instance];
        const float3x4 model = (float3x4)transform.model;
        if (!RtgiTrianglePoint(a.position, b.position, c.position, bary, model, (float3x4)transform.inverseModel,
                               emitter.localPosition, emitter.position, emitter.spawnPoint, emitter.geometricNormal,
                               emitter.originError))
            return 0;
    }
#endif
#else
    const RtgiInstanceTransform transform = RtgiTransforms[entry.instance];
    const float3x4 model = (float3x4)transform.model;
    RtgiSurface emitter = (RtgiSurface)0;
#if CACHED_COMPACT_LIGHTS
    if (compact.inverseMinAltitude > 0)
        emitter = RtgiWorldBakedEmitter(compact, bary);
    else
#endif
        if (!RtgiTrianglePoint(a.position, b.position, c.position, bary, model, (float3x4)transform.inverseModel,
                               emitter.localPosition, emitter.position, emitter.spawnPoint, emitter.geometricNormal,
                               emitter.originError))
        return 0;
#endif
    const float3 delta = emitter.position - surface.position;
    const float distanceSquared = dot(delta, delta);
    if (!(distanceSquared > 0))
        return 0;
    const float distance = sqrt(distanceSquared);
    const float3 L = delta / distance;
#if VRRT_GBUFFER_PRIMARY && !CACHED_PRIMARY_EMITTER_MIS
    // Preserve the physical sample's angle through candidate selection. The
    // robust emitter endpoint is distinct from its physical shading position.
    connectionCosine = dot(VrrtPrimaryBiasNormal(surface), L);
#endif
    const float receiverCos = RtgiProjectedCosine(surface, L);
    float emitterCos = dot(emitter.geometricNormal, -L);
#if EMITTER_COMPACT
    const MaterialGpuData mat = RtgiMaterials[compact.materialIndex];
#endif
    if (emitterCos < 0 && (mat.flags & 8u) != 0u)
    {
        emitter.geometricNormal = -emitter.geometricNormal;
        emitterCos = -emitterCos;
    }
    if (!(receiverCos > 0 && emitterCos > 0))
        return 0;
    const RayFootprint rayFootprint = ParallelFootprint(footprint);
#if CACHED_COMPACT_LIGHTS
    // Opaque emitters already passed the same material test. MASK emitters keep
    // the original alpha/gradient implementation, including its geometry loads.
#if EMITTER_COMPACT
    const float2 proposalUv = RtgiInterpolate(compact.uv0, compact.uv1, compact.uv2, bary);
    if (!RecordProposalAlpha(mat.flags, mat.alphaMode,
                             CompactProposalAlpha(compact, mat, proposalUv, entry.instance, surface.position, L,
                                                  distance, rayFootprint, CompactPositionNormal(compact, entry.instance))))
        return 0;
#else
    if (mat.alphaMode == 1u && !RtgiAlphaAccepted(entry.instance, entry.primitive, bary, model, surface.position, L,
                                                  distance, rayFootprint))
        return 0;
#endif
#else
    if (!RtgiAlphaAccepted(entry.instance, entry.primitive, bary, model, surface.position, L, distance,
                           rayFootprint))
        return 0;
#endif
    float3 radiance = mat.emissiveRadiance;
    if ((mat.flags & 16u) != 0u)
    {
#if EMITTER_COMPACT
        const float2 uv = proposalUv;
#else
        const float2 uv = RtgiInterpolate(a.uv, b.uv, c.uv, bary);
#endif
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.emissiveSrv)];
        radiance *= texture.SampleLevel(RtgiSampler, uv, 0).rgb;
    }
    if (!any(radiance > 0))
        return 0;
#if EMITTER_COMPACT
    if (baked)
        CompactSpawn(compact, bary, emitter.position, emitter.spawnPoint, emitter.originError);
#endif
    endpoint = RtgiSpawnOrigin(emitter);
#if VRRT_GBUFFER_PRIMARY
    if (RtgiMisc.y != 2u && dot(endpoint - VrrtSpawnOrigin(surface, L), L) <= 0)
        return 0;
#else
    if (RtgiMisc.y != 2u && dot(endpoint - RtgiSpawnOrigin(surface), L) <= 0)
        return 0;
#endif
    // The discrete PMF times 1 / world area gives p_A; convert to p_omega.
    const float pdfArea = entry.pmf / entry.area;
    const float pdfSolidAngle = pdfArea * distanceSquared / emitterCos;
#if CACHED_PRIMARY_EMITTER_MIS
    density.direction = L;
    density.pdfSolidAngle = pdfSolidAngle;
    // The existing BSDF ray cannot reach farther than its finite TMax. MASK
    // emitters keep NEE-only lighting because the two paths use different LODs.
    density.bsdfSupported = RtgiMisc.y != 2u && mat.alphaMode != 1u &&
#if VRRT_GBUFFER_PRIMARY
                            length(emitter.position - VrrtSpawnOrigin(surface, L)) <= RtgiSampling.z;
#else
                            length(emitter.position - RtgiSpawnOrigin(surface)) <= RtgiSampling.z;
#endif
#endif
    const float3 f =
        EvaluateBSDF(surface.shadingNormal, surface.view, L, surface.albedo, surface.metallic, surface.roughness);
    const float3 value = f * radiance * (receiverCos / pdfSolidAngle);
    if (!all(isfinite(value)))
        return 0;
    const float3 f0 = lerp(.04.xxx, surface.albedo, surface.metallic);
    const float3 F = F_Schlick(saturate(dot(surface.view, normalize(surface.view + L))), f0);
    const float3 fd = RTGI_LAMBERTIAN_REFERENCE ? surface.albedo / RTGI_PI
                                                : EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F);
    diffuse = fd * radiance * (receiverCos / pdfSolidAngle);
    return value;
}

#if CACHED_PRIMARY_EMITTER_MIS
// P1 and all existing call sites retain their full NEE contribution.
float3 RtgiMeshCandidate(RtgiSurface surface, uint word, float2 random, SurfaceFootprint footprint,
                         out float3 endpoint, out float3 diffuse
#if VRRT_GBUFFER_PRIMARY
                         ,
                         out float connectionCosine
#endif
                         ,
                         uint2 groupWord = uint2(0, 0))
{
    RtgiMeshCandidateDensity unused;
#if VRRT_GBUFFER_PRIMARY
    const float3 value =
        RtgiMeshCandidateWithDensity(surface, word, random, footprint, endpoint, diffuse, unused, groupWord);
    connectionCosine = dot(VrrtPrimaryBiasNormal(surface), unused.direction);
    return value;
#else
    return RtgiMeshCandidateWithDensity(surface, word, random, footprint, endpoint, diffuse, unused, groupWord);
#endif
}
#endif

bool RtgiMeshVisible(RtgiSurface surface, float3 endpoint, SurfaceFootprint footprint, out uint shadowRays
#if VRRT_GBUFFER_PRIMARY
                     ,
                     float connectionCosine
#endif
)
{
    shadowRays = 0;
    if (RtgiMisc.y == 2u)
        return true;
#if VRRT_GBUFFER_PRIMARY
    // Bias uses the physical sampled angle; retarget to the same robust endpoint
    // afterwards. The finite-connection angular difference is measured offline.
    const float3 origin = VrrtSpawnOriginForCosine(surface, connectionCosine), segment = endpoint - origin;
#else
    const float3 origin = RtgiSpawnOrigin(surface), segment = endpoint - origin;
#endif
    const float distance = length(segment);
    if (!(distance > 0))
        return false;
    shadowRays = 1;
    return RtgiVisibility(origin, segment / distance, asfloat(asuint(distance) - 1u), ParallelFootprint(footprint),
                          RtgiTLAS);
}

float3 RtgiEvaluateMeshLightSplit(RtgiSurface surface, uint word, float2 random, SurfaceFootprint footprint,
                                  out uint shadowRays, out float3 diffuse, uint2 groupWord = uint2(0, 0))
{
    float3 endpoint;
#if VRRT_GBUFFER_PRIMARY
    float connectionCosine;
    const float3 value =
        RtgiMeshCandidate(surface, word, random, footprint, endpoint, diffuse, connectionCosine, groupWord);
#else
    const float3 value = RtgiMeshCandidate(surface, word, random, footprint, endpoint, diffuse, groupWord);
#endif
    shadowRays = 0;
#if VRRT_GBUFFER_PRIMARY
    if (any(value > 0) && RtgiMeshVisible(surface, endpoint, footprint, shadowRays, connectionCosine))
        return value;
#else
    if (any(value > 0) && RtgiMeshVisible(surface, endpoint, footprint, shadowRays))
        return value;
#endif
    diffuse = 0;
    return 0;
}

float3 RtgiEvaluateMeshLight(RtgiSurface surface, uint word, float2 random, SurfaceFootprint footprint,
                             out uint shadowRays, uint2 groupWord = uint2(0, 0))
{
    float3 unused;
    return RtgiEvaluateMeshLightSplit(surface, word, random, footprint, shadowRays, unused, groupWord);
}

float3 RtgiShadowOrigin(RtgiSurface surface, float3 direction)
{
#if VRRT_GBUFFER_PRIMARY
    return VrrtSpawnOrigin(surface, direction);
#else
    return RtgiSpawnOrigin(surface);
#endif
}

bool RtgiLocalOccluded(RtgiSurface surface, float3 L, float distance, SurfaceFootprint footprint)
{
    const float3 origin = RtgiShadowOrigin(surface, L);
    const float3 delta = L * distance - (origin - surface.position);
    const float adjustedDistance = length(delta);
    if (!(adjustedDistance > 0) || dot(delta, L) <= 0)
        return true;
    return !RtgiVisibility(origin, delta / adjustedDistance, min(RtgiSampling.z, adjustedDistance),
                           ParallelFootprint(footprint), RtgiTLAS);
}

bool RtgiDistantOccluded(RtgiSurface surface, float3 L, SurfaceFootprint footprint)
{
    if (RtgiMisc.y == 2u)
        return false;
    return !RtgiVisibility(RtgiShadowOrigin(surface, L), L, RtgiSampling.z, ParallelFootprint(footprint), RtgiTLAS);
}

RtgiDirectResult RtgiEvaluateLight(RtgiSurface surface, uint randomWord, float2 areaRandom,
                                   SurfaceFootprint footprint)
{
    RtgiDirectResult result = (RtgiDirectResult)0;
    result.lightIndex = 0xffffffffu;
    if (RTGI_NO_ANALYTIC_LIGHTS || RtgiCounts.y == 0)
        return result;
    uint index = 0;
    if (RtgiCounts.y > 1)
    {
        const uint column = RtgiAliasColumn(randomWord, RtgiCounts.y);
        index = RtgiAliasSource(randomWord, column, RtgiAnalyticLights[column].alias);
    }
    const RtgiAnalyticLightEntry entry = RtgiAnalyticLights[index];
    if (!(entry.pmf > 0) || !isfinite(entry.pmf))
        return result;
    result.lightIndex = entry.lightIndex;
    result.pdf = entry.pmf;

    float3 L, E = 0;
    float distance = RtgiSampling.z;
    float sunDiskRadius = 0;
    bool castShadows = true;
    bool finiteLight = false;
    if (entry.kind == 4u)
    {
        L = RtgiSunDirCosR.xyz;
        E = RtgiSunIrradiance.xyz;
        result.pdf = 0; // Delta direction: PMF is not a conditional direction PDF.
    }
    else
    {
        if (entry.lightIndex >= RtgiCounts.x)
            return (RtgiDirectResult)0;
        const GpuLight light = RtgiLights[entry.lightIndex];
        castShadows = (light.flags & LIGHT_FLAG_CAST_SHADOWS) != 0u;
        if (light.type == LIGHT_TYPE_DIRECTIONAL)
        {
            L = -light.direction;
            sunDiskRadius = light.shadowParams1.w;
            E = light.color * light.intensity;
            result.pdf = 0;
        }
        else if (light.type == LIGHT_TYPE_POINT || light.type == LIGHT_TYPE_SPOT)
        {
            finiteLight = true;
            const float3 delta = light.position - surface.position;
            const float distanceSquared = dot(delta, delta);
            if (distanceSquared < 1e-12f || distanceSquared >= light.range * light.range)
                return result;
            distance = sqrt(distanceSquared);
            L = delta / distance;
            E = light.color * light.intensity * LocalLightAttenuation(distanceSquared, light.range);
            if (light.type == LIGHT_TYPE_SPOT)
                E *= SpotConeWeight(light, -L);
            result.pdf = 0;
        }
        else if (light.type == LIGHT_TYPE_RECT_AREA)
        {
            const float3 U = light.areaU, V = light.areaV;
            const float area = 4 * length(cross(U, V));
            if (!(area > 1e-12f) || !RectInConservativeRange(light, surface.position))
                return result;
            const float3 normal = light.direction;
            const float3 lightPoint = light.position + (2 * areaRandom.x - 1) * U + (2 * areaRandom.y - 1) * V;
            const float3 delta = lightPoint - surface.position;
            const float distanceSquared = dot(delta, delta);
            if (distanceSquared <= 1e-12f)
                return result;
            distance = sqrt(distanceSquared);
            L = delta / distance;
            float cosLight = dot(normal, -L);
            cosLight = (light.flags & LIGHT_FLAG_TWO_SIDED) != 0u ? abs(cosLight) : max(cosLight, 0);
            if (cosLight <= 0)
                return result;
            const float pdfArea = 1 / area;
            result.pdf = entry.pmf * pdfArea;
            const float cosine = RtgiProjectedCosine(surface, L);
            if (!(cosine > 0))
                return result;
            const float3 f = EvaluateBSDF(surface.shadingNormal, surface.view, L, surface.albedo, surface.metallic,
                                          surface.roughness);
            const float3 F0 = lerp(.04.xxx, surface.albedo, surface.metallic);
            const float3 F = F_Schlick(saturate(dot(surface.view, normalize(surface.view + L))), F0);
            const float3 fd = EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F);
            const float geometry = cosine * cosLight / distanceSquared;
            result.brdf = f;
            result.value = f * geometry * (light.color * light.intensity) / result.pdf;
            result.diffuse = fd * geometry * (light.color * light.intensity) / result.pdf;
            bool blocked = false;
            if (castShadows && RtgiMisc.y != 2u)
                blocked = RtgiLocalOccluded(surface, L, distance, footprint);
            if (blocked)
            {
                result.visibility = 0;
                result.value = 0;
                result.diffuse = 0;
            }
            else
                result.visibility = 1;
            result.shadowRays = castShadows && RtgiMisc.y != 2u ? 1u : 0u;
            if (!all(isfinite(result.value)) || !all(isfinite(result.diffuse)))
            {
                result.value = 0;
                result.diffuse = 0;
            }
            return result;
        }
        else
            return result;
    }

    const float NoL = RtgiProjectedCosine(surface, L);
    if (NoL <= 0 || !all(isfinite(E)))
        return result;
    const float3 f =
        EvaluateBSDF(surface.shadingNormal, surface.view, L, surface.albedo, surface.metallic, surface.roughness);
    const float3 F0 = lerp(.04.xxx, surface.albedo, surface.metallic);
    const float3 F = F_Schlick(saturate(dot(surface.view, normalize(surface.view + L))), F0);
    const float3 fd = EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F);
    result.brdf = f;
    result.value = f * (NoL * E) / entry.pmf;
    result.diffuse = fd * (NoL * E) / entry.pmf;
    // NRD-Sample evaluates the BRDF at the sun center and traces visibility
    // towards a point uniformly distributed on its projected disk.
    float3 shadowDirection = L;
    if (sunDiskRadius > 0)
    {
        float3 tangent, bitangent;
        BuildRtgiFrame(L, tangent, bitangent);
        float s, c;
        sincos(6.283185307 * areaRandom.y, s, c);
        shadowDirection = normalize(L + (c * tangent + s * bitangent) * (sunDiskRadius * sqrt(areaRandom.x)));
    }
    bool blocked = false;
    if (castShadows && RtgiMisc.y != 2u)
    {
        if (finiteLight)
            blocked = RtgiLocalOccluded(surface, shadowDirection, distance, footprint);
        else
            blocked = RtgiDistantOccluded(surface, shadowDirection, footprint);
    }
    if (blocked)
    {
        result.visibility = 0;
        result.value = 0;
        result.diffuse = 0;
    }
    else
        result.visibility = 1;
    result.shadowRays = castShadows && RtgiMisc.y != 2u ? 1u : 0u;
    if (!all(isfinite(result.value)) || !all(isfinite(result.diffuse)))
    {
        result.value = 0;
        result.diffuse = 0;
    }
    return result;
}

uint RtgiEnvironmentCdfLookup(uint word)
{
    uint low = 0, high = RtgiCounts.z;
    if (RtgiEnvironmentSize.w != 0)
    {
        const uint bin = word >> 16;
        low = RtgiEnvironmentDirectory[bin].x;
        high = min(high, RtgiEnvironmentDirectory[bin + 1].x + 1u);
    }
    while (low < high)
    {
        const uint mid = low + (high - low) / 2;
        if (word < RtgiEnvironmentCdf[mid].cdfEnd)
            high = mid;
        else
            low = mid + 1;
    }
    return low;
}

float3 RtgiEnvironmentTexel(uint index)
{
    const uint x = index % RtgiEnvironmentSize.x, y = index / RtgiEnvironmentSize.x;
    const Texture2D<float4> texture = ResourceDescriptorHeap[RtgiEnvironmentSize.z];
    return texture.Load(int3(x, y, 0)).rgb * asfloat(RtgiMeshInfo.yzw);
}

float3 RtgiEnvironmentDirection(uint index, float2 cellRandom)
{
    const uint x = index % RtgiEnvironmentSize.x, y = index / RtgiEnvironmentSize.x;
    const float u = (x + cellRandom.x) / RtgiEnvironmentSize.x;
    const float phi = (u - .5f) * 2 * RTGI_PI;
    // Uniform in cos(theta), with the half-angle form preserving polar precision.
    const uint southRow = RtgiEnvironmentSize.y - 1u - y;
    const bool south = southRow < y;
    const uint polarRow = min(y, southRow);
    const float2 s = sin(float2(polarRow, polarRow + 1u) * (RTGI_PI * .5f / RtgiEnvironmentSize.y));
    const float q = lerp(s.x * s.x, s.y * s.y, south ? 1.0f - cellRandom.y : cellRandom.y);
    const float radial = 2.0f * sqrt(max(0.0f, q * (1.0f - q)));
    const float vertical = (south ? -1.0f : 1.0f) * (1.0f - 2.0f * q);
    return float3(radial * cos(phi), vertical, radial * sin(phi));
}

uint RtgiEnvironmentCell(float3 direction)
{
    const float u = frac(atan2(direction.z, direction.x) / (2 * RTGI_PI) + .5f);
    const float v = atan2(length(direction.xz), direction.y) / RTGI_PI;
    const uint x = min(uint(u * RtgiEnvironmentSize.x), RtgiEnvironmentSize.x - 1);
    const uint y = min(uint(v * RtgiEnvironmentSize.y), RtgiEnvironmentSize.y - 1);
    return y * RtgiEnvironmentSize.x + x;
}

float RtgiEnvironmentPdf(float3 direction)
{
    if (RtgiCounts.z == 0)
        return 0;
    const uint texel = RtgiEnvironmentCell(direction);
    uint low = 0, high = RtgiCounts.z;
    if (RtgiEnvironmentSize.w != 0)
    {
        const uint stride = RtgiEnvironmentSize.w;
        const uint bin = texel / stride;
        low = RtgiEnvironmentDirectory[bin].y;
        high = RtgiEnvironmentDirectory[bin + 1].y;
        if (high - low == stride)
        {
            const RtgiEnvironmentCdfEntry entry = RtgiEnvironmentCdf[low + texel % stride];
            return entry.pmf / entry.cellOmega;
        }
    }
    while (low < high)
    {
        const uint mid = low + (high - low) / 2;
        if (RtgiEnvironmentCdf[mid].texelIndex < texel)
            low = mid + 1;
        else
            high = mid;
    }
    if (low >= RtgiCounts.z || RtgiEnvironmentCdf[low].texelIndex != texel)
        return 0;
    const RtgiEnvironmentCdfEntry entry = RtgiEnvironmentCdf[low];
    return entry.pmf > 0 && entry.cellOmega > 0 ? entry.pmf / entry.cellOmega : 0;
}

float3 RtgiEnvironmentRadiance(float3 direction)
{
    if (RTGI_NO_ENVIRONMENT)
        return 0;
    return RtgiEnvironmentTexel(RtgiEnvironmentCell(direction));
}

RtgiEnvironmentResult RtgiEvaluateEnvironment(RtgiSurface surface, uint randomWord, float2 cellRandom,
                                              float3 bsdfRandom, SurfaceFootprint footprint)
{
    RtgiEnvironmentResult result = (RtgiEnvironmentResult)0;
    if (RTGI_NO_ENVIRONMENT || RtgiCounts.z == 0)
        return result;

    if ((RtgiTransportFlags & 4u) != 0)
        return result;
    const bool bsdfOnly = (RtgiTransportFlags & 2u) != 0;
    const uint index = bsdfOnly ? RtgiCounts.z : RtgiEnvironmentCdfLookup(randomWord);
    if (index < RtgiCounts.z)
    {
        const RtgiEnvironmentCdfEntry entry = RtgiEnvironmentCdf[index];
        const float3 L = RtgiEnvironmentDirection(entry.texelIndex, cellRandom);
        const float pEnv = entry.pmf / entry.cellOmega;
        const float NoL = RtgiProjectedCosine(surface, L);
        if (pEnv > 0 && NoL > 0)
        {
            const float pB = EvaluateBSDFPdf(surface.shadingNormal, surface.view, L, surface.albedo,
                                             surface.metallic, surface.roughness);
            const float weight = pEnv / (pEnv + pB);
            const float3 f = EvaluateBSDF(surface.shadingNormal, surface.view, L, surface.albedo, surface.metallic,
                                          surface.roughness);
            const bool visible = !RtgiDistantOccluded(surface, L, footprint);
            result.rayCount++;
            result.visibility = visible ? 1 : 0;
            if (visible)
            {
                result.value += f * (NoL * RtgiEnvironmentTexel(entry.texelIndex)) * (weight / pEnv);
                const float3 F0 = lerp(.04.xxx, surface.albedo, surface.metallic);
                const float3 F = F_Schlick(saturate(dot(surface.view, normalize(surface.view + L))), F0);
                const float3 fd = EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F);
                result.diffuse += fd * (NoL * RtgiEnvironmentTexel(entry.texelIndex)) * (weight / pEnv);
            }
            result.environmentPdf = pEnv;
        }
    }

    const BSDFSample sample = SampleBSDF(surface.shadingNormal, surface.view, bsdfRandom, surface.albedo,
                                         surface.metallic, surface.roughness);
    if ((sample.flags & RTGI_SAMPLE_VALID) != 0u && sample.pdf > 0 &&
        RtgiReflectionDomain(surface, sample.direction))
    {
        const float3 radiance = RtgiEnvironmentRadiance(sample.direction);
        if (any(radiance != 0))
        {
            const float pEnv = bsdfOnly ? 0 : RtgiEnvironmentPdf(sample.direction);
            const float pB = sample.pdf;
            const float weight = pB / (pB + pEnv);
            const bool visible = !RtgiDistantOccluded(surface, sample.direction, footprint);
            result.rayCount++;
            if (visible)
            {
                result.value += sample.value * radiance * weight;
                const float3 F0 = lerp(.04.xxx, surface.albedo, surface.metallic);
                const float3 F =
                    F_Schlick(saturate(dot(surface.view, normalize(surface.view + sample.direction))), F0);
                const float3 fd = EvaluateDiffuseBRDF(surface.albedo, surface.metallic, F);
                const float NoL = RtgiProjectedCosine(surface, sample.direction);
                result.diffuse += fd * (NoL / sample.pdf) * radiance * weight;
            }
            result.bsdfPdf = pB;
        }
    }
    if (!all(isfinite(result.value)) || !all(isfinite(result.diffuse)))
    {
        result.value = 0;
        result.diffuse = 0;
    }
    return result;
}

#endif
