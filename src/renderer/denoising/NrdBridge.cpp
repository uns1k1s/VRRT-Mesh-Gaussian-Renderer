#include "NrdBridge.h"
#include "../core/Renderer.h"
#include <cmath>
#include <cstring>
#if ENABLE_NRD
#include "NRI.h"
#include "Extensions/NRIHelper.h"
#include "Extensions/NRIWrapperD3D12.h"
#include "NRD.h"
#include <fstream>
#include <string_view>
#include "NativeReblurBindings.h"
#include "../backend/d3d12/DxilDebugInfo.h"
#include "VrrtNrdIntegration.hpp"

namespace
{
// The combined SDK instance occupies the diffuse identifier.
constexpr nrd::Identifier diffuseId = 0;
constexpr nrd::Identifier specularId = 1;
}

struct NrdBridge::Impl
{
    nrd::Integration integration;
    DirectX::XMFLOAT4X4 previousView{}, previousProj{};
    NrdConfiguration configuration;
    uint32_t frame = 0;
    bool first = true;
};
#else
struct NrdBridge::Impl
{
};
#endif
NrdBridge::NrdBridge() = default;
NrdBridge::~NrdBridge() = default;
bool NrdBridge::Compiled()
{
    return ENABLE_NRD != 0;
}
void NrdBridge::Destroy()
{
    impl_.reset();
}
bool NrdBridge::Create(RenderContext &ctx, const NrdConfiguration &config)
{
#if ENABLE_NRD
    Destroy();
    auto next = std::make_unique<Impl>();
    next->configuration = config;
    const auto mode = config.mode;
    nrd::DenoiserDesc denoisers[2]{};
    uint32_t count = 0;
    if (config.combined)
        denoisers[count++] = {diffuseId, mode == NrdMode::Relax ? nrd::Denoiser::RELAX_DIFFUSE_SPECULAR
                                                                : nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR};
    else
    {
        if (config.diffuse)
            denoisers[count++] = {diffuseId, mode == NrdMode::Relax ? nrd::Denoiser::RELAX_DIFFUSE
                                                                    : nrd::Denoiser::REBLUR_DIFFUSE};
        if (config.specular)
            denoisers[count++] = {specularId, mode == NrdMode::Relax ? nrd::Denoiser::RELAX_SPECULAR
                                                                     : nrd::Denoiser::REBLUR_SPECULAR};
    }
    nrd::InstanceCreationDesc instance{};
    instance.denoisers = denoisers;
    instance.denoisersNum = count;
    nrd::IntegrationCreationDesc desc{};
    strcpy_s(desc.name, config.minimal ? NativeReblur::instanceName : "FastVRRT.NRD");
    desc.resourceWidth = uint16_t(ctx.Width());
    desc.resourceHeight = uint16_t(ctx.Height());
    desc.queuedFrameNum = 2;
    desc.autoWaitForIdle = true; // Lifecycle only; Denoise never waits.
    desc.enableWholeLifetimeDescriptorCaching = false;
    auto *queue = ctx.Gpu().queue.Get();
    nri::QueueFamilyD3D12Desc family{&queue, 1, nri::QueueType::GRAPHICS};
    nri::DeviceCreationD3D12Desc device{};
    device.d3d12Device = ctx.Gpu().device.Get();
    device.queueFamilies = &family;
    device.queueFamilyNum = 1;
    device.disableD3D12EnhancedBarriers = true; // Engine tracks legacy states.
    device.disableNVAPIInitialization = true;
    device.enableNRIValidation = ctx.Settings().nrdValidation;
    if (next->integration.RecreateD3D12(desc, instance, device) != nrd::Result::SUCCESS)
        return false;
    const auto &lib = *nrd::GetLibraryDesc();
    if (lib.versionMajor != 4 || lib.versionMinor != 18 ||
        lib.normalEncoding != nrd::NormalEncoding::R10_G10_B10_A2_UNORM ||
        lib.roughnessEncoding != nrd::RoughnessEncoding::LINEAR)
        throw std::runtime_error("NRD binary does not match the 4.18 / R10G10B10A2 / linear signal contract");
    impl_ = std::move(next);
    return true;
#else
    (void)ctx;
    (void)config;
    return false;
#endif
}
void NrdBridge::NewFrame(RenderContext &ctx, bool reset)
{
#if ENABLE_NRD
    auto &p = *impl_;
    const auto &s = ctx.Settings();
    const auto &config = p.configuration;
    p.integration.NewFrame();
    DirectX::XMFLOAT4X4 view, proj;
    // DirectX row-vector row-major bytes are the same bytes as the transposed
    // column-vector column-major matrices expected by NRD (no extra transpose).
    DirectX::XMStoreFloat4x4(&view, ctx.view);
    DirectX::XMStoreFloat4x4(&proj, ctx.proj);
    // NRD receives an unjittered projection and the raster sample offset separately.
    proj._31 += 2.f * ctx.pixelJitter.x / ctx.Width();
    proj._32 -= 2.f * ctx.pixelJitter.y / ctx.Height();
    if (reset || p.first)
    {
        p.previousView = view;
        p.previousProj = proj;
    }
    nrd::CommonSettings common{};
    const auto prevJitter = reset || p.first ? ctx.pixelJitter : ctx.previousPixelJitter;
    common.cameraJitter[0] = ctx.pixelJitter.x;
    common.cameraJitter[1] = ctx.pixelJitter.y;
    common.cameraJitterPrev[0] = prevJitter.x;
    common.cameraJitterPrev[1] = prevJitter.y;
    memcpy(common.worldToViewMatrix, &view, sizeof(view));
    memcpy(common.viewToClipMatrix, &proj, sizeof(proj));
    memcpy(common.worldToViewMatrixPrev, &p.previousView, sizeof(view));
    memcpy(common.viewToClipMatrixPrev, &p.previousProj, sizeof(proj));
    common.resourceSize[0] = common.resourceSizePrev[0] = common.rectSize[0] = common.rectSizePrev[0] =
        uint16_t(ctx.Width());
    common.resourceSize[1] = common.resourceSizePrev[1] = common.rectSize[1] = common.rectSizePrev[1] =
        uint16_t(ctx.Height());
    common.motionVectorScale[0] = common.motionVectorScale[1] = common.motionVectorScale[2] =
        1.f; // UV xy, linear-z delta
    common.frameIndex = p.frame++;
    common.accumulationMode =
        reset || p.first ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;
    common.enableValidation = s.nrdValidation || s.nrdDebugView == NrdDebugView::Validation;
    common.isHistoryConfidenceAvailable = ctx.nrdHistoryConfidence.Valid();
    common.isDisocclusionThresholdMixAvailable = false;
    common.timeDeltaBetweenFrames = ctx.renderer->config.deterministic ? 1000.f / 60.f : 0.f;
    p.integration.SetCommonSettings(common);
    nrd::RelaxSettings relax;
    relax.enableAntiFirefly = s.nrdAntiFirefly;
    relax.minMaterialForDiffuse = relax.minMaterialForSpecular = 0;
    relax.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::AREA_3X3;
    if (!s.nrdAntilag)
    {
        relax.antilagSettings.accelerationAmount = 0;
        relax.antilagSettings.resetAmount = 0;
    }
    nrd::ReblurSettings reblur;
    relax.fastHistoryClampingSigmaScale = reblur.fastHistoryClampingSigmaScale = 1.5f;
    relax.minMaterialForSpecular = 1;
    if (s.fastTaa)
    {
        const auto frames = ctx.adaptiveHistoryFrames;
        reblur.maxAccumulatedFrameNum = reblur.maxStabilizedFrameNum = frames;
        reblur.maxFastAccumulatedFrameNum = frames / 5;
        relax.diffuseMaxAccumulatedFrameNum = relax.specularMaxAccumulatedFrameNum = frames;
        relax.diffuseMaxFastAccumulatedFrameNum = relax.specularMaxFastAccumulatedFrameNum = frames / 5;
    }
    {
        auto capHistory = [](uint32_t &frames, int limit)
        {
            if (limit > 0)
                frames = (std::min)(frames, static_cast<uint32_t>(limit));
        };
        capHistory(reblur.maxAccumulatedFrameNum, s.nrdHistoryLimit);
        capHistory(reblur.maxStabilizedFrameNum, s.nrdHistoryLimit);
        capHistory(relax.diffuseMaxAccumulatedFrameNum, s.nrdHistoryLimit);
        capHistory(relax.specularMaxAccumulatedFrameNum, s.nrdHistoryLimit);
        // A shorter ordinary history caps the fast histories, too.
        const int fastLimit = s.nrdHistoryLimit > 0 && s.nrdFastHistoryLimit > 0
                                  ? (std::min)(s.nrdHistoryLimit, s.nrdFastHistoryLimit)
                                  : (std::max)(s.nrdHistoryLimit, s.nrdFastHistoryLimit);
        capHistory(reblur.maxFastAccumulatedFrameNum, fastLimit);
        capHistory(relax.diffuseMaxFastAccumulatedFrameNum, fastLimit);
        capHistory(relax.specularMaxFastAccumulatedFrameNum, fastLimit);
        reblur.diffusePrepassBlurRadius = s.reblurDiffusePrepassRadius;
        reblur.specularPrepassBlurRadius = s.reblurSpecularPrepassRadius;
    }
    if (config.minimal && s.vrrtMode == 3 && ctx.Height() < 1080)
    {
        // NRD scales by rect/resource size. With a native low-resolution target
        // that ratio is one, so a 30-pixel kernel can cover an entire moving shadow.
        const float scale = float(ctx.Height()) / 1080.f;
        reblur.diffusePrepassBlurRadius *= scale;
        reblur.specularPrepassBlurRadius *= scale;
        reblur.maxBlurRadius *= scale;
        const auto stride = [scale](uint32_t pixels)
        { return (std::max)(1u, static_cast<uint32_t>(std::lround(float(pixels) * scale))); };
        reblur.historyFixBasePixelStride = stride(reblur.historyFixBasePixelStride);
        reblur.historyFixAlternatePixelStride = stride(reblur.historyFixAlternatePixelStride);
    }
    reblur.enableAntiFirefly = s.nrdAntiFirefly;
    reblur.minMaterialForDiffuse = 0;
    reblur.minMaterialForSpecular = 1.f;
    reblur.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::AREA_3X3;
    // v4.18 has no enableAntilag switch. A finite large sensitivity makes the
    // reciprocal ComputeAntilag round to 1 in FP32, without uploading INF.
    if (!s.nrdAntilag)
        reblur.antilagSettings.luminanceSensitivity = 1e20f;
    if (config.diffuse)
        p.integration.SetDenoiserSettings(diffuseId,
                                          config.mode == NrdMode::Relax ? static_cast<void *>(&relax) : &reblur);
    if (config.specular && !config.combined)
        p.integration.SetDenoiserSettings(specularId,
                                          config.mode == NrdMode::Relax ? static_cast<void *>(&relax) : &reblur);
    p.previousView = view;
    p.previousProj = proj;
    p.first = false;
#else
    (void)ctx;
    (void)reset;
#endif
}

