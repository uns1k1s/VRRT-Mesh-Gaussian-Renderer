// Dielectric paths, following NRD-Sample TraceTransparent.cs.hlsl:
#include "camera_depth.hlsli"
// trace both first lobes, choose one lobe at each subsequent interface.
#ifdef GLASS_TRANSPORT_OPTIONS
#define CACHED_PATH_OPTIONS (GLASS_TRANSPORT_OPTIONS & 255)
#define GLASS_SINGLE_VOLUME (GLASS_TRANSPORT_OPTIONS & 256)
#define GLASS_FULL_TRANSMISSION (GLASS_TRANSPORT_OPTIONS & 512)
#define RTGI_IDENTITY_INSTANCES (GLASS_TRANSPORT_OPTIONS & 1024)
#define GLASS_ONLY_SHEETS (GLASS_TRANSPORT_OPTIONS & 2048)
#endif
Texture2D<float4> OpaqueColor : register(t0, space2);
Texture2D<float> OpaqueDepth : register(t1, space2);
#if VRRT_GBUFFER_PRIMARY
Texture2D<uint> OpaqueIdentity : register(t2, space2);
#else
Texture2D<uint4> OpaqueIdentity : register(t2, space2);
#endif
Texture2D<float4> OpaqueDiffuse : register(t3, space2);
Texture2D<float4> OpaqueSpecular : register(t4, space2);
Texture2D<float4> OpaqueEmission : register(t5, space2);
Texture2D<float4> OpaqueNormal : register(t6, space2);
#include "vrrt/gbuffer_normal.hlsli"
#if VRRT_DUAL_NORMAL
Texture2D<float4> OpaqueMaterial : register(t9, space2);
#endif
SamplerState RtgiSampler : register(s0);

#define RTGI_CB_REGISTER b0
#include "rtgi_constants.hlsli"
#define RTGI_OPAQUE_MASK 1u
#include "rtgi_hit.hlsli"
#include "rtgi_lighting.hlsli"
#include "rtgi_rng.hlsli"
void RtgiAddStat(uint index, uint value) {}
#include "rtgi_secondary.hlsli"
#include "radiance_cache.hlsli"
#include "radiance_cache_query.hlsli"
#include "glass_interface.hlsli"
#define ML_NAMESPACE
#include "vendor/MathLib/ml.hlsli"
#undef ML_NAMESPACE

cbuffer GlassFrame : register(b1)
{
    float4x4 GlassViewProj;
    uint GlassReadComponents;
    uint GlassFrameIndex;
    uint GlassCameraTranslated;
    uint GlassUseOpticalMotion;
    float4x4 GlassPreviousViewProj;
    float4 GlassEyeInPreviousClip;
};

cbuffer GlassDraw : register(b2)
{
    float4x4 GlassMvp, GlassPreviousMvp;
    uint GlassInstance;
    uint GlassSmoothVolume, GlassMaterial, GlassConstantNormal;
};

bool GlassReconstructBoundary(uint instID, uint primID, float2 bary, float3x4 model, float3x4 inverseModel,
                              float3 origin, float3 direction, float hitT, RayFootprint footprint,
                              out RtgiSurface surface, out float3x3 normals)
{
    surface = (RtgiSurface)0;
    normals = (float3x3)0;
    if (instID >= RtgiCounts.w)
        return false;
    const InstanceGpuData inst = RtgiInstances[instID];
    if (inst.materialIndex >= RtgiMisc.x || primID >= inst.indexCount / 3)
        return false;
#if !GLASS_ONLY_SHEETS
    if (GlassSmoothVolume && inst.materialIndex == GlassMaterial)
    {
        if (!GlassReconstructVolume(inst, instID, primID, bary, model, inverseModel, direction, GlassConstantNormal,
                                    surface))
            return false;
    }
    else
#endif
    {
        RtgiVertex a, b, c;
        if (!RtgiLoadTriangle(inst, primID, a, b, c))
            return false;
        if (!RtgiReconstructVertices(inst, a, b, c, instID, primID, bary, model, inverseModel, origin, direction,
                                     hitT, footprint, surface))
            return false;
        normals = float3x3(a.normal, b.normal, c.normal);
    }
    if (inst.glassBoundarySrv & GLASS_PAIRED_INSTANCE)
        surface.flags |= GLASS_PAIRED_SHELL;
    return true;
}

