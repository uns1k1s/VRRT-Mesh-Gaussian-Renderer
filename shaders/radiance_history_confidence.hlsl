// © 2024 NVIDIA Corporation
// Adapted from NRD-Sample/Shaders/ConfidenceBlur.cs.hlsl for Main3's +Z camera.
#include "radiance_confidence_common.hlsli"
#include "gradient_heatmap.hlsli"
Texture2D<float4> Source : register(t0, space8);
Texture2D<float4> StoredGuides : register(t1, space8);
RWTexture2D<float4> Destination : register(u0, space8);
RWTexture2D<float2> SamplingGradient : register(u1, space8);

float3 ViewPosition(int2 pixel, float depth)
{
    float2 uv = (pixel + .5) / ConfidenceInfo.xy;
    return float3((uv * float2(2, -2) + float2(-1, 1)) * ConfidenceParams.yz, 1) * depth;
}
struct ConfidencePlane
{
    float3 normal;
    float center;
    float invDistance;
};

ConfidencePlane MakePlane(int2 pixel, float4 reference)
{
    float z = reference.w * 8;
    ConfidencePlane plane;
    plane.normal = DecodeConfidenceNormal(reference.yz);
    plane.center = dot(plane.normal, ViewPosition(pixel, z));
    plane.invDistance = rcp(max(1e-6, .02 * ConfidenceParams.w * abs(z)));
    return plane;
}

float TapWeight(ConfidencePlane plane, int2 tap, float4 neighbor, int distanceSq)
{
    float distance = abs(dot(plane.normal, ViewPosition(tap, neighbor.w * 8)) - plane.center) * plane.invDistance;
    float cosine = saturate(dot(plane.normal, DecodeConfidenceNormal(neighbor.yz)));
    return exp(-.5 * distanceSq) * smoothstep(1, 0, distance) * cosine * cosine;
}

float AbsoluteGradient(uint2 p, float4 center)
{
    ConfidencePlane plane = MakePlane(p, center);
    float gradient = center.x, sum = 1;
    [unroll] for (int i = -2; i <= 2; ++i)[unroll] for (int j = -2; j <= 2; ++j)
    {
        if (!i && !j)
            continue;
        int2 tap = int2(p) + int2(i, j) * int(ConfidenceBlurInfo.x);
        float4 neighbor = Source[clamp(tap, 0, int2(ConfidenceInfo.xy) - 1)];
        float weight = TapWeight(plane, tap, neighbor, i * i + j * j);
        gradient += neighbor.x * weight;
        sum += weight;
    }
    return gradient / sum;
}

[numthreads(16, 16, 1)]
void CSBlur(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= ConfidenceInfo.xy))
        return;
    float4 center = Source[p];
    bool last = ConfidenceBlurInfo.x == 5;
    if (abs(center.w * 8) > 1e5)
    {
        Destination[p] = float4(last ? 1 : 0, center.yzw);
        return;
    }
    float gradient = AbsoluteGradient(p, center);
    Destination[p] = float4(last ? FinalizeHistoryConfidence(gradient, p) : saturate(gradient), center.yzw);
}

// Final step only. NRD consumes R while inspection needs the pre-map scalar in G.
[numthreads(16, 16, 1)]
void CSBlurForInspection(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= ConfidenceInfo.xy))
        return;
    float4 center = Source[p];
    if (abs(center.w * 8) > 1e5)
    {
        Destination[p] = float4(1, 0, center.zw);
        return;
    }
    float gradient = AbsoluteGradient(p, center);
    Destination[p] = float4(FinalizeHistoryConfidence(gradient, p), gradient, center.zw);
}

// First step only. G holds the relative measurement here, so recover the normal from StoredGuides.
[numthreads(16, 16, 1)]
void CSBlurRelativeForSampling(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= ConfidenceInfo.xy))
        return;
    float4 center = Source[p];
    float peak = center.y, localSum = center.y;
    center.y = StoredGuides[p].y;
    if (abs(center.w * 8) > 1e5)
    {
        SamplingGradient[p] = float2(0, center.w);
        Destination[p] = float4(0, center.yzw);
        return;
    }
    ConfidencePlane plane = MakePlane(p, center);
    float gradient = center.x, sum = 1;
    [unroll] for (int i = -2; i <= 2; ++i)[unroll] for (int j = -2; j <= 2; ++j)
    {
        if (!i && !j)
            continue;
        int2 tap = int2(p) + int2(i, j);
        int2 address = clamp(tap, 0, int2(ConfidenceInfo.xy) - 1);
        float4 neighbor = Source[address];
        float localTap = neighbor.y;
        neighbor.y = StoredGuides[address].y;
        float weight = TapWeight(plane, tap, neighbor, i * i + j * j);
        peak = max(peak, localTap * weight);
        localSum += localTap * weight;
        gradient += neighbor.x * weight;
        sum += weight;
    }
    // Boost a G0 peak only with support from other taps or strong absolute change.
    float evidence = max(localSum - peak, gradient);
    float boost = smoothstep(.02, .08, evidence);
    SamplingGradient[p] = float2(max(localSum / sum, peak * .5 * boost), center.w);
    Destination[p] = float4(saturate(gradient / sum), center.yzw);
}

[numthreads(16, 16, 1)]
void CSInspect(uint2 p : SV_DispatchThreadID)
{
    uint2 size;
    Destination.GetDimensions(size.x, size.y);
    if (any(p >= size))
        return;
    // The measurement grid is aligned up to 16 cells. TrainingStart samples (cell+jitter)/gridSize.
    uint2 cell = uint2((p + .5) * ConfidenceInfo.xy / size);
    float2 data = Source[cell].xy;
    // Inspect mode 4 reads the raw VRRT relative gradient in G before the blur.
    // Mode 2 reads the filtered absolute gradient in G after the blur.
    uint view = ConfidenceBlurInfo.x;
    float3 color;
    if (view == 3)
        color = data.xxx; // actual NRD input, including dither
    else if (ConfidenceInfo.w == 0)
        color = .012; // reset, no comparable previous frame
    else if (ConfidenceInfo.w == 2)
        color = 0; // cached, known zero difference
    else
        color = GradientHeat(view == 1 ? data.x : data.y);
    Destination[p] = float4(color, 1);
}
