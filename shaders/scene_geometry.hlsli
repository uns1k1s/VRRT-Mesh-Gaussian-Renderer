#ifndef SCENE_GEOMETRY_HLSLI
#define SCENE_GEOMETRY_HLSLI

// Mirrors ScenePreparation.h. These structures are shared by all DXR paths.
struct InstanceGpuData
{
    uint vbSrv, ibSrv, vertexCount, indexCount, materialIndex, vertexStride, alphaTriangleSrv, glassBoundarySrv;
};
struct MaterialGpuData
{
    float4 baseColorFactor;
    float metallic, roughness;
    uint flags, alphaMode, baseColorSrv, mrSrv, normalSrv;
    float alphaCutoff;
    float3 emissiveRadiance;
    uint emissiveSrv;
    float transmission, ior, thickness;
    uint volumePriority;
    float3 absorption;
    uint transmissionSrv;
};
#endif
