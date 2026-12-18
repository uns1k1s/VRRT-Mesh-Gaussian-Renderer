#pragma once
#include "VrrtShaderVariants.h"
#include "../RenderOptions.h"
#include "../diagnostics/VrrtSppFrame.h"
#include "../pipeline/RenderContext.h"
#include <array>
#include <cmath>
#include <cstdint>

// Storage and scheduling for the optional cached path tracer. Existing RTGI,
// ReSTIR DI and NRD passes do not depend on this class.
//
// Order: BeginFrame -> low-resolution update -> Resolve -> trace/query -> NRD -> compose/store.
// The history epoch covers scene content, materials, lights and integrator settings.
// Rigid transforms invalidate world-space SHARC separately. Camera cuts/frame gaps/resize are
// additionally handled here. No L1 query ever reads this frame's NRD output.
class RadianceCache
{
  public:
    static constexpr UINT RootParameterCount = 5;
    static constexpr UINT RegisterSpace = 7;
    static constexpr UINT Capacity = 1u << 22;
    static_assert(Capacity == (1u << 22),
                  "Keep Capacity synchronized with RADIANCE_CACHE_CAPACITY in radiance_cache.hlsli");
    struct FrameInfo
    {
        // Same untransposed DirectXMath memory layout as PerFrameData.
        DirectX::XMFLOAT4X4 viewProj{}, inverseViewProj{};
        DirectX::XMFLOAT4 cameraPosition{};
        uint64_t illumination = 0, frameIndex = 0, historyEpoch = 0, visibilityRevision = 0;
        bool reset = false, l1Enabled = true, l2Enabled = true, meshLightTraining = false;
        bool retainOnRigidMotion = false;
    };
    struct Constants
    {
        DirectX::XMFLOAT4X4 previousViewProj{}, currentViewProj{};
        DirectX::XMFLOAT4 camera{}, previousCamera{};
        DirectX::XMUINT4 info{}, controls{};
        DirectX::XMFLOAT4 grid{45.f, 100.f, 0, 0};
        DirectX::XMUINT4 resolve{30, 8, 32, 0}; // NRD accumulation window, SHARC stale and responsive windows
    };
    static_assert(sizeof(Constants) == 224);

