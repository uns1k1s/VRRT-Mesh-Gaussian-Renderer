// Project-owned NRD glue. Official helpers are supplied by the external SDK.
#include "NRD.hlsli"
#include "vrrt/raster_identity.hlsli"
#include "cached_nrd_remodulate.hlsli"
#include "cached_reblur_guides.hlsli"
Texture2D<float4> RawDiffuse : register(t0);
Texture2D<float4> RawSpecular : register(t1);
Texture2D<float4> NormalRoughness : register(t2);
Texture2D<float> ViewZ : register(t3);
Texture2D<float4> Material : register(t4);
Texture2D<float4> Motion : register(t5);
Texture2D<uint> Flags : register(t6);
Texture2D<float4> FilteredDiffuse : register(t7);
Texture2D<float4> FilteredSpecular : register(t8);
Texture2D<float4> Validation : register(t9);
Texture2D<float4> Reflection : register(t10);
Texture2D<float> Depth : register(t11);
Texture2D<float4> ReflectionAux : register(t12);
Texture2D<float4> GBufferMaterial : register(t13);
Texture2D<float4> DirectDiffuse : register(t14);
Texture2D<float4> DirectTotal : register(t15);
Texture2D<float> DirectDiffuseDistance : register(t16);
Texture2D<float> DirectSpecularDistance : register(t17);
Texture2D<float4> MeshDirectDiffuse : register(t18);
Texture2D<float4> MeshDirectTotal : register(t19);
Texture2D<float4> DiffuseWithPrimarySun : register(t20);
Texture2D<float4> HighlightHistory : register(t21);
Texture2D<uint4> HighlightGuide : register(t22);
Texture2D<float4> PreviousSampleMean : register(t23);
Texture2D<uint> ReceiverId : register(t24);
uint HighlightReceiver(uint2 pixel)
{
    uint value = ReceiverId[pixel];
#if VRRT_GBUFFER_PRIMARY
    return RasterOwner(value);
#else
    return value;
#endif
}
RWTexture2D<float4> StationaryMean : register(u5);
// Direct PSO: surface guide for motion reprojection. Indirect PSO: FP32
// mean of the stationary reflected radiance. The passes own separate textures.
RWTexture2D<float4> HighlightHistoryAux : register(u4);
RWTexture2D<uint4> CurrentHighlightGuide : register(u4); // Direct-history PSO only.
RWTexture2D<float4> Out0 : register(u0);
RWTexture2D<float4> Out1 : register(u1);
RWTexture2D<float4> Out2 : register(u2);
RWTexture2D<float> OutZ : register(u3);
cbuffer Params : register(b0)
{
    uint4 Info;       // extent, mode (1 RELAX / 2 REBLUR), active diffuse | specular << 1
    float4 HitParams; // REBLUR A,B,C; reset
    float4 Eye;
    float4x4 InverseViewProj;
    uint4 Debug;
    float4 PreviousEye;
};
void FactorsAt(uint2 p, float4 nr, out float3 df, out float3 sf, out float3 dm, out float3 sm)
{
    const float4 m = Material[p];
    const float2 uv = (float2(p) + .5) / Info.xy;
    float4 world = mul(InverseViewProj, float4(uv * float2(2, -2) + float2(-1, 1), Depth[p], 1));
    world.xyz /= world.w;
    const float3 f0 = lerp(.04.xxx, m.rgb, m.a), albedo = m.rgb * (1 - m.a);
    NRD_MaterialFactors(nr.xyz, normalize(Eye.xyz - world.xyz), albedo, f0, nr.w, df, sf);
    const uint flags = Flags[p];
    // SDK stability floors never give energy to physical zero channels.
    dm = float3(albedo > 0) * float3(f0 < 1) * (((flags & 2) != 0 && (Info.w & 1) != 0) ? 1.0 : 0.0);
    sm = float3(f0 > 0) * (((flags & 4) != 0 && (Info.w & 2) != 0) ? 1.0 : 0.0);
    if ((flags & 65536u) != 0)
        sm = ((flags & 4) != 0 && (Info.w & 2) != 0) ? 1.0.xxx : 0.0.xxx;
}
void Factors(uint2 p, out float3 df, out float3 sf, out float3 dm, out float3 sm)
{
    FactorsAt(p, NormalRoughness[p], df, sf, dm, sm);
}
float4 DirectNormal(uint2 p)
{
    return float4(NormalRoughness[p].xyz, GBufferMaterial[p].g);
}
float DirectScale()
{
    return asfloat(Debug.z) > 0 ? asfloat(Debug.z) : 1.;
}
void DirectFactors(uint2 p, float4 nr, out float3 df, out float3 sf, out float3 dm, out float3 sm)
{
    FactorsAt(p, nr, df, sf, dm, sm);
    // Zero F0 does not imply zero specular BRDF: Schlick's grazing term
    // remains nonzero. Preserve the actual PBR direct-specular signal.
    sm = ((Flags[p] & 1) != 0 && (Info.w & 2) != 0) ? 1.0.xxx : 0.0.xxx;
}
void DirectComponents(uint2 p, out float3 d, out float3 s)
{
    float3 total = 0;
    d = 0;
    if ((Debug.w & 1) != 0)
    {
        total += DirectTotal[p].rgb;
        d += DirectDiffuse[p].rgb;
    }
    if ((Debug.w & 2) != 0)
    {
        total += MeshDirectTotal[p].rgb;
        d += MeshDirectDiffuse[p].rgb;
    }
    // Preserve the original FP32 aggregate, including its rounding at zero.
    d = min(d, total);
    s = total - d;
}
// Mesh NEE's selected emitter is not a BRDF-lobe tracking ray. Reuse the
// independent cosine-lobe guide from the diffuse signal, never the emitter distance.
float DirectDiffuseGuide(uint2 p)
{
    return (Debug.w & 6) != 0 ? RawDiffuse[p].w : DirectDiffuseDistance[p];
}

