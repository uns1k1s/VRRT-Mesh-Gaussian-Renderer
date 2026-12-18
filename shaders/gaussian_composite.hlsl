// Gaussian RGB stores accumulated color C and alpha stores transmittance T.
// Compose C + T * background in the selected color space. The default uses the
// mapped mesh color. Linear HDR defers the display transform until final output.

Texture2D<float4> sceneColorHDR : register(t0);
Texture2D<float4> gaussianTex : register(t1);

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

#include "display_transfer.hlsli"
cbuffer GaussianCompositeSettings : register(b0)
{
    uint DisplayReferred;
    uint ToneMapping;
    float Exposure;
    float MeshExposure;
    uint SplatHistory;
};
float4 PSMain(float4 pos : SV_Position) : SV_Target
{
    float4 g = gaussianTex.Load(int3(int2(pos.xy), 0));
    float4 scene = sceneColorHDR.Load(int3(int2(pos.xy), 0));

    if (DisplayReferred != 0)
    {
        // Standard 3DGS SH and its C/T accumulation are trained in image RGB.
        // Preserve that trained blend, including the background in the same domain.
        // The authored ACES scale applies only to the scene-linear background.
        float viewZ = 1.0;
        if (SplatHistory)
        {
            viewZ = f16tof32(asuint(g.a) >> 16);
            g.a = f16tof32(asuint(g.a) & 0xffffu);
        }
        float3 background = EncodeDisplayGamma(SceneToDisplayLinear(scene, MeshExposure, ToneMapping));
        float3 image = g.rgb * pow(max(Exposure, 0.0), 1.0 / 2.2) + g.a * background;
        // Same final LDR clipping as the native image renderer/backbuffer. Do it
        // before the FP16 intermediate so an over-range SH value cannot overflow.
        return float4(DecodeDisplayGamma(saturate(image)), viewZ); // DisplayLinear, not scene radiance.
    }
    float panelCoverage = saturate(-scene.a) * saturate(g.a);
    return float4(g.rgb + g.a * scene.rgb, panelCoverage > 0 ? -panelCoverage : 1.0);
}
