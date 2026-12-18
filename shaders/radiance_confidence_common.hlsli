// Gradient data shared by the reduced-resolution path tracer and confidence filter.
#include "display_transfer.hlsli"
static const float3 ConfidenceLuma = float3(.2126, .7152, .0722);
cbuffer GradientCB : register(b0, space8)
{
    float4x4 ConfidencePreviousInverse, ConfidencePreviousView;
    float4 ConfidencePreviousEye;
    uint4 ConfidenceInfo;     // training extent, previous RNG seed, history mode (0 reset, 1 replay, 2 unchanged)
    float4 ConfidenceParams;  // exposure, tan(half FOV x/y), frustum normalization
    uint4 ConfidenceBlurInfo; // step, frame index, history count, RELAX
};
float2 EncodeConfidenceNormal(float3 n)
{
    n /= dot(abs(n), 1);
    float2 s = float2(n.x < 0 ? -1 : 1, n.y < 0 ? -1 : 1);
    return .5 + .5 * (n.z >= 0 ? n.xy : (1 - abs(n.yx)) * s);
}
float3 DecodeConfidenceNormal(float2 packed)
{
    float2 p = packed * 2 - 1;
    float3 n = float3(p, 1 - abs(p.x) - abs(p.y));
    n.xy -= saturate(-n.z) * float2(n.x < 0 ? -1 : 1, n.y < 0 ? -1 : 1);
    return normalize(n);
}

float FinalizeHistoryConfidence(float gradient, uint2 pixel)
{
    float x = saturate(UnchartedCurve(gradient).x / UnchartedCurve(11.2).x);
    float confidence = 1 - (x <= .0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - .055);
    if (ConfidenceBlurInfo.w)
        confidence *= confidence;
    uint b = ((pixel.y & 1) << 2) | ((pixel.x & 1) << 3) | ((pixel.y & 2) >> 1) | (pixel.x & 2);
    float dither = (((b + (reversebits(ConfidenceBlurInfo.y) >> 28)) & 15u) + .5) / 16;
    return saturate(confidence + (dither - .5) / max(ConfidenceBlurInfo.z, 1u));
}
