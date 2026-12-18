// shaders/common.hlsli
cbuffer PerFrame : register(b0)
{
    float4x4 view;
    float4x4 proj;
    float4x4 invViewProj;
    float4x4 lightVP;
    float4 cameraPos;
    float4 lightDir;
    float time;
    float aoEnable;
    float2 motionJitterUv;
    // Match PerFrameData. Shadow modes are 0 map, 1 ray query and 2 disabled.
    uint shadowMode;
    uint rasterNrdMotion;
    float2 pad3;
    float reflectionRoughnessMax; // GGX uses full weight through maxR and fades to IBL at roughness 1.
    uint reflectionEnabled;       // Blend with specular IBL to avoid double counting.
    float2 pad4;
    uint reflectionGGX; // GGX samples include Fresnel. Skip the deferred Fresnel factor for them.
    uint shadowFilter;
    uint shadowReceiverPlane;
    float pad5;
    // Current and previous view-projection matrices for motion vectors.
    float4x4 viewProj;
    float4x4 prevViewProj;
    // Rectangle enabled, SPP, debug mode and flags (bit 0 enables per-sample specular).
    float4 areaLightParams;
    // Normalized depth bias, world units per texel, reciprocal map size and world bias.
    float4 shadowParams;
};

cbuffer PerObject : register(b1)
{
    float4x4 model;
    float4x4 mvp;
    float metallic, roughness, useTexture, hasMRMap, hasNormalMap;
    uint objectID;
    uint instanceIndex;
    float transformSign;
    float4x4 prevModel;
    // Linear glTF RGBA multiplier, PerObjectData offset 224.
    float4 baseColorFactor;
    // Alpha mode, cutoff, double-sided flag and padding, PerObjectData offset 240.
    float4 alphaParams;
    float4 emissiveParams;
};
