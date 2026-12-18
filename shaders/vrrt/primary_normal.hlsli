#ifndef PACKED_PRIMARY_NORMAL_HLSLI
#define PACKED_PRIMARY_NORMAL_HLSLI
// Called only by the primary raster loader. Ng retains all geometric duties.
// The correction is local to primary shading. GBuffer and NRD keep the raster normals.
float3 PrimaryEffectiveNormal(float3 ns, float3 ng, float3 view)
{
    const float a = dot(ns, view), b = dot(ng, view);
    if (!(a <= 0 && b > 0) || !isfinite(a) || !isfinite(b))
        return ns;
    const float delta = min(.01f, .5f * b);
    const float denominator = b - a;
    if (denominator > 1.e-20f)
    {
        const float t = saturate((delta - a) / denominator);
        const float3 n = lerp(ns, ng, t);
        const float lengthSq = dot(n, n);
        if (lengthSq > 1.e-20f && isfinite(lengthSq))
        {
            const float3 corrected = n * rsqrt(lengthSq);
            if (dot(corrected, view) > 0 && dot(corrected, ng) > 0)
                return corrected;
        }
    }
    return ng;
}
#endif
