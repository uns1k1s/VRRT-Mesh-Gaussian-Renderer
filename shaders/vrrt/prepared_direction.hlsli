#ifndef VRRT_PREPARED_DIRECTION_HLSLI
#define VRRT_PREPARED_DIRECTION_HLSLI

#include "gbuffer_normal.hlsli"

// Both UNORM coordinates reserve code zero, leaving room for two task states.
static const uint VRRT_DIRECTION_UNPREPARED = 0u;
static const uint VRRT_DIRECTION_INVALID = 1u;

// The indirect ray keeps the same radius as the primary NEE cone.
struct VrrtPreparedRay
{
    float3 origin;
    float2 primaryCone;
    float indirectSpread;
};

uint EncodeVrrtDirection(float3 direction)
{
    const uint2 q = uint2(round(EncodeRasterOct(direction) * 65535.0));
    return q.x | (q.y << 16);
}

float3 DecodeVrrtDirection(uint packed)
{
    return DecodeRasterOct(float2(packed & 65535u, packed >> 16) / 65535.0);
}

#endif
