#ifndef DISPLAY_TRANSFER_HLSLI
#define DISPLAY_TRANSFER_HLSLI
// Identical mapping at both presentation sites. AcesFit is a compact filmic
// approximation, not the full ACES display transform. Krzysztof Narkowicz,
// "ACES Filmic Tone Mapping Curve" (2016), CC0 chosen; see THIRD_PARTY_NOTICES.
// Negative scene-color alpha marks the fraction covered by a visible analytic
// light panel. RGB always contains its original scene-linear radiance.
float4 RectPanelSceneColor(float3 radiance)
{
    return float4(radiance, -1.0);
}

// John Hable filmic curve with NRD-Sample's MathLib coefficients and white point.
float3 UnchartedCurve(float3 x)
{
    return ((x * (.22 * x + .03) + .002) / (x * (.22 * x + .3) + .06)) - .01 / .3;
}

float3 ApplyDisplayCurve(float3 c, uint toneMapping)
{
    if (toneMapping == 3)
        return UnchartedCurve(c) / UnchartedCurve(11.2).x;
    if (toneMapping == 2)
        return saturate((c * (2.51 * c + .03)) / (c * (2.43 * c + .59) + .14));
    return toneMapping != 0 ? c / (1.0 + c) : c;
}
float3 SceneToDisplayLinear(float4 scene, float exposure, uint toneMapping)
{
    float3 c = max(scene.rgb, 0.0) * exposure;
    float3 mapped = ApplyDisplayCurve(c, toneMapping);
    if (scene.a >= 0.0)
        return mapped;

    // Use one gain for the whole emitter so a bright pastel panel keeps its tint.
    float peak = max(c.r, max(c.g, c.b));
    float mappedPeak = saturate(max(mapped.r, max(mapped.g, mapped.b)));
    float3 panel = c * (mappedPeak / max(peak, 1e-20));
    return lerp(saturate(mapped), panel, saturate(-scene.a));
}
float3 EncodeDisplayGamma(float3 c)
{
    return pow(max(c, 0.0), 1.0 / 2.2);
}
float3 DecodeDisplayGamma(float3 c)
{
    return pow(max(c, 0.0), 2.2);
}
#endif
