#include "common.hlsli"

Texture2D<float4> decal : register(t0);
Texture2D<float> receiverDepth : register(t1);
SamplerState linearWrap : register(s0);

struct DecalVertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

DecalVertex VSMain(float3 pos : POSITION, float2 uv : TEXCOORD0)
{
    DecalVertex output;
    output.position = mul(mvp, float4(pos, 1));
    output.uv = uv;
    return output;
}

float4 PSMain(DecalVertex input) : SV_Target0
{
    float4 p = input.position;
    float depth = receiverDepth.Load(int3(p.xy, 0));
    // depth = A + B / viewZ. The difference below works for both normal and reversed Z.
    // Fade at gaps in the mesh so a decal never paints a distant wall through a silhouette.
    float gap = (p.z - depth) / ((depth - proj._33) * p.w);
    float4 color = decal.Sample(linearWrap, input.uv) * baseColorFactor;
    clip(min(gap + 0.0001, 0.08 - gap));
    color.a *= 1 - smoothstep(0.02, 0.08, gap);
    return color;
}
