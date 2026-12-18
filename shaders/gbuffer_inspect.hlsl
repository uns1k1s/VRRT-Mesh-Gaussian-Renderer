// Visualize raster guides when no denoiser is running, using the same ranges as NRD's debug output.
#include "camera_depth.hlsli"
#include "vrrt/gbuffer_normal.hlsli"
Texture2D<float4> Source : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float4> Output : register(u0);
cbuffer Inspection : register(b0)
{
    uint2 Size;
    uint Channel, NrdMotion;
    float2 JitterDeltaUv, DepthProjection;
};
[numthreads(8, 8, 1)]
void main(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= Size))
        return;
    float3 color = 0;
    float depth = Depth[p];
    if (CameraDepthHasSurface(depth))
    {
        float4 data = Source[p];
#if VRRT_DUAL_NORMAL
        if (Channel == 0)
        {
            float3 n = DecodeRasterNs(data);
            color = n * rsqrt(max(dot(n, n), 1e-12)) * .5 + .5;
        }
#else
        if (Channel == 0)
            color = data.xyz * rsqrt(max(dot(data.xyz, data.xyz), 1e-12)) * .5 + .5;
#endif
        else if (Channel == 1)
            color = data.ggg;
        else if (Channel == 2)
        {
            float z = DepthProjection.y / (depth - DepthProjection.x);
            color = z / (1 + z);
        }
        else
        {
            float2 motion = NrdMotion ? data.xy : -data.xy + JitterDeltaUv;
            color = float3((data.w > 0 ? motion : 0) * 10 + .5, data.w > 0);
        }
    }
    Output[p] = float4(color, 1);
}
