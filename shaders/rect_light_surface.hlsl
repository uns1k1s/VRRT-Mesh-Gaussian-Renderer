#include "common.hlsli"
#include "light_data.hlsli"
#include "display_transfer.hlsli"
#include "vrrt/gbuffer_normal.hlsli"

StructuredBuffer<GpuLight> lights : register(t7);

struct Vertex
{
    float4 position : SV_Position;
    nointerpolation float3 radiance : COLOR;
};

Vertex VSMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    static const float2 corners[6] = {float2(-1, -1), float2(1, -1), float2(1, 1),
                                      float2(-1, -1), float2(1, 1),  float2(-1, 1)};
    GpuLight light = lights[instance];
    Vertex result;
    result.radiance = min(light.color * light.intensity, 65504.f);
    result.position = float4(0, 0, -1, 1);
    if (light.type == LIGHT_TYPE_RECT_AREA && any(result.radiance > 0) &&
        ((light.flags & LIGHT_FLAG_TWO_SIDED) || dot(light.direction, cameraPos.xyz - light.position) > 0))
    {
        float3 p = light.position + corners[vertex].x * light.areaU + corners[vertex].y * light.areaV;
        result.position = mul(viewProj, float4(p, 1));
    }
    return result;
}

struct Surface
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 material : SV_Target2;
    float4 motion : SV_Target3;
    uint objectId : SV_Target4;
#if VRRT_GBUFFER_PRIMARY
    float4 emission : SV_Target5;
#else
    uint4 surfaceIdentity : SV_Target5;
    float4 emission : SV_Target6;
#endif
};

Surface PSMain(Vertex input)
{
    Surface s = (Surface)0;
    // Primary emission only. Zero surface identity excludes the panel from DI history.
#if VRRT_DUAL_NORMAL
    s.material.r = RasterTypeUnorm(RASTER_SURFACE_RECT);
#else
    s.normal.w = 1;
#endif
    s.emission = float4(input.radiance, 0);
    return s;
}

float4 PSColor(Vertex input) : SV_Target
{
    return RectPanelSceneColor(input.radiance);
}
