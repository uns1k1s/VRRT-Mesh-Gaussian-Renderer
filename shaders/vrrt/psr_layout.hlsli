#ifndef VRRT_PSR_LAYOUT_HLSLI
#define VRRT_PSR_LAYOUT_HLSLI
// Plane A.y retains the original P0 flags for fallback. Bits 8..11 hold the mirror direction bin.
static const uint PsrCandidate = 16u, PsrGuideOnly = 32u, PsrCompleted = 64u;
// Negative material alpha keeps NRD on the primary surface. Only a true miss supplies sky radiance.
static const float PsrFallback = -1.0;
static const float PsrSky = -2.0;
static const uint PsrPreviousPlane = 1u << 17;
bool PsrRasterPlane(float4 material)
{
    return RasterSurfaceType(material) == RASTER_SURFACE_MESH && material.a > .49 && material.a < .64;
}
bool PsrBlurPlane(float4 material)
{
    return PsrRasterPlane(material) && material.a > .56;
}
float3 PsrReflectPoint(float3 position, float3 plane, float3 normal)
{
    return position - 2 * dot(position - plane, normal) * normal;
}
#endif
