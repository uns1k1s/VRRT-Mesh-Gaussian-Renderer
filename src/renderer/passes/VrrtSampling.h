#pragma once
#include "../diagnostics/VrrtSppFrame.h"
#include "../diagnostics/FrameCapture.h"
#include "../pipeline/RenderContext.h"
#include "VrrtPathTasks.h"
#include "VrrtMappingScope.h"
#include "SecondaryLighting.h"
#include "../../../shaders/vrrt/prepare_variant.hlsli"
#include <array>
#include <algorithm>
#include <fstream>

// One render lane owns the full path sequence of one pixel. NRD owns the
// temporal radiance. Only the previous surface identity is private to VRRT.
class VrrtSampling
{
    static constexpr UINT tileRoot = 12;
    struct PrepareConstants
    {
        XMFLOAT4X4 invViewProj;
        XMFLOAT4 cameraPos;
        XMFLOAT2 texSize;
        UINT instanceCount, reserved;
    };
    static_assert(sizeof(PrepareConstants) == 96);

  public:
    struct Constants
    {
        XMUINT2 size, tiles;
        UINT frame, reset, maxSamples, budget;
        XMFLOAT2 depthAB, previousDepthAB, unjitter, padding;
        UINT rasterNrd, ringCount, seed, phase;
        UINT view, replayComparable, sharedConfidenceMode, historySource;
        UINT tileBuckets, activeBudget;
        float targetSpp;
        UINT reserved;
        XMUINT2 workOrigin, workExtent;
        UINT pathCapacity;
    } cb{};
    static_assert(sizeof(Constants) == 8 * 16 + 4);
    GpuTexture rawD, rawS;
    static bool InspectSignals(const RenderContext &ctx)
    {
        const auto view = ctx.Settings().vrrtDebug;
        return view == 13 || view == 14 || (ctx.sppCapture && ctx.sppCapture->audit);
    }
    VrrtPathTasks paths;

