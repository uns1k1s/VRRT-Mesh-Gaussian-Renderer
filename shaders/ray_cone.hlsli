#ifndef RTGI_RAY_CONE_HLSLI
#define RTGI_RAY_CONE_HLSLI

// B carries only a world-space radius and its growth per metre of travel.
// The slope is tan(angular half-width); it is independent of a triangle plane.
struct SurfaceFootprint
{
    float2 cone;
};
struct RayFootprint
{
    float2 cone;
};

float CameraConeSpread(float2 size, float4x4 invVP)
{
    // Inverse perspective x/y columns contain the rotated view-plane axes.
    // This uses one pixel's half extent, with no neighboring ray/plane solve.
    const float3 x = float3(invVP[0][0], invVP[1][0], invVP[2][0]);
    const float3 y = float3(invVP[0][1], invVP[1][1], invVP[2][1]);
    return max(length(x) / max(size.x, 1), length(y) / max(size.y, 1));
}
RayFootprint CameraRayCone(float2 size, float4x4 invVP)
{
    RayFootprint r;
    r.cone = float2(0, CameraConeSpread(size, invVP));
    return r;
}
SurfaceFootprint AdvanceMaterialRayCone(RayFootprint ray, float distance)
{
    SurfaceFootprint f;
    f.cone = float2(ray.cone.x + max(distance, 0) * ray.cone.y, ray.cone.y);
    return f;
}
SurfaceFootprint CameraSurfaceFootprint(float2 uv, float2 size, float3 P, float3 N, float3 eye, float4x4 invVP)
{
    return AdvanceMaterialRayCone(CameraRayCone(size, invVP), length(P - eye));
}
RayFootprint ParallelFootprint(SurfaceFootprint f)
{
    RayFootprint r;
    r.cone = f.cone;
    return r;
}
void SetMaterialRayCone(inout RayFootprint ray, float roughness)
{
    // Retain the old roughness widening scale, without an accumulated mip.
    ray.cone.y = max(ray.cone.y, roughness * roughness * 0.05);
}
#endif
