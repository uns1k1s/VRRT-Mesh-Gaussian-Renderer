#ifndef VRRT_RAY_PREPARATION_HLSLI
#define VRRT_RAY_PREPARATION_HLSLI

#include "../rtgi_rng.hlsli"
#define VRRT_PUBLISH_RAY_INPUTS 1
#include "path_types.hlsli"
#include "path_sampling_math.hlsli"
#include "prepared_direction.hlsli"
#include "path_layout.hlsli"
#include "../ray_cone.hlsli"

Texture2D<float> RtgiDepth : register(t20);
Texture2D<float4> RtgiNormal : register(t21);
Texture2D<float4> RtgiMaterial : register(t22);
Texture2D<float4> RtgiAlbedo : register(t23);
Texture2D<uint> PreparedIdentity : register(t24);
Texture2D<uint> PreviousSequence : register(t25);
cbuffer PrepareConstants : register(b0)
{
    float4x4 RtgiInvViewProj;
    float4 RtgiCameraPos;
    float2 RtgiTexSize;
    uint PrepareInstanceCount;
    uint PrepareReserved;
};

#include "path_raster.hlsli"
RWStructuredBuffer<uint4> PreparedRayPlanes : register(u20);

struct VrrtPixelSamplingInputs
{
    float3 shadingNormal, geometricNormal, localView;
    float roughness, probability;
    uint surfaceFlags; // Bit 0 selects Gaussian spawn math.
    bool reflectionAllowed;
    uint firstSequence;
    float2 cameraCone;
    float3 spawnPoint;
    float originError;
};

float3x3 VrrtPrepareBasis(VrrtPixelSamplingInputs input)
{
    return ml::Geometry::GetBasis(input.shadingNormal);
}

float PrimaryPreparePixel(uint2 pixel, out VrrtPixelSamplingInputs input)
{
    input = (VrrtPixelSamplingInputs)0;
    const int3 p = int3(pixel, 0);
    const float depth = RtgiDepth.Load(p);
    const uint identity = PreparedIdentity.Load(p);
    if (!CameraSurfaceValid(depth, identity))
        return -1;
    const uint payload = identity >> 16;
    const float4 raster = RtgiMaterial.Load(p);
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    VrrtRayAnchor anchor;
    VrrtShadingFrame frame;
    VrrtLobeMaterial material;
    if (RasterSurfaceType(raster) == RASTER_SURFACE_GAUSSIAN)
    {
        input.surfaceFlags = 1;
        const float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
        if (!(world.w > 0) || !all(isfinite(world)))
            return -1;
        anchor = (VrrtRayAnchor)0;
        anchor.position = anchor.spawnPoint = world.xyz / world.w;
        anchor.originError = 1e-5 + .5 * f16tof32(payload);
        const float3 ns = DecodeRasterNs(RtgiNormal.Load(p));
        const float3 eye = RtgiCameraPos.xyz - anchor.position;
        if (!(dot(ns, ns) > 0 && dot(eye, eye) > 0) || !all(isfinite(anchor.position)))
            return -1;
        frame.view = normalize(eye);
        frame.geometricNormal = frame.shadingNormal = normalize(ns);
        material.albedo = RtgiAlbedo.Load(p).rgb;
        material.roughness = raster.g;
        material.metallic = raster.b;
        if (!all(isfinite(material.albedo)))
            return -1;
    }
    else if (!payload || payload > PrepareInstanceCount ||
             !VrrtLoadRasterMesh(pixel, depth, raster, anchor, frame, material))
        return -1;

    const SurfaceFootprint footprint = CameraSurfaceFootprint(
        uv, RtgiTexSize, anchor.position, frame.geometricNormal, RtgiCameraPos.xyz, RtgiInvViewProj);
    input.cameraCone = footprint.cone;
    input.spawnPoint = anchor.spawnPoint;
    input.originError = anchor.originError;
    input.shadingNormal = frame.shadingNormal;
    input.geometricNormal = frame.geometricNormal;
    input.roughness = material.roughness;
#if VRRT_CLASSIFY_REFLECTION
    const float metalLimit = .30f;
    if (material.roughness <= lerp(.12f, metalLimit, material.metallic))
        input.surfaceFlags |= PathMaterialFreshP1;
#endif
    input.localView = mul(VrrtPrepareBasis(input), frame.view);
    input.firstSequence = ResetHistory ? VrrtResetSequence() : PreviousSequence.Load(p);
    // Domain rejection suppresses traversal only. DI still owns a complete trial.
    input.reflectionAllowed =
        dot(frame.shadingNormal, frame.view) > 0 && dot(frame.geometricNormal, frame.view) > 0;
    return VrrtDiffuseProbability(frame, material);
}

