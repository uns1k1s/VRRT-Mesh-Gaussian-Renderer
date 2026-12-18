#include "radiance_cache_query.hlsli"
#include "glass_interface.hlsli"
#include "radiance_confidence_common.hlsli"

Texture2D<float4> StoredGradient : register(t0, space8);
RWTexture2D<float4> NextGradient : register(u0, space8);
RWTexture2D<float4> CurrentGradient : register(u1, space8);

struct TrainingVertex
{
    RtgiSurface surface;
    SurfaceFootprint footprint;
    uint2 pixel;
    bool previousSampledMesh;
};

float3 CachedTrainingDirect(TrainingVertex vertex, uint seed, out bool sampledMesh)
{
    const RtgiSurface surface = vertex.surface;
    const uint2 pixel = vertex.pixel;
    const SurfaceFootprint footprint = vertex.footprint;
    sampledMesh = false;
#if CACHED_BSDF_EMITTERS
    float3 direct = RtgiEvaluateLight(surface, RtgiRandomWord(pixel, seed, 0, 3),
                                      float2(RtgiUnit(pixel, seed, 0, 4), RtgiUnit(pixel, seed, 0, 5)), footprint)
                        .value;
    // Rough walls reached through a mirror rarely find a small lamp with a BSDF draw.
    sampledMesh = CachedPathInfo.y > 1 && RtgiMeshInfo.x != 0 && surface.roughness > .25;
    if (sampledMesh)
    {
        uint shadowRays;
        direct += RtgiEvaluateMeshLight(surface, RtgiRandomWord(pixel, seed, 0, 48),
                                        float2(RtgiUnit(pixel, seed, 0, 49), RtgiUnit(pixel, seed, 0, 50)),
                                        footprint, shadowRays, R7GroupRandom(pixel, seed, 0, 48));
    }
    return direct;
#else
    // Environment radiance is accounted for by SharcUpdateMiss on the continued
    // BSDF ray. Sample one existing finite/analytic light family at each vertex.
    bool hasAnalytic = RtgiCounts.y != 0;
    bool hasMesh = RtgiMeshInfo.x != 0;
    if (!hasAnalytic && !hasMesh)
        return 0;
    float analyticProbability = hasAnalytic ? (hasMesh ? .5 : 1) : 0;
    uint word = RtgiRandomWord(pixel, seed, 0, 3);
    float2 pointSample = float2(RtgiUnit(pixel, seed, 0, 4), RtgiUnit(pixel, seed, 0, 5));
    if (RtgiUnit(pixel, seed, 0, 6) < analyticProbability)
        return RtgiEvaluateLight(surface, word, pointSample, footprint).value / analyticProbability;
    uint shadowRays;
    return RtgiEvaluateMeshLight(surface, word, pointSample, footprint, shadowRays,
                                 R7GroupRandom(pixel, seed, 0, 3)) /
           (1 - analyticProbability);
#endif
}