struct GlassVertex
{
    float4 position : SV_Position;
    float4 current : CURRENT;
    float4 previous : PREVIOUS;
    float2 uv : TEXCOORD;
};

GlassVertex VSGlass(float3 local : POSITION, float2 uv : TEXCOORD)
{
    GlassVertex v;
    v.position = mul(GlassMvp, float4(local, 1));
    v.current = v.position;
    v.previous = mul(GlassPreviousMvp, float4(local, 1));
    v.uv = uv;
    return v;
}

void PSGlassDepth(GlassVertex v)
{
    MaterialGpuData material = RtgiMaterials[RtgiInstances[GlassInstance].materialIndex];
    if (material.alphaMode == 1u)
    {
        Texture2D<float4> base = ResourceDescriptorHeap[material.baseColorSrv];
        float alpha = material.baseColorFactor.a;
        if (material.flags & 1u)
            alpha *= base.Sample(RtgiSampler, v.uv).a;
        clip(alpha - material.alphaCutoff);
    }
}

float3 GlassUnproject(float2 uv, float depth)
{
    float4 p = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    return p.xyz / p.w;
}

struct GlassProjection
{
    float2 uv;
    uint2 coord;
    float error;
};

// NRD-Sample RaytracingShared.hlsli::ReprojectIrradiance, current opaque frame.
bool GlassProjectOpaque(RtgiSurface hit, out GlassProjection projection)
{
    projection = (GlassProjection)0;
    float4 clip = mul(GlassViewProj, float4(hit.position, 1));
    if (clip.w <= 0 || !(RcControls.y & 1u))
        return false;
    float2 uv = clip.xy / clip.w * float2(.5, -.5) + .5;
    if (any(uv < 0) || any(uv >= 1))
        return false;
    uint2 coord = uint2(uv * RtgiTexSize);
#if VRRT_GBUFFER_PRIMARY
    if ((OpaqueIdentity[coord] >> 16) != hit.instanceIndex + 1 ||
        RasterSurfaceType(OpaqueMaterial[coord]) != RASTER_SURFACE_MESH)
        return false;
#else
    uint4 id = OpaqueIdentity[coord];
    if (id.x != hit.instanceIndex + 1)
        return false;
#endif
    float2 ndc = (float2(coord) + .5) / RtgiTexSize * float2(2, -2) + float2(-1, 1);
    float viewZ = rcp(mul(RtgiInvViewProj, float4(ndc, OpaqueDepth[coord], 1)).w);
    projection.uv = uv;
    projection.coord = coord;
    projection.error = (clip.w - viewZ) / max(clip.w, viewZ);
    return true;
}

float4 GlassOpaqueRadiance(uint2 coord, float confidence)
{
    if (confidence == 0)
        return 0;
    float3 radiance;
    if (GlassReadComponents)
    {
        const float3 emission = OpaqueEmission[coord].rgb;
#if VRRT_DUAL_NORMAL
        const bool rect = RasterIsRect(OpaqueNormal.Load(int3(coord, 0)), OpaqueMaterial.Load(int3(coord, 0)));
#else
        const bool rect = OpaqueNormal[coord].w > .5;
#endif
        const float3 combined = rect ? emission : OpaqueDiffuse[coord].rgb + OpaqueSpecular[coord].rgb + emission;
        // Match the FP16 opaque color target at L1 before weighting this path.
        uint3 bits = f32tof16(combined);
        bits -= uint3(abs(f16tof32(bits)) > abs(combined));
        radiance = f16tof32(bits);
    }
    else
        radiance = OpaqueColor[coord].rgb;
    return all(isfinite(radiance)) ? float4(radiance * saturate(confidence * 1000), confidence) : 0;
}

float4 GlassReadTransmission(RtgiSurface hit)
{
    GlassProjection p;
    if (!GlassProjectOpaque(hit, p))
        return 0;
    return GlassOpaqueRadiance(p.coord, saturate((.01 - max(p.error, 0)) * 200));
}

