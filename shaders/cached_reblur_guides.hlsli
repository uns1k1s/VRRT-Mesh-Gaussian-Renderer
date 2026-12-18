#ifndef CACHED_REBLUR_GUIDES_HLSLI
#define CACHED_REBLUR_GUIDES_HLSLI
#include "vrrt/gbuffer_normal.hlsli"

// The GGX signal already includes angular blur. Narrow the reconstruction
// lobe only where the surface is smooth enough in screen space to resolve it.
float CachedReblurGuideRoughness(float4 nr, float metallic, float3 nx, float3 ny)
{
    const float3 dx = nx - nr.xyz;
    const float3 dy = ny - nr.xyz;
    float normalStepSq = max(dot(dx, dx), dot(dy, dy));
    float alpha = max(nr.w * nr.w, .0025);
    // Fade back to the original filter over 2.5 to 4 GGX widths per pixel.
    float resolved = 1.0 - smoothstep(6.25 * alpha * alpha, 16.0 * alpha * alpha, normalStepSq);
    float polished = smoothstep(.8, .98, metallic) * (1 - smoothstep(.07, .14, nr.w));
    return nr.w * lerp(1.0, .70, polished * resolved);
}

float CachedReblurVectorGuide(Texture2D<float4> normals, uint2 p, uint2 size, float4 nr, float metallic)
{
    [branch] if (metallic <= .8 || nr.w >= .14)
        return nr.w;
    const float3 nx = normals[min(p + uint2(1, 0), size - 1)].xyz;
    const float3 ny = normals[min(p + uint2(0, 1), size - 1)].xyz;
    return CachedReblurGuideRoughness(nr, metallic, nx, ny);
}

#if VRRT_DUAL_NORMAL
float CachedReblurRasterGuide(Texture2D<float4> normals, uint2 p, uint2 size, float4 nr, float metallic)
{
    [branch] if (metallic <= .8 || nr.w >= .14)
        return nr.w;
    const float3 nx = DecodeRasterNs(normals.Load(int3(min(p + uint2(1, 0), size - 1), 0)));
    const float3 ny = DecodeRasterNs(normals.Load(int3(min(p + uint2(0, 1), size - 1), 0)));
    return CachedReblurGuideRoughness(nr, metallic, nx, ny);
}
#endif
#endif