// Find a training surface behind glass or a sharp mirror. As in NRD-Sample's
// FULL update, delta events do not consume diffuse/glossy propagation depth.
bool CachedTrainingSurface(float2 uv, uint2 pixel, uint seed, float2 size, float3 eye, float4x4 inverseViewProj,
                           uint eventCount, out RtgiSurface surface, out SurfaceFootprint footprint)
{
    surface = (RtgiSurface)0;
    footprint = (SurfaceFootprint)0;
    float3 origin = eye;
    float4 h = mul(inverseViewProj, float4(uv * float2(2, -2) + float2(-1, 1), .5, 1));
    float3 direction = normalize(h.xyz - origin * h.w);
    uint4 media = AIR;
    RayFootprint ray = (RayFootprint)0;
#if RTGI_SIMPLE_CONE
    ray = CameraRayCone(size, inverseViewProj);
#elif RTGI_MATERIAL_CONES
    ray.cone = float2(0, RtgiSampling.w * 5);
    ray.useCone = true;
#endif
    [loop] for (uint event = 0; event < eventCount; ++event)
    {
        float distance;
        bool glassEnabled = (RtgiTransportFlags & 0x10000u) != 0;
        uint mask = glassEnabled && event + 1 < eventCount ? GLASS_AND_OPAQUE : RTGI_OPAQUE_MASK;
        if (!GlassTrace(origin, direction, RtgiSampling.z, mask, ray, surface, distance))
            return false;
#if RTGI_SIMPLE_CONE
        footprint = AdvanceMaterialRayCone(ray, distance);
#else
        if (event == 0)
            footprint =
                CameraSurfaceFootprint(uv, size, surface.position, surface.geometricNormal, eye, inverseViewProj);
        else
        {
#if RTGI_LEGACY_FOOTPRINT
            footprint.dx = NeighborHitOffset(origin, direction, distance, ray.originDx, ray.directionDx,
                                             surface.position, surface.geometricNormal);
            footprint.dy = NeighborHitOffset(origin, direction, distance, ray.originDy, ray.directionDy,
                                             surface.position, surface.geometricNormal);
#endif
        }
#endif
        bool glass = glassEnabled && RtgiMaterials[surface.materialIndex].transmission > 0;
        bool mirror = surface.roughness < .041 && sqrt(abs(surface.curvature)) < 2.5 &&
                      (surface.metallic > .941 || dot(surface.albedo, float3(.2126, .7152, .0722)) < .005);
        if ((!glass && !mirror) || event + 1 == eventCount)
            return true;
        if (glass)
        {
            float2 u = float2(RtgiUnit(pixel, seed, event, 31), RtgiUnit(pixel, seed, event, 32));
            GlassStep step = GlassScatter(surface, media, u);
            bool reflectRay = RtgiUnit(pixel, seed, event, 33) < step.fresnel;
            direction = reflectRay ? step.reflected : step.refracted;
            if (!reflectRay)
                media = step.nextMedia;
        }
        else
            direction = reflect(-surface.view, surface.shadingNormal);
        origin = GlassSpawn(surface, direction);
        ray = ParallelFootprint(footprint);
    }
    return false;
}

// Adapted from NVIDIA NRD-Sample SharcUpdate.cs.hlsl.
bool TrainingStart(uint2 cell, uint2 size, uint seed, float3 eye, float4x4 inverseViewProj, uint eventCount,
                   out TrainingVertex vertex)
{
    const float2 jitter = float2(RtgiUnit(cell, seed, 0, 0), RtgiUnit(cell, seed, 0, 1));
    const float2 uv = (cell + jitter) / size;
    const uint2 extent = uint2(RtgiTexSize);
    vertex.pixel = min(uint2(uv * extent), extent - 1u);
    vertex.previousSampledMesh = false;
    return CachedTrainingSurface(uv, vertex.pixel, seed, size, eye, inverseViewProj, eventCount,
                                 vertex.surface, vertex.footprint);
}

bool TrainingHit(SharcParameters sharc, inout SharcState path, TrainingVertex vertex, uint seed, float3 lighting)
{
    const RtgiSurface surface = vertex.surface;
    SharcHitData hit = RadianceCacheHit(surface.position, surface.geometricNormal, surface.view,
                                        CachedMaterialFactor(surface));
#if CACHED_BSDF_EMITTERS
    hit.emissive = vertex.previousSampledMesh ? 0 : surface.emission;
#endif
    return SharcUpdateHit(sharc, path, hit, lighting, RtgiUnit(vertex.pixel, seed, 0, 7)
#if SHARC_ENABLE_RESPONSIVE_LIGHTING
                          , false
#endif
    );
}

BSDFSample TrainingBounce(TrainingVertex vertex, uint seed, bool sampledMesh)
{
    const uint2 pixel = vertex.pixel;
    const RtgiSurface surface = vertex.surface;
    const float3 u =
        float3(RtgiUnit(pixel, seed, 0, 8), RtgiUnit(pixel, seed, 0, 9), RtgiUnit(pixel, seed, 0, 10));
#if CACHED_BSDF_EMITTERS
    const float probability = CachedDiffuseProbability(surface);
    const bool specular = u.x >= probability;
    RTGI_DIFF_LOCAL(float3, halfVector)
    BSDFSample sample;
    // An explicit mesh connection already accounts for emitter visibility.
    if (sampledMesh)
        sample = CachedSingleDirection(surface, u.yz, specular RTGI_DIFF_ARG(halfVector));
    else
        sample = CachedEmitterDirection(surface, pixel, seed, u.yz, specular, vertex.footprint RTGI_DIFF_ARG(halfVector));
    sample.value /= specular ? 1 - probability : probability;
    return sample;
#else
    return SampleBSDF(surface.shadingNormal, surface.view, u, surface.albedo, surface.metallic, surface.roughness);
#endif
}

