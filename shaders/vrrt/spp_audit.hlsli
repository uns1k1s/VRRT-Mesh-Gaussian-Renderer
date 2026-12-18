Texture2D<uint> Request : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> Motion : register(t2);
Texture2D<float4> SharedGradient : register(t3);
RWStructuredBuffer<uint4> Receipts : register(u21);

#include "shared_gradient.hlsli"
#include "gradient_request.hlsli"

[numthreads(8, 8, 1)]
void CSMain(uint2 p : SV_DispatchThreadID)
{
    if (any(p >= Size))
        return;
    const uint packed = Request[p], bucket = packed & 255u;
    const bool eligible = bucket != 255u;
    const float2 gradient = eligible ? ReceiverGradient(p, Motion[p], LinearZ(Depth[p], DepthAB)) : 0;
    uint reason = 0;
    if (eligible)
    {
        if (ResetHistory)
            reason = 1;
        else if (!(packed & 4096u))
            reason = 2;
        else if (VrrtHasGradientRequest(gradient))
            reason = 3;
        else if (!ReplayComparable)
            reason = 4;
        else if (gradient.y <= 0)
            reason = 5;
        else
            reason = bucket == 64u ? 6 : 8;
    }
    Receipts[p.y * Size.x + p.x] = uint4(packed, asuint(gradient.x), asuint(gradient.y), reason);
}
