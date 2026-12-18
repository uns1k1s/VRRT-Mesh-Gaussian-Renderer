#ifndef LIGHT_DATA_HLSLI
#define LIGHT_DATA_HLSLI

static const uint LIGHT_TYPE_DIRECTIONAL = 0u;
static const uint LIGHT_TYPE_POINT = 1u;
static const uint LIGHT_TYPE_SPOT = 2u;
static const uint LIGHT_TYPE_RECT_AREA = 3u;
static const uint LIGHT_FLAG_CAST_SHADOWS = 1u;
static const uint LIGHT_FLAG_TWO_SIDED = 2u;
static const uint INVALID_SHADOW_SLICE = 0xffffffffu;
static const uint INVALID_LIGHT_INDEX = 0xffffffffu;

// Mirrors src/renderer/scene/LightGpuData.h (192 bytes).
struct GpuLight
{
    float4x4 shadowViewProj;
    float3 position;
    float range;
    float3 direction;
    float intensity;
    float3 color;
    uint type;
    float3 areaU;
    float innerConeCos;
    float3 areaV;
    float outerConeCos;
    float4 shadowParams0;
    float4 shadowParams1;
    uint flags;
    uint shadowSlice;
    uint reserved0;
    uint reserved1;
};

bool LightEnabledShadow(const GpuLight light)
{
    return (light.flags & LIGHT_FLAG_CAST_SHADOWS) != 0u && light.shadowSlice != INVALID_SHADOW_SLICE;
}

float PointRangeWindow(float distanceToLight, float range)
{
    const float x = saturate(distanceToLight / max(range, 1e-6f));
    const float cutoff = saturate(1.0f - x * x * x * x);
    return cutoff * cutoff;
}

float LocalLightAttenuation(float distanceSquared, float range)
{
    // Point/spot are finite-valued within the 1 cm regularization radius.
    return PointRangeWindow(sqrt(distanceSquared), range) / max(distanceSquared, 1e-4f);
}

float SpotConeWeight(const GpuLight light, float3 fromLightToPoint)
{
    // For unit vectors |u-v|^2 / 4 = sin(theta/2)^2. Unlike 1-dot(u,v),
    // this remains accurate when a small cone's cosines both round to 1.
    const float3 delta = light.direction - fromLightToPoint;
    const float angleSquared = .25f * dot(delta, delta);
    const float inner = light.shadowParams1.y;
    const float outer = light.shadowParams1.z;
    if (inner == outer)
        return angleSquared <= outer ? 1.0f : 0.0f;
    const float x = saturate((outer - angleSquared) / (outer - inner));
    return x * x * (3.0f - 2.0f * x);
}

bool RectInConservativeRange(const GpuLight light, float3 worldPos)
{
    const float radius = sqrt(max(dot(light.areaU, light.areaU) + dot(light.areaV, light.areaV), 0.0f));
    const float3 delta = worldPos - light.position;
    const float limit = light.range + radius;
    return dot(delta, delta) <= limit * limit;
}

#endif
