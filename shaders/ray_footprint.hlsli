#ifndef RAY_FOOTPRINT_HLSLI
#define RAY_FOOTPRINT_HLSLI
#include "camera_depth.hlsli"
#include "vrrt/lod_contract.hlsli"

#if defined(RTGI_CACHE_CURVATURE) && VRRT_GBUFFER_PRIMARY
float CachedPixelWorldSize(float3 position);
#endif

#if RTGI_LEGACY_FOOTPRINT

// Locally planar one-pixel ray differentials. No extra rays or screen-space ddx in compute shaders.
struct SurfaceFootprint
{
    float3 dx;
    float3 dy;
};
struct RayFootprint
{
    float3 originDx;
    float3 originDy;
    float3 directionDx;
    float3 directionDy;
#if RTGI_MATERIAL_CONES
    float2 cone; // accumulated mip level at the origin, tangent of the angular radius
    bool useCone;
#endif
};

#if RTGI_MATERIAL_CONES
float CachedPixelWorldSize(float3 position);
// NVIDIA NRD-Sample, GetConeAngleFromRoughness and CastRay. Mips are expressed
// relative to a 2048-wide texture so one cone can be used for the whole material.
void SetMaterialRayCone(inout RayFootprint footprint, float originMip, float roughness)
{
    footprint.cone = float2(originMip, max(RtgiSampling.w, roughness * roughness * 0.05));
    // A bounce always has a cone. Knowing the sampling mode at the call site
    // lets DXC discard unused ray differentials before traversing the BVH.
    footprint.useCone = true;
}

float MaterialHitMip(float2 cone, float distance, float normalCosine, float twiceArea, float2 uvEdge1,
                     float2 uvEdge2)
{
    float uvArea = abs(uvEdge1.x * uvEdge2.y - uvEdge1.y * uvEdge2.x);
    float uvRadius = distance * cone.y * sqrt(uvArea / max(twiceArea, 1e-20)) / max(abs(normalCosine), 1e-6);
    return cone.x + max(0, log2(max(uvRadius, 1e-20)) + 11.0);
}

#endif