float4 GlassReadReflection(RtgiSurface hit, uint2 pixel)
{
    GlassProjection p;
    if (!GlassProjectOpaque(hit, p))
        return 0;
#if VRRT_DUAL_NORMAL
    const float3 normal = DecodeRasterNs(OpaqueNormal.Load(int3(p.coord, 0)));
#else
    const float3 normal = OpaqueNormal[p.coord].xyz;
#endif
    float2 edge = saturate(p.uv * 10) * saturate((1 - p.uv) * 10);
    float2 delta = p.uv * RtgiTexSize - (float2(pixel) + .5);
    float3 axis = dot(RtgiSunDirCosR.xyz, RtgiSunDirCosR.xyz) > .1 ? RtgiSunDirCosR.xyz : float3(.31, .83, .46);
    float confidence = saturate((.01 - abs(p.error)) * 200);
    confidence *= edge.x * edge.y * saturate((length(delta) - 1) * .5);
    confidence *= float(dot(hit.shadingNormal, axis) * dot(normal, axis) > 0);
    return GlassOpaqueRadiance(p.coord, confidence);
}

float3 GlassShadeDirect(RtgiSurface hit, uint2 pixel, uint seed, SurfaceFootprint footprint, float4 history)
{
#if !VRRT_NO_INTEROBJECT_BOUNCE
    if (RtgiUnit(pixel, seed, 0, 57) < history.a)
        return history.rgb;
#endif
    RtgiDirectResult direct;
    RtgiEnvironmentResult environment;
    float3 radiance = hit.emission + RtgiEvaluateP1(hit, pixel, seed, 0, 1, footprint, direct, environment).estimate;
#if VRRT_NO_INTEROBJECT_BOUNCE
    return radiance;
#else
    return max(history.rgb, radiance);
#endif
}

float3 GlassShadeOpaque(RtgiSurface hit, uint2 pixel, uint seed, SurfaceFootprint footprint, float4 history)
{
#if !VRRT_NO_INTEROBJECT_BOUNCE
    float3 radiance;
    if (RtgiUnit(pixel, seed, 0, 56) >= history.a && (RcControls.y & 2u) &&
        CachedQueryWorldRadiance(hit, pixel, seed, 0, 0, radiance))
        return hit.emission + radiance;
#endif
    return GlassShadeDirect(hit, pixel, seed, footprint, history);
}

// Raster glass has no shared group of reflected hits. Sample opposite points
// inside one SHARC footprint to stabilize reflected cutout foliage.
float3 GlassShadeRasterCutout(RtgiSurface hit, uint2 pixel, uint seed, SurfaceFootprint footprint, float4 history)
{
    if (RtgiUnit(pixel, seed, 0, 56) >= history.a && (RcControls.y & 2u))
    {
        const float3 factor = CachedMaterialFactor(hit);
        const float3 jitter = CachedJitter(hit, pixel, seed, 1.5 * CachedVoxelSize(hit.position));
        float3 a, b;
        bool found = RadianceCacheQueryL2(hit.position + jitter, hit.geometricNormal, hit.view, factor, a);
        if (RadianceCacheQueryL2(hit.position - jitter, hit.geometricNormal, hit.view, factor, b))
            return hit.emission + (found ? .5 * (a + b) : b);
        if (found)
            return hit.emission + a;
        if (RadianceCacheQueryL2(hit.position, hit.geometricNormal, hit.view, factor, a))
            return hit.emission + a;
    }
    return GlassShadeDirect(hit, pixel, seed, footprint, history);
}

struct GlassRay
{
    float3 direction;
    float3 throughput;
    float3 radiance;
    GlassMedia media;
    uint medium;
    uint reflections;
};

struct GlassEndpoint
{
    RtgiSurface hit;
    SurfaceFootprint footprint;
    float3 throughput;
    float4 history;
    uint seed;
};

void GlassTransmit(RtgiSurface hit, SurfaceFootprint footprint, uint2 pixel, uint seed, GlassStep step,
                   inout GlassRay ray)
{
#if !GLASS_FULL_TRANSMISSION
    if (step.transmission < 1)
    {
#if VRRT_NO_INTEROBJECT_BOUNCE
        if (ray.reflections == 0)
            ray.radiance += ray.throughput * (1 - step.transmission) * GlassShadeDirect(hit, pixel, seed, footprint, 0);
        else if (ray.reflections == 1)
            ray.radiance += ray.throughput * (1 - step.transmission) * hit.emission;
#else
        ray.radiance += ray.throughput * (1 - step.transmission) *
                        GlassShadeOpaque(hit, pixel, seed, footprint, GlassReadTransmission(hit));
#endif
    }
    ray.throughput *= step.transmission;
#endif
    // Thin transmission is tinted at the surface. Volumes absorb along each ray segment.
    if (GLASS_ONLY_SHEETS || RtgiMaterials[hit.materialIndex].thickness == 0)
        ray.throughput *= hit.albedo;
    ray.media = step.nextMedia;
    ray.medium = step.nextMedium;
    ray.direction = step.refracted;
}

