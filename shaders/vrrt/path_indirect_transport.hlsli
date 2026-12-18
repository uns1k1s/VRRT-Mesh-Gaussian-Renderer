#include "path_sampling.hlsli"
#include "path_transport.hlsli"

bool VrrtProposalRay(uint2 pixel, bool specular, VrrtRayAnchor anchor, VrrtShadingFrame frame,
                     VrrtLobeMaterial material, SurfaceFootprint footprint, out float3 origin, out float3 direction,
                     out RayFootprint ray, out float3 throughput)
{
    origin = direction = throughput = 0;
    ray = (RayFootprint)0;
    const uint seed = VrrtSampleSeed;
    const float2 random = float2(RtgiUnit(pixel, seed, 0, 0), RtgiUnit(pixel, seed, 0, 1));
#if CACHED_BSDF_EMITTERS
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
    PathCount(PathStatProposalCandidate);
    const BSDFSample sample = VrrtSingleDirection(frame, material, random, specular);
#else
    const BSDFSample sample =
        VrrtEmitterGuidedDirection(anchor, frame, material, pixel, seed, random, specular, footprint);
#endif
#else
    const float3 f0 = lerp(.04.xxx, material.albedo, material.metallic);
    BSDFSample sample;
    if (specular)
        sample = VrrtSampleSpecular(frame, material, random);
    else
        sample =
            SampleDiffuseCosine(frame.shadingNormal, frame.view, random, material.albedo, material.metallic, f0);
#endif
    if (!(sample.flags & RTGI_SAMPLE_VALID) || !VrrtReflectionDomain(frame, sample.direction))
        return false;
    direction = sample.direction;
    origin = VrrtOffsetRayDirection(anchor, frame.geometricNormal, direction);
    ray = ParallelFootprint(footprint);
    SetMaterialRayCone(ray, specular ? material.roughness : 1);
    throughput = sample.value;
    return true;
}

struct VrrtIncident
{
    float3 radiance;
    float3 emitter;
    float hitT;
};

VrrtIncident VrrtTraceIncident(uint2 pixel, float primaryRoughness, float diffuseProbability, bool specular,
                               float3 origin, float3 direction, RayFootprint ray
#if CACHED_PRIMARY_EMITTER_MIS
                               ,
                               VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material
#endif
)
{
    VrrtIncident result = (VrrtIncident)0;
    const bool connectMesh = !specular || primaryRoughness > .3;
    VrrtHitRef hit;
    VrrtRayAnchor receiverAnchor;
    VrrtShadingFrame receiverFrame;
    VrrtLobeMaterial receiverMaterial;
    float3 emission;
    float curvature;
    uint materialIndex;
    float2 uv;
    const bool landed = VrrtIntersect(origin, direction, ray, hit, receiverAnchor, receiverFrame, receiverMaterial,
                                      emission, curvature, materialIndex, uv);
    result.hitT = hit.distance > 0 ? min(hit.distance, 65504.f) : 65504.f;
    float3 outgoing = 0;
    if (landed)
    {
#if CACHED_PRIMARY_EMITTER_MIS
        result.emitter = VrrtPrimaryEmitterHit(anchor, frame, material, hit, receiverAnchor.position,
                                               receiverFrame.geometricNormal, materialIndex, uv, direction,
                                               specular, max(CachedPathInfo.x, 1u));
#endif
        SurfaceFootprint nextFootprint = AdvanceMaterialRayCone(ray, hit.distance);
        float roughness = specular ? primaryRoughness : 1;
        float3 reflectedWeight = 1;
        bool readLighting = true;
#if CACHED_BSDF_EMITTERS
#if CACHED_REFINE_GLOSSY || CACHED_ROUGH_PASS
        outgoing = connectMesh ? 0 : emission;
#else
        outgoing = emission;
#endif
#endif
#if CACHED_REFINE_GLOSSY
        if (roughness < .12 && diffuseProbability < .5 && receiverMaterial.roughness > .25 && RtgiMeshInfo.x)
        {
            float3 incident;
            readLighting =
                VrrtAdvanceGlossy(pixel, primaryRoughness, receiverAnchor, receiverFrame, receiverMaterial,
                                  nextFootprint, hit.distance, roughness, curvature, incident, reflectedWeight);
            outgoing += incident;
        }
#endif
        if (readLighting)
        {
            const float r2 = roughness * roughness;
            outgoing +=
                reflectedWeight * VrrtHitOutgoing(receiverAnchor, receiverFrame, receiverMaterial, curvature, pixel,
                                                  hit.distance, r2 / (1 + r2), nextFootprint);
        }
    }
    else
    {
        VrrtRoute = 1;
        if (hit.distance == 0 && RtgiCounts.z && !(RtgiTransportFlags & 4u))
            outgoing = RtgiEnvironmentRadiance(direction);
    }
    result.radiance = outgoing;
    return result;
}
