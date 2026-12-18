#pragma once
#include "../diagnostics/VrrtSppFrame.h"
#include "../pipeline/RenderContext.h"

// NRD-Sample's reduced-resolution irradiance gradient. Two captures retain
// per-camera stochastic measurements; two scratch images filter their change.
class RadianceHistoryConfidence
{
  public:
    struct ReplayInputs
    {
        uint64_t sceneRevision, environmentTextureVersion;
        UINT shaderOptions, transportFlags;
        bool hasEmitterTlas;
        float maxRayDistance, pixelAngularRadius, exposure;
        bool operator==(const ReplayInputs &) const = default;
    };
    UINT Width() const { return constants_.info.x; }
    UINT Height() const { return constants_.info.y; }
    bool ReusedMeasurement() const { return constants_.info.w == 2; }
    static void Describe(D3D12_ROOT_PARAMETER *roots, const D3D12_DESCRIPTOR_RANGE &outputs)
    {
        static const D3D12_DESCRIPTOR_RANGE input{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 8, 0};
        roots[0].ParameterType = roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[0].DescriptorTable = {1, &input};
        roots[1].DescriptorTable = {1, &outputs};
        roots[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[2].Descriptor = {0, 8};
    }

    void BindTraining(RenderContext &ctx, UINT slot, const PerFrameData &frame, UINT seed, ReplayInputs inputs)
    {
        if (!blur_)
            Initialize(ctx);
        const auto index = ctx.renderer->frameNumber;
        const bool valid = index == lastFrame_ + 1 && scene_ == ctx.scene->Identity() &&
                           resetEpoch_ == ctx.Settings().nrdResetEpoch && stored_[read_].ContentsValid() &&
                           stored_[read_].Version() == storedVersion_;
        const float tanX = 1.f / XMVectorGetX(ctx.proj.r[0]), tanY = 1.f / XMVectorGetY(ctx.proj.r[1]);
        // PREV reuses the saved camera and RNG. The measurement traces exactly one opaque bounce,
        // does not query SHARC, and its lighting is independent of the current camera. Any tracked
        // geometry, texture, lighting, transport or lens change restores the full previous ray.
        const bool reuse = valid && ctx.Settings().cachedReuseConfidenceMeasurement &&
                           !ctx.scene->NativeGeometryMayDiffer() && inputs == previousInputs_;
        constants_.info = {blurred_[0]->width, blurred_[0]->height, previousSeed_, valid ? (reuse ? 2u : 1u) : 0u};
        constants_.params = {ctx.Settings().output.MeshExposure(ctx.scene->acesInputScale), tanX, tanY,
                             2.f * tanY * float(ctx.Width()) / ctx.Height()};
        const auto denoiserFrames = ctx.Settings().fastTaa ? ctx.adaptiveHistoryFrames : 30u;
        constants_.blurInfo = {0, UINT(index), 2u * denoiserFrames, ctx.Settings().nrdMode == NrdMode::Relax};
        if (!valid)
        {
            XMStoreFloat4x4(&constants_.previousView, ctx.view);
            constants_.previousInverse = frame.invViewProj;
            constants_.previousEye = frame.cameraPos;
        }
        // On an unchanged scene (or a reset), training writes final confidence directly.
        const GpuTexture outputs[]{stored_[1 - read_], blurred_[constants_.info.w == 1 ? 0 : 1]};
        {
            ctx.BindTexture(slot, stored_[read_]);
            ctx.BindUavs(slot + 1, outputs);
        }
        ctx.BindConstants(slot + 2, constants_);
        read_ = 1 - read_;
        previousSeed_ = seed;
        previousInputs_ = inputs;
        scene_ = ctx.scene->Identity();
        resetEpoch_ = ctx.Settings().nrdResetEpoch;
        lastFrame_ = index;
        storedVersion_ = stored_[read_].Version();
    }

    void FilterForDenoising(RenderContext &ctx, const PerFrameData &frame)
    {
        if (localGradient_.Valid())
        {
            ctx.Resources().Destroy(localGradient_);
            localGradient_ = {};
        }
        const bool replay = constants_.info.w == 1;
        if (auto *capture = ctx.sppCapture)
        {
            RecordHistory(*capture);
            capture->gradientActive = -1;
            capture->rawChannel = replay ? 0 : -1;
            capture->samplingChannel = -1;
            capture->depthChannel = 3;
        }
        InspectAbsoluteInput(ctx);
        if (replay)
        {
            Blur(ctx, 1, blur_.Get());
            FinishFiltering(ctx);
        }
        ctx.samplingGradient = blurred_[1];
        ctx.sharedConfidenceMode = constants_.info.w;
        PublishConfidence(ctx, frame);
    }

    void FilterForSampling(RenderContext &ctx, const PerFrameData &frame)
    {
        const bool replay = constants_.info.w == 1;
        const UINT receiver = constants_.info.w + (replay ? 4u : 0u);
        if (auto *capture = ctx.sppCapture)
        {
            RecordHistory(*capture);
            capture->gradientActive = int(kVrrtGradientLocalRelative);
            capture->rawChannel = replay ? 1 : -1;
            capture->samplingChannel = replay ? 0 : -1;
            capture->depthChannel = replay ? 1 : 3;
        }
        const UINT modeBit = 1u << constants_.info.w;
        if (!(reportedModes_ & modeBit))
        {
            reportedModes_ |= modeBit;
            std::printf("[VRRT Gradient] actual=G0 history=%u blurSteps=%u receiver=%u signal=%s\n",
                        constants_.info.w, replay ? 5u : 0u, receiver,
                        replay ? "Sampling.R/Sampling.G" : "zero-change");
        }
        if (ctx.Settings().vrrtDebug == 1)
            Inspect(ctx, blurred_[replay ? 0 : 1], 4u);
        else
            InspectAbsoluteInput(ctx);
        if (replay)
        {
            PublishRelativeGradient(ctx);
            FinishFiltering(ctx);
        }
        ctx.samplingGradient = replay ? localGradient_ : blurred_[1];
        ctx.sharedConfidenceMode = receiver;
        PublishConfidence(ctx, frame);
    }

  private:
    void RecordHistory(VrrtSppFrame &capture) const
    {
        capture.confidenceHistoryMode = constants_.info.w;
        capture.blurSteps = constants_.info.w == 1 ? 5 : 0;
        if (capture.blurSteps)
            capture.ConfidenceInputs(std::as_bytes(std::span(&constants_, 1)));
    }

    void InspectAbsoluteInput(RenderContext &ctx)
    {
        const auto view = ctx.Settings().fastHistoryView;
        if (view == FastHistoryView::RawGradient)
            Inspect(ctx, blurred_[constants_.info.w == 1 ? 0 : 1], UINT(view));
        else if (view == FastHistoryView::Off && inspection_.Valid())
        {
            ctx.Resources().Destroy(inspection_);
            inspection_ = {};
        }
    }

    void PublishRelativeGradient(RenderContext &ctx)
    {
        if (!localRoot_)
        {
            D3D12_ROOT_PARAMETER roots[3]{};
            const D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 8, 0};
            Describe(roots, outputs);
            D3D12_DESCRIPTOR_RANGE pair{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 8, 0};
            roots[0].DescriptorTable = {1, &pair};
            D3D12_ROOT_SIGNATURE_DESC sig{};
            sig.NumParameters = _countof(roots);
            sig.pParameters = roots;
            localRoot_ = ctx.CreateRootSignature(sig);
        }
        if (!relativeBlur_)
            relativeBlur_ = ShaderPipeline(ctx, L"CSBlurRelativeForSampling", localRoot_.Get());
        if (!localGradient_.Valid())
            localGradient_ = ctx.CreateTexture("CachedPT.Confidence.Sampling",
                                               {.format = DXGI_FORMAT_R16G16_FLOAT,
                                                .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                .divisor = 5,
                                                .alignWidth = 16,
                                                .alignHeight = 16});
        const GpuTexture inputs[]{blurred_[0], stored_[1 - read_]};
        const GpuTexture outputs[]{blurred_[1], localGradient_};
        constants_.blurInfo.x = 1;
        ctx.SetComputePipeline(relativeBlur_.Get(), localRoot_.Get());
        ctx.BindTextures(0, inputs);
        ctx.BindUavs(1, outputs);
        ctx.BindConstants(2, constants_);
        ctx.Dispatch((constants_.info.x + 15) / 16, (constants_.info.y + 15) / 16);
    }