[numthreads(8, 8, 1)]
void CSPrepare(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    if (any(p >= Info.xy))
        return;
    const bool valid = (Flags[p] & 1) != 0;
    float3 df, sf, dm, sm;
    Factors(p, df, sf, dm, sm);
    float4 d = RawDiffuse[p], s = RawSpecular[p];
    d.rgb = valid ? d.rgb / df * dm : 0;
    s.rgb = valid ? s.rgb / sf * sm : 0;
    const bool cached = (Flags[p] & 65536u) != 0;
    const float4 nr = NormalRoughness[p];
    const float guideRoughness =
        cached && Info.z == 2 ? CachedReblurVectorGuide(NormalRoughness, p, Info.xy, nr, Material[p].a) : nr.w;
    if (cached)
    {
        d.rgb = min(d.rgb, 65504);
        s.rgb = min(s.rgb, 65504);
    }
    if (Info.z == 2)
    {
        d = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            d.rgb, REBLUR_FrontEnd_GetNormHitDist(d.w, ViewZ[p], HitParams.xyz, 1), false);
        s = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            s.rgb, REBLUR_FrontEnd_GetNormHitDist(s.w, ViewZ[p], HitParams.xyz, guideRoughness), false);
    }
    else
    {
        d = RELAX_FrontEnd_PackRadianceAndHitDist(d.rgb, d.w, false);
        s = RELAX_FrontEnd_PackRadianceAndHitDist(s.rgb, s.w, false);
    }
    if ((Info.w & 1) != 0)
        Out0[p] = d;
    if ((Info.w & 2) != 0)
        Out1[p] = s;
    const float materialID = cached ? (Material[p].a > .5 ? 1 : 0) : (any(dm) > 0 ? 1 : 0) + (any(sm) > 0 ? 2 : 0);
    Out2[p] = NRD_FrontEnd_PackNormalAndRoughness(valid ? nr.xyz : float3(0, 0, 1), guideRoughness, materialID);
    OutZ[p] = valid ? ViewZ[p] : 1e6; // sky outside the default 500000 denoising range
}

struct RemodulatedIndirect
{
    float3 diffuse, specular, primarySpecular;
    bool valid;
};

