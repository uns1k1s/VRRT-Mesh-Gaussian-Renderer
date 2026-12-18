#ifndef CACHED_EMITTER_SAMPLE_HLSLI
#define CACHED_EMITTER_SAMPLE_HLSLI

#include "cached_bsdf.hlsli"

// Keep the local expression inlined as it was in Fast's emitter loop.
#define CachedEmitterLocalDirection(random, roughness, view, specular, trim)                                       \
    ((specular) ? reflect(-(view), ml::ImportanceSampling::VNDF::GetRay(random, roughness, view, trim))            \
                : ml::ImportanceSampling::Cosine::GetRay(random))

BSDFSample CachedEvaluateEmitterSample(RtgiSurface surface, float3x3 basis, float3 view, float3 chosen,
                                       bool specular RTGI_DIFF_PARAM(out float3, halfVector))
{
    const float roughness = surface.roughness;
    const float trim = 0.95;
#include "cached_emitter_sample_eval.hlsli"
}

BSDFSample CachedSingleDirection(RtgiSurface surface, float2 random, bool specular
                                 RTGI_DIFF_PARAM(out float3, halfVector))
{
    const float3x3 basis = ml::Geometry::GetBasis(surface.shadingNormal);
    const float3 view = mul(basis, surface.view);
    const float3 local = CachedEmitterLocalDirection(random, surface.roughness, view, specular, 0.95);
    return CachedEvaluateEmitterSample(surface, basis, view, local, specular RTGI_DIFF_ARG(halfVector));
}

#endif