bool AdvanceTraining(inout TrainingVertex vertex, BSDFSample bsdf, out float distance)
{
    const float3 origin = RtgiSpawnOrigin(vertex.surface);
    RayFootprint ray = ParallelFootprint(vertex.footprint);
#if RTGI_SIMPLE_CONE
    SetMaterialRayCone(ray, bsdf.lobeType == RTGI_LOBE_SPECULAR ? vertex.surface.roughness : 1);
#elif RTGI_MATERIAL_CONES
    SetMaterialRayCone(ray, vertex.surface.mip, bsdf.lobeType == RTGI_LOBE_SPECULAR ? vertex.surface.roughness : 1);
#endif
    if (!RtgiTraceClosest(origin, bsdf.direction, 0, RtgiSampling.z, ray, RtgiCounts.w, RtgiMisc.x,
                          RtgiTLAS, vertex.surface, distance))
        return false;
#if RTGI_SIMPLE_CONE
    vertex.footprint = AdvanceMaterialRayCone(ray, distance);
#else
    vertex.footprint.dx = NeighborHitOffset(origin, bsdf.direction, distance, ray.originDx, ray.directionDx,
                                            vertex.surface.position, vertex.surface.geometricNormal);
    vertex.footprint.dy = NeighborHitOffset(origin, bsdf.direction, distance, ray.originDy, ray.directionDy,
                                            vertex.surface.position, vertex.surface.geometricNormal);
#endif
    return true;
}

bool TrainContinuation(SharcParameters sharc, inout SharcState path, inout TrainingVertex vertex,
                       BSDFSample bsdf, out float distance)
{
    SharcSetThroughput(path, bsdf.value);
#if SHARC_ENABLE_SH_ENCODING
    SharcSetRadianceDirectionWeight(path, bsdf.lobeType == RTGI_LOBE_SPECULAR ? 1 : 0);
#endif
    if (AdvanceTraining(vertex, bsdf, distance))
        return true;
    if (distance == 0 && RtgiCounts.z && !(RtgiTransportFlags & 4u))
        SharcUpdateMiss(sharc, path, RtgiEnvironmentRadiance(bsdf.direction)
#if SHARC_ENABLE_RESPONSIVE_LIGHTING
                        , false
#endif
        );
    return false;
}

// Full propagation follows delta surfaces and never reads the confidence buffers.
void TrainFull(uint2 cell, uint2 size, uint seed)
{
    TrainingVertex vertex;
    if (!TrainingStart(cell, size, seed, RtgiCameraPos.xyz, RtgiInvViewProj, GLASS_MAX_EVENTS, vertex))
        return;
    SharcState path;
    SharcInit(path);
    SharcParameters sharc = RadianceCacheParameters();
    [loop] for (uint depth = 0; depth <= SHARC_PROPAGATION_DEPTH; ++depth)
    {
        seed ^= 0x9e3779b9u * (depth + 1);
        bool sampledMesh;
        const float3 lighting = CachedTrainingDirect(vertex, seed, sampledMesh);
        const bool continuePath = TrainingHit(sharc, path, vertex, seed, lighting);
        if ((depth > 0 && !continuePath) || depth == SHARC_PROPAGATION_DEPTH)
            break;
        const BSDFSample bsdf = TrainingBounce(vertex, seed, sampledMesh);
        if (!(bsdf.flags & RTGI_SAMPLE_VALID) || !RtgiReflectionDomain(vertex.surface, bsdf.direction))
            break;
        vertex.previousSampledMesh = sampledMesh;
        float distance;
        if (!TrainContinuation(sharc, path, vertex, bsdf, distance))
            break;
    }
}

