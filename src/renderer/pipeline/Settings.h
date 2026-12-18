#pragma once
#include <cstdint>
#include <string_view>
#include <stdexcept>
#include <DirectXMath.h>

enum class ToneMapper : uint32_t
{
    Reinhard = 1,
    AcesFit = 2,
    Uncharted = 3
};
struct PipelineOutputSettings
{
    bool toneMapping = true;
    float exposure = 1.f;
    ToneMapper toneMapper = ToneMapper::Reinhard;
    float MeshExposure(float acesInputScale) const
    {
        return exposure * (toneMapping && toneMapper == ToneMapper::AcesFit ? acesInputScale : 1.f);
    }
};

// Standard photo-trained 3DGS PLY has image RGB SH, not scene-linear radiance.
enum class GaussianColorMode : uint32_t
{
    DisplayReferred,
    LinearHDR
};

enum class NrdMode : uint32_t
{
    Off,
    Relax,
    Reblur
};
enum class FastHistoryView : uint32_t
{
    Off,
    RawGradient,
    FilteredGradient,
    Confidence
};
enum class ReflectionMeshSampling : uint32_t
{
    Single,
    RoughMetalRIS4,
    AllRIS4
};
enum class NrdDebugView : uint32_t
{
    Off,
    RawDiffuse,
    DenoisedDiffuse,
    RawSpecular,
    DenoisedSpecular,
    FinalHdr,
    Validation,
    DiffuseHitT,
    SpecularHitT,
    Motion,
    HistoryReset,
    SplitScreen,
    Normal,
    Roughness,
    ViewZ,
    Count
};

inline bool IsRawInspectionView(NrdDebugView view)
{
    using V = NrdDebugView;
    return view == V::Normal || view == V::Roughness || view == V::ViewZ || view == V::Motion ||
           view == V::RawDiffuse || view == V::RawSpecular;
}

enum class VrrtInterobjectBounce
{
    On,
    Off
};
enum class VrrtPsr
{
    Off,
    Strict,
    Approx
};
enum class VrrtPsrView
{
    Off,
    Mask,
    Motion,
    Depth,
    Normal,
    GuideOnly
};
// Stable identifiers used by the replay and SPP capture formats.
inline constexpr unsigned kVrrtRequestFullRange = 1;
inline constexpr unsigned kVrrtGradientLocalRelative = 0;
inline constexpr auto kFootprintQuery = L";VRRT_SHARC_QUERY=2";

struct RenderSettings
{
    VrrtPsr vrrtPsr = VrrtPsr::Off;
    bool vrrtPsrGroup = true;
    VrrtPsrView vrrtPsrView = VrrtPsrView::Off;
    bool vrrtGradientDynamicShadow = true;
    bool vrrtOpacityMicromaps = true;
    bool vrrtProposalAlphaMip0 = false;
    bool vrrtSharcRetainOnMotion = true;
    VrrtInterobjectBounce vrrtInterobjectBounce = VrrtInterobjectBounce::On;
    GaussianColorMode gaussianColorMode = GaussianColorMode::DisplayReferred;
    PipelineOutputSettings output;
    bool reuseStationaryGeometry = false;
    bool cameraFrustumCulling = true;   // Geometry: skip meshes wholly outside the camera clip volume.
    bool lightFrameCacheEnabled = true; // All light types; unchanged CPU light data need not be rebuilt.