RemodulatedIndirect ReadIndirect(uint2 p)
{
    float3 df, sf, dm, sm;
    Factors(p, df, sf, dm, sm);
    const bool valid = (Flags[p] & 1) != 0;
    float4 d = 0, s = 0;
    if ((Info.w & 1) != 0)
        d = Info.z == 2 ? REBLUR_BackEnd_UnpackRadianceAndNormHitDist(FilteredDiffuse[p])
                        : RELAX_BackEnd_UnpackRadiance(FilteredDiffuse[p]);
    if ((Info.w & 2) != 0)
        s = Info.z == 2 ? REBLUR_BackEnd_UnpackRadianceAndNormHitDist(FilteredSpecular[p])
                        : RELAX_BackEnd_UnpackRadiance(FilteredSpecular[p]);
    float3 diffuse = valid ? d.rgb * df * dm : 0;
    if (valid && (Info.w & 1) != 0 && (Flags[p] & 32768u) != 0 && (Flags[p] & 65536u) == 0)
        diffuse += max(DiffuseWithPrimarySun[p].rgb - RawDiffuse[p].rgb, 0);
    float3 primarySpecular = 0;
    if (valid && (Info.w & 2) != 0 && (Flags[p] & 65536u) == 0)
        primarySpecular = min(Reflection[p].rgb, ReflectionAux[p].rgb);
    float3 specular = valid ? s.rgb * sf * sm + primarySpecular : 0;
    RemodulatedIndirect result = {diffuse, specular, primarySpecular, valid};
    return result;
}

void WriteIndirect(uint2 p, RemodulatedIndirect lighting)
{
    const float3 diffuse = lighting.diffuse;
    const float3 specular = lighting.specular;
    const float3 primarySpecular = lighting.primarySpecular;
    const bool valid = lighting.valid;
    if ((Info.w & 1) != 0)
        Out0[p] = float4(diffuse, RawDiffuse[p].a);
    if ((Info.w & 2) != 0)
        Out1[p] = float4(specular, Reflection[p].a);
    float3 color = diffuse;
    if (Debug.x == 1)
        color = DiffuseWithPrimarySun[p].rgb;
    if (Debug.x == 3)
        color = RawSpecular[p].rgb + primarySpecular;
    if (Debug.x == 4)
        color = specular;
    if (Debug.x == 6)
        color = Validation[p].rgb;
    if (Debug.x == 7)
        color = (RawDiffuse[p].w / (1 + RawDiffuse[p].w)).xxx;
    if (Debug.x == 8)
        color = (RawSpecular[p].w / (1 + RawSpecular[p].w)).xxx;
    if (Debug.x == 9)
        color = float3(Motion[p].xy * 10 + .5, Motion[p].w);
    if (Debug.x == 10)
        color = HitParams.w != 0 ? float3(1, 0, 0) : float3(0, 1, 0);
    if (Debug.x == 11)
        color = p.x < Info.x / 2 ? DiffuseWithPrimarySun[p].rgb : diffuse;
    if (Debug.x == 12)
        color = NormalRoughness[p].xyz * .5 + .5;
    if (Debug.x == 13)
        color = NormalRoughness[p].www;
    if (Debug.x == 14)
        color = (ViewZ[p] / (1 + ViewZ[p])).xxx;
    if (Debug.x != 0 && Debug.x != 5)
        Out2[p] = float4(valid ? color : 0, 1);
}
// The stock cached graph only exposes denoised lighting. Recreate the same
// physical factors from raster inputs, retaining the original lobe alpha values.
[numthreads(8, 8, 1)]
void CSRemodulateCached(uint3 id : SV_DispatchThreadID)
{
    uint2 p = id.xy;
    if (any(p >= Info.xy))
        return;
    uint guide = Flags[p];
    if (guide == 0x7fc00000u)
    {
        Out0[p] = Out1[p] = 0;
        return;
    }
    float2 uv = (p + .5) / Info.xy;
    float4 h = mul(InverseViewProj, float4(uv * float2(2, -2) + float2(-1, 1), Depth[p], 1));
    float4 diffuse, specular;
#if VRRT_DUAL_NORMAL
    RemodulateCachedLighting(guide, DecodeRasterNs(NormalRoughness.Load(int3(p, 0))), Eye.xyz - h.xyz / h.w,
                             Material[p].rgb,
#else
    RemodulateCachedLighting(guide, NormalRoughness[p].xyz, Eye.xyz - h.xyz / h.w, Material[p].rgb,
#endif
                             GBufferMaterial[p], FilteredDiffuse[p], FilteredSpecular[p], diffuse, specular);
    Out0[p] = diffuse;
    Out1[p] = specular;
}

[numthreads(8, 8, 1)]
void CSRemodulate(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Info.xy))
        return;
    WriteIndirect(id.xy, ReadIndirect(id.xy));
}

