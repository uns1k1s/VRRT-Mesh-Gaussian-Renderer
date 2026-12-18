bool VrrtHasGradientRequest(float2 gradient)
{
    return gradient.y > 0 && gradient.x > .08;
}

uint VrrtGradientRequest(float change, uint maximum)
{
    const float scale = float(maximum - 1u);
    return min(maximum, 1u + (uint)ceil(scale * saturate(change)));
}