    void Blur(RenderContext &ctx, UINT step, ID3D12PipelineState *filter)
    {
        constants_.blurInfo.x = step;
        ctx.SetComputePipeline(filter, root_.Get());
        ctx.BindTexture(0, blurred_[(step - 1) & 1u]);
        ctx.BindUav(1, blurred_[step & 1u]);
        ctx.BindConstants(2, constants_);
        ctx.Dispatch((constants_.info.x + 15) / 16, (constants_.info.y + 15) / 16);
    }

    void FinishFiltering(RenderContext &ctx)
    {
        for (UINT step = 2; step < 5; ++step)
            Blur(ctx, step, blur_.Get());
        if (ctx.Settings().fastHistoryView == FastHistoryView::FilteredGradient)
        {
            if (!inspectBlur_)
                inspectBlur_ = ShaderPipeline(ctx, L"CSBlurForInspection", root_.Get());
            Blur(ctx, 5, inspectBlur_.Get());
        }
        else
            Blur(ctx, 5, blur_.Get());
    }

    void PublishConfidence(RenderContext &ctx, const PerFrameData &frame)
    {
        ctx.nrdHistoryConfidence = blurred_[1];
        const auto view = ctx.Settings().fastHistoryView;
        if (view == FastHistoryView::FilteredGradient || view == FastHistoryView::Confidence)
            Inspect(ctx, ctx.nrdHistoryConfidence, UINT(view));
        XMStoreFloat4x4(&constants_.previousView, ctx.view);
        constants_.previousInverse = frame.invViewProj;
        constants_.previousEye = frame.cameraPos;
    }