[numthreads(8, 8, 1)]
void CSRemodulateStationaryReflection(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    if (any(p >= Info.xy))
        return;
    RemodulatedIndirect lighting = ReadIndirect(p);
    if (lighting.valid && Material[p].w > .5)
    {
        // u4 belongs to the static reflection mean in this PSO. Reset at a
        // changed view or scene. Moving frames use the current REBLUR output.
        uint count = Debug.w >> 8;
        float3 mean = lighting.specular;
        if (count > 1)
            mean = lerp(HighlightHistoryAux[p].rgb, lighting.specular, rcp(float(count)));
        HighlightHistoryAux[p] = float4(mean, 1);
        lighting.specular = lerp(lighting.specular, mean, smoothstep(16., 64., float(count)));
    }
    WriteIndirect(p, lighting);
}

[numthreads(8, 8, 1)]
void CSPrepareDirect(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    if (any(p >= Info.xy))
        return;
    const bool valid = (Flags[p] & 1) != 0;
    const float4 nr = DirectNormal(p);
    float3 df, sf, dm, sm;
    DirectFactors(p, nr, df, sf, dm, sm);
    float3 diffuse, specular;
    DirectComponents(p, diffuse, specular);
    diffuse = valid ? diffuse / df * dm * DirectScale() : 0;
    specular = valid ? specular / sf * sm * DirectScale() : 0;
    const float dh = valid ? DirectDiffuseGuide(p) : 0, sh = valid ? DirectSpecularDistance[p] : 0;
    if (Info.z == 2)
    {
        Out0[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            diffuse, REBLUR_FrontEnd_GetNormHitDist(dh, ViewZ[p], HitParams.xyz, 1), false);
        Out1[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            specular, REBLUR_FrontEnd_GetNormHitDist(sh, ViewZ[p], HitParams.xyz, nr.w), false);
    }
    else
    {
        Out0[p] = RELAX_FrontEnd_PackRadianceAndHitDist(diffuse, dh, false);
        Out1[p] = RELAX_FrontEnd_PackRadianceAndHitDist(specular, sh, false);
    }
    const float materialID = (any(dm) > 0 ? 1 : 0) + (any(sm) > 0 ? 2 : 0);
    Out2[p] = NRD_FrontEnd_PackNormalAndRoughness(valid ? nr.xyz : float3(0, 0, 1), nr.w, materialID);
    OutZ[p] = valid ? ViewZ[p] : 1e6;
}
struct RemodulatedDirect
{
    float3 diffuse, specular, rawDiffuse, rawSpecular;
    float4 normalRoughness;
    bool valid;
};

RemodulatedDirect ReadDirect(uint2 p)
{
    const bool valid = (Flags[p] & 1) != 0;
    const float4 nr = DirectNormal(p);
    float3 df, sf, dm, sm;
    DirectFactors(p, nr, df, sf, dm, sm);
    const float3 d = Info.z == 2 ? REBLUR_BackEnd_UnpackRadianceAndNormHitDist(FilteredDiffuse[p]).rgb
                                 : RELAX_BackEnd_UnpackRadiance(FilteredDiffuse[p]).rgb;
    const float3 s = Info.z == 2 ? REBLUR_BackEnd_UnpackRadianceAndNormHitDist(FilteredSpecular[p]).rgb
                                 : RELAX_BackEnd_UnpackRadiance(FilteredSpecular[p]).rgb;
    const float3 diffuse = valid ? d * df * dm / DirectScale() : 0;
    float3 specular = valid ? s * sf * sm / DirectScale() : 0;
    float3 rawD, rawS;
    DirectComponents(p, rawD, rawS);
    RemodulatedDirect result = {diffuse, specular, rawD, rawS, nr, valid};
    return result;
}