#if ENABLE_NRD
namespace
{
class NrdDispatch
{
  public:
    NrdDispatch(RenderContext &ctx, const NrdOutput &out, const NrdConfiguration &config)
        : ctx_(ctx), out_(out), config_(config)
    {
        snapshot_.restoreInitialState = true;
        Input(nrd::ResourceType::IN_NORMAL_ROUGHNESS, out.normalRoughness);
        Input(nrd::ResourceType::IN_VIEWZ, out.viewZ);
        Input(nrd::ResourceType::IN_MV, ctx.nrdSignals.motion);
        if (config.minimal)
            Input(nrd::ResourceType::IN_DIFF_SH0, ctx.vrrtNrdCount);
    }

    void BindDiffuse()
    {
        if (config_.minimal)
            Output(nrd::ResourceType::OUT_DIFF_SH0, out_.spatialSupportDiffuse);
        if (ctx_.nrdHistoryConfidence.Valid())
            Input(nrd::ResourceType::IN_DIFF_CONFIDENCE, ctx_.nrdHistoryConfidence);
        Input(nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, out_.packedDiffuse);
        Output(nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, out_.diffuse);
    }

    void BindSpecular()
    {
        if (config_.minimal)
            Output(nrd::ResourceType::OUT_SPEC_SH0, out_.spatialSupportSpecular);
        if (ctx_.nrdHistoryConfidence.Valid())
            Input(nrd::ResourceType::IN_SPEC_CONFIDENCE, ctx_.nrdHistoryConfidence);
        Input(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, out_.packedSpecular);
        Output(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, out_.specular);
    }