GlassRay GlassFirstReflection(GlassStep first)
{
    GlassRay ray = (GlassRay)0;
    ray.direction = first.reflected;
    ray.throughput = first.fresnel;
    ray.media = GLASS_EMPTY_MEDIA;
    ray.medium = AIR;
    ray.reflections = 1;
    return ray;
}

GlassRay GlassFirstTransmission(RtgiSurface hit, SurfaceFootprint footprint, uint2 pixel, GlassStep first)
{
    GlassRay ray = (GlassRay)0;
    ray.throughput = 1 - first.fresnel;
    GlassTransmit(hit, footprint, pixel, RtgiFrameSeed, first, ray);
    return ray;
}

// W is distance from a planar pane to the virtual image used for reprojection.
float4 GlassPath(RtgiSurface hit, SurfaceFootprint footprint, uint2 pixel, GlassRay path,
                 out GlassEndpoint endpoint, out uint reflectedCutout)
{
    // Preserve one stratum per pixel in each 4x4 block. Independent block
    // phases keep a whole row of identical glasses from changing lobes together.
    const uint tilePhase = RtgiPcg((pixel.x >> 2) + 65537u * (pixel.y >> 2));
    const float bayer = ml::Sequence::Bayer4x4(pixel, GlassFrameIndex + tilePhase);
    const float subStratum = (float((tilePhase >> 8) & 65535u) / 65536.0 - .5) / 16.0;
    endpoint = (GlassEndpoint)0;
    reflectedCutout = 0;
    bool reflection = path.reflections != 0;
    bool trackDistance = (hit.flags & GLASS_PLANAR_SHEET) != 0;
    const bool planarReflection = reflection && trackDistance;
    float imageDistance = 0;
    [loop] for (uint event = 0; event < GLASS_MAX_EVENTS; ++event)
    {
        uint seed = RtgiFrameSeed ^ (0x9e3779b9u * event);
        if (event != 0)
        {
            float2 sampleNormal = float2(RtgiUnit(pixel, seed, 0, 52), RtgiUnit(pixel, seed, 0, 53));
            GlassStep step = GlassScatter(hit, path.media, sampleNormal, path.medium);
            reflection = frac(bayer + subStratum + ml::Sequence::Halton(event + 1, 3)) < step.fresnel;
            if (trackDistance)
            {
                // Straight transmission preserves the virtual ray. A later bend ends it.
                trackDistance = !reflection && (GLASS_ONLY_SHEETS || RtgiMaterials[hit.materialIndex].thickness == 0);
#if !GLASS_FULL_TRANSMISSION
                if (step.transmission < .99)
                    trackDistance = false;
#endif
            }
            if (reflection)
            {
                path.reflections++;
                path.direction = step.reflected;
            }
            else
                GlassTransmit(hit, footprint, pixel, seed, step, path);
        }
        if (all(path.throughput <= 0))
            break;
        float3 direction = path.direction;
        float3 origin = GlassSpawn(hit, direction);
        RayFootprint ray = ParallelFootprint(footprint);
        uint mask = event + 1 == GLASS_MAX_EVENTS ? RTGI_OPAQUE_MASK : GLASS_AND_OPAQUE;
        RayQuery<RAY_FLAG_NONE> query;
        if (!GlassIntersect(origin, direction, RtgiSampling.z, mask, ray, query))
        {
            if (trackDistance)
                imageDistance = 1e10; // Environment at infinity.
#if VRRT_NO_INTEROBJECT_BOUNCE
            if (path.reflections <= 1)
#endif
                if (RtgiCounts.z != 0 && !(RtgiTransportFlags & 4u))
                    path.radiance += path.throughput * RtgiEnvironmentRadiance(direction);
            break;
        }
        const float distance = query.CommittedRayT();
        if (trackDistance)
            imageDistance += distance;
        if (path.medium != AIR)
            path.throughput *= exp(-RtgiMaterials[path.medium].absorption * distance);
        // Refraction can read the opaque image before reconstructing the endpoint.
        const uint instance = query.CommittedInstanceID();
        const uint material = RtgiInstances[instance].materialIndex;
        const bool opaque = RtgiMaterials[material].transmission == 0;
        float4 history = 0;
#if VRRT_NO_INTEROBJECT_BOUNCE
        if (opaque && path.reflections == 0 && (RcControls.y & 1u))
#else
        if (opaque && !reflection && (RcControls.y & 1u))
#endif
        {
            RtgiSurface projected = (RtgiSurface)0;
            projected.instanceIndex = instance;
            projected.position = origin + distance * direction;
            history = GlassReadTransmission(projected);
            if (history.a == 1)
                return float4(path.radiance + path.throughput * history.rgb, imageDistance);
        }
        float3x3 normals;
        if (!GlassReconstructBoundary(instance, query.CommittedPrimitiveIndex(), query.CommittedTriangleBarycentrics(),
                                      RTGI_COMMITTED_TO_WORLD(query), RTGI_COMMITTED_FROM_WORLD(query), origin,
                                      direction, distance, ray, hit, normals))
            break;
#if RTGI_SIMPLE_CONE
        footprint = AdvanceMaterialRayCone(ray, distance);
#else
        footprint.dx = NeighborHitOffset(origin, direction, distance, ray.originDx, ray.directionDx, hit.position,
                                         hit.geometricNormal);
        footprint.dy = NeighborHitOffset(origin, direction, distance, ray.originDy, ray.directionDy, hit.position,
                                         hit.geometricNormal);
#endif
        if (opaque)
        {
            if (planarReflection && trackDistance && RtgiMaterials[hit.materialIndex].alphaMode == 1u)
                reflectedCutout = hit.materialIndex + 1;
#if VRRT_NO_INTEROBJECT_BOUNCE
            if (path.reflections == 0)
                path.radiance += path.throughput * GlassShadeDirect(hit, pixel, seed, footprint, history);
            else if (path.reflections == 1)
                path.radiance += path.throughput * hit.emission;
#else
            if (reflection)
                history = GlassReadReflection(hit, pixel);
            endpoint.hit = hit;
            endpoint.footprint = footprint;
            endpoint.throughput = path.throughput;
            endpoint.history = history;
            endpoint.seed = seed;
#endif
            break;
        }
    }
    return float4(path.radiance, imageDistance);
}

