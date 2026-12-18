#ifndef RTGI_HIT_HLSLI
#define RTGI_HIT_HLSLI

#include "light_data.hlsli"
#include "ray_footprint.hlsli"

#include "scene_geometry.hlsli"
struct RtgiVertex
{
    float3 position, normal, color;
    float2 uv;
    float4 tangent;
};
#include "rtgi_surface.hlsli"
#ifndef SCENE_REFLECTION_CONFIG
StructuredBuffer<InstanceGpuData> RtgiInstances : register(t5);
StructuredBuffer<MaterialGpuData> RtgiMaterials : register(t6);
#endif
struct RtgiInstanceTransform
{
    float4x4 model, inverseModel;
    uint64_t geometry, transformRevision;
    uint instance, generation, surfelOwner, padding;
};
StructuredBuffer<RtgiInstanceTransform> RtgiTransforms : register(t11);

RtgiSurfaceKey RtgiMakeSurfaceKey(RtgiSurface surface, RtgiInstanceTransform transform, uint64_t scene,
                                  uint64_t materialRevision)
{
    RtgiSurfaceKey key;
    key.scene = scene;
    key.geometry = transform.geometry;
    key.materialRevision = materialRevision;
    key.transformRevision = transform.transformRevision;
    key.instance = transform.instance;
    key.generation = transform.generation;
    key.primitive = surface.primitiveIndex;
    key.material = surface.materialIndex;
    key.barycentrics = surface.barycentrics;
    key.objectPosition = surface.localPosition;
    return key;
}

RtgiVertex LoadRtgiVertex(ByteAddressBuffer vb, uint index, uint stride)
{
    const uint b = index * stride;
    RtgiVertex v;
    v.position = asfloat(vb.Load3(b));
    v.normal = asfloat(vb.Load3(b + 12));
    v.color = asfloat(vb.Load3(b + 24));
    v.uv = asfloat(vb.Load2(b + 36));
    v.tangent = asfloat(vb.Load4(b + 44));
    return v;
}

#include "triangle_spawn.hlsli"

bool RtgiLoadTriangle(InstanceGpuData inst, uint primitive, out RtgiVertex a, out RtgiVertex b, out RtgiVertex c)
{
    a = b = c = (RtgiVertex)0;
    if (primitive >= inst.indexCount / 3u)
        return false;
    const ByteAddressBuffer ib = ResourceDescriptorHeap[NonUniformResourceIndex(inst.ibSrv)];
    const uint3 indices = ib.Load3(primitive * 12u);
    if (any(indices >= inst.vertexCount))
        return false;
    const ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(inst.vbSrv)];
    a = LoadRtgiVertex(vb, indices.x, inst.vertexStride);
    b = LoadRtgiVertex(vb, indices.y, inst.vertexStride);
    c = LoadRtgiVertex(vb, indices.z, inst.vertexStride);
    return true;
}

float3 RtgiInterpolate(float3 a, float3 b, float3 c, float2 barycentrics)
{
    const float w = 1.0f - barycentrics.x - barycentrics.y;
    return a * w + b * barycentrics.x + c * barycentrics.y;
}
float2 RtgiInterpolate(float2 a, float2 b, float2 c, float2 barycentrics)
{
    const float w = 1.0f - barycentrics.x - barycentrics.y;
    return a * w + b * barycentrics.x + c * barycentrics.y;
}

// DXR supplies the inverse instance transform. Multiplying the row normal by
// its linear part applies the inverse transpose, including mirrored transforms.
float3 RtgiShadingNormal(float3 normal, float3x4 worldToObject, float3 fallback)
{
    float3 worldNormal = mul(normal, (float3x3)worldToObject);
    float lengthSquared = dot(worldNormal, worldNormal);
    return isfinite(lengthSquared) && lengthSquared > 1e-24 ? worldNormal * rsqrt(lengthSquared) : fallback;
}

