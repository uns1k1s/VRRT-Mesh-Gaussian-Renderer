#ifndef VRRT_PATH_HIT_HLSLI
#define VRRT_PATH_HIT_HLSLI

#include "path_alpha_geometry.hlsli"

bool VrrtVisible(float3 origin, float3 direction, float distance, RayFootprint ray)
{
    if (!(distance > 0))
        return true;
    RayDesc desc = {origin, 0, direction, distance};
    VrrtQueries.y++;
    RayQuery<RAY_FLAG_NONE> query;
    CountProposalAlpha(ProposalVisibility);
    query.TraceRayInline(RtgiTLAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, VRRT_OPAQUE_MASK, desc);
#if OMM_BINARY
    // Only opaque triangles and native two-state OMM are reachable in this variant.
    query.Proceed();
#else
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            VrrtAlphaAcceptedTraversal(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                                       query.CandidateTriangleBarycentrics(), VRRT_CANDIDATE_TRANSFORM(query),
                                       direction, query.CandidateTriangleRayT(), ray))
        {
            query.CommitNonOpaqueTriangleHit();
            break;
        }
    }
#endif
    return query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

bool VrrtClosest(float3 origin, float3 direction, RayFootprint ray, out VrrtHitRef hit, out float3x4 model,
                 out float3x4 inverseModel)
{
    hit = (VrrtHitRef)0;
    model = inverseModel = 0;
    RayDesc desc = {origin, 0, direction, RtgiSampling.z};
    VrrtQueries.x++;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(RtgiTLAS, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, VRRT_OPAQUE_MASK, desc);
#if OMM_BINARY
    // Only opaque triangles and native two-state OMM are reachable in this variant.
    query.Proceed();
#else
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            VrrtAlphaAcceptedTraversal(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                                       query.CandidateTriangleBarycentrics(), VRRT_CANDIDATE_TRANSFORM(query),
                                       direction, query.CandidateTriangleRayT(), ray))
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
#endif
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return false;
    hit.instanceIndex = query.CommittedInstanceID();
    hit.primitiveIndex = query.CommittedPrimitiveIndex();
    hit.barycentrics = query.CommittedTriangleBarycentrics();
    hit.distance = query.CommittedRayT();
    model = VRRT_HIT_TRANSFORM(query);
    inverseModel = VRRT_HIT_INVERSE(query);
    return true;
}