float3 PixelSurfaceOffset(float2 uv, float3 P, float3 N, float3 eye, float4x4 invVP)
{
    const float4 h = mul(invVP, float4(uv * float2(2, -2) + float2(-1, 1), CameraFarDeviceZ, 1));
    const float3 D = h.xyz - eye * h.w;
    const float denominator = dot(N, D);
    if (abs(denominator) < 1e-12f)
        return 0;
    const float3 offset = eye + D * (dot(N, P - eye) / denominator) - P;
    return all(isfinite(offset)) ? offset : float3(0, 0, 0);
}
SurfaceFootprint CameraSurfaceFootprint(float2 uv, float2 size, float3 P, float3 N, float3 eye, float4x4 invVP)
{
    SurfaceFootprint f;
    f.dx = PixelSurfaceOffset(uv + float2(1.f / size.x, 0), P, N, eye, invVP);
    f.dy = PixelSurfaceOffset(uv + float2(0, 1.f / size.y), P, N, eye, invVP);
    return f;
}
RayFootprint ParallelFootprint(SurfaceFootprint f)
{
    RayFootprint r = (RayFootprint)0;
    r.originDx = f.dx;
    r.originDy = f.dy;
    r.directionDx = r.directionDy = 0;
    return r;
}
RayFootprint ReflectionFootprint(SurfaceFootprint f, float3 P, float3 eye, float3 H, float3 direction)
{
    RayFootprint r = ParallelFootprint(f);
    // Hold this sample's microfacet normal fixed. This propagates a pixel footprint, not the
    // stochastic variation of independently sampled neighboring GGX rays (which would overblur).
    r.directionDx = reflect(normalize(P + f.dx - eye), H) - direction;
    r.directionDy = reflect(normalize(P + f.dy - eye), H) - direction;
    return r;
}
float3 NeighborHitOffset(float3 origin, float3 direction, float hitT, float3 dO, float3 dD, float3 p0,
                         float3 normal)
{
    const float3 D = direction + dD;
    const float denominator = dot(normal, D);
    if (abs(denominator) < 1e-12f)
        return 0;
    const float t = dot(normal, p0 - origin - dO) / denominator;
    const float3 delta = dO + t * D - hitT * direction;
    return t >= 0 && all(isfinite(delta)) ? delta : float3(0, 0, 0);
}
void TriangleUvGradients(float3 p0, float3 p1, float3 p2, float2 uv0, float2 uv1, float2 uv2, float3 origin,
                         float3 direction, float hitT, RayFootprint ray, out float2 dx, out float2 dy,
                         out float3 px, out float3 py)
{
    const float3 e1 = p1 - p0, e2 = p2 - p0;
    const float3 n = cross(e1, e2);
    const float det = dot(n, n);
    dx = dy = 0;
    px = py = 0;
    if (det <= 1e-20f)
        return; // No invertible geometric-to-UV map.
    const float3 dual1 = cross(e2, n) / det, dual2 = cross(n, e1) / det;
    px = NeighborHitOffset(origin, direction, hitT, ray.originDx, ray.directionDx, p0, n);
    py = NeighborHitOffset(origin, direction, hitT, ray.originDy, ray.directionDy, p0, n);
    const float2 t1 = uv1 - uv0, t2 = uv2 - uv0;
    dx = dot(px, dual1) * t1 + dot(px, dual2) * t2;
    dy = dot(py, dual1) * t1 + dot(py, dual2) * t2;
}
void TriangleUvGradients(float3 p0, float3 p1, float3 p2, float2 uv0, float2 uv1, float2 uv2, float3 origin,
                         float3 direction, float hitT, RayFootprint ray, out float2 dx, out float2 dy)
{
    float3 px, py;
    TriangleUvGradients(p0, p1, p2, uv0, uv1, uv2, origin, direction, hitT, ray, dx, dy, px, py);
}
#elif RTGI_SIMPLE_CONE

#include "ray_cone.hlsli"

float MaterialHitMip(float2 cone, float distance, float normalCosine, float twiceArea, float2 uvEdge1,
                     float2 uvEdge2)
{
    const float uvArea = abs(uvEdge1.x * uvEdge2.y - uvEdge1.y * uvEdge2.x);
    const float radius = cone.x + max(distance, 0) * cone.y;
    const float uvRadius = radius * sqrt(uvArea / max(twiceArea, 1e-20)) / max(abs(normalCosine), 1e-6);
    return log2(max(uvRadius, 1e-20)) + 11.0;
}
#endif // RTGI_LEGACY_FOOTPRINT / RTGI_SIMPLE_CONE

#if RTGI_SIMPLE_CONE || (RTGI_LEGACY_FOOTPRINT && RTGI_MATERIAL_CONES)
float MaterialMipCount(Texture2D<float4> texture, uint materialFlags, uint textureSlot)
{
    const uint encoded = (materialFlags >> (8 + 4 * textureSlot)) & 15u;
    if (encoded != 0)
        return float(encoded) - 1;
    uint width, height;
    texture.GetDimensions(width, height);
    return log2(float(max(width, height)));
}

float4 SampleMaterialCone(Texture2D<float4> texture, float2 uv, float mip, uint materialFlags, uint textureSlot)
{
    const float count = MaterialMipCount(texture, materialFlags, textureSlot);
    return texture.SampleLevel(RtgiSampler, uv, clamp(mip + count - 11.0, 0, max(count - 1.0, 0)));
}

// Preserve cutout coverage and small emitters by excluding the coarsest levels.
float4 SampleCoverageCone(Texture2D<float4> texture, float2 uv, float mip, uint materialFlags, uint textureSlot)
{
    const float count = MaterialMipCount(texture, materialFlags, textureSlot);
    return texture.SampleLevel(RtgiSampler, uv, clamp(mip + count - 11.0, 0, max(count - 7.0, 0)));
}
#endif
#endif