bool RtgiLoadAlphaTriangle(InstanceGpuData inst, uint primID, out RtgiVertex a0, out RtgiVertex a1, out RtgiVertex a2)
{
#if defined(RTGI_CACHE_CURVATURE)
    if (inst.alphaTriangleSrv && !(RtgiTransportFlags & 0x20000u))
    {
        a0 = a1 = a2 = (RtgiVertex)0;
        const ByteAddressBuffer triangles = ResourceDescriptorHeap[NonUniformResourceIndex(inst.alphaTriangleSrv)];
        const uint offset = primID * 60u;
        a0.position = asfloat(triangles.Load3(offset));
        a1.position = asfloat(triangles.Load3(offset + 12));
        a2.position = asfloat(triangles.Load3(offset + 24));
        a0.uv = asfloat(triangles.Load2(offset + 36));
        a1.uv = asfloat(triangles.Load2(offset + 44));
        a2.uv = asfloat(triangles.Load2(offset + 52));
        return true;
    }
#endif
    return RtgiLoadTriangle(inst, primID, a0, a1, a2);
}

bool RtgiAlphaAccepted(uint instID, uint primID, float2 bary, float3x4 objectToWorld, float3 origin,
                       float3 direction, float hitT, RayFootprint footprint)
{
    const InstanceGpuData inst = RtgiInstances[instID];
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
    if (mat.alphaMode != 1u)
        return true;
    if ((mat.flags & 1u) == 0u)
        return mat.baseColorFactor.a >= mat.alphaCutoff;
    RtgiVertex a0, a1, a2;
    if (!RtgiLoadAlphaTriangle(inst, primID, a0, a1, a2))
        return false;
    const float2 uv = RtgiInterpolate(a0.uv, a1.uv, a2.uv, bary);
    const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
    const float3 p0 = mul(objectToWorld, float4(a0.position, 1));
    const float3 p1 = mul(objectToWorld, float4(a1.position, 1));
    const float3 p2 = mul(objectToWorld, float4(a2.position, 1));
#if RTGI_MATERIAL_CONES
#if !RTGI_SIMPLE_CONE
    if (footprint.useCone)
#endif
    {
        const float3 normal = cross(p1 - p0, p2 - p0);
        const float area = length(normal);
        const float cosine = dot(direction, normal) / max(area, 1e-20);
        const float mip = MaterialHitMip(footprint.cone, hitT, cosine, area, a1.uv - a0.uv, a2.uv - a0.uv);
        return SampleCoverageCone(texture, uv, mip, mat.flags, 0).a * mat.baseColorFactor.a >=
               mat.alphaCutoff;
    }
#endif
#if RTGI_LEGACY_FOOTPRINT
    float2 dx, dy;
    TriangleUvGradients(p0, p1, p2, a0.uv, a1.uv, a2.uv, origin, direction, hitT, footprint, dx, dy);
    return texture.SampleGrad(RtgiSampler, uv, dx, dy).a * mat.baseColorFactor.a >= mat.alphaCutoff;
#endif
}

bool RtgiAlphaAcceptedTraversal(uint instID, uint primID, float2 bary, float3x4 objectToWorld, float3 origin,
                                float3 direction, float hitT, RayFootprint footprint)
{
#if OMM_MIP0
    const InstanceGpuData inst = RtgiInstances[instID];
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
    if (mat.alphaMode != 1u)
        return true;
    if ((mat.flags & 1u) == 0u)
        return mat.baseColorFactor.a >= mat.alphaCutoff;
    RtgiVertex a0, a1, a2;
    if (!RtgiLoadAlphaTriangle(inst, primID, a0, a1, a2))
        return false;
    const float2 uv = RtgiInterpolate(a0.uv, a1.uv, a2.uv, bary);
    const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
    return texture.SampleLevel(RtgiSampler, uv, 0).a * mat.baseColorFactor.a >= mat.alphaCutoff;
#else
    return RtgiAlphaAccepted(instID, primID, bary, objectToWorld, origin, direction, hitT, footprint);
#endif
}

