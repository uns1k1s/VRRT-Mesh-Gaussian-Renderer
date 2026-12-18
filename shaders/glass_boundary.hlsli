#ifndef MAIN3_GLASS_BOUNDARY_HLSLI
#define MAIN3_GLASS_BOUNDARY_HLSLI
#ifndef GLASS_ONLY_SHEETS
#define GLASS_ONLY_SHEETS 0
#endif

static const uint GLASS_PAIRED_SHELL = 8u; // RtgiSurface.flags
static const uint GLASS_PLANAR_SHEET = 16u;
static const uint GLASS_PAIRED_INSTANCE = 1u << 31; // InstanceGpuData.glassBoundarySrv

#ifndef GLASS_DIRECT_TRIANGLES
#define GLASS_DIRECT_TRIANGLES 1
#endif

// CPU checks full transmission without a transmission texture, a closed smooth
// volume and a constant tangent-space normal. Its only surface response is
// Fresnel reflection/refraction and attenuation over the distance inside the mesh.
// Retain the exact positions, normals, tangent handedness and ray spawn computation.
RtgiVertex GlassBoundaryVertex(ByteAddressBuffer triangles, uint base, uint corner)
{
    RtgiVertex v = (RtgiVertex)0;
    v.position = asfloat(triangles.Load3(base + corner * 12));
    v.normal = asfloat(triangles.Load3(base + 36 + corner * 12));
    v.tangent = asfloat(triangles.Load4(base + 72 + corner * 16));
    return v;
}

bool GlassReconstructVolume(InstanceGpuData inst, uint instID, uint primID, float2 bary, float3x4 model,
                            float3x4 inverseModel, float3 direction, uint packedNormal, out RtgiSurface surface)
{
    surface = (RtgiSurface)0;
    RtgiVertex a, b, c;
#if GLASS_DIRECT_TRIANGLES
    const uint boundarySrv = inst.glassBoundarySrv & ~GLASS_PAIRED_INSTANCE;
    if (boundarySrv)
    {
        const ByteAddressBuffer triangles = ResourceDescriptorHeap[NonUniformResourceIndex(boundarySrv)];
        const uint base = primID * 128;
        a = GlassBoundaryVertex(triangles, base, 0);
        b = GlassBoundaryVertex(triangles, base, 1);
        c = GlassBoundaryVertex(triangles, base, 2);
    }
    else
#endif
    {
        if (!RtgiLoadTriangle(inst, primID, a, b, c))
            return false;
    }
    if (!RtgiHitGeometry(a, b, c, instID, primID, inst.materialIndex, bary, model, inverseModel, direction, surface))
        return false;
    const MaterialGpuData mat = RtgiMaterials[inst.materialIndex];
    surface.albedo = RtgiInterpolate(a.color, b.color, c.color, bary) * mat.baseColorFactor.rgb;
    if (!all(isfinite(surface.albedo)))
        return false;
    surface.emission = mat.emissiveRadiance;
    if (mat.flags & 4u)
    {
        const float3 encoded = float3(uint3(packedNormal, packedNormal >> 8, packedNormal >> 16) & 255u) / 255.0;
        RtgiApplyNormal(a, b, c, bary, model, encoded, 0, surface);
    }
    RtgiOrientSurface(mat.flags, surface);
    return true;
}

bool GlassIsPlanarSheet(RtgiSurface surface, float3x3 normals)
{
    return RtgiMaterials[surface.materialIndex].thickness == 0 && surface.roughness <= .06 &&
           all(abs(normals[0] - normals[1]) < 1e-4) && all(abs(normals[0] - normals[2]) < 1e-4) &&
           abs(dot(surface.shadingNormal, surface.geometricNormal)) > .999;
}
#endif
