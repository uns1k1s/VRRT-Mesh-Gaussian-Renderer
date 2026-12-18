#include "common.hlsli"
#include "camera_depth.hlsli"

// Share the VS and PS signature to keep SV_Position and TEXCOORD0 registers aligned.
struct SkyVSOut
{
    float4 pos : SV_Position;
    float3 dir : TEXCOORD0;
};

SkyVSOut VSMain(uint id : SV_VertexID)
{
    float2 uv = float2((id << 1) & 2, id & 2);
    float4 pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, CameraFarDeviceZ, 1.0f);

    float4 wp = mul(invViewProj, pos);
    SkyVSOut o;
    o.pos = pos;
    o.dir = wp.xyz / wp.w - cameraPos.xyz;
    return o;
}
