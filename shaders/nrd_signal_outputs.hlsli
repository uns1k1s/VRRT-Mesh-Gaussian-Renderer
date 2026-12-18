cbuffer NrdSignalCB : register(b2)
{
    uint4 NrdInfo;
    float4 NrdParams;
    float4x4 NrdViewProj, NrdPreviousViewProj, NrdPreviousInverse;
    float4 NrdMotionJitter;
};
RWTexture2D<float4> NrdDiffuseOut : register(u20);
RWTexture2D<float4> NrdSpecularOut : register(u21);
RWTexture2D<float4> NrdNormalOut : register(u22);
RWTexture2D<float> NrdViewZOut : register(u23);
RWTexture2D<float4> NrdMaterialOut : register(u24);
RWTexture2D<float4> NrdMotionOut : register(u25);
RWTexture2D<float4> NrdDistancesOut : register(u26);
RWTexture2D<uint> NrdFlagsOut : register(u27);
RWTexture2D<float> NrdDirectSpecularDistance : register(u28);

#ifdef NRD_RUNTIME
#include "cached_reblur_guides.hlsli"
RWTexture2D<float4> PreparedDiffuse : register(u29);
RWTexture2D<float4> PreparedSpecular : register(u30);
RWTexture2D<float4> PreparedNormal : register(u31);
RWTexture2D<float> PreparedViewZ : register(u32);

// Match CSPrepare's reconstruction from raster depth. P0 from triangle barycentrics
// is used for the physical signals and can differ from this demodulation position.
void PrepareReblur(uint2 p, float4 d, float4 s, float4 nr, float4 m, float viewZ, uint flags)
{
    float2 uv = (float2(p) + .5) / RtgiTexSize;
    float4 world = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), RtgiDepth[p], 1));
    float3 view = normalize(RtgiCameraPos.xyz - world.xyz / world.w);
    float3 f0 = lerp(.04.xxx, m.rgb, m.a), albedo = m.rgb * (1 - m.a), df, sf;
    NRD_MaterialFactors(nr.xyz, view, albedo, f0, nr.w, df, sf);
    float3 dm = float3(albedo > 0) * float3(f0 < 1) * ((flags & 2u) != 0 ? 1.0 : 0.0);
    float3 sm = float3(f0 > 0) * ((flags & 4u) != 0 ? 1.0 : 0.0);
    // Cached input includes direct specular. Schlick's grazing term can be
    // nonzero even in a zero-F0 channel; NRD's material factor supplies its floor.
    if ((flags & 65536u) != 0)
        sm = (flags & 4u) != 0 ? 1.0.xxx : 0.0.xxx;
    const float3 hitParams = float3(3, .1, 20);
    bool cached = (flags & 65536u) != 0;
#if VRRT_DUAL_NORMAL
    float guideRoughness = cached ? CachedReblurRasterGuide(RtgiNormal, p, RtgiTexSize, nr, m.a) : nr.w;
#else
    float guideRoughness = cached ? CachedReblurVectorGuide(RtgiNormal, p, RtgiTexSize, nr, m.a) : nr.w;
#endif
    // Bound demodulated HDR before writing the reference FP16 signal format.
    float3 dr = d.rgb / df * dm, sr = s.rgb / sf * sm;
    if (cached)
    {
        dr = min(dr, 65504);
        sr = min(sr, 65504);
    }
    PreparedDiffuse[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
        dr, REBLUR_FrontEnd_GetNormHitDist(d.w, viewZ, hitParams, 1), false);
    PreparedSpecular[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
        sr, REBLUR_FrontEnd_GetNormHitDist(s.w, viewZ, hitParams, guideRoughness), false);
    float materialID = cached ? (m.a > .5 ? 1 : 0) : (any(dm) > 0 ? 1 : 0) + (any(sm) > 0 ? 2 : 0);
    PreparedNormal[p] = NRD_FrontEnd_PackNormalAndRoughness(nr.xyz, guideRoughness, materialID);
    PreparedViewZ[p] = viewZ;
}
#endif

bool HasRasterNrdMotion()
{
    return (NrdInfo.w & 131072u) != 0 && NrdParams.w != 0;
}

void StoreNrdMotion(uint2 p, float4 motion, float viewZ)
{
    float3 mv = 0;
    float motionValid = 0;
    if (NrdParams.w != 0 && motion.w != 0)
    {
        const float2 oldUv = (float2(p) + .5) / RtgiTexSize - motion.xy;
        const float4 oldWorld = mul(NrdPreviousInverse, float4(oldUv * float2(2, -2) + float2(-1, 1), motion.z, 1));
        if (abs(oldWorld.w) > 1e-12)
        {
            const float previousZ = mul(NrdPreviousViewProj, float4(oldWorld.xyz / oldWorld.w, 1)).w;
            // NRD convention: old = new + MV; z is linear ViewZprev - ViewZ.
            mv = float3(-motion.xy + NrdMotionJitter.xy, previousZ - viewZ);
            motionValid = all(isfinite(mv)) && previousZ > 0 ? 1 : 0;
            if (motionValid == 0)
                mv = 0;
        }
    }
    NrdMotionOut[p] = float4(mv, motionValid);
}
