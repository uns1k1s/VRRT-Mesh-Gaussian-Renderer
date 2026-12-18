#pragma once
#include <DirectXMath.h>
#include <cstdint>
#include <cstddef>
using namespace DirectX;

constexpr uint32_t kCbStride = 512;
constexpr UINT kFrameCbSlot = 0;
constexpr UINT kInitialSrvCapacity = 4096;
constexpr UINT kMainSrvStaticCapacity = 256;
constexpr UINT kMainObjCbSlotBase = 1;
constexpr UINT kObjTableSlots = 7;
constexpr UINT kFrameTableSlots = 7;

struct PerFrameData
{
    XMFLOAT4X4 view;
    XMFLOAT4X4 proj;
    XMFLOAT4X4 invViewProj;
    XMFLOAT4X4 lightVP;
    XMFLOAT4 cameraPos;
    XMFLOAT4 lightDir;
    float time;
    float aoEnable;
    XMFLOAT2 motionJitterUv;
    // Match common.hlsli. Shadow map, ray query or disabled.
    uint32_t shadowMode;
    uint32_t rasterNrdMotion;
    float pad2[2];
    float reflectionRoughnessMax; // Fade GGX into IBL from maxR to 1.
    uint32_t reflectionEnabled;
    float pad3[2];
    uint32_t reflectionGGX; // GGX has already applied Fresnel.
    uint32_t shadowFilter;
    uint32_t shadowReceiverPlane;
    float pad4;
    XMFLOAT4X4 viewProj;
    XMFLOAT4X4 prevViewProj;
    // Active rectangle flag, samples per pixel, debug mode, flags (bit 0 requests per-sample specular).
    XMFLOAT4 areaLightParams;
    // Normalized bias, world-space texel size, inverse shadow map size and world-space bias.
    XMFLOAT4 shadowParams;
};

struct PerObjectData
{
    XMFLOAT4X4 model;
    XMFLOAT4X4 mvp;
    float metallic, roughness;
    float useTexture, hasMRMap, hasNormalMap;
    // Stable identity for validating object history.
    uint32_t objectID;
    uint32_t instanceIndex;
    float transformSign;
    XMFLOAT4X4 prevModel;
    // Linear RGBA multiplier, neutral for procedural materials.
    XMFLOAT4 baseColorFactor = {1.f, 1.f, 1.f, 1.f};
    // Alpha mode, cutoff, double-sided flag and padding. Back faces flip the tangent frame.
    XMFLOAT4 alphaParams = {0.f, 0.5f, 0.f, 0.f};
    XMFLOAT4 emissiveParams{};
};

static_assert(offsetof(PerObjectData, objectID) == 148, "PerObjectData.objectID offset");
static_assert(offsetof(PerObjectData, prevModel) == 160, "PerObjectData.prevModel offset");
static_assert(offsetof(PerObjectData, baseColorFactor) == 224, "PerObjectData.baseColorFactor offset");
static_assert(offsetof(PerObjectData, alphaParams) == 240, "PerObjectData.alphaParams offset");
static_assert(sizeof(PerObjectData) == 272 && offsetof(PerObjectData, emissiveParams) == 256);
// Independent b1 layout shared by lighting_ps and RayTracedReflection.
// SH stores cosine-convolved irradiance. iblParams.x is the prefilter mip count.
struct EnvIblConstants
{
    XMFLOAT4 sh[9];
    XMFLOAT4 iblParams;
};
static_assert(sizeof(EnvIblConstants) == 160, "EnvIblConstants must be 160 bytes (9*16 + 16)");

static_assert(offsetof(PerFrameData, areaLightParams) == 480, "PerFrameData.areaLightParams offset");
static_assert(offsetof(PerFrameData, shadowParams) == 496, "PerFrameData.shadowParams offset");
static_assert(offsetof(PerFrameData, shadowFilter) == 340, "PerFrameData.shadowFilter offset");
static_assert(offsetof(PerFrameData, shadowReceiverPlane) == 344, "PerFrameData.shadowReceiverPlane offset");
static_assert(sizeof(PerFrameData) == 512, "PerFrameData size");
static_assert(sizeof(PerFrameData) <= kCbStride, "PerFrameData must fit kCbStride");
static_assert(sizeof(PerFrameData) <= kCbStride);
static_assert(sizeof(PerObjectData) <= kCbStride);