    void Submit(nrd::Integration &integration, nrd::Identifier id)
    {
        Output(nrd::ResourceType::OUT_VALIDATION, out_.validation);
        const auto states = std::span(states_).first(stateCount_);
        ctx_.Commands().Use(states);
        nri::CommandBufferD3D12Desc command{ctx_.commandList, nullptr};
        integration.DenoiseD3D12(&id, 1, command, snapshot_);
        for (size_t i = 0; i < outputCount_; ++i)
            ctx_.Resources().MarkWritten(*outputs_[i]);
        ctx_.FinishNative(states);
        ID3D12DescriptorHeap *heap = ctx_.Gpu().srvHeap.Get();
        ctx_.Commands().SetDescriptorHeaps(1, &heap);
    }

  private:
    void Input(nrd::ResourceType slot, const GpuTexture &texture)
    {
        nrd::Resource resource;
        resource.d3d12 = {texture->res.Get(), int32_t(texture->res->GetDesc().Format)};
        resource.state = nri::AccessLayoutStage{nri::AccessBits::SHADER_RESOURCE, nri::Layout::SHADER_RESOURCE,
                                                nri::StageBits::ALL_SHADERS};
        states_.at(stateCount_++) = {texture->res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false};
        snapshot_.SetResource(slot, resource);
    }

