#ifndef VRRT_PATH_TRANSPORT_HLSLI
#define VRRT_PATH_TRANSPORT_HLSLI

#include "path_mesh_lighting.hlsli"

#if defined(VRRT_ORDINARY_GI_ENTRY)
#define VRRT_SHARC_EXACT 1
#endif

float3 VrrtShadeHit(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, uint2 pixel, uint seed,
                    SurfaceFootprint footprint)
{
#if CACHED_BSDF_EMITTERS
    const VrrtLightSplit direct =
        VrrtEvaluateLight(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 2),
                          float2(RtgiUnit(pixel, seed, 0, 3), RtgiUnit(pixel, seed, 0, 4)), footprint);
    return direct.diffuse + max(direct.value - direct.diffuse, 0);
#else
    float3 weights = 1;
    if (RtgiTransportFlags & 16u)
    {
        const float3 mass =
            float3(RtgiCounts.y > 0 ? 4 : 0, RtgiCounts.z > 0 && (RtgiTransportFlags & 4u) == 0 ? 3 : 0,
                   RtgiMeshInfo.x > 0 ? 1 : 0);
        const float total = mass.x + mass.y + mass.z;
        const float pick = RtgiUnit(pixel / 4u, seed, 0, 33) * total;
        weights = 0;
        if (pick < mass.x)
            weights.x = total / mass.x;
        else if (pick < mass.x + mass.y)
            weights.y = total / mass.y;
        else if (mass.z > 0)
            weights.z = total / mass.z;
    }
    VrrtLighting result = (VrrtLighting)0;
    if (weights.x > 0)
    {
        const VrrtLightSplit direct =
            VrrtEvaluateLight(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 2),
                              float2(RtgiUnit(pixel, seed, 0, 3), RtgiUnit(pixel, seed, 0, 4)), footprint);
        result.diffuse += direct.diffuse * weights.x;
        result.specular += max(direct.value - direct.diffuse, 0) * weights.x;
    }
    if (weights.y > 0)
    {
        const VrrtLightSplit environment = VrrtEvaluateEnvironment(
            anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 5),
            float2(RtgiUnit(pixel, seed, 0, 9), RtgiUnit(pixel, seed, 0, 10)),
            float3(RtgiUnit(pixel, seed, 0, 6), RtgiUnit(pixel, seed, 0, 7), RtgiUnit(pixel, seed, 0, 8)),
            footprint);
        result.diffuse += environment.diffuse * weights.y;
        result.specular += max(environment.value - environment.diffuse, 0) * weights.y;
    }
    if (weights.z > 0)
    {
#if CACHED_SINGLE_MESH_FAST
        VrrtLighting mesh;
        uint shadowRays;
        const float3 light =
            VrrtEvaluateMeshLightSplit(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 48),
                                       float2(RtgiUnit(pixel, seed, 0, 49), RtgiUnit(pixel, seed, 0, 50)),
                                       footprint, shadowRays, mesh.diffuse, R7GroupRandom(pixel, seed, 0, 48));
        mesh.specular = max(light - mesh.diffuse, 0);
#else
        const VrrtLighting mesh = VrrtMeshLighting(anchor, frame, material, pixel, seed, 1, footprint);
#endif
        result.diffuse += mesh.diffuse * weights.z;
        result.specular += mesh.specular * weights.z;
    }
    return result.diffuse + result.specular;
#endif
}

#if !(CACHED_PATH_OPTIONS & 16)
float3 VrrtWorldMaterialFactor(VrrtShadingFrame frame, VrrtLobeMaterial material)
{
    const float3 albedo = material.albedo * (1 - material.metallic);
    const float3 rf0 = lerp(.04.xxx, material.albedo, material.metallic);
#if CACHED_PATH_OPTIONS & 64
    float3 diffuse, specular;
    NRD_MaterialFactors(frame.shadingNormal, frame.view, albedo, rf0, material.roughness, diffuse, specular);
    return diffuse + specular;
#else
    return max(albedo + rf0, .04);
#endif
}

float VrrtSharcVoxelSize(float3 position)
{
    const SharcParameters sharc = RadianceCacheParameters();
    const uint level = HashGridGetLevel(position, sharc.hashGridParameters);
    return HashGridGetVoxelSize(level, sharc.hashGridParameters);
}

#if VRRT_SHARC_EXACT
float VrrtSharcFootprint(float distance, float pathRoughness)
{
    const float r = min(pathRoughness, .99f);
    const float alpha = r * r;
    return distance * sqrt(.5f * alpha * alpha / (1.f - alpha * alpha));
}

bool VrrtSharcEligible(float distance, float pathRoughness, float voxelSize)
{
    return distance > voxelSize * sqrt(3.f) && VrrtSharcFootprint(distance, pathRoughness) > voxelSize;
}
#endif

#if !VRRT_SHARC_EXACT

bool VrrtProbeWorldRadiance(float3 position, float3 normal, float3 view, float3 factor, uint2 pixel, uint seed,
                            float distance, float coneSpread, float size, out float3 radiance)
{
    const float coneToVoxel = saturate(2 * distance * coneSpread / size);
    if (coneToVoxel >= 1)
        return RadianceCacheQueryL2(position, normal, view, factor, radiance);
    const float radius = 1.5 * size * (1 - coneToVoxel) * sqrt(RtgiUnit(pixel, seed, 0, 38));
    const float angle = 2 * RTGI_PI * RtgiUnit(pixel, seed, 0, 39);
    float3 tangent, bitangent;
    BuildRtgiFrame(normal, tangent, bitangent);
    const float3 jitter = radius * (cos(angle) * tangent + sin(angle) * bitangent);
    if (RadianceCacheQueryL2(position + jitter, normal, view, factor, radiance))
        return true;
    return RadianceCacheQueryL2(position, normal, view, factor, radiance);
}
bool VrrtLookupWorldRadiance(float3 position, float3 normal, float3 view, float3 factor, uint2 pixel, uint seed,
                             float distance, float coneSpread, out float3 radiance)
{
    return VrrtProbeWorldRadiance(position, normal, view, factor, pixel, seed, distance, coneSpread,
                                  VrrtSharcVoxelSize(position), radiance);
}

