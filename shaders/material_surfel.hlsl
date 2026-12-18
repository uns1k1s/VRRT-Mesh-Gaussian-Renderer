// Resolve accumulated MaterialRefGS samples into the primary G-buffer.
#include "vrrt/gbuffer_normal.hlsli"
#include "vrrt/raster_identity.hlsli"
#include "camera_depth.hlsli"

cbuffer Camera : register(b0)
{
    float4x4 inverseViewProjection, viewProjection, previousViewProjection;
    float4 eye;
    uint2 extent;
    uint tileColumns;
    uint objectId;
    float2 motionJitterUv;
};
struct GBufferOut
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 material : SV_Target2;
    float4 motion : SV_Target3;
    uint objectIdentity : SV_Target4;
#if VRRT_GBUFFER_PRIMARY
    float4 emission : SV_Target5;
#else
    uint4 surface : SV_Target5;
    float4 emission : SV_Target6;
#endif
    float depth : SV_Depth;
};
Texture2D<float4> cachedBaseRough : register(t0, space1);
Texture2D<float4> cachedNormalMetal : register(t1, space1);
Texture2D<uint2> cachedDepthCoverage : register(t2, space1);
Texture2D<uint> cachedOwner : register(t3, space1);

GBufferOut PSMain(float4 pos : SV_Position)
{
    const uint2 pixel = uint2(pos.xy);
    const uint2 packed = cachedDepthCoverage[pixel];
    if (packed.y == 0)
        discard;
    const float2 zc = float2(asfloat(packed.x), f16tof32(packed.y & 0xffff));
    const float2 uv = pos.xy / extent;
    const float4 farPoint =
        mul(inverseViewProjection, float4(uv * float2(2, -2) + float2(-1, 1), CameraFarDeviceZ, 1));
    const float3 world = eye.xyz + (farPoint.xyz - eye.xyz * farPoint.w) * zc.x;
    const float4 clip = mul(viewProjection, float4(world, 1)), prev = mul(previousViewProjection, float4(world, 1));
    GBufferOut o;
    o.depth = clip.z / clip.w;
#if VRRT_REVERSED_Z
    if (o.depth < 0 || o.depth > 1)
        discard;
#else
    if (o.depth < 0 || o.depth >= 1)
        discard;
#endif
    const float4 baseRough = cachedBaseRough[pixel], normalMetal = cachedNormalMetal[pixel];
    o.albedo = float4(baseRough.rgb, zc.y);
#if VRRT_DUAL_NORMAL
    // Accumulation remains in vector space; Gaussian proxy consumes only Ns.
    o.normal = EncodeRasterNormals(normalMetal.xyz, 0);
    o.material = float4(RasterTypeUnorm(RASTER_SURFACE_GAUSSIAN), baseRough.w, normalMetal.w, 1);
#else
    o.normal = float4(normalMetal.xyz, 0);
    o.material = float4(0, baseRough.w, normalMetal.w, 1);
#endif
#if SURFEL_NRD_MOTION
    const float2 previousUv = prev.xy / prev.w * float2(.5, -.5) + .5;
    const float3 mv = float3(previousUv - uv + motionJitterUv, prev.w - clip.w);
    o.motion = prev.w > 1e-6 && all(isfinite(mv)) ? float4(mv, 1) : 0;
#else
    o.motion = prev.w > 0 ? float4(uv - (prev.xy / prev.w * float2(.5, -.5) + .5), prev.z / prev.w, 1) : 0;
#endif
    uint owner = cachedOwner[pixel];
#if VRRT_GBUFFER_PRIMARY
    o.objectIdentity = (packed.y & 0xffff0000u) | (owner ? owner : RasterUnownedGaussian);
#else
    o.objectIdentity = owner ? owner : objectId;
    o.surface = uint4(0xffffffffu, o.objectIdentity, packed.y >> 16, 0);
#endif
    o.emission = 0;
    return o;
}
