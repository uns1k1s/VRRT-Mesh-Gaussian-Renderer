#ifndef VRRT_ALPHA_GEOMETRY
#define VRRT_ALPHA_GEOMETRY
#include "../scene_geometry.hlsli"
#include "../triangle_spawn.hlsli"

StructuredBuffer<InstanceGpuData> RtgiInstances : register(t5);
StructuredBuffer<MaterialGpuData> RtgiMaterials : register(t6);
struct VrrtInstanceTransform
{
    float4x4 model, inverseModel;
    uint64_t geometry, transformRevision;
    uint instance, generation, surfelOwner, padding;
};
StructuredBuffer<VrrtInstanceTransform> RtgiTransforms : register(t11);
RaytracingAccelerationStructure RtgiTLAS : register(t4);

#if RTGI_IDENTITY_INSTANCES
static const float3x4 VrrtIdentityTransform = float3x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
#define VRRT_CANDIDATE_TRANSFORM(q) VrrtIdentityTransform
#define VRRT_HIT_TRANSFORM(q) VrrtIdentityTransform
#define VRRT_HIT_INVERSE(q) VrrtIdentityTransform
#else
#define VRRT_CANDIDATE_TRANSFORM(q) q.CandidateObjectToWorld3x4()
#define VRRT_HIT_TRANSFORM(q) q.CommittedObjectToWorld3x4()
#define VRRT_HIT_INVERSE(q) q.CommittedWorldToObject3x4()
#endif

struct VrrtHitRef
{
    uint instanceIndex, primitiveIndex;
    float2 barycentrics;
    float distance;
};

bool VrrtTriangleOffsets(InstanceGpuData instance, uint primitive, out uint3 offsets)
{
    offsets = 0;
    if (primitive >= instance.indexCount / 3u)
        return false;
    const ByteAddressBuffer indices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.ibSrv)];
    const uint3 vertices = indices.Load3(primitive * 12u);
    if (any(vertices >= instance.vertexCount))
        return false;
    offsets = vertices * instance.vertexStride;
    return true;
}

float2 VrrtInterpolate(float2 a, float2 b, float2 c, float2 bary)
{
    const float w = 1.0f - bary.x - bary.y;
    return a * w + b * bary.x + c * bary.y;
}

float3 VrrtInterpolate(float3 a, float3 b, float3 c, float2 bary)
{
    const float w = 1.0f - bary.x - bary.y;
    return a * w + b * bary.x + c * bary.y;
}

bool VrrtAlphaTriangle(InstanceGpuData instance, uint primitive, out float3 a, out float3 b, out float3 c,
                       out float2 ua, out float2 ub, out float2 uc)
{
    a = b = c = 0;
    ua = ub = uc = 0;
    if (instance.alphaTriangleSrv && !(RtgiTransportFlags & 0x20000u))
    {
        const ByteAddressBuffer triangles =
            ResourceDescriptorHeap[NonUniformResourceIndex(instance.alphaTriangleSrv)];
        const uint offset = primitive * 60u;
        a = asfloat(triangles.Load3(offset));
        b = asfloat(triangles.Load3(offset + 12));
        c = asfloat(triangles.Load3(offset + 24));
        ua = asfloat(triangles.Load2(offset + 36));
        ub = asfloat(triangles.Load2(offset + 44));
        uc = asfloat(triangles.Load2(offset + 52));
    }
    else
    {
        uint3 offsets;
        if (!VrrtTriangleOffsets(instance, primitive, offsets))
            return false;
        const ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vbSrv)];
        a = asfloat(vertices.Load3(offsets.x));
        b = asfloat(vertices.Load3(offsets.y));
        c = asfloat(vertices.Load3(offsets.z));
        ua = asfloat(vertices.Load2(offsets.x + 36));
        ub = asfloat(vertices.Load2(offsets.y + 36));
        uc = asfloat(vertices.Load2(offsets.z + 36));
    }
    return true;
}

bool VrrtAlphaAccepted(uint instanceId, uint primitive, float2 bary, float3x4 model, float3 direction,
                       float distance, RayFootprint ray)
{
    const InstanceGpuData instance = RtgiInstances[instanceId];
    const MaterialGpuData mat = RtgiMaterials[instance.materialIndex];
    if (mat.alphaMode != 1u)
        return true;
    if ((mat.flags & 1u) == 0u)
        return mat.baseColorFactor.a >= mat.alphaCutoff;

    float3 a, b, c;
    float2 ua, ub, uc;
    if (!VrrtAlphaTriangle(instance, primitive, a, b, c, ua, ub, uc))
        return false;
    const Texture2D<float4> base = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
    const float2 uv = VrrtInterpolate(ua, ub, uc, bary);
    const float3 normal = cross(mul((float3x3)model, b - a), mul((float3x3)model, c - a));
    const float area = length(normal);
    const float cosine = dot(direction, normal) / max(area, 1e-20);
    const float mip = MaterialHitMip(ray.cone, distance, cosine, area, ub - ua, uc - ua);
    const float alpha = SampleCoverageCone(base, uv, mip, mat.flags, 0).a * mat.baseColorFactor.a;
    return alpha >= mat.alphaCutoff;
}

bool VrrtAlphaAcceptedTraversal(uint instanceId, uint primitive, float2 bary, float3x4 model, float3 direction,
                                float distance, RayFootprint ray)
{
#if OMM_MIP0
    const InstanceGpuData instance = RtgiInstances[instanceId];
    const MaterialGpuData mat = RtgiMaterials[instance.materialIndex];
    if (mat.alphaMode != 1u)
        return true;
    if ((mat.flags & 1u) == 0u)
        return mat.baseColorFactor.a >= mat.alphaCutoff;

    float3 a, b, c;
    float2 ua, ub, uc;
    if (!VrrtAlphaTriangle(instance, primitive, a, b, c, ua, ub, uc))
        return false;
    const Texture2D<float4> base = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
    const float2 uv = VrrtInterpolate(ua, ub, uc, bary);
    // OMM traversal tests the base level without any cone or texture-size bias.
    return base.SampleLevel(RtgiSampler, uv, 0).a * mat.baseColorFactor.a >= mat.alphaCutoff;
#else
    return VrrtAlphaAccepted(instanceId, primitive, bary, model, direction, distance, ray);
#endif
}

#endif