bool VrrtReadWorldRadiance(float3 position, VrrtShadingFrame frame, VrrtLobeMaterial material, uint2 pixel,
                           uint seed, float distance, float coneSpread, out float3 radiance)
{
    return VrrtLookupWorldRadiance(position, frame.geometricNormal, frame.view,
                                   VrrtWorldMaterialFactor(frame, material), pixel, seed, distance, coneSpread,
                                   radiance);
}
#endif
#endif

float3 VrrtHitOutgoing(VrrtRayAnchor anchor, VrrtShadingFrame frame, VrrtLobeMaterial material, float curvature,
#if VRRT_SHARC_EXACT
                       float pathRoughness,
#endif
                       uint2 pixel, float distance,
#if !VRRT_SHARC_EXACT
                       float coneSpread,
#endif
                       SurfaceFootprint footprint)
{
    const uint seed = VrrtSampleSeed ^ 0x721fd3a5u;
    const float3 axis =
        dot(RtgiSunDirCosR.xyz, RtgiSunDirCosR.xyz) > .1 ? RtgiSunDirCosR.xyz : float3(.31, .83, .46);
    const float4 history =
        RadianceCacheQueryL1(anchor.position, frame.shadingNormal, material.roughness, curvature, pixel, axis);
#if !(CACHED_PATH_OPTIONS & 16)
    if (RtgiUnit(pixel, seed, 0, 37) >= history.a && (RcControls.y & 2u) != 0)
    {
        float3 radiance;
#if VRRT_SHARC_EXACT
        const float size = VrrtSharcVoxelSize(anchor.position);
        const bool eligible = 0 || VrrtSharcEligible(distance, pathRoughness, size);
        const bool found = eligible && RadianceCacheQueryL2(anchor.position, frame.geometricNormal, frame.view,
                                                            VrrtWorldMaterialFactor(frame, material), radiance);
        if (found)
#else
        if (VrrtReadWorldRadiance(anchor.position, frame, material, pixel, seed, distance, coneSpread, radiance))
#endif
        {
            VrrtRoute = 3;
            return radiance;
        }
    }
#endif
    if (RtgiUnit(pixel, seed, 0, 40) < history.a)
    {
        VrrtRoute = 2;
        return history.rgb;
    }
    VrrtRoute = 4;
    return max(history.rgb, VrrtShadeHit(anchor, frame, material, pixel, seed, footprint));
}

#if CACHED_REFINE_GLOSSY && !VRRT_PACKED_PATH
bool VrrtAdvanceGlossy(uint2 pixel, float primaryRoughness, inout VrrtRayAnchor anchor, inout VrrtShadingFrame frame,
                       inout VrrtLobeMaterial material, inout SurfaceFootprint footprint, inout float distance,
                       inout float roughness, inout float curvature, out float3 direct, out float3 throughput)
{
    const uint seed = VrrtSampleSeed ^ 0x0f4a7c15u;
    const VrrtLighting mesh = VrrtGlossyMeshLighting(anchor, frame, material, pixel, seed, footprint, primaryRoughness);
    direct = mesh.diffuse + mesh.specular +
             VrrtEvaluateLight(anchor, frame, material, RtgiRandomWord(pixel, seed, 0, 18),
                               float2(RtgiUnit(pixel, seed, 0, 19), RtgiUnit(pixel, seed, 0, 20)), footprint)
                 .value;
    throughput = 0;
    const float diffuse = VrrtDiffuseProbability(frame, material);
    const bool glossy = RtgiUnit(pixel, seed, 0, 26) >= diffuse;
    PathCount(PathStatProposalCandidate);
    const BSDFSample bounce = VrrtSingleDirection(
        frame, material, float2(RtgiUnit(pixel, seed, 0, 27), RtgiUnit(pixel, seed, 0, 28)), glossy);
    if (!(bounce.flags & RTGI_SAMPLE_VALID) || !VrrtReflectionDomain(frame, bounce.direction))
        return false;
    throughput = bounce.value / (glossy ? 1 - diffuse : diffuse);
    roughness = glossy ? material.roughness : 1;
    RayFootprint ray = ParallelFootprint(footprint);
    SetMaterialRayCone(ray, roughness);
    const float3 origin = VrrtOffsetTriangle(anchor.spawnPoint, anchor.originError, frame.geometricNormal);
    VrrtHitRef hit;
    float3 emission;
    uint materialIndex;
    float2 uv;
    const bool landed = VrrtIntersect(origin, bounce.direction, ray, hit, anchor, frame, material, emission,
                                      curvature, materialIndex, uv);
    distance = hit.distance;
    if (!landed)
    {
        if (distance == 0 && RtgiCounts.z && !(RtgiTransportFlags & 4u))
            direct += throughput * RtgiEnvironmentRadiance(bounce.direction);
        return false;
    }
    footprint = AdvanceMaterialRayCone(ray, distance);
    return true;
}
#endif
#endif