    // Shared light data and editor capacity checks.
    uint32_t shadowMode = 0;
    uint32_t shadowMapResolution = 2048;
    uint32_t localShadowMapResolution = 1024;
    float shadowBiasTexels = 2.f;
    float directionalShadowBiasScale = 1.f; // Scales only the directional map's receiver bias.
    uint32_t reflectionDebugMode = 0;
    bool areaLightEnabled = false;
    bool showRectLightSurfaces = false;
    bool PointShadowMapsNeeded() const { return shadowMode != 2; }
    bool SpotShadowMapsNeeded() const { return shadowMode != 2; }
    bool DirectionalShadowsNeeded() const { return shadowMode != 2; }
    float areaLightSizeScale = 1.0f;
    float areaLightHeightScale = 1.0f;
    float areaLightLeScale = 1.0f;
    float areaLightLateral = 0.0f;
    bool glassTransport = false;
    bool glassComputeShading = false;
    bool cachedPathTracing = false;
    bool cachedL1 = false, cachedL2 = false;
    bool fastTaa = false;
    bool cameraJitter = true;              // Subpixel camera offsets while Fast TAA is active.
    bool cachedPublishRawLighting = false; // Materialize intermediates for an external reader of the stock graph.
    bool cachedFuseCompose = true;         // Remodulate the denoised pair while composing and writing L1.
    bool cachedRasterMotion = true;        // Share raster motion with REBLUR and TAA.
    bool cachedHistoryConfidence = true;   // SHARC camera replay and NRD history-confidence inputs.
    FastHistoryView fastHistoryView = FastHistoryView::Off;
    bool cachedReuseConfidenceMeasurement =
        true; // Reuse a measured ray only while every scene input to its replay is unchanged.
    bool cachedCompactEmitters = true, cachedSingleMeshFast = true, cachedShaderSpecialization = true;
    bool cachedAlphaTriangles = true;
    bool cachedGroupLobes = true;
    bool cachedFuseSignals =
        true; // Publish REBLUR inputs in the path-tracing dispatch when the passes are adjacent.
    bool cachedEmitterMis = false; // Optional complementary BSDF/mesh-light estimator at P0.
    bool cachedEmitterBvh = false; // NRD-Sample BSDF-direction proposals against an emissive-only TLAS.
    uint32_t cachedMeshCandidates = 4;
    bool secondaryEnvironmentBsdf =
        false; // One BSDF sky sample at P1, instead of a BSDF + HDR-importance MIS pair.
    bool sampleOneSecondaryLightFamily = false; // Select one of analytic, environment, or mesh at P1.
    bool nrdSignalsEnabled = false;             // Independently inspect/test the physical Raw input contract.
    bool nrdCompactMaterialGuide = true;        // Match the albedo and metalness G-buffer precision when possible.
    NrdMode nrdMode = NrdMode::Off;             // Optional external SDK; unavailable builds fall back to Raw.
    bool nrdDiffuse = true, nrdSpecular = true;
    bool nrdFuseIndirectPrepare = false; // Produce REBLUR inputs alongside the physical signals.
    bool nrdCombinedIndirect = true;     // Share REBLUR passes when both indirect lobes are active.
    bool nrdValidation = false, nrdAntilag = false, nrdAntiFirefly = false;
    int nrdHistoryLimit = 0, nrdFastHistoryLimit = 0; // Zero keeps the SDK/adaptive limits.
    float reblurDiffusePrepassRadius = 30.f, reblurSpecularPrepassRadius = 50.f;
    NrdDebugView nrdDebugView = NrdDebugView::Off;
    uint32_t nrdResetEpoch = 0;
    bool meshLightTextureProposal =
        true; // Use the emitter texture to importance sample mesh NEE at ray hits and ordinary mesh direct lighting.
    ReflectionMeshSampling reflectionMeshSampling = ReflectionMeshSampling::RoughMetalRIS4;
    uint32_t rtgiDebugMode = 0;
    uint32_t rtgiSeed = 1;
    int vrrtMode = 0; // 0: fixed Fast, 3: adaptive ring budget
    float vrrtTargetSpp = 1.f;
    int vrrtMaxSpp = 16, vrrtDebug = 0, vrrtStbnPhase = 0;
    bool rtgiFreezeSeed = false;
    bool rtgiDiagnostics = false;
    float rtgiMaxRayT = 10000.f;
};

namespace preset
{
inline RenderSettings DefaultRenderSettings()
{
    RenderSettings s;
    s.output.toneMapper = ToneMapper::AcesFit;
    s.showRectLightSurfaces = true;
    s.reuseStationaryGeometry = true;
    s.vrrtMode = 3;
    s.vrrtPsr = VrrtPsr::Approx;
    s.fastTaa = true;
    s.glassTransport = true;
    s.cachedPathTracing = true;
    s.cachedL1 = true;
    s.cachedL2 = true;
    s.cachedEmitterBvh = true;
    s.glassComputeShading = true;
    s.secondaryEnvironmentBsdf = true;
    s.sampleOneSecondaryLightFamily = true;
    s.nrdMode = NrdMode::Reblur;
    s.nrdDiffuse = true;
    s.nrdSpecular = true;
    s.nrdFuseIndirectPrepare = true;
    s.nrdAntiFirefly = true;
    s.nrdAntilag = true;
    return s;
}
} // namespace preset