    void Output(nrd::ResourceType slot, const GpuTexture &texture)
    {
        nrd::Resource resource;
        resource.d3d12 = {texture->res.Get(), int32_t(texture->res->GetDesc().Format)};
        resource.state =
            nri::AccessLayoutStage{nri::AccessBits::SHADER_RESOURCE_STORAGE, nri::Layout::SHADER_RESOURCE_STORAGE,
                                   nri::StageBits::COMPUTE_SHADER};
        states_.at(stateCount_++) = {texture->res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true};
        outputs_.at(outputCount_++) = &texture;
        snapshot_.SetResource(slot, resource);
    }

    RenderContext &ctx_;
    const NrdOutput &out_;
    const NrdConfiguration &config_;
    nrd::ResourceSnapshot snapshot_;
    // Four shared inputs, two sets of four lobe resources, and validation.
    std::array<ResourceUse, 13> states_{};
    std::array<const GpuTexture *, 5> outputs_{};
    size_t stateCount_ = 0, outputCount_ = 0;
};
}
#endif

void NrdBridge::DenoiseDiffuse(RenderContext &ctx, const NrdOutput &out)
{
#if ENABLE_NRD
    NrdDispatch pass(ctx, out, impl_->configuration);
    pass.BindDiffuse();
    pass.Submit(impl_->integration, diffuseId);
#else
    (void)ctx;
    (void)out;
#endif
}

void NrdBridge::DenoiseSpecular(RenderContext &ctx, const NrdOutput &out)
{
#if ENABLE_NRD
    NrdDispatch pass(ctx, out, impl_->configuration);
    pass.BindSpecular();
    pass.Submit(impl_->integration, specularId);
#else
    (void)ctx;
    (void)out;
#endif
}

void NrdBridge::DenoiseCombined(RenderContext &ctx, const NrdOutput &out)
{
#if ENABLE_NRD
    NrdDispatch pass(ctx, out, impl_->configuration);
    pass.BindDiffuse();
    pass.BindSpecular();
    pass.Submit(impl_->integration, diffuseId);
#else
    (void)ctx;
    (void)out;
#endif
}
