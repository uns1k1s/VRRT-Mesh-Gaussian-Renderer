StructuredBuffer<float4x4> PsrPreviousTransforms : register(t42);
Texture2D<uint2> PsrPreviousIdentity : register(t41);

#if PSR_MIXED
#include "primary_normal.hlsli"
// The reflected image uses both NRD lobes. Keep the physical cosine sample
// separate, with the same mesh-emitter ownership as an ordinary diffuse ray.
float3 PsrDiffuseBounce(uint2 pixel, VrrtRayAnchor anchor, float3 ng, float3 view, SurfaceFootprint footprint,
                        float4 mr)
{
    const float3 ns = PrimaryEffectiveNormal(DecodeRasterNs(RtgiNormal[pixel]), ng, view);
    const VrrtShadingFrame frame = {ns, ng, view};
    const VrrtLobeMaterial material = {RtgiAlbedo[pixel].rgb, mr.g, mr.b};
    if (!any(material.albedo > 0))
        return 0;
    const uint seed = CachedPathInfo.w ^ VrrtSequence;
    const float2 random = float2(RtgiUnit(pixel, seed, 0, 0), RtgiUnit(pixel, seed, 0, 1));
    const BSDFSample sample = VrrtSingleDirection(frame, material, random, false);
    if (!(sample.flags & RTGI_SAMPLE_VALID) || !VrrtReflectionDomain(frame, sample.direction))
        return 0;
    RayFootprint ray = ParallelFootprint(footprint);
    SetMaterialRayCone(ray, 1);
    const GITracePolicy policy = {1, PathPolicy(false, mr.g, 1)};
    const float3 origin = VrrtOffsetRayDirection(anchor, ng, sample.direction);
    return sample.value * TraceGI(pixel, seed, origin, sample.direction, ray.cone, policy).Li;
}
#endif

void PsrStoreGuide(uint2 pixel, float3 plane, float3 ng, float3 localHit, float3 worldHit, uint instance,
                   VrrtShadingFrame frame, VrrtLobeMaterial material)
{
    const float3 virtualNormal = reflect(frame.shadingNormal, ng);
    const float4 current = mul(NrdViewProj, float4(PsrReflectPoint(worldHit, plane, ng), 1));
    const float3 oldHit = mul(PsrPreviousTransforms[instance], float4(localHit, 1)).xyz;
    const float4 previous = mul(NrdPreviousViewProj, float4(PsrReflectPoint(oldHit, plane, ng), 1));
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    const float2 oldUv = previous.xy / previous.w * float2(.5, -.5) + .5;
    // An out-of-range screen-space reprojection is rejected by the existing REBLUR tests.
    float4 motion = float4(3, 3, 0, 1);
    if (NrdParams.w != 0 && previous.w > 0 && all(isfinite(previous)) && all(oldUv >= 0) && all(oldUv < 1))
    {
        const uint2 oldIdentity = PsrPreviousIdentity[uint2(oldUv * RtgiTexSize)];
        if (oldIdentity.x == RasterOwner(RtgiRasterSurface[pixel]) && (oldIdentity.y & PsrPreviousPlane))
            motion = float4(oldUv - uv + NrdMotionJitter.xy, previous.w - current.w, 1);
    }
    PreparedViewZ[pixel] = current.w;
    PreparedNormal[pixel] =
        NRD_FrontEnd_PackNormalAndRoughness(virtualNormal, material.roughness, material.metallic > .5 ? 3 : 2);
    NrdMaterialOut[pixel] = float4(material.albedo, material.metallic);
    NrdMotionOut[pixel] = motion;
}