struct GlassOutput
{
    float4 color : SV_Target0;
    float4 motion : SV_Target1;
};

bool PrepareGlassPixel(uint2 pixel, float depth, uint instance, uint primitive, float2 bary,
                       out RtgiSurface hit, out SurfaceFootprint footprint, out GlassStep first)
{
    footprint = (SurfaceFootprint)0;
    first = (GlassStep)0;
    float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    float3 eye = RtgiCameraPos.xyz;
    float3 world = GlassUnproject(uv, depth);
    float3 direction = normalize(world - eye);
    RayFootprint ray = (RayFootprint)0;
#if RTGI_SIMPLE_CONE
    ray = CameraRayCone(RtgiTexSize, RtgiInvViewProj);
#else
    ray.directionDx = normalize(GlassUnproject(uv + float2(1 / RtgiTexSize.x, 0), .5) - eye) - direction;
    ray.directionDy = normalize(GlassUnproject(uv + float2(0, 1 / RtgiTexSize.y), .5) - eye) - direction;
#endif
#if RTGI_IDENTITY_INSTANCES
    float3x4 model = RtgiIdentityTransform, inverseModel = RtgiIdentityTransform;
#else
    RtgiInstanceTransform transform = RtgiTransforms[instance];
    float3x4 model = (float3x4)transform.model, inverseModel = (float3x4)transform.inverseModel;
#endif
    float3x3 normals;
    if (!GlassReconstructBoundary(instance, primitive, bary, model, inverseModel, eye, direction,
                                  length(world - eye), ray, hit, normals))
        return false;
    if (GlassUseOpticalMotion && GlassIsPlanarSheet(hit, normals))
        hit.flags |= GLASS_PLANAR_SHEET;
    footprint = CameraSurfaceFootprint(uv, RtgiTexSize, hit.position, hit.geometricNormal, eye, RtgiInvViewProj);
    float2 sampleNormal = float2(RtgiUnit(pixel, RtgiFrameSeed, 0, 52), RtgiUnit(pixel, RtgiFrameSeed, 0, 53));
    first = GlassScatter(hit, GLASS_EMPTY_MEDIA, sampleNormal);
#if !GLASS_FULL_TRANSMISSION
    if (first.transmission < .99)
        hit.flags &= ~GLASS_PLANAR_SHEET;
#endif
    return true;
}

