#ifndef GRADIENT_HEATMAP_HLSLI
#define GRADIENT_HEATMAP_HLSLI
// Display-linear colors at 0, .25, .5, .75 and 1: black, blue, cyan, yellow and red.
float3 GradientHeat(float value)
{
    float t = 4 * saturate(value);
    return saturate(float3(t - 2, min(t - 1, 4 - t), min(t, 3 - t)));
}
#endif