bool TracePsrTask(uint2 pixel, uint ordinal, uint flags, uint a, uint b)
{
    VrrtQueries = VrrtRoute = 0;
    const bool guideOnly = (flags & PsrGuideOnly) != 0;
    const bool writer = ordinal == 0;
    // Negative metalness denotes deterministic fallback. Resolve restores all P0 guides.
    if (writer)
        NrdMaterialOut[pixel] = float4(0, 0, 0, PsrFallback);
    const float2 uv = (float2(pixel) + .5) / RtgiTexSize;
    const float4 h = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), RtgiDepth[pixel], 1));
    const float3 plane = h.xyz / h.w;
    const float3 eye = RtgiCameraPos.xyz - plane;
    const float3 view = normalize(eye);
    float3 ng = DecodeRasterNg(RtgiNormal[pixel]);
    if (dot(ng, view) < 0)
        ng = -ng;
    const float3 rayDirection = reflect(-view, ng);
    VrrtRayAnchor mirror = (VrrtRayAnchor)0;
    mirror.rasterMesh = true;
    mirror.originError = max(length(eye) * 1e-4, 1e-4);
    mirror.position = plane;
    mirror.spawnPoint = plane + mirror.originError * view;
    const float3 origin = VrrtOffsetRayDirection(mirror, ng, rayDirection);
    const SurfaceFootprint camera =
        CameraSurfaceFootprint(uv, RtgiTexSize, plane, ng, RtgiCameraPos.xyz, RtgiInvViewProj);
    const RayFootprint ray = ParallelFootprint(camera);
    VrrtHitRef hit;
    float3x4 model, inverseModel;
    PathHitGeometry surface;
    VrrtShadingFrame frame;
    if (!VrrtClosest(origin, rayDirection, ray, hit, model, inverseModel))
    {
        if (writer && PsrBlurPlane(RtgiMaterial[pixel]) && RtgiCounts.z && !(RtgiTransportFlags & 4u))
        {
            float3 sky = RtgiEnvironmentRadiance(rayDirection);
            if (all(isfinite(sky)))
                NrdMaterialOut[pixel] = float4(clamp(sky, 0, 65504), PsrSky);
        }
        return guideOnly;
    }
    if (!LoadCacheGeometry(hit, model, inverseModel, origin, rayDirection, ray, surface, frame) ||
        surface.mat.transmission > 0 || any(surface.mat.emissiveRadiance > 0) ||
        (surface.roughness < .041 && surface.metallic > .941) || !VrrtReflectionDomain(frame, frame.shadingNormal))
        return guideOnly;
    VrrtRayAnchor anchor;
    if (!LoadSpawn(surface, hit.barycentrics, model, inverseModel, anchor))
        return guideOnly;
    const float3 localHit = VrrtInterpolate(surface.a, surface.b, surface.c, hit.barycentrics);
    const float3 worldHit = mul(model, float4(localHit, 1));
    const float4 virtualClip = mul(NrdViewProj, float4(PsrReflectPoint(worldHit, plane, ng), 1));
    if (!(virtualClip.w > 0) || !all(isfinite(virtualClip)))
        return guideOnly;
    const VrrtLobeMaterial material = LoadShadingMaterial(surface, hit.barycentrics);
    if (writer)
        PsrStoreGuide(pixel, plane, ng, localHit, worldHit, hit.instanceIndex, frame, material);
    if (guideOnly)
        return true;

    VrrtSequence = SequenceAt(pixel) + ordinal;
    VrrtSampleSeed = CachedPathInfo.w ^ VrrtSequence;
    const float pd = VrrtDiffuseProbability(frame, material);
    const bool specular = VrrtSpecularTrial(pixel, VrrtSequence, pd);
    const float q = rcp(specular ? 1 - pd : pd);
    const SurfaceFootprint footprint = AdvanceMaterialRayCone(ray, hit.distance);
    const float3 direct =
        VrrtDirect(pixel, specular, anchor, frame, material, footprint);
    const float2 random = float2(RtgiUnit(pixel, VrrtSampleSeed, 0, 0), RtgiUnit(pixel, VrrtSampleSeed, 0, 1));
    const BSDFSample sample = VrrtSingleDirection(frame, material, random, specular);
    float3 indirect = 0;
    float hitT = 0;
    if ((sample.flags & RTGI_SAMPLE_VALID) && VrrtReflectionDomain(frame, sample.direction))
    {
        RayFootprint bounceRay = ParallelFootprint(footprint);
        const float roughness = specular ? material.roughness : 1;
        SetMaterialRayCone(bounceRay, roughness);
        const GITracePolicy policy = {roughness,
                                      (PathPolicy(specular, material.roughness, pd) & ~PathRefine) | 0x80000000u};
        const GIResult gi =
            TraceGI(pixel, VrrtSampleSeed, VrrtOffsetRayDirection(anchor, frame.geometricNormal, sample.direction),
                    sample.direction, bounceRay.cone, policy);
        indirect = sample.value * gi.Li;
        hitT = gi.hitT;
    }
    const float3 rgb = (direct + indirect) * q;
    RayPlanes[b] = uint4(asuint(all(isfinite(rgb)) ? rgb : 0), asuint(hitT) | (uint(specular) << 31));
    // Plane B stores the P1 result. The freed direction and cone fields in plane A
    // carry P0 diffuse until DI and Resolve, without expanding the task.
#if PSR_MIXED
    const float4 mr = RtgiMaterial[pixel];
    if (mr.b < 1)
    {
        const float3 diffuse = PsrDiffuseBounce(pixel, mirror, ng, view, camera, mr);
        RayPlanes[a] = uint4(asuint(diffuse.x), flags | PsrCompleted, asuint(diffuse.yz));
        return true;
    }
#endif
    RayPlanes[a].y |= PsrCompleted;
    return true;
}