#if !VRRT_DIRECT_STAGE
bool VrrtLoadHit(VrrtHitRef hit, float3x4 model, float3x4 inverseModel, float3 direction, RayFootprint ray,
                 out VrrtRayAnchor anchor, out VrrtShadingFrame frame, out VrrtLobeMaterial material,
                 out float3 emission, out float curvature, out uint materialIndex, out float2 uv)
{
    anchor = (VrrtRayAnchor)0;
    frame = (VrrtShadingFrame)0;
    material = (VrrtLobeMaterial)0;
    emission = curvature = 0;
    uv = 0;
    materialIndex = 0;
    if (hit.instanceIndex >= RtgiCounts.w)
        return false;
    const InstanceGpuData instance = RtgiInstances[hit.instanceIndex];
    materialIndex = instance.materialIndex;
    if (materialIndex >= RtgiMisc.x)
        return false;
    uint3 offsets;
    if (!VrrtTriangleOffsets(instance, hit.primitiveIndex, offsets))
        return false;
    const ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vbSrv)];
    const float3 a = asfloat(vertices.Load3(offsets.x));
    const float3 b = asfloat(vertices.Load3(offsets.y));
    const float3 c = asfloat(vertices.Load3(offsets.z));
    float3 local;
    if (!RtgiTrianglePoint(a, b, c, hit.barycentrics, model, inverseModel, local, anchor.position,
                           anchor.spawnPoint, frame.geometricNormal, anchor.originError))
        return false;

    const float3 na = asfloat(vertices.Load3(offsets.x + 12));
    const float3 nb = asfloat(vertices.Load3(offsets.y + 12));
    const float3 nc = asfloat(vertices.Load3(offsets.z + 12));
    float3 normal = mul(VrrtInterpolate(na, nb, nc, hit.barycentrics), (float3x3)inverseModel);
    const float normalSq = dot(normal, normal);
    normal = isfinite(normalSq) && normalSq > 1e-24 ? normal * rsqrt(normalSq) : frame.geometricNormal;
    const float2 ua = asfloat(vertices.Load2(offsets.x + 36));
    const float2 ub = asfloat(vertices.Load2(offsets.y + 36));
    const float2 uc = asfloat(vertices.Load2(offsets.z + 36));
    uv = VrrtInterpolate(ua, ub, uc, hit.barycentrics);
    if (!all(isfinite(anchor.position)) || !all(isfinite(normal)) || !all(isfinite(uv)))
        return false;

    const float3 wa = mul(model, float4(a, 1));
    const float3 wb = mul(model, float4(b, 1));
    const float3 wc = mul(model, float4(c, 1));
    const float twiceArea = length(cross(wb - wa, wc - wa));
    const float3 d0 = na - nb, d1 = nb - nc, d2 = nc - na;
    curvature = sqrt(max(dot(d0, d0), max(dot(d1, d1), dot(d2, d2))) / max(.5 * twiceArea, 1e-12));

    const MaterialGpuData mat = RtgiMaterials[materialIndex];
    const float mip = MaterialHitMip(ray.cone, hit.distance, dot(direction, normal), twiceArea, ub - ua, uc - ua);
    float3 albedo;
    if (mat.flags & 1u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
        albedo = SampleMaterialCone(texture, uv, mip, mat.flags, 0).rgb;
    }
    else
        albedo = VrrtInterpolate(asfloat(vertices.Load3(offsets.x + 24)), asfloat(vertices.Load3(offsets.y + 24)),
                                 asfloat(vertices.Load3(offsets.z + 24)), hit.barycentrics);
    albedo *= mat.baseColorFactor.rgb;

    float metallic = mat.metallic, roughness = mat.roughness;
    if (mat.flags & 2u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.mrSrv)];
        const float4 mr = SampleMaterialCone(texture, uv, mip, mat.flags, 1);
        roughness *= mr.g;
        metallic *= mr.b;
    }
    if (mat.flags & 4u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.normalSrv)];
        const float3 nts = SampleMaterialCone(texture, uv, mip, mat.flags, 2).rgb * 2 - 1;
        const float4 ta = asfloat(vertices.Load4(offsets.x + 44));
        const float4 tb = asfloat(vertices.Load4(offsets.y + 44));
        const float4 tc = asfloat(vertices.Load4(offsets.z + 44));
        float3 tangent = mul((float3x3)model, VrrtInterpolate(ta.xyz, tb.xyz, tc.xyz, hit.barycentrics));
        tangent -= normal * dot(normal, tangent);
        const float tangentSq = dot(tangent, tangent);
        if (isfinite(tangentSq) && tangentSq > 1e-20f && all(isfinite(nts)))
        {
            const float pixelSize = abs(mul(RcCurrentViewProj, float4(anchor.position, 1)).w) * RtgiSampling.y;
            curvature += length(nts.xy) / max(pixelSize, 1e-5);
            tangent *= rsqrt(tangentSq);
            const float2 bary = hit.barycentrics;
            const float interpolatedW = ta.w * (1 - bary.x - bary.y) + tb.w * bary.x + tc.w * bary.y;
            const float mirror = determinant((float3x3)model) < 0 ? -1 : 1;
            const float handedness = (interpolatedW < 0 ? -1 : 1) * mirror;
            const float3 bitangent = cross(normal, tangent) * handedness;
            const float3 mapped = nts.x * tangent + nts.y * bitangent + nts.z * normal;
            if (all(isfinite(mapped)) && dot(mapped, mapped) > 1e-20f)
                normal = normalize(mapped);
        }
    }
    if (dot(frame.geometricNormal, direction) > 0 && (mat.flags & 8u))
    {
        frame.geometricNormal = -frame.geometricNormal;
        normal = -normal;
    }
    if (!all(isfinite(albedo)) || !isfinite(metallic) || !isfinite(roughness))
        return false;
    frame.shadingNormal = normal;
    frame.view = normalize(-direction);
    material.albedo = albedo;
    material.metallic = saturate(metallic);
    material.roughness = saturate(roughness);
    emission = mat.emissiveRadiance;
    if ((mat.flags & 16u) && any(emission > 0))
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.emissiveSrv)];
        emission *= SampleCoverageCone(texture, uv, mip, mat.flags, 3).rgb;
    }
    return true;
}

bool VrrtIntersect(float3 origin, float3 direction, RayFootprint ray, out VrrtHitRef hit, out VrrtRayAnchor anchor,
                   out VrrtShadingFrame frame, out VrrtLobeMaterial material, out float3 emission,
                   out float curvature, out uint materialIndex, out float2 uv)
{
    float3x4 model, inverseModel;
    if (VrrtClosest(origin, direction, ray, hit, model, inverseModel))
        return VrrtLoadHit(hit, model, inverseModel, direction, ray, anchor, frame, material, emission, curvature,
                           materialIndex, uv);
    anchor = (VrrtRayAnchor)0;
    frame = (VrrtShadingFrame)0;
    material = (VrrtLobeMaterial)0;
    emission = curvature = 0;
    materialIndex = 0;
    uv = 0;
    return false;
}
#endif

#endif