float4 MeasurementGuide(RtgiSurface surface)
{
    const float3 n = normalize(mul((float3x3)ConfidencePreviousView, surface.shadingNormal));
    return float4(0, EncodeConfidenceNormal(n),
                  mul(ConfidencePreviousView, float4(surface.position, 1)).z * .125);
}

float OccluderChange(uint originInstance, uint receiverInstance, float distance)
{
#if !VRRT_SKIP_DYNAMIC_SHADOW
    if (RtgiTransforms[originInstance].transformRevision <= 1 &&
        RtgiTransforms[receiverInstance].transformRevision > 1)
        return (1 - sqrt(saturate(distance / 3))) * 25 / max(1e-6, ConfidenceParams.x);
#endif
    return 0;
}

float MeasurementLight(TrainingVertex vertex, uint depth, float3 lighting, float throughput, float dynamicShadow)
{
    const float3 emission = depth && !vertex.previousSampledMesh ? vertex.surface.emission : 0;
    return (dot(lighting + emission, ConfidenceLuma) + dynamicShadow) * throughput;
}

// The current one-bounce measurement also updates SHARC. A full primary bucket must not stop the bounce.
float4 TrainCurrent(uint2 cell, uint2 size, uint seed)
{
    TrainingVertex vertex;
    if (!TrainingStart(cell, size, seed, RtgiCameraPos.xyz, RtgiInvViewProj, 1, vertex))
        return float4(0, 0, 0, 65504);
    float4 gradient = MeasurementGuide(vertex.surface);
    float throughput = 1, dynamicShadow = 0;
    SharcState path;
    SharcInit(path);
    SharcParameters sharc = RadianceCacheParameters();
    [loop] for (uint depth = 0; depth <= 1; ++depth)
    {
        seed ^= 0x9e3779b9u * (depth + 1);
        bool sampledMesh;
        const float3 lighting = CachedTrainingDirect(vertex, seed, sampledMesh);
        gradient.x += MeasurementLight(vertex, depth, lighting, throughput, dynamicShadow);
        TrainingHit(sharc, path, vertex, seed, lighting);
        if (depth == 1)
            break;
        const BSDFSample bsdf = TrainingBounce(vertex, seed, sampledMesh);
        if (!(bsdf.flags & RTGI_SAMPLE_VALID) || !RtgiReflectionDomain(vertex.surface, bsdf.direction))
            break;
        throughput *= dot(bsdf.value, ConfidenceLuma);
        const uint originInstance = vertex.surface.instanceIndex;
        vertex.previousSampledMesh = sampledMesh;
        float distance;
        if (!TrainContinuation(sharc, path, vertex, bsdf, distance))
            break;
        dynamicShadow = OccluderChange(originInstance, vertex.surface.instanceIndex, distance);
    }
    gradient.x = min(gradient.x * ConfidenceParams.x, 2);
    return gradient;
}

// Replay is a read-only measurement of the previous camera and seed, with no SHARC lookup or update.
float4 ReplayPrevious(uint2 cell, uint2 size, uint seed, out float relativeFloor)
{
    relativeFloor = .01;
    TrainingVertex vertex;
    if (!TrainingStart(cell, size, seed, ConfidencePreviousEye.xyz, ConfidencePreviousInverse, 1, vertex))
        return float4(0, 0, 0, 65504);
    const float matte = smoothstep(.30, .55, vertex.surface.roughness) *
                        (1 - smoothstep(.15, .5, vertex.surface.metallic));
    relativeFloor = lerp(.01, .16, matte);
    float4 gradient = MeasurementGuide(vertex.surface);
    float throughput = 1, dynamicShadow = 0;
    [loop] for (uint depth = 0; depth <= 1; ++depth)
    {
        seed ^= 0x9e3779b9u * (depth + 1);
        bool sampledMesh;
        const float3 lighting = CachedTrainingDirect(vertex, seed, sampledMesh);
        gradient.x += MeasurementLight(vertex, depth, lighting, throughput, dynamicShadow);
        if (depth == 1)
            break;
        const BSDFSample bsdf = TrainingBounce(vertex, seed, sampledMesh);
        if (!(bsdf.flags & RTGI_SAMPLE_VALID) || !RtgiReflectionDomain(vertex.surface, bsdf.direction))
            break;
        throughput *= dot(bsdf.value, ConfidenceLuma);
        const uint originInstance = vertex.surface.instanceIndex;
        vertex.previousSampledMesh = sampledMesh;
        float distance;
        if (!AdvanceTraining(vertex, bsdf, distance))
            break;
        dynamicShadow = OccluderChange(originInstance, vertex.surface.instanceIndex, distance);
    }
    gradient.x = min(gradient.x * ConfidenceParams.x, 2);
    return gradient;
}

