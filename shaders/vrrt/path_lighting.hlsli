#ifndef VRRT_PATH_LIGHTING_HLSLI
#define VRRT_PATH_LIGHTING_HLSLI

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

struct VrrtLightSplit
{
    float3 value;
    float3 diffuse;
};
StructuredBuffer<GpuLight> RtgiLights : register(t7);
StructuredBuffer<RtgiAnalyticLightEntry> RtgiAnalyticLights : register(t8);
StructuredBuffer<uint2> RtgiEnvironmentDirectory : register(t20);
StructuredBuffer<RtgiEnvironmentCdfEntry> RtgiEnvironmentCdf : register(t9);
struct RtgiMeshLightEntry
{
    uint2 alias;
    uint instance, primitive;
    float pmf, area;
};
StructuredBuffer<RtgiMeshLightEntry> RtgiMeshLights : register(t12);

// Alias construction preserves the original sorted (instance, primitive) order.
// Zero means the direction proposal cannot sample this emitter.
float VrrtEmitterHitAreaPdf(float3 receiver, VrrtHitRef hit)
{
    uint low = 0, high = RtgiMeshInfo.x;
    while (low < high)
    {
        const uint mid = low + (high - low) / 2;
        const RtgiMeshLightEntry entry = RtgiMeshLights[mid];
        if (entry.instance < hit.instanceIndex ||
            (entry.instance == hit.instanceIndex && entry.primitive < hit.primitiveIndex))
            low = mid + 1;
        else
            high = mid;
    }
    if (low >= RtgiMeshInfo.x)
        return 0;
    const RtgiMeshLightEntry entry = RtgiMeshLights[low];
    if (entry.instance != hit.instanceIndex || entry.primitive != hit.primitiveIndex || !(entry.area > 0))
        return 0;
    return entry.pmf / entry.area;
}

float VrrtEmitterHitLightPdf(float3 receiverPosition, VrrtHitRef hit, float3 emitterPosition, float3 emitterNormal)
{
    const float pdfArea = VrrtEmitterHitAreaPdf(receiverPosition, hit);
    if (!(pdfArea > 0))
        return 0;
    const float3 delta = emitterPosition - receiverPosition;
    const float distanceSquared = dot(delta, delta);
    if (!(distanceSquared > 0))
        return 0;
    // RtgiTraceClosest already oriented double-sided emitter normals toward
    // this ray; single-sided back faces cannot be committed by that query.
    const float emitterCos = dot(emitterNormal, -delta * rsqrt(distanceSquared));
    return emitterCos > 0 ? pdfArea * distanceSquared / emitterCos : 0;
}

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
#include "../compact_emitter.hlsli"
#endif

