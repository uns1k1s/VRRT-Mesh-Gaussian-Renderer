
// Source-order t21 positions and UVs match the indexed triangle. Used only
// with native mesh equivalence. Keep the two consumers' FP operation orders.
float3 CompactPhysicalPoint(RtgiCompactMeshLightEntry t, float2 bary)
{
    precise float3 e1 = t.position1 - t.position0, e2 = t.position2 - t.position0;
    precise float3 p = t.position0 + mad(bary.x, e1, bary.y * e2);
    return p;
}

void CompactSpawn(RtgiCompactMeshLightEntry t, float2 bary, float3 p, out float3 spawn, out float errorAlongNormal)
{
    precise float3 e1 = t.position1 - t.position0, e2 = t.position2 - t.position0;
    const float3 error = t.errorBase + (1.7881397695873602e-7f + 1.1920931797249068e-7f) * abs(p);
    const float margin = min(1.0f / 3.0f, length(error) * t.inverseMinAltitude);
    errorAlongNormal = dot(error, abs(t.normal));
    spawn = RtgiInsetTriangleSpawn(p, e1, e2, bary, margin);
}

float3x4 CompactEmitterModel(uint instance)
{
#if EMITTER_BAKED
    return float3x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
#else
    return (float3x4)RtgiTransforms[instance].model;
#endif
}

// Preserve each estimator's original order of floating point operations.
float3 CompactPositionNormal(RtgiCompactMeshLightEntry t, uint instance)
{
    const float3x4 model = CompactEmitterModel(instance);
    const float3 a = mul(model, float4(t.position0, 1));
    const float3 b = mul(model, float4(t.position1, 1));
    const float3 c = mul(model, float4(t.position2, 1));
    return cross(b - a, c - a);
}

float3 CompactEdgeNormal(RtgiCompactMeshLightEntry t, uint instance)
{
    const float3x3 model = (float3x3)CompactEmitterModel(instance);
    return cross(mul(model, t.position1 - t.position0), mul(model, t.position2 - t.position0));
}

bool CompactProposalAlpha(RtgiCompactMeshLightEntry t, MaterialGpuData mat, float2 uv, uint instance, float3 origin,
                          float3 direction, float distance, RayFootprint footprint, float3 normal)
{
    if (mat.alphaMode != 1u)
        return true;
    if (!(mat.flags & 1u))
        return mat.baseColorFactor.a >= mat.alphaCutoff;
#if VRRT_PROPOSAL_ALPHA_MIP0
    const Texture2D<float4> tex = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
    const bool accepted = tex.SampleLevel(RtgiSampler, uv, 0).a * mat.baseColorFactor.a >= mat.alphaCutoff;
    return accepted;
#else
    const Texture2D<float4> tex = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
#if RTGI_LEGACY_FOOTPRINT
#if RTGI_MATERIAL_CONES
    if (!footprint.useCone)
#endif
    {
        const float3x4 model = CompactEmitterModel(instance);
        const float3 a = mul(model, float4(t.position0, 1));
        const float3 b = mul(model, float4(t.position1, 1));
        const float3 c = mul(model, float4(t.position2, 1));
        float2 dx, dy;
        TriangleUvGradients(a, b, c, t.uv0, t.uv1, t.uv2, origin, direction, distance, footprint, dx, dy);
        return tex.SampleGrad(RtgiSampler, uv, dx, dy).a * mat.baseColorFactor.a >= mat.alphaCutoff;
    }
#endif
    const float area = length(normal);
    const float cosine = dot(direction, normal) / max(area, 1e-20);
    const float mip = MaterialHitMip(footprint.cone, distance, cosine, area, t.uv1 - t.uv0, t.uv2 - t.uv0);
    const float alpha = SampleCoverageCone(tex, uv, mip, mat.flags, 0).a * mat.baseColorFactor.a;
    return alpha >= mat.alphaCutoff;
#endif
}