    Microsoft::WRL::ComPtr<ID3D12PipelineState> ShaderPipeline(RenderContext &ctx, const wchar_t *entry,
                                                               ID3D12RootSignature *root)
    {
        auto *cs = ctx.Shader(L"shaders/radiance_history_confidence.hlsl", entry, L"cs_6_6");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root;
        desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return ctx.CreateComputePipeline(desc);
    }
    void Inspect(RenderContext &ctx, const GpuTexture &source, UINT shaderChannel)
    {
        if (!inspect_)
            inspect_ = ShaderPipeline(ctx, L"CSInspect", root_.Get());
        if (!inspection_.Valid())
            inspection_ = ctx.CreateTexture(
                "CachedPT.Confidence.Inspection",
                {.format = DXGI_FORMAT_R16G16B16A16_FLOAT, .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS});
        auto inspectionConstants = constants_;
        inspectionConstants.blurInfo.x = shaderChannel;
        ctx.SetComputePipeline(inspect_.Get(), root_.Get());
        ctx.BindTexture(0, source);
        ctx.BindUav(1, inspection_);
        ctx.BindConstants(2, inspectionConstants);
        ctx.Dispatch((ctx.Width() + 15) / 16, (ctx.Height() + 15) / 16);
        ctx.fastHistoryInspection = inspection_;
    }
    void Initialize(RenderContext &ctx)
    {
        D3D12_ROOT_PARAMETER roots[3]{};
        const D3D12_DESCRIPTOR_RANGE filtered{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 8, 0};
        Describe(roots, filtered);
        D3D12_ROOT_SIGNATURE_DESC sig{};
        sig.NumParameters = _countof(roots);
        sig.pParameters = roots;
        root_ = ctx.CreateRootSignature(sig);
        blur_ = ShaderPipeline(ctx, L"CSBlur", root_.Get());
        TextureDesc image{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                          .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          .divisor = 5,
                          .alignWidth = 16,
                          .alignHeight = 16};
        blurred_[0] = ctx.CreateTexture("CachedPT.Confidence.FilterPing", image);
        blurred_[1] = ctx.CreateTexture("CachedPT.Confidence.FilterPong", image);
        image.contents = ResourceContents::Preserve;
        stored_[0] = ctx.CreateTexture("CachedPT.Confidence.MeasurementPing", image);
        stored_[1] = ctx.CreateTexture("CachedPT.Confidence.MeasurementPong", image);
    }
    struct Constants
    {
        DirectX::XMFLOAT4X4 previousInverse, previousView;
        DirectX::XMFLOAT4 previousEye;
        DirectX::XMUINT4 info;
        DirectX::XMFLOAT4 params;
        DirectX::XMUINT4 blurInfo;
    } constants_{};
    ReplayInputs previousInputs_{};
    GpuTexture stored_[2], blurred_[2], inspection_;
    GpuTexture localGradient_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> localRoot_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> relativeBlur_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> blur_, inspectBlur_, inspect_;
    UINT read_ = 0, previousSeed_ = 0;
    UINT reportedModes_ = 0;
    uint64_t lastFrame_ = UINT64_MAX, scene_ = 0, resetEpoch_ = 0, storedVersion_ = 0;
};
