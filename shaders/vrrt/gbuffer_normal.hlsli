#ifndef VRRT_GBUFFER_NORMAL_HLSLI
#define VRRT_GBUFFER_NORMAL_HLSLI
#ifndef VRRT_DUAL_NORMAL
#define VRRT_DUAL_NORMAL 0
#endif
static const uint RASTER_SURFACE_BACKGROUND = 0u;
static const uint RASTER_SURFACE_MESH = 1u;
static const uint RASTER_SURFACE_GAUSSIAN = 2u;
static const uint RASTER_SURFACE_RECT = 3u;
float RasterTypeUnorm(uint type)
{
    return float(type) / 255.0;
}
uint RasterSurfaceType(float4 material)
{
    return uint(round(saturate(material.r) * 255.0));
}

float2 RasterOctSign(float2 v)
{
    return float2(v.x >= 0 ? 1 : -1, v.y >= 0 ? 1 : -1);
}
float2 EncodeRasterOct(float3 n)
{
    float scale = abs(n.x) + abs(n.y) + abs(n.z);
    if (!(scale > 0) || !all(isfinite(n)))
        return 0;
    n /= scale;
    float2 oct = n.z >= 0 ? n.xy : (1.0 - abs(n.yx)) * RasterOctSign(n.xy);
    // Reserve both coordinate zero codes. The RTV stores exactly these UNORM16 values.
    float2 q = round(saturate(oct * .5 + .5) * 65534.0) + 1.0;
    return q / 65535.0;
}
float3 DecodeRasterOct(float2 encoded)
{
    float2 q = round(encoded * 65535.0);
    if (any(q < 1.0))
        return 0;
    float2 oct = (q - 1.0) * (2.0 / 65534.0) - 1.0;
    float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    n.xy += RasterOctSign(n.xy) * -saturate(-n.z);
    return n * rsqrt(dot(n, n));
}
float4 EncodeRasterNormals(float3 ns, float3 ng)
{
#if VRRT_DUAL_NORMAL
    return float4(EncodeRasterOct(ns), EncodeRasterOct(ng));
#else
    return float4(ns, 0);
#endif
}
float3 DecodeRasterNs(float4 encoded)
{
#if VRRT_DUAL_NORMAL
    return DecodeRasterOct(encoded.xy);
#else
    return encoded.xyz;
#endif
}
float3 DecodeRasterNg(float4 encoded)
{
#if VRRT_DUAL_NORMAL
    return DecodeRasterOct(encoded.zw);
#else
    return encoded.xyz;
#endif
}
bool RasterIsRect(float4 normal, float4 material)
{
#if VRRT_DUAL_NORMAL
    return RasterSurfaceType(material) == RASTER_SURFACE_RECT;
#else
    return normal.w > .5;
#endif
}
#endif