    void Initialize(RenderContext &ctx)
    {
        if (root_)
            return;
        D3D12_DESCRIPTOR_RANGE inputs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 13, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE prepareInputs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 20, 0, 0};
        D3D12_ROOT_PARAMETER rp[tileRoot + 1]{};
        rp[0].ParameterType = rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable = {1, &inputs};
        rp[1].DescriptorTable = {1, &outputs};
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp[2].Descriptor = {6, 0};
        rp[3].ParameterType = rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp[3].Descriptor = {16, 0};
        rp[4].Descriptor = {19, 0};
        rp[5].ParameterType = rp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[5].Descriptor = {16, 0};
        rp[6].Descriptor = {17, 0};
        rp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[7].Descriptor = {18, 0};
        rp[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[8].Descriptor = {19, 0};
        rp[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[9].DescriptorTable = {1, &prepareInputs};
        rp[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp[10].Descriptor = {0, 0};
        rp[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[11].Descriptor = {20, 0};
        D3D12_ROOT_SIGNATURE_DESC sig{};
        rp[tileRoot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[tileRoot].Descriptor = {21, 0};
        sig.NumParameters = UINT(std::size(rp));
        sig.pParameters = rp;
        sig.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        root_ = ctx.CreateRootSignature(sig);
        auto tex =
            [&](const char *name, DXGI_FORMAT format, ResourceContents contents = ResourceContents::Temporary)
        {
            return ctx.CreateTexture(
                std::string("VRRT.") + name,
                {.format = format, .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, .contents = contents});
        };
        // Each pixel advances by its number of completed paths, including across zero-count frames.
        sequence_ = tex("Sequence", DXGI_FORMAT_R32_UINT, ResourceContents::Preserve);
        auto integerFormat = [&](DXGI_FORMAT format)
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT caps{format};
            const auto needed = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_LOAD |
                                D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
            return SUCCEEDED(
                       ctx.Gpu().device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &caps, sizeof(caps))) &&
                           (caps.Support1 & needed) == needed &&
                           (caps.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)
                       ? format
                       : DXGI_FORMAT_R32_UINT;
        };
        request_ = tex("RequestedBucket", integerFormat(DXGI_FORMAT_R16_UINT));
        count_ = tex("Count", integerFormat(DXGI_FORMAT_R8_UINT));
        lobeFormat_ = integerFormat(DXGI_FORMAT_R16_UINT);
        ownerMaterial_[0] = tex("OwnerMaterial0", DXGI_FORMAT_R32G32_UINT, ResourceContents::Preserve);
        ownerMaterial_[1] = tex("OwnerMaterial1", DXGI_FORMAT_R32G32_UINT, ResourceContents::Preserve);
        auto buf = [&](const char *n)
        {
            return ctx.CreateBuffer(std::string("VRRT.") + n,
                                    {.stride = 4, .capacity = 1, .unorderedAccess = true});
        };
        hist_ = buf("Histogram");
        telemetry_ = ctx.CreateBuffer("VRRT.Counters",
                                      {.stride = 4, .capacity = VRRT_COUNTER_WORDS, .unorderedAccess = true});
        PrepareController(ctx);
    }
    void PrepareController(RenderContext &ctx)
    {
        if (noise_.Valid())
            return;
        quota_ = ctx.CreateBuffer("VRRT.RingThreshold", {.stride = 4, .capacity = 1, .unorderedAccess = true});
        std::ifstream file("shaders/vrrt/stbn.u8", std::ios::binary | std::ios::ate);
        if (!file || file.tellg() != 1048576)
            throw std::runtime_error("VRRT requires the 128 x 128 x 64 scalar STBN volume");
        std::vector<std::byte> bytes(1048576);
        file.seekg(0);
        file.read(reinterpret_cast<char *>(bytes.data()), bytes.size());
        if (!file)
            throw std::runtime_error("Incomplete VRRT noise volume");
        noise_ = ctx.CreateBuffer("VRRT.StbnValues", {.stride = 4, .capacity = UINT(bytes.size() / 4)});
        ctx.Upload(noise_, std::span(bytes));
    }
    void Begin(RenderContext &ctx, uint64_t lightingEpoch)
    {
        Initialize(ctx);
        const auto &s = ctx.Settings();
        const auto &frame = *static_cast<const PerFrameData *>(ctx.cbPtr);
        const UINT w = ctx.Width(), h = ctx.Height(), maximum = UINT(std::clamp(s.vrrtMaxSpp, 1, 16));
        const float target = std::clamp(s.vrrtTargetSpp, 1.f / 16.f, float(maximum));
        if (UINT64(w) * h * maximum > UINT32_MAX - 63)
            throw std::runtime_error("VRRT pixel or path count exceeds 32 bits");
        const bool inspect = InspectSignals(ctx);
        auto diagnostic = [&](GpuTexture &texture, const char *name, DXGI_FORMAT format)
        {
            if (inspect && !texture.Valid())
                texture = ctx.CreateTexture(
                    name, {.format = format, .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS});
            if (!inspect && texture.Valid())
            {
                ctx.Resources().Destroy(texture);
                texture = {};
            }
        };
        diagnostic(rawD, "VRRT.RawDiffuse", DXGI_FORMAT_R32G32B32A32_FLOAT);
        diagnostic(rawS, "VRRT.RawSpecular", DXGI_FORMAT_R32G32B32A32_FLOAT);
        diagnostic(lobes_, "VRRT.LobeCounts", lobeFormat_);
        diagnostic(first_, "VRRT.First", DXGI_FORMAT_R16G16B16A16_FLOAT);
        const UINT64 frameNo = ctx.renderer->frameNumber;
        const XMVECTOR forward = XMVector3Normalize(XMMatrixTranspose(ctx.view).r[2]);
        const bool cut = XMVectorGetX(XMVector3LengthSq(ctx.scene->cam.eye - XMLoadFloat3(&eye_))) > 4 ||
                         XMVectorGetX(XMVector3Dot(forward, XMLoadFloat3(&forward_))) < .93937f;
        const bool reset = last_ == UINT64_MAX || frameNo != last_ + 1 || cut || w != cb.size.x || h != cb.size.y ||
                           scene_ != ctx.scene->Identity() || topology_ != ctx.scene->topologyVersion ||
                           material_ != ctx.scene->materialVersion || epoch_ != s.nrdResetEpoch ||
                           cb.seed != s.rtgiSeed || ctx.nrdSignals.reset ||
                           !ownerMaterial_[read_].ContentsValid() || !previousZ_.resource ||
                           previousZ_ != RasterTextureStamp::Read(ctx.nrdSignals.prepared.viewZ) ||
                           previousNormal_ != RasterTextureStamp::Read(ctx.nrdSignals.prepared.normalRoughness);
        cb.previousDepthAB = cb.depthAB;
        cb.depthAB = {frame.proj._33, frame.proj._43};
        cb.size = {w, h};
        cb.tiles = {(w + 31) / 32, (h + 15) / 16};
        cb.frame = UINT(frameNo);
        cb.reset = UINT(reset);
        cb.ringCount = ((std::min)(cb.tiles.x, cb.tiles.y) + 1) / 2;
        cb.seed = s.rtgiSeed;
        cb.maxSamples = maximum;
        cb.targetSpp = target;
        cb.budget = UINT(std::llround(double(w) * h * target));
        cb.activeBudget = 1;
        cb.tileBuckets = 4 + maximum;
        paths.Prepare(ctx, maximum, cb.budget);
        cb.pathCapacity = paths.plan.slots;
        SetWorkOrigin(0, 0);
        cb.unjitter = {(ctx.previousPixelJitter.x - ctx.pixelJitter.x) / w,
                       (ctx.previousPixelJitter.y - ctx.pixelJitter.y) / h};
        cb.padding = {};
        cb.rasterNrd = UINT(ctx.gbuffer.nrdMotion);
        cb.view = ctx.countRecording ? 11u : UINT(s.vrrtDebug);
        cb.phase = UINT(s.vrrtStbnPhase);
        cb.sharedConfidenceMode = ctx.sharedConfidenceMode;
        cb.replayComparable = !reset && lightingEpoch == lightingEpoch_;
        cb.historySource = ctx.vrrtResolvedDiffuse.Valid() && ctx.vrrtResolvedSpecular.Valid() ? 2u : 0u;
        lightingEpoch_ = lightingEpoch;
        last_ = frameNo;
        scene_ = ctx.scene->Identity();
        epoch_ = s.nrdResetEpoch;
        topology_ = ctx.scene->topologyVersion;
        material_ = ctx.scene->materialVersion;
        XMStoreFloat3(&eye_, ctx.scene->cam.eye);
        XMStoreFloat3(&forward_, forward);
        ctx.EnsureCapacity(hist_, cb.ringCount * 80);
        ctx.EnsureCapacity(quota_, cb.ringCount + 1);
        SetStage(ctx, clear_, L"shaders/vrrt/budget_clear.hlsl", L"CSClearBudget");
        ctx.BindUav(5, telemetry_);
        ctx.BindUav(6, hist_);
        ctx.Dispatch(((std::max)(UINT(VRRT_COUNTER_WORDS), cb.ringCount * 80u) + 127) / 128);
    }
    void Schedule(RenderContext &ctx)
    {
        auto &g = ctx.gbuffer;
        auto &guide = ctx.nrdSignals.prepared;
        // Slots unused by this entry have valid descriptors of the same resource type.
        const auto &change = ctx.samplingGradient.Valid() ? ctx.samplingGradient : g.normal;
        auto &request = ctx.vrrtPsrActive ? psrRequest_ : requestPipeline_;
        if (!request)
            std::printf("[VRRT Request] actual=R1 gradient=G0 target=%.3f max=%u\n", cb.targetSpp, cb.maxSamples);
        SetStage(ctx, request, L"shaders/vrrt/control.hlsl", L"CSRequest", ctx.vrrtPsrActive ? L"VRRT_PSR=1" : L"");
        const GpuTexture outputs[]{ownerMaterial_[1 - read_], request_};
        ctx.BindUavs(1, outputs);
        const GpuTexture inputs[]{g.depth,
                                  g.normal,
                                  g.material,
                                  g.objectId,
                                  g.motion,
                                  ownerMaterial_[read_],
                                  change,
                                  ctx.vrrtResolvedDiffuse.Valid() ? ctx.vrrtResolvedDiffuse : g.depth,
                                  guide.normalRoughness,
                                  guide.viewZ,
                                  ctx.vrrtResolvedSpecular.Valid() ? ctx.vrrtResolvedSpecular : g.depth,
                                  g.surface};
        ctx.BindTextures(0, {inputs, ctx.VrrtGBufferPrimary() ? 11u : 12u});
        ctx.BindUav(6, hist_);
        ctx.Dispatch(cb.tiles.x, cb.tiles.y);
        SetStage(ctx, threshold_, L"shaders/vrrt/threshold.hlsli", L"CSSolveThreshold");
        ctx.BindBuffer(3, hist_);
        ctx.BindUav(5, quota_);
        ctx.BindUav(6, telemetry_);
        ctx.Dispatch(1);
    }
    bool NextBatch()
    {
        UINT x = cb.workOrigin.x + cb.workExtent.x;
        UINT y = cb.workOrigin.y;
        if (x == cb.size.x)
        {
            x = 0;
            y += cb.workExtent.y;
        }
        if (y == cb.size.y)
            return false;
        SetWorkOrigin(x, y);
        return true;
    }
    void SetWorkOrigin(UINT x, UINT y)
    {
        cb.workOrigin = {x, y};
        cb.workExtent = {(std::min)(cb.size.x - x, paths.plan.width), (std::min)(cb.size.y - y, paths.plan.height)};
    }
    const GpuTexture &PreviousPsrIdentity() const { return ownerMaterial_[read_]; }
    void PublishOrderTiles(RenderContext &ctx, const SecondaryLighting::Constants &lighting)
    {
        VrrtMappingScope scope(ctx, L"VRRT/BudgetPublish", GpuSection::MappingPublish);
        auto &stage = ctx.vrrtPsrActive ? psrPublish_ : orderedPublish_;
        SetStage(ctx, stage, L"shaders/vrrt/st2_publish.hlsl", L"CSPublish",
                 ctx.vrrtPsrActive ? L"VRRT_CLASSIFY_REFLECTION=1;VRRT_SHARC_QUERY=2;VRRT_PSR=1"
                                   : L"VRRT_CLASSIFY_REFLECTION=1;VRRT_SHARC_QUERY=2");
        BindPublication(ctx);
        BindRayInputs(ctx, lighting);
        ctx.BindUav(tileRoot, paths.tiles);
        DispatchPublication(ctx);
    }
    void PublishRayBatch(RenderContext &ctx, const SecondaryLighting::Constants &lighting)
    {
        VrrtMappingScope scope(ctx, L"VRRT/BudgetPublish", GpuSection::MappingPublish);
        ClearBatch(ctx);
        SetStage(ctx, rayBatch_, L"shaders/vrrt/ray_publish.hlsl", L"CSPublish",
                 L"VRRT_BATCH=1;VRRT_CLASSIFY_REFLECTION=1;VRRT_SHARC_QUERY=2");
        BindPublication(ctx);
        BindRayInputs(ctx, lighting);
        DispatchPublication(ctx);
    }
    void PublishProposals(RenderContext &ctx)
    {
        VrrtMappingScope scope(ctx, L"VRRT/BudgetPublish", GpuSection::MappingPublish);
        if (paths.plan.batched)
        {
            ClearBatch(ctx);
            SetStage(ctx, proposalBatch_, L"shaders/vrrt/proposal_publish.hlsl", L"CSPublish", L"VRRT_BATCH=1");
        }
        else
            SetStage(ctx, proposals_, L"shaders/vrrt/proposal_publish.hlsl", L"CSPublish");
        BindPublication(ctx);
        DispatchPublication(ctx);
    }
    void PreparePathArgs(RenderContext &ctx)
    {
        VrrtMappingScope scope(ctx, L"VRRT/Args", GpuSection::MappingArgs);
        if (paths.plan.batched)
            SetStage(ctx, batchArgs_, L"shaders/vrrt/mapping_args.hlsl", L"CSBatchArgs");
        else
        {
            SetStage(ctx, frameArgs_, L"shaders/vrrt/mapping_args.hlsl", L"CSFrameArgs");
            ctx.BindUav(6, telemetry_);
        }
        paths.BindArgs(ctx);
        ctx.Dispatch(1);
    }
    void BindSequence(RenderContext &ctx) const { ctx.BindUav(29, sequence_); }
    void BindRayTasks(RenderContext &ctx) const
    {
        BindSequence(ctx);
        ctx.BindConstants(30, cb);
        paths.BindTrace(ctx);
    }
    void BindPixelTasks(RenderContext &ctx) const
    {
        ctx.BindTexture(28, count_);
        ctx.BindConstants(30, cb);
        paths.BindTrace(ctx);
        ctx.vrrtNrdCount = count_;
    }
    void BindInspectionOutputs(RenderContext &ctx) const
    {
        const GpuTexture out[]{sequence_, first_, lobes_};
        const GpuTexture raw[]{rawD, rawS};
        ctx.BindUavs(29, out);
        ctx.BindUavs(12, raw);
    }
    void DrawDebug(RenderContext &ctx)
    {
        if (!cb.view || last_ != ctx.renderer->frameNumber || !ctx.Settings().vrrtMode)
            return;
        if (cb.view == 1 && ctx.fastHistoryInspection.Valid())
        {
            ctx.SetColor(ctx.fastHistoryInspection, ColorDomain::DisplayLinear);
            return;
        }
        if (!debugImage_.Valid())
            debugImage_ =
                ctx.CreateTexture("VRRT.DebugView", {.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                     .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS});
        const auto &g = ctx.gbuffer;
        SetStage(ctx, debug_, L"shaders/vrrt/shared_debug.hlsli", L"CSDebug");
        const GpuTexture inputs[]{request_,
                                  count_,
                                  g.depth,
                                  g.motion,
                                  lobes_.Valid() ? lobes_ : count_,
                                  rawD.Valid() ? rawD : g.normal,
                                  rawS.Valid() ? rawS : g.normal,
                                  ctx.VrrtGBufferPrimary() ? g.material : g.surface,
                                  ctx.samplingGradient.Valid() ? ctx.samplingGradient : g.normal,
                                  ctx.nrdHistoryConfidence.Valid() ? ctx.nrdHistoryConfidence : g.normal,
                                  g.PrimaryIdentity()};
        ctx.BindTextures(0, inputs);
        ctx.BindUav(1, debugImage_);
        ctx.BindBuffer(3, telemetry_);
        const bool spp = cb.view == 10 || cb.view == 11;
        if (spp)
        {
            VrrtMappingScope timing(ctx, L"VRRT/SPPDisplay", GpuSection::VrrtSppDisplay);
            ctx.Dispatch((cb.size.x + 7) / 8, (cb.size.y + 7) / 8);
        }
        else
            ctx.Dispatch((cb.size.x + 7) / 8, (cb.size.y + 7) / 8);
        if (ctx.countRecording)
        {
            // Record the actual Count palette without replacing this frame's final color.
            auto *image = debugImage_->res.Get();
            auto &tracking = ctx.Gpu().tracking;
            const auto before = tracking.State(image);
            ResourceUse copy{image, D3D12_RESOURCE_STATE_COPY_SOURCE, false};
            ctx.Commands().Use({&copy, 1});
            ctx.countRecording->Record(ctx.Gpu(), ctx.Native(), image);
            ResourceUse restore{image, before, false};
            ctx.Commands().Use({&restore, 1});
            return;
        }
        ctx.SetColor(debugImage_, spp ? ColorDomain::DisplayPalette : ColorDomain::DisplayLinear);
    }
    void Finish(RenderContext &ctx)
    {
        if (auto *capture = ctx.sppCapture)
        {
            capture->frame = cb.frame;
            capture->budget = cb.budget;
            capture->target = cb.targetSpp;
            capture->mode = kVrrtRequestFullRange;
            capture->gradientRequested = kVrrtGradientLocalRelative;
            capture->maximum = cb.maxSamples;
            capture->capacity = cb.pathCapacity;
            capture->rings = cb.ringCount;
            capture->reset = cb.reset;
            capture->comparable = cb.replayComparable;
            capture->receiverMode = cb.sharedConfidenceMode;
            if (capture->audit)
            {
                capture->Texture(ctx, "count", count_);
                capture->Texture(ctx, "lobes", lobes_);
                capture->Texture(ctx, "raw-diffuse", rawD);
                capture->Texture(ctx, "raw-specular", rawS);
            }
            capture->Counters(ctx, telemetry_);
        }
        if (ctx.replayBudgetJournal)
            ctx.replayBudgetSource = telemetry_.Native();
        previousZ_ = RasterTextureStamp::Read(ctx.nrdSignals.prepared.viewZ);
        previousNormal_ = RasterTextureStamp::Read(ctx.nrdSignals.prepared.normalRoughness);
        read_ = 1 - read_;
    }

  private:
    void ClearBatch(RenderContext &ctx)
    {
        SetStage(ctx, clearBatch_, L"shaders/vrrt/mapping_args.hlsl", L"CSClearBatch");
        paths.BindPublish(ctx);
        ctx.Dispatch(1);
    }
    void BindPublication(RenderContext &ctx)
    {
        ctx.BindTexture(0, request_);
        ctx.BindUav(1, count_);
        ctx.BindBuffer(3, quota_);
        ctx.BindBuffer(4, noise_);
        ctx.BindUav(6, telemetry_);
        paths.BindPublish(ctx);
    }
    void BindRayInputs(RenderContext &ctx, const SecondaryLighting::Constants &lighting)
    {
        const auto &g = ctx.gbuffer;
        const GpuTexture inputs[]{g.depth, g.normal, g.material, g.albedo, g.PrimaryIdentity(), sequence_};
        ctx.BindTextures(9, inputs);
        ctx.BindConstants(
            10, PrepareConstants{lighting.invViewProj, lighting.cameraPos, lighting.texSize, lighting.counts.w, 0});
        paths.BindPreparation(ctx);
    }
    void DispatchPublication(RenderContext &ctx) const
    {
        ctx.Dispatch((cb.workExtent.x + 31) / 32,
                     (cb.workExtent.y + VRRT_PUBLISH_HEIGHT - 1) / VRRT_PUBLISH_HEIGHT);
    }
    void SetStage(RenderContext &ctx, ComPtr<ID3D12PipelineState> &stage, const wchar_t *file, const wchar_t *entry,
                  const wchar_t *defines = L"")
    {
        ctx.BeginComputeStage();
        if (!stage)
        {
            auto *shader = ctx.Shader(file, entry, L"cs_6_6", defines);
            D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
            p.pRootSignature = root_.Get();
            p.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            stage = ctx.CreateComputePipeline(p);
        }
        ctx.SetComputePipeline(stage.Get(), root_.Get());
        ctx.BindConstants(2, cb);
    }
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> clear_, requestPipeline_, psrRequest_, threshold_, debug_;
    ComPtr<ID3D12PipelineState> clearBatch_, frameArgs_, batchArgs_;
    ComPtr<ID3D12PipelineState> orderedPublish_, psrPublish_, rayBatch_, proposals_, proposalBatch_;
    GpuTexture ownerMaterial_[2], sequence_, request_, count_, lobes_, first_, debugImage_;
    GpuBuffer hist_, quota_, telemetry_, noise_;
    unsigned read_ = 0, epoch_ = 0;
    uint64_t last_ = UINT64_MAX, scene_ = 0, topology_ = 0, material_ = 0, lightingEpoch_ = 0;
    RasterTextureStamp previousZ_, previousNormal_;
    XMFLOAT3 eye_{}, forward_{};
    DXGI_FORMAT lobeFormat_ = DXGI_FORMAT_R16_UINT;
};