[numthreads(8, 8, 1)]
void CSTrainRadianceCache(uint3 tid : SV_DispatchThreadID)
{
    uint2 size = (uint2(RtgiTexSize) + 4u) / 5u;
    if (any(tid.xy >= size))
        return;
    TrainFull(tid.xy, size, RtgiFrameSeed ^ 0xc55d8c9bu);
}

[numthreads(8, 8, 1)]
void CSTrainForVariableRate(uint3 tid : SV_DispatchThreadID)
{
    // The production confidence pass also contributes its current path to SHARC.
    // Keep both writers, their sampling grid and their exact RNG streams when
    // the separate VRRT replay takes over detection of lighting changes.
    const uint2 size = (((uint2(RtgiTexSize) + 4u) / 5u) + 15u) & ~15u;
    if (any(tid.xy >= size))
        return;
    const uint seed = RtgiFrameSeed ^ 0xc55d8c9bu;
    TrainCurrent(tid.xy, size, seed);
    TrainFull(tid.xy, size, seed ^ 0x9e3779b9u);
}

float4 TrainedGradient(uint2 cell, out float relative)
{
    const uint2 size = ConfidenceInfo.xy;
    relative = 0;
    const uint seed = RtgiFrameSeed ^ 0xc55d8c9bu;
    // PREV casts the replay to FP16 in the ALU. Round CURR the same way before
    // the typed UAV store, whose floating-point format conversion can differ.
    NextGradient[cell] = (float16_t4)TrainCurrent(cell, size, seed);
    TrainFull(cell, size, seed ^ 0x9e3779b9u);
    if (!ConfidenceInfo.w)
    {
        return float4(1, 0, 0, 65504);
    }
    float16_t4 stored = (float16_t4)StoredGradient[cell];
    if (ConfidenceInfo.w == 2)
    {
        // A zero gradient stays zero through every normalized bilateral pass.
        float confidence = abs(float(stored.w) * 8) > 1e5 ? 1 : FinalizeHistoryConfidence(0, cell);
        return float4(confidence, stored.yzw);
    }
    float relativeFloor;
    float16_t4 previous = (float16_t4)ReplayPrevious(cell, size, ConfidenceInfo.z ^ 0xc55d8c9bu, relativeFloor);
    float relativeZ = abs(float(previous.w) - float(stored.w)) / max(1e-5, max(float(previous.w), float(stored.w)));
    float16_t gradient = abs(previous.x - stored.x) * (float16_t)smoothstep(.25, .05, relativeZ);
    // R remains the stock absolute difference used by the denoiser. The first
    // filter can recover the untouched normal from the stored measurement.
    relative = float(gradient) / max(relativeFloor, max(float(previous.x), float(stored.x)));
    return float4(gradient, float(stored.y), stored.zw);
}

[numthreads(8, 8, 1)]
void CSTrainWithConfidence(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= ConfidenceInfo.xy))
        return;
    float relative;
    CurrentGradient[tid.xy] = TrainedGradient(tid.xy, relative);
}

[numthreads(8, 8, 1)]
void CSTrainWithSamplingConfidence(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= ConfidenceInfo.xy))
        return;
    float relative;
    float4 gradient = TrainedGradient(tid.xy, relative);
    if (ConfidenceInfo.w == 1)
        gradient.y = relative;
    CurrentGradient[tid.xy] = gradient;
}