bool RtgiHitGeometry(RtgiVertex a0, RtgiVertex a1, RtgiVertex a2, uint instID, uint primID, uint material,
                     float2 bary, float3x4 objectToWorld, float3x4 worldToObject, float3 rayDirection,
                     out RtgiSurface surface)
{
    surface = (RtgiSurface)0;
    const float3 localNormal = RtgiInterpolate(a0.normal, a1.normal, a2.normal, bary);
    const float2 uv = RtgiInterpolate(a0.uv, a1.uv, a2.uv, bary);
    float3 local, position, spawnPoint, geometricNormal;
    float originError;
    if (!RtgiTrianglePoint(a0.position, a1.position, a2.position, bary, objectToWorld, worldToObject, local,
                           position, spawnPoint, geometricNormal, originError))
        return false;
    float3 shadingNormal = RtgiShadingNormal(localNormal, worldToObject, geometricNormal);
    if (!all(isfinite(position)) || !all(isfinite(shadingNormal)) || !all(isfinite(uv)))
        return false;

    surface.position = position;
    surface.spawnPoint = spawnPoint;
    surface.localPosition = local;
    surface.geometricNormal = geometricNormal;
    surface.originError = originError;
    surface.shadingNormal = shadingNormal;
    surface.view = normalize(-rayDirection);
    surface.uv = uv;
    surface.barycentrics = bary;
    surface.instanceIndex = instID;
    surface.primitiveIndex = primID;
    surface.materialIndex = material;
    const bool backface = dot(geometricNormal, rayDirection) > 0;
    surface.flags = RTGI_SURFACE_VALID | (backface ? RTGI_SURFACE_BACKFACE : 0u);
    return true;
}

void RtgiApplyNormal(RtgiVertex a0, RtgiVertex a1, RtgiVertex a2, float2 bary, float3x4 objectToWorld,
                     float3 encodedNormal, float pixelSize, inout RtgiSurface surface)
{
    const float3 localTangent = RtgiInterpolate(a0.tangent.xyz, a1.tangent.xyz, a2.tangent.xyz, bary);
    float3 shadingNormal = surface.shadingNormal;
    const float3 nts = encodedNormal * 2 - 1;
    float3 tangent = mul((float3x3)objectToWorld, localTangent);
    tangent -= shadingNormal * dot(shadingNormal, tangent);
    const float tangentLengthSq = dot(tangent, tangent);
    if (isfinite(tangentLengthSq) && tangentLengthSq > 1e-20f && all(isfinite(nts)))
    {
#ifdef RTGI_CACHE_CURVATURE
        surface.curvature += length(nts.xy) / max(pixelSize, 1e-5);
#endif
        tangent *= rsqrt(tangentLengthSq);
        const float interpolatedW =
            a0.tangent.w * (1 - bary.x - bary.y) + a1.tangent.w * bary.x + a2.tangent.w * bary.y;
        const float mirror = determinant((float3x3)objectToWorld) < 0 ? -1 : 1;
        const float handedness = (interpolatedW < 0 ? -1 : 1) * mirror;
        const float3 bitangent = cross(shadingNormal, tangent) * handedness;
        const float3 mapped = nts.x * tangent + nts.y * bitangent + nts.z * shadingNormal;
        if (all(isfinite(mapped)) && dot(mapped, mapped) > 1e-20f)
            shadingNormal = normalize(mapped);
    }
    surface.shadingNormal = shadingNormal;
}

void RtgiOrientSurface(uint materialFlags, inout RtgiSurface surface)
{
    if ((surface.flags & RTGI_SURFACE_BACKFACE) && (materialFlags & 8u))
    {
        surface.geometricNormal = -surface.geometricNormal;
        surface.shadingNormal = -surface.shadingNormal;
    }
}