void WriteDirect(uint2 p, RemodulatedDirect lighting)
{
    const float3 diffuse = lighting.diffuse, specular = lighting.specular;
    const float3 rawD = lighting.rawDiffuse, rawS = lighting.rawSpecular;
    const float4 nr = lighting.normalRoughness;
    const bool valid = lighting.valid;
    Out0[p] = float4(diffuse, valid ? 1 : 0);
    Out1[p] = float4(specular, valid ? 1 : 0);
    float3 color = diffuse + specular;
    if (Debug.x == 6)
        color = Validation[p].rgb;
    if (Debug.x == 7)
        color = (DirectDiffuseGuide(p) / (1 + DirectDiffuseGuide(p))).xxx;
    if (Debug.x == 8)
        color = (DirectSpecularDistance[p] / (1 + DirectSpecularDistance[p])).xxx;
    if (Debug.x == 9)
        color = float3(Motion[p].xy * 10 + .5, Motion[p].w);
    if (Debug.x == 10)
        color = HitParams.w != 0 ? float3(1, 0, 0) : float3(0, 1, 0);
    if (Debug.x == 12)
        color = nr.xyz * .5 + .5;
    if (Debug.x == 13)
        color = nr.www;
    if (Debug.x == 14)
        color = (ViewZ[p] / (1 + ViewZ[p])).xxx;
    if (Debug.x == 15)
        color = rawD;
    if (Debug.x == 16)
        color = diffuse;
    if (Debug.x == 17)
        color = rawS;
    if (Debug.x == 18)
        color = specular;
    if (Debug.x == 19)
        color = p.x < Info.x / 2 ? rawD + rawS : diffuse + specular;
    if (Debug.x != 0 && Debug.x != 5)
        Out2[p] = float4(valid ? color : 0, 1);
}

[numthreads(8, 8, 1)]
void CSRemodulateDirect(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Info.xy))
        return;
    WriteDirect(id.xy, ReadDirect(id.xy));
}

[numthreads(8, 8, 1)]
void CSRemodulateMeshHistory(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    if (any(p >= Info.xy))
        return;
    RemodulatedDirect lighting = ReadDirect(p);
    const float4 nr = lighting.normalRoughness;
    const bool valid = lighting.valid;
    const float3 rawS = lighting.rawSpecular;
    float3 specular = lighting.specular;
    const uint staticFrames = Debug.w >> 8;
    if (staticFrames > 0)
    {
        const bool metal = Material[p].w > .5;
        const bool trackSamples = (Debug.w & 32u) != 0 && metal && nr.w >= .45;
        // Preserve integer receiver identity and pack the two FP16 pairs losslessly
        // relative to the input normal/roughness. Signed depth labels metal.
        CurrentHighlightGuide[p] =
            valid ? uint4((Debug.w & 32u) != 0 ? HighlightReceiver(p) : 0, asuint((metal ? 1 : -1) * ViewZ[p]),
                          f32tof16(nr.x) | (f32tof16(nr.y) << 16), f32tof16(nr.z) | (f32tof16(nr.w) << 16))
                  : 0;
        if (valid && staticFrames == 1)
            StationaryMean[p] = float4(rawS, 1);
        if (valid && staticFrames > 1)
        {
            const float4 previous = StationaryMean[p];
            const float count = trackSamples ? min(16777215., previous.a + 1.) : float(staticFrames);
            const float3 previousMean = previous.rgb;
            const float3 mean = lerp(previousMean, rawS, rcp(count));
            StationaryMean[p] = float4(mean, count);
            // The spatial estimate only conditions the displayed warm-up frames.
            // Keeping the raw mean independent prevents recurrent blurring.
            const float spatialWeight = .65 * (1 - smoothstep(96., 256., count));
            const float previousWeight = .65 * (1 - smoothstep(96., 256., count - 1));
            if (staticFrames > 2 && previousWeight > .05)
            {
                // The previous published result is the same mixture. Recover
                // its filtered part and smooth only that term, at one texel.
                const float3 previousFiltered =
                    (HighlightHistory[p].rgb - (1 - previousWeight) * previousMean) / previousWeight;
                specular = lerp(max(previousFiltered, 0), specular, .125);
            }
            specular = lerp(mean, specular, spatialWeight);
        }
        else if (valid && metal && nr.w > .06 && (Debug.w & 16) != 0 && Motion[p].w != 0)
        {
            const float2 uv = (float2(p) + .5) / Info.xy;
            const float2 previous = (uv + Motion[p].xy) * Info.xy - .5;
            const int2 base = int2(floor(previous));
            const float expected = ViewZ[p] + Motion[p].z;
            const float2 fracPos = frac(previous);
            float3 sum = 0, rawHistory = 0;
            float support = 0, priorCount = 0;
            [unroll] for (int j = 0; j < 2; ++j)[unroll] for (int i = 0; i < 2; ++i)
            {
                const int2 q = base + int2(i, j);
                if (any(q < 0) || any(q >= int2(Info.xy)))
                    continue;
                const uint4 guide = HighlightGuide[q];
                const float z = asfloat(guide.y);
                if (z <= 0 || abs(z - expected) > max(.001, .007 * expected))
                    continue;
                if ((Debug.w & 32u) != 0 &&
                    (guide.x != HighlightReceiver(p) || abs(f16tof32(guide.w >> 16) - nr.w) > .04))
                    continue;
                const float3 normal =
                    float3(f16tof32(guide.z & 65535), f16tof32(guide.z >> 16), f16tof32(guide.w & 65535));
                const float alignment = dot(normal, nr.xyz);
                const float angularWidth = max(.0005, .12 * nr.w * nr.w);
                float w = saturate(1 - (1 - alignment) / angularWidth);
                w *= (i ? fracPos.x : 1 - fracPos.x) * (j ? fracPos.y : 1 - fracPos.y);
                sum += w * HighlightHistory[q].rgb;
                support += w;
                if (trackSamples)
                {
                    const float4 previous = PreviousSampleMean[q];
                    rawHistory += w * previous.rgb;
                    priorCount += w * previous.a;
                }
            }
            if (support > .25)
            {
                float4 world = mul(InverseViewProj, float4(uv * float2(2, -2) + float2(-1, 1), Depth[p], 1));
                const float3 receiverPosition = world.xyz / world.w;
                const float delta =
                    length(normalize(Eye.xyz - receiverPosition) - normalize(PreviousEye.xyz - receiverPosition));
                const float viewConfidence = saturate(1 - delta / max(.002, .75 * nr.w * nr.w));
                specular = lerp(specular, sum / support, .85 * support * viewConfidence);
                if (trackSamples)
                {
                    // Shorten history when the view-dependent GGX lobe moves or
                    // only part of the footprint belongs to the same receiver.
                    // A small angular change near the peak of a broad lobe
                    // changes its response quadratically. Reject sharp changes
                    // while allowing effective sample count to grow during travel.
                    const float motionFraction = 1 - viewConfidence;
                    const float sampleConfidence = 1 - motionFraction * motionFraction;
                    float retained = min(192., priorCount / support) * support * sampleConfidence;
                    const float count = retained + 1;
                    const float3 mean = lerp(rawHistory / support, rawS, rcp(count));
                    StationaryMean[p] = float4(mean, count);
                    // During warm-up RELAX is a better predictor than a short
                    // mean of sparse visibility samples. Match the stationary
                    // handover and keep a current-frame contribution in motion.
                    specular = lerp(specular, mean, .9 * smoothstep(48., 144., count) * support * viewConfidence);
                }
            }
        }
    }
    lighting.specular = specular;
    WriteDirect(p, lighting);
}