float4 GlassMotion(GlassVertex v)
{
    if (v.previous.w > 1e-6 && all(isfinite(v.previous)))
    {
        float3 previous = v.previous.xyz / v.previous.w;
        float2 previousUv = previous.xy * float2(.5, -.5) + .5;
        float2 currentUv = v.current.xy / v.current.w * float2(.5, -.5) + .5;
        return float4(currentUv - previousUv, previous.z, 1);
    }
    return 0;
}

float4 PlanarGlassMotion(float4 front, uint2 pixel, float depth, float4 reflected, float4 transmitted)
{
    if (front.w <= 0)
        return front;
    front.w = 2; // Identify the planar layer even when the camera is stationary.
    if (!GlassCameraTranslated)
        return front;
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    float3 position = GlassUnproject(uv, depth);
    float4 previous = mul(GlassPreviousViewProj, float4(position, 1));
    if (previous.w <= 0)
        return front;
    float2 staticUv = previous.xy / previous.w * float2(.5, -.5) + .5;
    // Moving panes also move the virtual image. Keep the object's own motion in that case.
    if (any(abs((uv - front.xy - staticUv) * RtgiTexSize) > .5))
        return front;

    // A plane mirror places the virtual hit one reflected ray length behind the pane.
    // Thin transmission follows the eye ray. Blend their parallaxes by visible radiance.
    const float3 luma = float3(.2126, .7152, .0722);
    float2 weights = float2(dot(reflected.rgb, luma), dot(transmitted.rgb, luma));
    float2 distances = float2(reflected.w, transmitted.w);
    float eyeDistance = max(length(position - RtgiCameraPos.xyz), 1e-5);
    float2 parallaxByPath = distances / (eyeDistance + distances);
    float energy = weights.x + weights.y;
    // Both stochastic estimates may be black on a leaf. Its geometric motion
    // still exists; a zero sum must not select the near window's velocity.
    float parallax = energy > 1e-7 ? dot(weights, parallaxByPath) / energy
                                   : (distances.x > 0 ? parallaxByPath.x : parallaxByPath.y);
    // Homogeneous form of projecting P + (P-eye) * hitDistance/eyeDistance.
    previous -= parallax * GlassEyeInPreviousClip;
    if (previous.w <= 1e-6)
        return front;
    front.xy = uv - (previous.xy / previous.w * float2(.5, -.5) + .5);
    return front;
}

[earlydepthstencil] GlassOutput PSGlass(GlassVertex v, uint primitive : SV_PrimitiveID,
                                        float3 bary : SV_Barycentrics)
{
    PSGlassDepth(v);
    uint2 pixel = uint2(v.position.xy);
    if (CameraDepthBehindOrEqual(v.position.z, OpaqueDepth[pixel]))
        discard;
    RtgiSurface hit;
    SurfaceFootprint footprint;
    GlassStep first;
    if (!PrepareGlassPixel(pixel, v.position.z, GlassInstance, primitive, bary.yz, hit,
                           footprint, first))
        discard;
    GlassRay rays[2];
    rays[0] = GlassFirstReflection(first);
    rays[1] = GlassFirstTransmission(hit, footprint, pixel, first);
    float4 paths[2];
    [loop] for (uint lobe = 0; lobe < 2; ++lobe)
    {
        GlassEndpoint endpoint;
        uint unusedCutout;
        paths[lobe] = GlassPath(hit, footprint, pixel, rays[lobe], endpoint, unusedCutout);
#if !VRRT_NO_INTEROBJECT_BOUNCE
        if (endpoint.hit.flags & RTGI_SURFACE_VALID)
        {
            float3 radiance;
            if (rays[lobe].reflections && (hit.flags & GLASS_PLANAR_SHEET) &&
                RtgiMaterials[endpoint.hit.materialIndex].alphaMode == 1u)
                radiance = GlassShadeRasterCutout(endpoint.hit, pixel, endpoint.seed, endpoint.footprint,
                                                  endpoint.history);
            else
                radiance = GlassShadeOpaque(endpoint.hit, pixel, endpoint.seed, endpoint.footprint, endpoint.history);
            paths[lobe].rgb += endpoint.throughput * radiance;
        }
#endif
    }
    GlassOutput o;
    o.color = float4(paths[0].rgb + paths[1].rgb, 1);
    o.motion = GlassMotion(v);
    if (hit.flags & GLASS_PLANAR_SHEET)
        o.motion = PlanarGlassMotion(o.motion, pixel, v.position.z, paths[0], paths[1]);
    return o;
}

