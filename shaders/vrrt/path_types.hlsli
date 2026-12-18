#ifndef VRRT_PATH_TYPES_HLSLI
#define VRRT_PATH_TYPES_HLSLI

// These values have separate consumers. Traversal only needs the biased origin
// and cone. Shading uses the physical position and the two oriented normals.
struct VrrtRayAnchor
{
    float3 position;
    float3 spawnPoint;
    float originError;
    bool rasterMesh;
};

struct VrrtShadingFrame
{
    float3 shadingNormal;
    float3 geometricNormal;
    float3 view;
};

struct VrrtLobeMaterial
{
    float3 albedo;
    float roughness;
    float metallic;
};

float3 VrrtOffsetTriangle(float3 spawn, float error, float3 normal)
{
#if VRRT_PUBLISH_RAY_INPUTS
    // The final operation is an explicit mad. Marking this entire expression
    // precise would also constrain direction and PDF arithmetic.
    float3 origin = mad(error, normal, spawn);
#else
    precise float3 origin = mad(error, normal, spawn);
#endif
    return origin;
}

float3 VrrtOffsetRay(VrrtRayAnchor anchor, float3 normal, float normalCosine)
{
    if (!anchor.rasterMesh)
        return VrrtOffsetTriangle(anchor.spawnPoint, anchor.originError, normal);
    const float minimum = 1.0e-4f;
    const float bias = lerp(max(minimum, anchor.originError), minimum, saturate(normalCosine));
    return VrrtOffsetTriangle(anchor.spawnPoint, bias, normal);
}

float3 VrrtOffsetRayDirection(VrrtRayAnchor anchor, float3 normal, float3 direction)
{
    return VrrtOffsetRay(anchor, normal, dot(normal, direction));
}

#endif