    // Append these five parameters to the caller's root signature. Their range
    // descriptor has static storage and remains valid through serialization.
    static void DescribeRootParameters(D3D12_ROOT_PARAMETER *first)
    {
        static const D3D12_DESCRIPTOR_RANGE historyRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, RegisterSpace, 0};
        for (UINT i = 0; i < RootParameterCount; ++i)
            first[i] = {};
        first[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        first[0].DescriptorTable = {1, &historyRange};
        for (UINT i = 0; i < 3; ++i)
        {
            first[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            first[1 + i].Descriptor = {i, RegisterSpace};
        }
        first[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        first[4].Descriptor = {0, RegisterSpace};
    }

    void Initialize(RenderContext &ctx)
    {
        if (resolveRoot_)
            return;
        D3D12_ROOT_PARAMETER resolveParameters[RootParameterCount]{};
        DescribeRootParameters(resolveParameters);
        D3D12_ROOT_SIGNATURE_DESC resolveDescription{};
        resolveDescription.NumParameters = RootParameterCount;
        resolveDescription.pParameters = resolveParameters;
        resolveRoot_ = ctx.CreateRootSignature(resolveDescription);
        clearPipeline_ = MakePipeline(ctx, resolveRoot_.Get(), L"shaders/radiance_cache_resolve.hlsl", L"CSClear");
        resolvePipeline_ =
            MakePipeline(ctx, resolveRoot_.Get(), L"shaders/radiance_cache_resolve.hlsl", L"CSResolve");

        TextureDesc image{.format = DXGI_FORMAT_R16_FLOAT,
                          .flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          .contents = ResourceContents::Preserve};
        signedDepth_ = ctx.CreateTexture("CachedPT.L1.SignedViewDepth", image);
        BufferDesc buffer{.stride = 8,
                          .capacity = Capacity,
                          .unorderedAccess = true,
                          .contents = ResourceContents::Preserve,
                          .exactCapacity = true};
        hash_ = ctx.CreateBuffer("CachedPT.SHARC.Hash", buffer);
        buffer.stride = 16;
        accumulation_ = ctx.CreateBuffer("CachedPT.SHARC.Accumulation", buffer);
        buffer.stride = 16;

        resolved_ = ctx.CreateBuffer("CachedPT.SHARC.Resolved", buffer);
    }

    unsigned recovery_ = 0;
    void Invalidate()
    {
        invalidated_ = true;
        storedHistory_ = false;
    }

    void BeginFrame(RenderContext &ctx, const FrameInfo &frame)
    {
        Initialize(ctx);
        const bool gap = !begun_ || frame.frameIndex != lastFrame_ + 1;
        const bool resized = width_ != ctx.Width() || height_ != ctx.Height();
        const bool changed = !begun_ || frame.historyEpoch != frame_.historyEpoch;
        const auto forward = CameraForward(frame);
        bool cut = false;
        if (begun_)
        {
            using namespace DirectX;
            const auto delta = XMLoadFloat4(&frame.cameraPosition) - XMLoadFloat4(&frame_.cameraPosition);
            cut = XMVectorGetX(XMVector3LengthSq(delta)) > 4.f ||
                  XMVectorGetX(XMVector3Dot(XMLoadFloat3(&forward), XMLoadFloat3(&lastForward_))) < .9396926f;
        }
        const bool l2Restart =
            begun_ && (frame.l2Enabled != frame_.l2Enabled || frame.meshLightTraining != frame_.meshLightTraining);
        const bool resetHistory = invalidated_ || frame.reset || gap || resized || changed || cut;
        // Geometry content still invalidates history through historyEpoch. Replay keeps the full visibility revision.
        const bool resetSharc =
            resetHistory || l2Restart ||
            (!frame.retainOnRigidMotion && frame.visibilityRevision != frame_.visibilityRevision) ||
            (frame.l2Enabled && (!hash_.ContentsValid() || !resolved_.ContentsValid()));
        const bool historyValid = !resetHistory && storedHistory_ && frame.l1Enabled &&
                                  storedFrame_ + 1 == frame.frameIndex && diffuseHistory_.Valid() &&
                                  specularHistory_.Valid() && signedDepth_.ContentsValid() &&
                                  signedDepth_.Version() == storedDepthVersion_;
        constants_.previousViewProj = historyValid ? storedViewProj_ : frame.viewProj;
        constants_.currentViewProj = frame.viewProj;
        // NRD-Sample discounts screen-space cache confidence even after convergence.
        const auto denoiserFrames = ctx.Settings().fastTaa ? ctx.adaptiveHistoryFrames : 30u;
        constants_.resolve.x = 2u * denoiserFrames;
        // Reflected, off-screen walls get fewer training paths than a directly
        // visible surface. Keep their cells for the lighting history window.
        constants_.resolve.y = frame.meshLightTraining ? (std::max)(8u, constants_.resolve.x) : 8u;
        constants_.grid.x = frame.meshLightTraining ? 30.f : 45.f;
        const float accumulation = historyValid ? .3f * denoiserFrames : 0.f;
        constants_.grid.z = accumulation / (1.f + accumulation);
        constants_.camera = frame.cameraPosition;
        // SHARC needs the preceding frame's camera even if no L1 image was stored.
        constants_.previousCamera = begun_ && !resetSharc ? frame_.cameraPosition : frame.cameraPosition;
        constants_.info = {ctx.Width(), ctx.Height(), static_cast<UINT>(frame.frameIndex), historyValid ? 1u : 0u};
        constants_.controls = {Capacity, (frame.l1Enabled ? 1u : 0u) | (frame.l2Enabled ? 2u : 0u), 0, 0};
        const bool motion = begun_ && frame.visibilityRevision != frame_.visibilityRevision;
        const bool signal = motion || (begun_ && (changed || frame.illumination != frame_.illumination));
        if (!begun_ || resized || gap)
            recovery_ = 0;
        const bool guarded = signal || recovery_ != 0;
        recovery_ = signal ? 30u : (recovery_ ? recovery_ - 1 : 0);
        constants_.controls.z = guarded;
        constants_.controls.w = resetSharc;
        frame_ = frame;
        width_ = ctx.Width();
        height_ = ctx.Height();
        lastFrame_ = frame.frameIndex;
        lastForward_ = forward;
        begun_ = true;
        invalidated_ = false;
        // StoreHistory must explicitly commit a new image before the next frame.
        storedHistory_ = false;
        if ((resetSharc) && frame.l2Enabled)
        {
            ctx.SetComputePipeline(clearPipeline_.Get(), resolveRoot_.Get());
            Bind(ctx, 0);
            if (ctx.profiler)
                ctx.profiler->BeginSection(ctx.commandList, GpuSection::SharcClear);
            ctx.Dispatch((Capacity + 255) / 256);
            if (ctx.profiler)
                ctx.profiler->EndSection(ctx.commandList, GpuSection::SharcClear);
        }
    }

    void BindHistoryInputs(RenderContext &ctx, UINT firstRootSlot)
    {
        // Both physical outputs survive until NRD runs again, after the next opaque trace.
        // The signed depth separately retains surface orientation without changing either lobe's alpha.
        const GpuTexture inputs[]{diffuseHistory_.Or(signedDepth_), signedDepth_,
                                  specularHistory_.Or(signedDepth_)};
        ctx.BindTextures(firstRootSlot, inputs);
        ctx.BindConstants(firstRootSlot + 4, constants_);
    }

    void Bind(RenderContext &ctx, UINT firstRootSlot)
    {
        BindHistoryInputs(ctx, firstRootSlot);
        ctx.BindUav(firstRootSlot + 1, hash_);
        ctx.BindUav(firstRootSlot + 2, accumulation_);
        ctx.BindUav(firstRootSlot + 3, resolved_);
    }

    void Resolve(RenderContext &ctx)
    {
        if (!begun_ || !frame_.l2Enabled)
            return;
        ctx.SetComputePipeline(resolvePipeline_.Get(), resolveRoot_.Get());
        Bind(ctx, 0);
        // The binding API inserts UAV barriers after the caller's trace dispatch
        // and before this resolve; its writes are also ordered before next trace.
        ctx.Dispatch((Capacity + 255) / 256);
    }

    void BindHistoryOutputs(RenderContext &ctx, UINT firstSlot, DirectX::XMFLOAT4 orientationAxis)
    {
        struct StoreConstants
        {
            DirectX::XMFLOAT4X4 inverseViewProj;
            DirectX::XMFLOAT4 orientationAxis, eye;
        };
        ctx.BindUav(firstSlot, signedDepth_);
        ctx.BindConstants(firstSlot + 1,
                          StoreConstants{frame_.inverseViewProj, orientationAxis, frame_.cameraPosition});
    }

    void CommitHistory(const GpuTexture &denoisedDiffuse, const GpuTexture &denoisedSpecular)
    {
        diffuseHistory_.Observe(denoisedDiffuse);
        specularHistory_.Observe(denoisedSpecular);
        storedViewProj_ = frame_.viewProj;
        storedFrame_ = frame_.frameIndex;
        storedDepthVersion_ = signedDepth_.Version();
        storedHistory_ = true;
    }

    bool L1HistoryValid() const { return constants_.info.w != 0; }

  private:
    static Microsoft::WRL::ComPtr<ID3D12PipelineState> MakePipeline(RenderContext &ctx, ID3D12RootSignature *root,
                                                                    const wchar_t *file, const wchar_t *entry)
    {
        auto *shader = ctx.Shader(file, entry, L"cs_6_6", {}, vrrt::SharcFlags);
        D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
        description.pRootSignature = root;
        description.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        return ctx.CreateComputePipeline(description);
    }
    static DirectX::XMFLOAT3 CameraForward(const FrameInfo &frame)
    {
        using namespace DirectX;
        const auto farPosition =
            XMVector3TransformCoord(XMVectorSet(0, 0, .9f, 1), XMLoadFloat4x4(&frame.inverseViewProj));
        XMFLOAT3 direction;
        XMStoreFloat3(&direction, XMVector3Normalize(farPosition - XMLoadFloat4(&frame.cameraPosition)));
        return direction;
    }
    struct BorrowedImage
    {
        GpuTexture::WeakHandle handle;
        uint64_t version = 0, content = 0;
        void Observe(const GpuTexture &texture)
        {
            handle = texture.Observe();
            version = texture.Version();
            content = texture->contentVersion;
        }
        bool Valid() const
        {
            const auto texture = GpuTexture::Lock(handle);
            return texture.ContentsValid() && texture.Version() == version && texture->contentVersion == content;
        }
        GpuTexture Or(const GpuTexture &fallback) const
        {
            const auto texture = GpuTexture::Lock(handle);
            return texture.Valid() ? texture : fallback;
        }
    } diffuseHistory_, specularHistory_;
    GpuTexture signedDepth_;
    GpuBuffer hash_, accumulation_, resolved_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> resolveRoot_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> clearPipeline_, resolvePipeline_;
    Constants constants_{};
    FrameInfo frame_{};
    DirectX::XMFLOAT4X4 storedViewProj_{};
    DirectX::XMFLOAT3 lastForward_{};
    UINT width_ = 0, height_ = 0;
    uint64_t lastFrame_ = 0, storedFrame_ = 0;
    uint64_t storedDepthVersion_ = 0;
    bool begun_ = false, invalidated_ = true, storedHistory_ = false;
};