VrrtRayAnchor VrrtWorldBakedEmitter(RtgiCompactMeshLightEntry tri, float2 bary)
{
    precise float3 edge1 = tri.position1 - tri.position0;
    precise float3 edge2 = tri.position2 - tri.position0;
    precise float3 position = tri.position0 + mad(bary.x, edge1, bary.y * edge2);
    // For the identity transform, both position-dependent error terms are
    // proportional to |position|. The CPU supplies the vertex and extent terms.
    const float3 error = tri.errorBase + (1.7881397695873602e-7f + 1.1920931797249068e-7f) * abs(position);
    const float margin = min(1.0f / 3.0f, length(error) * tri.inverseMinAltitude);
    VrrtRayAnchor emitter = (VrrtRayAnchor)0;
    emitter.position = position;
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

#if CACHED_PRIMARY_EMITTER_MIS
struct VrrtMeshCandidateDensity
{
    float3 direction;
    float pdfSolidAngle;
    bool bsdfSupported;
};

float3 VrrtMeshCandidateWithDensity(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                                    uint word, float2 random, SurfaceFootprint footprint, out float3 endpoint,
                                    out float3 diffuse, out VrrtMeshCandidateDensity density,
                                    uint2 groupWord = uint2(0, 0))
#else
float3 VrrtMeshCandidate(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint word,
                         float2 random, SurfaceFootprint footprint, out float3 endpoint, out float3 diffuse,
                         out float connectionCosine, uint2 groupWord = uint2(0, 0))
#endif
{
    endpoint = 0;
    diffuse = 0;
#if VRRT_GBUFFER_PRIMARY && !CACHED_PRIMARY_EMITTER_MIS
    connectionCosine = 0;
#endif
#if CACHED_PRIMARY_EMITTER_MIS
    density = (VrrtMeshCandidateDensity)0;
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
    float3 a, b, c;
    float2 ua, ub, uc;
#if CACHED_COMPACT_LIGHTS
    const RtgiCompactMeshLightEntry compact = RtgiCompactMeshLights[index];
#if !EMITTER_COMPACT
    const MaterialGpuData mat = RtgiMaterials[compact.materialIndex];
#endif
    a = compact.position0;
    ua = compact.uv0;
    b = compact.position1;
    ub = compact.uv1;
    c = compact.position2;
    uc = compact.uv2;
#else
    const InstanceGpuData inst = RtgiInstances[entry.instance];
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
    uint3 offsets;
    if (!VrrtTriangleOffsets(inst, entry.primitive, offsets))
        return 0;
    const ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(inst.vbSrv)];
    a = asfloat(vertices.Load3(offsets.x));
    b = asfloat(vertices.Load3(offsets.y));
    c = asfloat(vertices.Load3(offsets.z));
    ua = asfloat(vertices.Load2(offsets.x + 36));
    ub = asfloat(vertices.Load2(offsets.y + 36));
    uc = asfloat(vertices.Load2(offsets.z + 36));
#endif
    const float s = sqrt(random.x);
    const float2 bary = float2(s * (1 - random.y), s * random.y);
#if EMITTER_COMPACT
    VrrtRayAnchor emitter = (VrrtRayAnchor)0;
    float3 emitterNormal;
    float3 emitterLocal;
    const bool baked = EMITTER_BAKED || compact.inverseMinAltitude > 0;
    if (baked)
    {
        emitter.position = CompactPhysicalPoint(compact, bary);
        emitterNormal = compact.normal;
    }
#if !EMITTER_BAKED
    else
    {
        const VrrtInstanceTransform transform = RtgiTransforms[entry.instance];
        const float3x4 model = (float3x4)transform.model;
        if (!RtgiTrianglePoint(a, b, c, bary, model, (float3x4)transform.inverseModel, emitterLocal,
                               emitter.position, emitter.spawnPoint, emitterNormal, emitter.originError))
            return 0;
    }
#endif
#else
    const VrrtInstanceTransform transform = RtgiTransforms[entry.instance];
    const float3x4 model = (float3x4)transform.model;
    VrrtRayAnchor emitter = (VrrtRayAnchor)0;
    float3 emitterNormal;
    float3 emitterLocal;
#if CACHED_COMPACT_LIGHTS
    if (compact.inverseMinAltitude > 0)
    {
        emitter = VrrtWorldBakedEmitter(compact, bary);
        emitterNormal = compact.normal;
    }
    else
#endif
        if (!RtgiTrianglePoint(a, b, c, bary, model, (float3x4)transform.inverseModel, emitterLocal,
                               emitter.position, emitter.spawnPoint, emitterNormal, emitter.originError))
        return 0;
#endif
    const float3 delta = emitter.position - anchor.position;
    const float distanceSquared = dot(delta, delta);
    if (!(distanceSquared > 0))
        return 0;
    const float distance = sqrt(distanceSquared);
    const float3 L = delta / distance;
#if VRRT_GBUFFER_PRIMARY && !CACHED_PRIMARY_EMITTER_MIS
    // Preserve the physical sample's angle through candidate selection. The
    // robust emitter endpoint is distinct from its physical shading position.
    connectionCosine = dot(frame.geometricNormal, L);
#endif
    const float receiverCos = VrrtCosine(frame, L);
    float emitterCos = dot(emitterNormal, -L);
#if EMITTER_COMPACT
    const MaterialGpuData mat = RtgiMaterials[compact.materialIndex];
#endif
    if (emitterCos < 0 && (mat.flags & 8u) != 0u)
    {
        emitterNormal = -emitterNormal;
        emitterCos = -emitterCos;
    }
    if (!(receiverCos > 0 && emitterCos > 0))
        return 0;
    const RayFootprint rayFootprint = ParallelFootprint(footprint);
#if CACHED_COMPACT_LIGHTS
    // Opaque emitters already passed the same material test. MASK emitters keep
    // the original alpha/gradient implementation, including its geometry loads.
#if EMITTER_COMPACT
    const float2 proposalUv = VrrtInterpolate(compact.uv0, compact.uv1, compact.uv2, bary);
    if (!RecordProposalAlpha(mat.flags, mat.alphaMode,
                             CompactProposalAlpha(compact, mat, proposalUv, entry.instance, anchor.position, L,
                                                  distance, rayFootprint, CompactEdgeNormal(compact, entry.instance))))
        return 0;
#else
    if (mat.alphaMode == 1u &&
        !VrrtAlphaAccepted(entry.instance, entry.primitive, bary, model, L, distance, rayFootprint))
        return 0;
#endif
#else
    if (!VrrtAlphaAccepted(entry.instance, entry.primitive, bary, model, L, distance, rayFootprint))
        return 0;
#endif
    float3 radiance = mat.emissiveRadiance;
    if ((mat.flags & 16u) != 0u)
    {
#if EMITTER_COMPACT
        const float2 uv = proposalUv;
#else
        const float2 uv = VrrtInterpolate(ua, ub, uc, bary);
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
    endpoint = VrrtOffsetTriangle(emitter.spawnPoint, emitter.originError, emitterNormal);
    if (RtgiMisc.y != 2u && dot(endpoint - VrrtOffsetRayDirection(anchor, frame.geometricNormal, L), L) <= 0)
        return 0;
    // The discrete PMF times 1 / world area gives p_A; convert to p_omega.
    const float pdfArea = entry.pmf / entry.area;
    const float pdfSolidAngle = pdfArea * distanceSquared / emitterCos;
#if CACHED_PRIMARY_EMITTER_MIS
    density.direction = L;
    density.pdfSolidAngle = pdfSolidAngle;
    // The existing BSDF ray cannot reach farther than its finite TMax. MASK
    // emitters keep NEE-only lighting because the two paths use different LODs.
    density.bsdfSupported =
        RtgiMisc.y != 2u && mat.alphaMode != 1u &&
        length(emitter.position - VrrtOffsetRayDirection(anchor, frame.geometricNormal, L)) <= RtgiSampling.z;
#endif
    const float3 f =
        EvaluateBSDF(frame.shadingNormal, frame.view, L, material.albedo, material.metallic, material.roughness);
    const float3 value = f * radiance * (receiverCos / pdfSolidAngle);
    if (!all(isfinite(value)))
        return 0;
    const float3 f0 = lerp(.04.xxx, material.albedo, material.metallic);
    const float3 F = F_Schlick(saturate(dot(frame.view, normalize(frame.view + L))), f0);
    const float3 fd = RTGI_LAMBERTIAN_REFERENCE ? material.albedo / RTGI_PI
                                                : EvaluateDiffuseBRDF(material.albedo, material.metallic, F);
    diffuse = fd * radiance * (receiverCos / pdfSolidAngle);
    return value;
}

#if CACHED_PRIMARY_EMITTER_MIS
// P1 and all existing call sites retain their full NEE contribution.
float3 VrrtMeshCandidate(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint word,
                         float2 random, SurfaceFootprint footprint, out float3 endpoint, out float3 diffuse,
                         out float connectionCosine, uint2 groupWord = uint2(0, 0))
{
    VrrtMeshCandidateDensity unused;
    const float3 value = VrrtMeshCandidateWithDensity(anchor, frame, material, word, random, footprint, endpoint,
                                                      diffuse, unused, groupWord);
    connectionCosine = dot(frame.geometricNormal, unused.direction);
    return value;
}
#endif

bool VrrtMeshVisible(VrrtRayAnchor anchor, VrrtShadingFrame frame, float3 endpoint, SurfaceFootprint footprint,
                     out uint shadowRays, float connectionCosine)
{
    shadowRays = 0;
    if (RtgiMisc.y == 2u)
        return true;
    // Bias uses the physical sampled angle; retarget to the same robust endpoint
    // afterwards. The finite-connection angular difference is measured offline.
    const float3 origin = VrrtOffsetRay(anchor, frame.geometricNormal, connectionCosine),
                 segment = endpoint - origin;
    const float distance = length(segment);
    if (!(distance > 0))
        return false;
    shadowRays = 1;
    return VrrtVisible(origin, segment / distance, asfloat(asuint(distance) - 1u), ParallelFootprint(footprint));
}

float3 VrrtEvaluateMeshLightSplit(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                                  uint word, float2 random, SurfaceFootprint footprint, out uint shadowRays,
                                  out float3 diffuse, uint2 groupWord = uint2(0, 0))
{
    float3 endpoint;
    float connectionCosine;
    const float3 value = VrrtMeshCandidate(anchor, frame, material, word, random, footprint, endpoint, diffuse,
                                           connectionCosine, groupWord);
    shadowRays = 0;
    if (any(value > 0) && VrrtMeshVisible(anchor, frame, endpoint, footprint, shadowRays, connectionCosine))
        return value;
    diffuse = 0;
    return 0;
}

bool VrrtLocalOccluded(VrrtRayAnchor anchor, VrrtShadingFrame frame, float3 L, float distance,
                       SurfaceFootprint footprint)
{
    const float3 origin = VrrtOffsetRayDirection(anchor, frame.geometricNormal, L);
    const float3 delta = L * distance - (origin - anchor.position);
    const float adjustedDistance = length(delta);
    if (!(adjustedDistance > 0) || dot(delta, L) <= 0)
        return true;
    return !VrrtVisible(origin, delta / adjustedDistance, min(RtgiSampling.z, adjustedDistance),
                        ParallelFootprint(footprint));
}

bool VrrtDistantOccluded(VrrtRayAnchor anchor, VrrtShadingFrame frame, float3 L, SurfaceFootprint footprint)
{
    if (RtgiMisc.y == 2u)
        return false;
    const float3 origin = VrrtOffsetRayDirection(anchor, frame.geometricNormal, L);
    return !VrrtVisible(origin, L, RtgiSampling.z, ParallelFootprint(footprint));
}

// Sample geometry and visibility once. Preserve the area-light multiply and divide order.
struct VrrtAnalyticSample
{
    float3 direction;
    float geometry;
    float3 irradiance;
    float pdf;
};

VrrtAnalyticSample VrrtSampleLight(VrrtRayAnchor anchor, VrrtShadingFrame frame, uint randomWord,
                                   float2 areaRandom, SurfaceFootprint footprint)
{
    VrrtAnalyticSample result = (VrrtAnalyticSample)0;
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

    float3 L, E = 0;
    float distance = RtgiSampling.z;
    float sunDiskRadius = 0;
    bool castShadows = true;
    bool finiteLight = false;
    if (entry.kind == 4u)
    {
        L = RtgiSunDirCosR.xyz;
        E = RtgiSunIrradiance.xyz;
    }
    else
    {
        if (entry.lightIndex >= RtgiCounts.x)
            return result;
        const GpuLight light = RtgiLights[entry.lightIndex];
        castShadows = (light.flags & LIGHT_FLAG_CAST_SHADOWS) != 0u;
        if (light.type == LIGHT_TYPE_DIRECTIONAL)
        {
            L = -light.direction;
            sunDiskRadius = light.shadowParams1.w;
            E = light.color * light.intensity;
        }
        else if (light.type == LIGHT_TYPE_POINT || light.type == LIGHT_TYPE_SPOT)
        {
            finiteLight = true;
            const float3 delta = light.position - anchor.position;
            const float distanceSquared = dot(delta, delta);
            if (distanceSquared < 1e-12f || distanceSquared >= light.range * light.range)
                return result;
            distance = sqrt(distanceSquared);
            L = delta / distance;
            E = light.color * light.intensity * LocalLightAttenuation(distanceSquared, light.range);
            if (light.type == LIGHT_TYPE_SPOT)
                E *= SpotConeWeight(light, -L);
        }
        else if (light.type == LIGHT_TYPE_RECT_AREA)
        {
            const float3 U = light.areaU, V = light.areaV;
            const float area = 4 * length(cross(U, V));
            if (!(area > 1e-12f) || !RectInConservativeRange(light, anchor.position))
                return result;
            const float3 normal = light.direction;
            const float3 lightPoint = light.position + (2 * areaRandom.x - 1) * U + (2 * areaRandom.y - 1) * V;
            const float3 delta = lightPoint - anchor.position;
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
            const float pdf = entry.pmf * pdfArea;
            const float cosine = VrrtCosine(frame, L);
            if (!(cosine > 0))
                return result;
            if (castShadows && RtgiMisc.y != 2u)
            {
                if (VrrtLocalOccluded(anchor, frame, L, distance, footprint))
                    return result;
            }
            result.direction = L;
            result.geometry = cosine * cosLight / distanceSquared;
            result.irradiance = light.color * light.intensity;
            result.pdf = pdf;
            return result;
        }
        else
            return result;
    }

    const float NoL = VrrtCosine(frame, L);
    if (NoL <= 0 || !all(isfinite(E)))
        return result;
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
    if (castShadows && RtgiMisc.y != 2u)
    {
        bool blocked;
        if (finiteLight)
            blocked = VrrtLocalOccluded(anchor, frame, shadowDirection, distance, footprint);
        else
            blocked = VrrtDistantOccluded(anchor, frame, shadowDirection, footprint);
        if (blocked)
            return result;
    }
    result.direction = L;
    result.geometry = 1;
    result.irradiance = NoL * E;
    result.pdf = entry.pmf;
    return result;
}

float3 VrrtDiffuseBrdf(VrrtShadingFrame frame, VrrtLobeMaterial material, float3 L)
{
    const float3 F0 = lerp(.04.xxx, material.albedo, material.metallic);
    const float3 F = F_Schlick(saturate(dot(frame.view, normalize(frame.view + L))), F0);
    return EvaluateDiffuseBRDF(material.albedo, material.metallic, F);
}

float3 VrrtDiffuseLight(VrrtShadingFrame frame, VrrtLobeMaterial material, VrrtAnalyticSample light)
{
    if (!(light.pdf > 0))
        return 0;
    const float3 f = VrrtDiffuseBrdf(frame, material, light.direction);
    const float3 value = f * light.geometry * light.irradiance / light.pdf;
    return all(isfinite(value)) ? value : 0;
}

float3 VrrtSpecularLight(VrrtShadingFrame frame, VrrtLobeMaterial material, VrrtAnalyticSample light)
{
    if (!(light.pdf > 0))
        return 0;
    const float3 F0 = lerp(.04.xxx, material.albedo, material.metallic);
    float3 f = EvaluateSpecularBRDF(frame.shadingNormal, frame.view, light.direction, material.albedo,
                                    material.metallic, material.roughness, F0);
    if (RTGI_LAMBERTIAN_REFERENCE)
    {
        const float3 total = EvaluateBSDF(frame.shadingNormal, frame.view, light.direction, material.albedo,
                                          material.metallic, material.roughness);
        f = max(total - VrrtDiffuseBrdf(frame, material, light.direction), 0);
    }
    const float3 value = f * light.geometry * light.irradiance / light.pdf;
    return all(isfinite(value)) ? value : 0;
}

// P1 and mixed P0 consume both lobes of the same light draw.
VrrtLightSplit VrrtEvaluateLight(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                                 uint randomWord, float2 areaRandom, SurfaceFootprint footprint)
{
    const VrrtAnalyticSample light = VrrtSampleLight(anchor, frame, randomWord, areaRandom, footprint);
    VrrtLightSplit result = (VrrtLightSplit)0;
    if (!(light.pdf > 0))
        return result;
    const float3 f = EvaluateBSDF(frame.shadingNormal, frame.view, light.direction, material.albedo,
                                  material.metallic, material.roughness);
    const float3 fd = VrrtDiffuseBrdf(frame, material, light.direction);
    result.value = f * light.geometry * light.irradiance / light.pdf;
    result.diffuse = fd * light.geometry * light.irradiance / light.pdf;
    if (!all(isfinite(result.value)) || !all(isfinite(result.diffuse)))
        return (VrrtLightSplit)0;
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

VrrtLightSplit VrrtEvaluateEnvironment(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material,
                                       uint randomWord, float2 cellRandom, float3 bsdfRandom,
                                       SurfaceFootprint footprint)
{
    VrrtLightSplit result = (VrrtLightSplit)0;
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
        const float NoL = VrrtCosine(frame, L);
        if (pEnv > 0 && NoL > 0)
        {
            const float pB = EvaluateBSDFPdf(frame.shadingNormal, frame.view, L, material.albedo, material.metallic,
                                             material.roughness);
            const float weight = pEnv / (pEnv + pB);
            const float3 f = EvaluateBSDF(frame.shadingNormal, frame.view, L, material.albedo, material.metallic,
                                          material.roughness);
            const bool visible = !VrrtDistantOccluded(anchor, frame, L, footprint);
            if (visible)
            {
                result.value += f * (NoL * RtgiEnvironmentTexel(entry.texelIndex)) * (weight / pEnv);
                const float3 F0 = lerp(.04.xxx, material.albedo, material.metallic);
                const float3 F = F_Schlick(saturate(dot(frame.view, normalize(frame.view + L))), F0);
                const float3 fd = EvaluateDiffuseBRDF(material.albedo, material.metallic, F);
                result.diffuse += fd * (NoL * RtgiEnvironmentTexel(entry.texelIndex)) * (weight / pEnv);
            }
        }
    }

    const BSDFSample sample = SampleBSDF(frame.shadingNormal, frame.view, bsdfRandom, material.albedo,
                                         material.metallic, material.roughness);
    if ((sample.flags & RTGI_SAMPLE_VALID) != 0u && sample.pdf > 0 && VrrtReflectionDomain(frame, sample.direction))
    {
        const float3 radiance = RtgiEnvironmentRadiance(sample.direction);
        if (any(radiance != 0))
        {
            const float pEnv = bsdfOnly ? 0 : RtgiEnvironmentPdf(sample.direction);
            const float pB = sample.pdf;
            const float weight = pB / (pB + pEnv);
            const bool visible = !VrrtDistantOccluded(anchor, frame, sample.direction, footprint);
            if (visible)
            {
                result.value += sample.value * radiance * weight;
                const float3 F0 = lerp(.04.xxx, material.albedo, material.metallic);
                const float3 F = F_Schlick(saturate(dot(frame.view, normalize(frame.view + sample.direction))), F0);
                const float3 fd = EvaluateDiffuseBRDF(material.albedo, material.metallic, F);
                const float NoL = VrrtCosine(frame, sample.direction);
                result.diffuse += fd * (NoL / sample.pdf) * radiance * weight;
            }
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