struct GlassVisibilityOutput
{
    uint4 surface : SV_Target0;
    float4 motion : SV_Target1;
};

GlassVisibilityOutput PSGlassVisibility(GlassVertex v, uint primitive : SV_PrimitiveID,
                                        float3 bary : SV_Barycentrics)
{
    PSGlassDepth(v);
    GlassVisibilityOutput o;
    o.surface = uint4(GlassInstance, primitive, asuint(bary.yz));
    o.motion = GlassMotion(v);
    return o;
}

Texture2D<float> GlassDepth : register(t7, space2);
Texture2D<uint4> GlassSurface : register(t8, space2);
RWTexture2D<float4> GlassColorOut : register(u0, space2);
RWTexture2D<float4> GlassMotionOut : register(u1, space2);

// Two layers of warps trace separate first-interface lobes. Both contribute
// to the same pixel and share a single output write after the group barrier.
groupshared float4 reflectedPath[64];
groupshared uint reflectedCutoutMaterial[64];

// Reconstruct a cutout's reflected radiance before tone mapping. Each 2x2
// quad already traced four samples. A different material or depth is an edge.
float4 ReconstructReflectedCutout(uint slot)
{
    float4 center = reflectedPath[slot];
    uint material = reflectedCutoutMaterial[slot];
    if (!material)
        return center;
    float3 sum = center.rgb;
    float count = 1;
    const uint neighborOffsets[] = {1u, 8u, 9u}; // adjacent x, y, and diagonal in an 8-wide group
    [unroll] for (uint i = 0; i < 3; ++i)
    {
        uint other = slot ^ neighborOffsets[i];
        float4 neighbor = reflectedPath[other];
        if (reflectedCutoutMaterial[other] == material && abs(neighbor.w - center.w) < .04 * center.w)
        {
            sum += neighbor.rgb;
            count += 1;
        }
    }
    return float4(sum / count, center.w);
}

[numthreads(8, 8, 2)]
void CSGlass(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID)
{
    uint2 pixel = id.xy;
    uint slot = local.y * 8 + local.x;
    bool reflection = local.z == 0;
    float depth = all(pixel < uint2(RtgiTexSize)) ? GlassDepth[pixel] : CameraFarDeviceZ;
    float4 path = 0;
    uint cutout = 0;
    bool planar = false;
    bool shaded = false;
    if (CameraDepthHasSurface(depth) && CameraDepthBefore(depth, OpaqueDepth[pixel]))
    {
        uint4 surface = GlassSurface[pixel];
        RtgiSurface hit;
        SurfaceFootprint footprint;
        GlassStep first;
        shaded = PrepareGlassPixel(pixel, depth, surface.x, surface.y, asfloat(surface.zw), hit, footprint,
                                   first);
        if (shaded)
        {
            planar = (hit.flags & GLASS_PLANAR_SHEET) != 0;
            GlassRay ray;
            if (reflection)
                ray = GlassFirstReflection(first);
            else
                ray = GlassFirstTransmission(hit, footprint, pixel, first);
            GlassEndpoint endpoint;
            path = GlassPath(hit, footprint, pixel, ray, endpoint, cutout);
#if !VRRT_NO_INTEROBJECT_BOUNCE
            if (endpoint.hit.flags & RTGI_SURFACE_VALID)
                path.rgb += endpoint.throughput *
                            GlassShadeOpaque(endpoint.hit, pixel, endpoint.seed, endpoint.footprint, endpoint.history);
#endif
        }
    }
    if (reflection)
    {
        reflectedPath[slot] = path;
        reflectedCutoutMaterial[slot] = cutout;
    }
    GroupMemoryBarrierWithGroupSync();
    if (!reflection && CameraDepthHasSurface(depth))
    {
        if (shaded)
        {
            float4 reflected = ReconstructReflectedCutout(slot);
            GlassColorOut[pixel] = float4(reflected.rgb + path.rgb, 1);
            if (planar)
                GlassMotionOut[pixel] = PlanarGlassMotion(GlassMotionOut[pixel], pixel, depth, reflected, path);
        }
        else
            GlassMotionOut[pixel] = float4(0, 0, 0, -1);
    }
}
