// Map linear HDR to the display back buffer. Keep this shader independent of runtime include paths.

Texture2D<float4> sceneColorHDR : register(t0);
#include "display_transfer.hlsli"
#ifndef OUTPUT_TONEMAPPING
#define OUTPUT_TONEMAPPING 1
#endif
cbuffer OutputParameters : register(b0)
{
    float OutputExposure;
    uint OutputCurve;
};

struct VSOut
{
    float4 pos : SV_Position;
};

VSOut VSFullscreen(uint vid : SV_VertexID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2); // (0,0) / (2,0) / (0,2)
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float4 PSMain(float4 pos : SV_Position) : SV_Target
{
    float4 hdr = sceneColorHDR.Load(int3(int2(pos.xy), 0));

    float3 displayLinear = SceneToDisplayLinear(hdr, OutputExposure, OUTPUT_TONEMAPPING != 0 ? OutputCurve : 0);
    float3 c = EncodeDisplayGamma(displayLinear);
    if (OutputCurve == 3)
    {
        displayLinear = saturate(displayLinear);
        c = lerp(12.92 * displayLinear, 1.055 * pow(displayLinear, .41666) - .055, step(.0031308, displayLinear));
    }

    return float4(c, 1.0f);
}
