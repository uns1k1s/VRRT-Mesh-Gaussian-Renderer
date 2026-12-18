#include "common.hlsli"

struct VSIn
{
    float3 pos : POSITION;
    float3 normal : NORMAL;
    float3 color : COLOR;
    float2 uv : TEXCOORD0;
    float4 tangent : TANGENT;
};

struct VSOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal : NORMAL;
    float3 color : COLOR;
    float2 uv : TEXCOORD1;
    float4 tangent : TANGENT;
    float3 localPos : TEXCOORD2; // Preserve local coordinates to reconstruct the previous world position.
};




VSOut VSMain(VSIn input)
{
    float4 world = mul(model, float4(input.pos, 1.f));
    VSOut o;
    o.pos = mul(mvp, float4(input.pos, 1.0f));
    const float3x3 basis = (float3x3)model;
    const float3x3 cofactor =
        float3x3(cross(basis[1], basis[2]), cross(basis[2], basis[0]), cross(basis[0], basis[1]));
    o.normal = mul(cofactor, input.normal) * transformSign;
    o.worldPos = world.xyz;
    o.color = input.color;
    o.uv = input.uv;
    o.tangent = float4(mul(basis, input.tangent.xyz), input.tangent.w * transformSign);
    o.localPos = input.pos;
    return o;
}
