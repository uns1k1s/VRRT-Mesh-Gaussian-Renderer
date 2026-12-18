// Resolve the total path count before preparing the full-resolution REBLUR input.
struct QualityGuide
{
    float3 normal;
    float viewZ;
    bool valid;
};

void StoreQualitySignal(uint2 p, QualityGuide guide, inout float4 diffuse, float4 specular)
{
#if VRRT_PSR
    if (guide.valid && PsrRasterPlane(RtgiMaterial[p]) && NrdMaterialOut[p].a >= 0)
    {
        const float4 mr = NrdMaterialOut[p];
        const float4 nr = NRD_FrontEnd_UnpackNormalAndRoughness(PreparedNormal[p]);
        const float2 uv = (float2(p) + .5) / RtgiTexSize;
        const float4 wh = mul(RtgiInvViewProj, float4(uv * float2(2, -2) + float2(-1, 1), RtgiDepth[p], 1));
        const float3 plane = wh.xyz / wh.w;
        const float3 view = normalize(RtgiCameraPos.xyz - plane);
        const float3 ng = DecodeRasterNg(RtgiNormal[p]);
        const float3 virtualHit = RtgiCameraPos.xyz + (plane - RtgiCameraPos.xyz) * (PreparedViewZ[p] * wh.w);
        const float hitViewZ = mul(NrdViewProj, float4(PsrReflectPoint(virtualHit, plane, ng), 1)).w;
        float3 df, sf;
        const float3 albedo = mr.rgb * (1 - mr.a);
        const float3 f0 = lerp(.04.xxx, mr.rgb, mr.a);
        const float3 applies = float3(albedo > 0) * float3(f0 < 1);
        NRD_MaterialFactors(nr.xyz, view, albedo, f0, nr.w, df, sf);
        PreparedDiffuse[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            min(diffuse.rgb / df * applies, 65504),
            REBLUR_FrontEnd_GetNormHitDist(diffuse.w, hitViewZ, float3(3, .1, 20), 1), false);
        PreparedSpecular[p] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            min(specular.rgb / sf, 65504),
            REBLUR_FrontEnd_GetNormHitDist(specular.w, hitViewZ, float3(3, .1, 20), nr.w), false);
        NrdFlagsOut[p] = f32tof16(min(diffuse.w, 65504.)) | (f32tof16(min(specular.w, 65504.)) << 16);
        return;
    }
#endif
    float4 material = RtgiMaterial[p];
    float3 color = RtgiAlbedo[p].rgb;
    bool applicable = any((1 - lerp(.04.xxx, color, material.b)) * (1 - material.b) * color > 0);
    if (!applicable)
        diffuse.w = 0;
    if (guide.valid)
    {
        uint flags = 1 | 4 | 16 | NrdInfo.w | (applicable ? 2u : 0u) | (diffuse.w >= 65504 ? 128u : 0u) |
                     (specular.w >= 65504 ? 256u : 0u);
        PrepareReblur(p, diffuse, specular, float4(guide.normal, material.g), float4(color, material.b),
                      guide.viewZ, flags);
        NrdFlagsOut[p] = f32tof16(min(diffuse.w, 65504.)) | (f32tof16(min(specular.w, 65504.)) << 16);
#if VRRT_PSR
        if (HasRasterNrdMotion())
            NrdMotionOut[p] = CachedMotion[p];
        else
            StoreNrdMotion(p, CachedMotion[p], guide.viewZ);
#else
        if (!HasRasterNrdMotion())
            StoreNrdMotion(p, CachedMotion[p], guide.viewZ);
#endif
    }
    else
    {
        PreparedDiffuse[p] = PreparedSpecular[p] = 0;
        PreparedNormal[p] = NRD_FrontEnd_PackNormalAndRoughness(float3(0, 0, 1), 0, 0);
        PreparedViewZ[p] = 1e6;
        NrdFlagsOut[p] = 0xffffffffu;
#if VRRT_PSR
        NrdMotionOut[p] = 0;
#else
        if (!HasRasterNrdMotion())
            NrdMotionOut[p] = 0;
#endif
    }
}

QualityGuide QualityEmptyGuide(uint2 p)
{
    QualityGuide guide;
    float depth = RtgiDepth[p];
    guide.valid = CameraSurfaceValid(depth, RtgiRasterSurface[p].x);
    guide.normal = DecodeRasterNs(RtgiNormal.Load(int3(p, 0)));
    guide.viewZ = LinearZ(depth, DepthAB);
    return guide;
}

struct ResolvedSignal
{
    float4 diffuse;
    float4 specular;
    float4 first;
    uint lobes;
};

ResolvedSignal FinishQualityPixel(uint2 p, uint sequence, MomentSum sum, QualityGuide guide)
{
    uint complete = sum.nd + sum.ns;
    NextSequence[p] = sequence + complete;
    float inv = rcp(max(complete, 1u));
    float4 diffuse = float4(sum.diffuse * inv, sum.diffuseT / max(sum.ndHit, 1u));
    float4 specular = float4(sum.specular * inv, sum.specT);
    StoreQualitySignal(p, guide, diffuse, specular);
    const ResolvedSignal signal = {diffuse, specular, sum.first, sum.nd | (sum.ns << 8)};
    return signal;
}