bool RtgiReconstructVertices(InstanceGpuData inst, RtgiVertex a0, RtgiVertex a1, RtgiVertex a2, uint instID,
                             uint primID, float2 bary, float3x4 objectToWorld, float3x4 worldToObject,
                             float3 rayOrigin, float3 rayDirection, float hitT, RayFootprint footprint,
                             out RtgiSurface surface)
{
    if (!RtgiHitGeometry(a0, a1, a2, instID, primID, inst.materialIndex, bary, objectToWorld,
                         worldToObject, rayDirection, surface))
        return false;
    const float2 uv = surface.uv;
    const float3 shadingNormal = surface.shadingNormal;
    const float3 vertexColor = RtgiInterpolate(a0.color, a1.color, a2.color, bary);
    // Hit texel density and cache curvature use the triangle in world space.
    const float3 p0 = mul(objectToWorld, float4(a0.position, 1));
    const float3 p1 = mul(objectToWorld, float4(a1.position, 1));
    const float3 p2 = mul(objectToWorld, float4(a2.position, 1));

#ifdef RTGI_CACHE_CURVATURE
    float3 dn0 = a0.normal - a1.normal, dn1 = a1.normal - a2.normal, dn2 = a2.normal - a0.normal;
    float worldArea = .5 * length(cross(p1 - p0, p2 - p0));
    surface.curvature = sqrt(max(dot(dn0, dn0), max(dot(dn1, dn1), dot(dn2, dn2))) / max(worldArea, 1e-12));
#endif
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
#if RTGI_SIMPLE_CONE
    // Compute texel density at the hit. Only radius and slope travel to the next ray.
    const float materialMip = MaterialHitMip(footprint.cone, hitT, dot(rayDirection, shadingNormal),
                                             length(cross(p1 - p0, p2 - p0)), a1.uv - a0.uv, a2.uv - a0.uv);
#define RTGI_MATERIAL_SAMPLE(tex, slot)                                                                \
    SampleMaterialCone(tex, uv, materialMip, mat.flags, slot)
#else
    float2 dx = 0, dy = 0;
    float3 worldDx = 0, worldDy = 0;
#if RTGI_MATERIAL_CONES
    if (footprint.useCone)
        surface.mip = MaterialHitMip(footprint.cone, hitT, dot(rayDirection, shadingNormal), 2 * worldArea,
                                     a1.uv - a0.uv, a2.uv - a0.uv);
    else
#endif
        TriangleUvGradients(p0, p1, p2, a0.uv, a1.uv, a2.uv, rayOrigin, rayDirection, hitT, footprint, dx, dy,
                            worldDx, worldDy);
#if RTGI_MATERIAL_CONES
#define RTGI_MATERIAL_SAMPLE(tex, slot)                                                                \
    (footprint.useCone ? SampleMaterialCone(tex, uv, surface.mip, mat.flags, slot)                     \
                       : tex.SampleGrad(RtgiSampler, uv, dx, dy))
#else
#define RTGI_MATERIAL_SAMPLE(tex, slot) tex.SampleGrad(RtgiSampler, uv, dx, dy)
#endif
#endif
    float3 albedo = vertexColor;
    if ((mat.flags & 1u) != 0u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
        albedo = RTGI_MATERIAL_SAMPLE(texture, 0).rgb;
    }
    albedo *= mat.baseColorFactor.rgb;
    float metallic = mat.metallic, roughness = mat.roughness;
    if ((mat.flags & 2u) != 0u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.mrSrv)];
        const float4 mr = RTGI_MATERIAL_SAMPLE(texture, 1);
        roughness *= mr.g;
        metallic *= mr.b;
    }
    if ((mat.flags & 4u) != 0u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.normalSrv)];
#ifdef RTGI_CACHE_CURVATURE
#if VRRT_GBUFFER_PRIMARY
        // Keep the existing cache curvature consumer with the camera-pixel
        // scalar estimate. C/B never create neighboring-ray derivatives.
        float pixelSize = CachedPixelWorldSize(surface.position);
#else
        // Projected world-space pixel size, including the normal-map slope.
        float pixelSize = max(length(worldDx), length(worldDy));
#if RTGI_MATERIAL_CONES
        // The normal map's curvature is measured over one camera pixel.
        if (footprint.useCone)
            pixelSize = CachedPixelWorldSize(surface.position);
#endif
#endif
#else
        float pixelSize = 0;
#endif
        RtgiApplyNormal(a0, a1, a2, bary, objectToWorld, RTGI_MATERIAL_SAMPLE(texture, 2).rgb, pixelSize, surface);
    }
    RtgiOrientSurface(mat.flags, surface);
    if (!all(isfinite(albedo)) || !isfinite(metallic) || !isfinite(roughness))
        return false;

    surface.albedo = albedo;
    surface.emission = mat.emissiveRadiance;
    if ((mat.flags & 16u) != 0u && any(surface.emission > 0))
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.emissiveSrv)];
#if RTGI_SIMPLE_CONE
        surface.emission *= SampleCoverageCone(texture, uv, materialMip, mat.flags, 3).rgb;
