#pragma once

#include "Light.h"
#include <cstddef>
#include <cstdint>
#include <vector>

struct RenderSettings;
struct Scene;

constexpr uint32_t kInvalidLightIndex = 0xFFFFFFFFu;
constexpr uint32_t kInvalidShadowSlice = 0xFFFFFFFFu;

enum LightGpuFlags : uint32_t
{
    kLightGpuCastShadows = 1u << 0,
    kLightGpuTwoSided = 1u << 1,
};

// StructuredBuffer ABI shared with shaders/light_data.hlsli. All matrices use
// the project's existing row-vector HLSL mul(matrix, vector) convention.
struct GpuLight
{
    DirectX::XMFLOAT4X4 shadowViewProj; //   0: Directional/Spot
    DirectX::XMFLOAT3 position;         //  64
    float range;                        //  76
    DirectX::XMFLOAT3 direction;        //  80: normalized local -Z
    float intensity;                    //  92
    DirectX::XMFLOAT3 color;            //  96: linear RGB
    uint32_t type;                      // 108: LightType
    DirectX::XMFLOAT3 areaU;            // 112: world half-width axis
    float innerConeCos;                 // 124
    DirectX::XMFLOAT3 areaV;            // 128: world half-height axis
    float outerConeCos;                 // 140
    DirectX::XMFLOAT4 shadowParams0;    // 144
    DirectX::XMFLOAT4 shadowParams1;    // 160
    uint32_t flags;                     // 176: LightGpuFlags
    uint32_t shadowSlice;               // 180: per-resource slice; Point is six-aligned
    uint32_t reserved0;                 // 184
    uint32_t reserved1;                 // 188
};

static_assert(offsetof(GpuLight, shadowViewProj) == 0);
static_assert(offsetof(GpuLight, position) == 64);
static_assert(offsetof(GpuLight, range) == 76);
static_assert(offsetof(GpuLight, direction) == 80);
static_assert(offsetof(GpuLight, intensity) == 92);
static_assert(offsetof(GpuLight, color) == 96);
static_assert(offsetof(GpuLight, type) == 108);
static_assert(offsetof(GpuLight, areaU) == 112);
static_assert(offsetof(GpuLight, innerConeCos) == 124);
static_assert(offsetof(GpuLight, areaV) == 128);
static_assert(offsetof(GpuLight, outerConeCos) == 140);
static_assert(offsetof(GpuLight, shadowParams0) == 144);
static_assert(offsetof(GpuLight, shadowParams1) == 160);
static_assert(offsetof(GpuLight, flags) == 176);
static_assert(offsetof(GpuLight, shadowSlice) == 180);
static_assert(sizeof(GpuLight) == 192, "GpuLight ABI must be 192 bytes");

// shadowParams0:
//   Directional = (nearZ, farZ, 1/resolution, biasNdc)
//   Spot        = (nearZ, farZ, 1/resolution, biasTexels)
//   Point       = (nearZ, farZ, 1/resolution, biasTexels)
// shadowParams1:
//   Directional = (texelWorld, biasWorld, 0, tan(angularRadius))
//   Spot        = (tan(outerConeAngle) if shadowed, sin(inner/2)^2, sin(outer/2)^2, 0)
//   Point       = (0, 0, 0, 0)

struct LightFrameData
{
    // Dense, enabled-only, current-frame GPU order. Indices may change after
    // any scene edit and are never CPU Light object identities.
    std::vector<GpuLight> lights;
    std::vector<LightIdentity> identities; // CPU sidecar, identical current-frame order; GpuLight ABI unchanged.
    uint32_t firstDirectional = kInvalidLightIndex;
    uint32_t primaryRtDirectional = kInvalidLightIndex;
    uint32_t legacyRectArea = kInvalidLightIndex;
    uint32_t rectAreaCount = 0; // Nonzero-energy Rect emitters after legacy scaling.
    uint32_t directionalShadowCount = 0;
    uint32_t spotShadowCount = 0;
    uint32_t pointShadowCount = 0;
    uint64_t sourceVersion = 0;
};

float LocalShadowNear(float range);
DirectX::XMMATRIX PointLightFaceView(const DirectX::XMFLOAT3 &position, uint32_t face);

// Builds the single mapping consumed by upload and every shadow/lighting pass.
// It has no GPU side effects and never requests mesh BLAS rebuilding.
void BuildLightFrame(Scene &scene, const RenderSettings &settings, LightFrameData &frame);
