// Lane-local working set. The compiler can drop triangle data before cache returns.
struct PathHitGeometry
{
    float3 position;
    float3 a, b, c;
    uint3 offsets;
    uint vertexSrv;
    MaterialGpuData mat;
    float2 uv;
    float mip, roughness, metallic, curvature;
};

bool LoadCacheGeometry(VrrtHitRef hit, float3x4 model, float3x4 inverseModel, float3 origin, float3 direction,
                       RayFootprint ray, out PathHitGeometry surface, out VrrtShadingFrame frame)
{
    surface = (PathHitGeometry)0;
    frame = (VrrtShadingFrame)0;
    if (hit.instanceIndex >= RtgiCounts.w)
        return false;
    const InstanceGpuData instance = RtgiInstances[hit.instanceIndex];
    const uint materialIndex = instance.materialIndex;
    if (materialIndex >= RtgiMisc.x)
        return false;
    uint3 offsets;
    if (!VrrtTriangleOffsets(instance, hit.primitiveIndex, offsets))
        return false;
    const ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vbSrv)];
    const float3 a = asfloat(vertices.Load3(offsets.x));
    const float3 b = asfloat(vertices.Load3(offsets.y));
    const float3 c = asfloat(vertices.Load3(offsets.z));
    surface.a = a;
    surface.b = b;
    surface.c = c;
    surface.offsets = offsets;
    surface.vertexSrv = instance.vbSrv;
    surface.position = mad(hit.distance, direction, origin);
    const float3 e1 = b - a, e2 = c - a;
    const float extent = max(max(abs(e1.x), abs(e2.x)), max(max(abs(e1.y), abs(e2.y)), max(abs(e1.z), abs(e2.z))));
    if (!(extent > 0))
        return false;
    const float3 ng = mul(cross(e1 / extent, e2 / extent), (float3x3)inverseModel);
    const float n2 = dot(ng, ng);
    if (!(n2 > 0) || !isfinite(n2))
        return false;
    frame.geometricNormal = ng * rsqrt(n2);
    const float3 na = asfloat(vertices.Load3(offsets.x + 12));
    const float3 nb = asfloat(vertices.Load3(offsets.y + 12));
    const float3 nc = asfloat(vertices.Load3(offsets.z + 12));
    float3 normal = mul(VrrtInterpolate(na, nb, nc, hit.barycentrics), (float3x3)inverseModel);
    const float normalSq = dot(normal, normal);
    normal = isfinite(normalSq) && normalSq > 1e-24 ? normal * rsqrt(normalSq) : frame.geometricNormal;
    const float2 ua = asfloat(vertices.Load2(offsets.x + 36));
    const float2 ub = asfloat(vertices.Load2(offsets.y + 36));
    const float2 uc = asfloat(vertices.Load2(offsets.z + 36));
#if VRRT_NO_INTEROBJECT_BOUNCE
    // The Full path needs these values for later ray spawning. Keep its
    // arithmetic precision at the emission texture lookup when OFF.
    precise float2 uv = VrrtInterpolate(ua, ub, uc, hit.barycentrics);
#else
    float2 uv = VrrtInterpolate(ua, ub, uc, hit.barycentrics);
#endif
    if (!all(isfinite(surface.position)) || !all(isfinite(normal)) || !all(isfinite(uv)))
        return false;

    const float twiceArea = length(cross(mul((float3x3)model, e1), mul((float3x3)model, e2)));
    const float3 d0 = na - nb, d1 = nb - nc, d2 = nc - na;
    surface.curvature = sqrt(max(dot(d0, d0), max(dot(d1, d1), dot(d2, d2))) / max(.5 * twiceArea, 1e-12));

    const MaterialGpuData mat = RtgiMaterials[materialIndex];
#if VRRT_NO_INTEROBJECT_BOUNCE
    precise float mip = MaterialHitMip(ray.cone, hit.distance, dot(direction, normal), twiceArea, ub - ua, uc - ua);
#else
    const float mip = MaterialHitMip(ray.cone, hit.distance, dot(direction, normal), twiceArea, ub - ua, uc - ua);
#endif
    surface.mat = mat;
    surface.mip = mip;
    surface.uv = uv;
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
            const float pixelSize = abs(mul(RcCurrentViewProj, float4(surface.position, 1)).w) * RtgiSampling.y;
            surface.curvature += length(nts.xy) / max(pixelSize, 1e-5);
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
    if (!isfinite(metallic) || !isfinite(roughness))
        return false;
    frame.shadingNormal = normal;
    frame.view = normalize(-direction);
    surface.roughness = saturate(roughness);
    surface.metallic = saturate(metallic);
    return true;
}

VrrtLobeMaterial LoadShadingMaterial(PathHitGeometry surface, float2 bary)
{
    const MaterialGpuData mat = surface.mat;
    const ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(surface.vertexSrv)];
    const uint3 offsets = surface.offsets;
    const float2 uv = surface.uv;
    const float mip = surface.mip;
    float3 albedo;
    if (mat.flags & 1u)
    {
        const Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(mat.baseColorSrv)];
        albedo = SampleMaterialCone(texture, uv, mip, mat.flags, 0).rgb;
    }
    else
    {
        albedo = VrrtInterpolate(asfloat(vertices.Load3(offsets.x + 24)), asfloat(vertices.Load3(offsets.y + 24)),
                                 asfloat(vertices.Load3(offsets.z + 24)), bary);
    }
    albedo *= mat.baseColorFactor.rgb;

    VrrtLobeMaterial material = {albedo, surface.roughness, surface.metallic};
    return material;
}

float3 LoadHitEmission(PathHitGeometry surface)
{
    float3 value = surface.mat.emissiveRadiance;
    if ((surface.mat.flags & 16u) && any(value > 0))
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(surface.mat.emissiveSrv)];
        value *= SampleCoverageCone(texture, surface.uv, surface.mip, surface.mat.flags, 3).rgb;
    }
    return value;
}

bool LoadSpawn(PathHitGeometry surface, float2 bary, float3x4 model, float3x4 inverseModel,
               out VrrtRayAnchor anchor)
{
    anchor = (VrrtRayAnchor)0;
    float3 local, world, normal;
    anchor.position = surface.position;
    return RtgiTrianglePoint(surface.a, surface.b, surface.c, bary, model, inverseModel, local, world,
                             anchor.spawnPoint, normal, anchor.originError);
}
