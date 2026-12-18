// Sample the previous-camera confidence grid on the current receiver.
float2 ReceiverGradient(uint2 p, float4 mv, float z)
{
    if (ResetHistory || !VrrtConfidenceMode || mv.w <= 0)
        return 0;
    const float2 previous = (p + .5) / Size + (NrdMotion ? mv.xy - UnjitterMotion : -mv.xy);
    if (any(previous < 0) || any(previous >= 1))
        return 0;
    uint2 extent;
    SharedGradient.GetDimensions(extent.x, extent.y);
    const float2 cell = previous * extent - .5;
    const float predicted = NrdMotion ? z + mv.z : LinearZ(mv.z, PreviousDepthAB);
    float change = 0, support = 0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        int2 off = int2(i & 1, i >> 1), tap = int2(floor(cell)) + off;
        if (any(tap < 0) || any(tap >= int2(extent)))
            continue;
        float4 sample = SharedGradient[tap];
        const float depth = (VrrtConfidenceMode == 5 ? sample.y : sample.w) * 8;
        if (abs(depth) >= 1e5 || abs(depth - predicted) > max(.04, .05 * predicted))
            continue;
        const float2 weights = lerp(1 - frac(cell), frac(cell), float2(off));
        const float w = weights.x * weights.y;
        if (VrrtConfidenceMode == 5)
            change += w * sample.x;
        support += w;
    }
    return float2(change / max(support, 1e-6), support);
}
