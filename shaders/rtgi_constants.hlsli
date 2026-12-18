cbuffer RtgiCB : register(RTGI_CB_REGISTER)
{
    float4x4 RtgiInvViewProj;
    float4 RtgiCameraPos;
    float2 RtgiTexSize;
    uint
        RtgiTransportFlags; // 1 visible sky, 2 BSDF sky, 4 black sky, 8 one P1 lobe, 16 one P1 light family, 32 one primary ray
    uint RtgiFrameSeed;
    uint4 RtgiCounts; // total GPU lights, analytic light entries, environment CDF entries, instances
    uint4 RtgiMisc;   // materials, shadowMode, debugMode, diagnostics
    float4 RtgiSunDirCosR;
    float4 RtgiSunIrradiance;
    float4 RtgiSampling;       // SPP, reserved, max ray T, reserved
    uint4 RtgiEnvironmentSize; // width, height, environment SRV, reserved
    uint64_t RtgiSceneIdentity, RtgiTopologyRevision;
    uint64_t RtgiVisibilityRevision, RtgiLightRevision;
    uint64_t RtgiEnvironmentRevision, RtgiMaterialRevision;
    uint4 RtgiMeshInfo; // emissive triangle count, environment RGB scale (float bits)
};
#include "proposal_alpha_statistics.hlsli"