#elif RTGI_MATERIAL_CONES
        surface.emission *= footprint.useCone
                                ? SampleCoverageCone(texture, uv, surface.mip, mat.flags, 3).rgb
                                : texture.SampleGrad(RtgiSampler, uv, dx, dy).rgb;
#else
        surface.emission *= texture.SampleGrad(RtgiSampler, uv, dx, dy).rgb;
#endif
    }
    surface.metallic = saturate(metallic);
    surface.roughness = saturate(roughness);
    return true;
}
#undef RTGI_MATERIAL_SAMPLE

bool RtgiReconstructTriangle(uint instID, uint primID, float2 bary, float3x4 objectToWorld, float3x4 worldToObject,
                             float3 rayOrigin, float3 rayDirection, float hitT, RayFootprint footprint,
                             uint instanceCount, uint materialCount, out RtgiSurface surface)
{
    surface = (RtgiSurface)0;
    if (instID >= instanceCount)
        return false;
    const InstanceGpuData inst = RtgiInstances[instID];
    if (inst.materialIndex >= materialCount)
        return false;
    RtgiVertex a, b, c;
    if (!RtgiLoadTriangle(inst, primID, a, b, c))
        return false;
    return RtgiReconstructVertices(inst, a, b, c, instID, primID, bary, objectToWorld, worldToObject, rayOrigin,
                                   rayDirection, hitT, footprint, surface);
}

// The frame scheduler proves all instance transforms are exactly identity and
// invalidates this specialization on any transform or native geometry change.
#if RTGI_IDENTITY_INSTANCES
static const float3x4 RtgiIdentityTransform = float3x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
#define RTGI_CANDIDATE_TO_WORLD(q) RtgiIdentityTransform
#define RTGI_COMMITTED_TO_WORLD(q) RtgiIdentityTransform
#define RTGI_COMMITTED_FROM_WORLD(q) RtgiIdentityTransform
#else
#define RTGI_CANDIDATE_TO_WORLD(q) q.CandidateObjectToWorld3x4()
#define RTGI_COMMITTED_TO_WORLD(q) q.CommittedObjectToWorld3x4()
#define RTGI_COMMITTED_FROM_WORLD(q) q.CommittedWorldToObject3x4()
#endif

#ifndef RTGI_OPAQUE_MASK
#define RTGI_OPAQUE_MASK 0xffu
#endif

void RtgiQueryClosest(float3 origin, float3 direction, float tMin, float tMax, RayFootprint footprint,
                      RaytracingAccelerationStructure tlas, inout RayQuery<RAY_FLAG_NONE> query)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = tMin;
    ray.TMax = tMax;
#ifdef VRRT_EVALUATE
    VrrtQueries.x++;
#endif

    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, RTGI_OPAQUE_MASK, ray);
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
}

bool RtgiTraceClosest(float3 origin, float3 direction, float tMin, float tMax, RayFootprint footprint,
                      uint instanceCount, uint materialCount, RaytracingAccelerationStructure tlas,
                      out RtgiSurface surface, out float hitDistance)
{
    surface = (RtgiSurface)0;
    hitDistance = 0;
    RayQuery<RAY_FLAG_NONE> query;
    RtgiQueryClosest(origin, direction, tMin, tMax, footprint, tlas, query);
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return false;
    hitDistance = query.CommittedRayT();
    return RtgiReconstructTriangle(query.CommittedInstanceID(), query.CommittedPrimitiveIndex(),
                                   query.CommittedTriangleBarycentrics(), RTGI_COMMITTED_TO_WORLD(query),
                                   RTGI_COMMITTED_FROM_WORLD(query), origin, direction, hitDistance, footprint,
                                   instanceCount, materialCount, surface);
}

bool RtgiVisibility(float3 origin, float3 direction, float tMax, RayFootprint footprint,
                    RaytracingAccelerationStructure tlas)
{
    if (!(tMax > 0))
        return true;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_NONE> query;
#ifdef VRRT_EVALUATE
    VrrtQueries.y++;
#endif

    query.TraceRayInline(tlas, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, RTGI_OPAQUE_MASK, ray);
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
        {
            query.CommitNonOpaqueTriangleHit();
            break;
        }
    }
#endif
    return query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

#endif
