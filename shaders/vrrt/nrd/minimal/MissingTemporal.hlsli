// Included inside TemporalAccumulation after the original plane, normal, screen
// and material tests. Each missing lane reads one verified history footprint.
if (gMissingCount[pixelPos] == 0)
{
    float4 geometry = float4(smbOcclusion0.z, smbOcclusion1.y, smbOcclusion2.y, smbOcclusion3.x);
    float4 validD = geometry * float4((smbInternalData & MissingDiffuseBit) == 0);
    float4 validS = geometry * float4((smbInternalData & MissingSpecularBit) == 0);
    float4 weightsD = Filtering::GetBilinearCustomWeights(smbBilinearFilter, validD);
    float4 weightsS = Filtering::GetBilinearCustomWeights(smbBilinearFilter, validS);
    float2 support = float2(dot(weightsD,1.0),dot(weightsS,1.0));
    float2 trust = support;
    #if NRD_HAS_DIFF
        if (gHasHistoryConfidence != 0 && NRD_SUPPORTS_HISTORY_CONFIDENCE)
            trust.x = min(trust.x, saturate(gIn_DiffConfidence.SampleLevel(gLinearClamp,smbPixelUv,0)));
    #endif
    #if NRD_HAS_SPEC
        if (gHasHistoryConfidence != 0 && NRD_SUPPORTS_HISTORY_CONFIDENCE)
            trust.y = min(trust.y, saturate(gIn_SpecConfidence.SampleLevel(gLinearClamp,smbPixelUv,0)));
    #endif
    bool2 hold = gResetHistory == 0 ? trust >= 0.5 : bool2(false,false);
    float2 age = 0;
    uint2 code = MissingUnknown;
    float4 d = 0, s = 0;
    float df = 0, sf = 0;
    float4 stableTaps = geometry;
    #if NRD_HAS_DIFF
        if (hold.x) {
            BicubicFilterNoCornersWithFallbackToBilinearFilterWithCustomWeights(
                NRD_PIXEL_POS(gHistory_Diff, saturate(smbPixelUv)*gRectSizePrev), gResourceSizeInvPrev,
                weightsD,false,gHistory_Diff,d,gHistory_DiffFast,df);
            d = ClampNegativeToZero(d); df = max(df,0.0);
            age.x = max(0.0,round(dot(float4(smbInternalData & 63u),weightsD) / support.x * trust.x) - 1.0);
            code.x = MissingHeldByte(age.x);
            stableTaps *= validD;
        }
    #endif
    #if NRD_HAS_SPEC
        if (hold.y) {
            BicubicFilterNoCornersWithFallbackToBilinearFilterWithCustomWeights(
                NRD_PIXEL_POS(gHistory_Spec, saturate(smbPixelUv)*gRectSizePrev), gResourceSizeInvPrev,
                weightsS,false,gHistory_Spec,s,gHistory_SpecFast,sf);
            s = ClampNegativeToZero(s); sf = max(sf,0.0);
            age.y = max(0.0,round(dot(float4((smbInternalData >> 6) & 63u),weightsS) / support.y * trust.y) - 1.0);
            code.y = MissingHeldByte(age.y);
            stableTaps *= validS;
        }
        NRD_SURFACE(gOut_SpecHitDistForTracking,pixelPos) = 0;
    #endif
    // Only disoccluded/low-confidence missing receivers run this search. Raw
    // geometry and Count remain available even when the prepass is disabled.
    if ((NRD_HAS_DIFF && !hold.x) || (NRD_HAS_SPEC && !hold.y)) {
        float2 total = 0;
        [loop] for (int ring = 1; ring <= 2; ++ring) {
            if ((!NRD_HAS_DIFF || hold.x || total.x > 0.0) && (!NRD_HAS_SPEC || hold.y || total.y > 0.0)) break;
            [unroll] for (uint k=0; k<8; ++k) {
                static const int2 offsets[8] = { int2(-1,0),int2(1,0),int2(0,-1),int2(0,1),
                    int2(-1,-1),int2(-1,1),int2(1,-1),int2(1,1) };
                int2 q = int2(pixelPos) + offsets[k]*ring;
                if (any(q<0) || any(q>gRectSizeMinusOne) || gMissingCount[q] == 0) continue;
                float z = UnpackViewZ(NRD_SURFACE(gIn_ViewZ,q));
                float mid;
                float4 nr = NRD_FrontEnd_UnpackNormalAndRoughness(NRD_SURFACE(gIn_Normal_Roughness,q),mid);
                float3 qv = Geometry::ReconstructViewPosition((float2(q)+0.5)*gRectSizeInv,gFrustum,z,gOrthoMode);
                float plane = abs(dot(Geometry::RotateVectorInverse(gViewToWorld,N),qv-Xv));
                if (!IsInDenoisingRange(z) || plane > max(pixelSize*2.0,frustumSize*gPlaneDistSensitivity) || dot(N,nr.xyz)<0.85 || mid!=materialID) continue;
                float w = rcp(float(dot(offsets[k],offsets[k])*ring*ring));
                #if NRD_HAS_DIFF
                    if (!hold.x) { d += NRD_SURFACE(gIn_Diff,q)*w; total.x += w; }
                #endif
                #if NRD_HAS_SPEC
                    if (!hold.y && abs(nr.w-roughness)<=gRoughnessFraction) { s += NRD_SURFACE(gIn_Spec,q)*w; total.y += w; }
                #endif
            }
        }
        if (total.x>0) { d /= total.x; df=GetLuma(d); code.x=MissingSpatial; }
        if (total.y>0) { s /= total.y; sf=GetLuma(s); code.y=MissingSpatial; }
    }
    #if NRD_HAS_DIFF
        NRD_SURFACE(gOut_Diff,pixelPos) = d;
        NRD_SURFACE(gOut_DiffFast,pixelPos) = df;
    #else
        code.x = code.y;
    #endif
    #if NRD_HAS_SPEC
        NRD_SURFACE(gOut_Spec,pixelPos) = s;
        NRD_SURFACE(gOut_SpecFast,pixelPos) = sf;
    #endif
    NRD_SURFACE(gOut_Data1,pixelPos) = float2(code)/255.0;
    NRD_SURFACE(gOut_Data2,pixelPos) = PackData2(dot(stableTaps,float4(1,2,4,8)), 0, 0, false);
    return;
}