// Spatial reconstruction of rough-metal Mesh NEE. Filter irradiance-like
// values and reapply the center's color, keeping the temporal history independent.
[numthreads(8, 8, 1)]
void CSResolveMeshHighlight(uint3 id : SV_DispatchThreadID)
{
    int2 p = id.xy;
    if (any(id.xy >= Info.xy))
        return;
    float4 center = FilteredSpecular[p], m = Material[p], n = DirectNormal(p);
    if (center.w == 0 || m.w < .5 || n.w < .24)
    {
        Out1[p] = center;
        return;
    }
    float z = ViewZ[p];
    float3 tint = max(.08, lerp(.04.xxx, m.rgb, m.w));
    float3 sum = center.rgb;
    float weight = 1;
    [unroll] for (int j = -2; j <= 2; ++j)[unroll] for (int i = -2; i <= 2; ++i)
    {
        if (i == 0 && j == 0)
            continue;
        int2 q = p + int2(i, j);
        if (any(q < 0) || any(q >= int2(Info.xy)))
            continue;
        float4 qm = Material[q], qn = DirectNormal(q);
        float dz = abs(ViewZ[q] - z);
        if (abs(qm.w - m.w) > .04 || dz > z * .015 || abs(qn.w - n.w) > .09)
            continue;
        float4 light = FilteredSpecular[q];
        float w = light.a * exp(-.22 * float(i * i + j * j) - dz / max(.0001, z * .003) -
                                max(0, 1 - dot(n.xyz, qn.xyz)) / (.002 + .035 * n.w * n.w) - abs(n.w - qn.w) * 28);
        sum += w * light.rgb * tint / max(.08, lerp(.04.xxx, qm.rgb, qm.w));
        weight += w;
    }
    Out1[p] = float4(lerp(center.rgb, sum / weight, smoothstep(.24, .45, n.w)), center.w);
}
