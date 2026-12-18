#include "common.hlsli"
static const float PI = 3.14159265f;

Texture2D baseColorTex : register(t0);
Texture2D mrTex : register(t1);
Texture2D shadowMap : register(t5);
Texture2D envMap : register(t6);
Texture2D skySunRows : register(t7);
cbuffer SkyDisplay : register(b2)
{
    float4 skyRowsUV;
    float sunTurn;
    float3 skyScale;
    float elevationDelta;
    float3 sunScale;
    float4 inverseX, inverseY, inverseZ;
}
SamplerState samp0 : register(s0); //WRAP
SamplerState samp1 : register(s1); //BORDER

float2 EnvUV(float3 dir)
{
    return float2(atan2(dir.z, dir.x) / (2.0f * PI) + 0.5f, acos(clamp(dir.y, -1.0f, 1.0f)) / PI);
}

float3 SampleEnv(float3 dir)
{
    float2 uv = EnvUV(dir);
    float3 sky = envMap.SampleLevel(samp0, uv, 0).rgb * skyScale;
    if (skyRowsUV.z <= 0)
        return sky;
    float2 source = float2(uv.x - sunTurn, uv.y);
    if (elevationDelta != 0)
        source = EnvUV(dir.x * inverseX.xyz + dir.y * inverseY.xyz + dir.z * inverseZ.xyz);
    if (source.y >= skyRowsUV.x && source.y <= skyRowsUV.y)
    {
        float3 original = skySunRows.SampleLevel(samp0, float2(source.x, source.y * skyRowsUV.z + skyRowsUV.w), 0).rgb;
        if (sunTurn == 0 && elevationDelta == 0 && all(sunScale == skyScale))
            return original * skyScale;
        // Move only the energy removed by sun extraction, leaving clouds and horizon stationary.
        return sky + sunScale * max(0, original - envMap.SampleLevel(samp0, source, 0).rgb);
    }
    return sky;
}

struct SkyVSOut
{
    float4 pos : SV_Position;
    float3 dir : TEXCOORD0;
};

float4 PSMain(SkyVSOut input) : SV_Target
{
    float3 c = SampleEnv(normalize(input.dir));
    return float4(min(c, 65504.f), 1.0f); // Keep the FP16 scene target finite before tone mapping.
}