bool VrrtPrepareSharedPath(uint2 pixel, uint ordinal, uint metadata, VrrtPixelSamplingInputs input)
{
    uint preparedLobe = VrrtUnknownPreparedLobe;
    uint state = VRRT_DIRECTION_INVALID;
    if (input.probability >= 0)
    {
        const uint trial = input.firstSequence + ordinal;
        const uint seed = Seed ^ trial;
        const bool specular = VrrtSpecularTrial(pixel, trial, input.probability);
        preparedLobe = asuint(input.probability) | (uint(specular) << 31);
        const float2 random = float2(RtgiUnit(pixel, seed, 0, 0), RtgiUnit(pixel, seed, 0, 1));
        const float3 chosen = VrrtLocalDirection(random, input.roughness, input.localView, specular);
        const float3 direction = mul(chosen, VrrtPrepareBasis(input));
        if (input.reflectionAllowed && chosen.z > 0 && input.localView.z > 0 &&
            dot(input.geometricNormal, direction) > 0 && dot(input.shadingNormal, direction) > 0)
        {
            const uint packed = EncodeVrrtDirection(direction);
            const float3 decoded = DecodeVrrtDirection(packed);
            // EncodeRasterOct reserves zero on both axes. Retain every legal raw
            // sample, including quantization crossings. DI consumes the original
            // packed code. Traversal precision on these paths needs review.
            if (packed > VRRT_DIRECTION_INVALID)
            {
                VrrtRayAnchor anchor = (VrrtRayAnchor)0;
                const bool gaussian = (input.surfaceFlags & 1u) != 0;
                anchor.rasterMesh = !gaussian;
                anchor.spawnPoint = input.spawnPoint;
                anchor.originError = input.originError;
                float3 offsetDirection = decoded;
                if (gaussian || abs(input.shadingNormal.z) < 1.e-6 || dot(input.geometricNormal, decoded) <= 0 ||
                    dot(input.shadingNormal, decoded) <= 0)
                    offsetDirection = direction;
                const float3 origin = VrrtOffsetRayDirection(anchor, input.geometricNormal, offsetDirection);
                SurfaceFootprint footprint = {input.cameraCone};
                RayFootprint ray = ParallelFootprint(footprint);
                SetMaterialRayCone(ray, specular ? input.roughness : 1);
                uint flags = PathPolicy(specular, input.roughness, input.probability);
#if VRRT_CLASSIFY_REFLECTION
                flags |= input.surfaceFlags & PathMaterialFreshP1;
#endif
                PreparedRayPlanes[metadata] = uint4(packed, flags, asuint(ray.cone));
                PreparedRayPlanes[metadata + PathCapacity] =
                    uint4(asuint(origin), asuint(specular ? input.roughness : 1.f));
                return true;
            }
        }
    }
    const bool known = preparedLobe != VrrtUnknownPreparedLobe;
    const bool spec = (preparedLobe >> 31) != 0;
    PreparedRayPlanes[metadata] =
        uint4(state, known ? PathPolicy(spec, input.roughness, input.probability) : 0, 0, 0);
    PreparedRayPlanes[metadata + PathCapacity] = 0;
    return input.probability != -1;
}

#endif
