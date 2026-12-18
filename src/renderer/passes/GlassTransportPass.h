#pragma once
#include "CachedPathTracingPass.h"
#include "GlassMaterialProof.h"

// The opaque compositor feeds the transparent paths, as in NRD-Sample.
class GlassTransportPass final : public RenderPass
{
  public:
    static constexpr const wchar_t *shaderFile = L"shaders/glass_transport.hlsl";
    const CachedPathTracingPass &Trace() const { return trace_; }
    explicit GlassTransportPass(CachedPathTracingPass &trace) : RenderPass("Glass.Transport"), trace_(trace) {}

    void Initialize(RenderContext &ctx) override
    {
        D3D12_DESCRIPTOR_RANGE input[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 2, 0},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 9, 2, 7}};
        D3D12_DESCRIPTOR_RANGE surfaceInputs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 7, 2, 0};
        D3D12_DESCRIPTOR_RANGE glassOutputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 2, 0};
        D3D12_ROOT_PARAMETER roots[kGlassOutputs + 1]{};
        roots[kSurfaceInputs].ParameterType = roots[kGlassOutputs].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[kSurfaceInputs].DescriptorTable = {1, &surfaceInputs};
        roots[kGlassOutputs].DescriptorTable = {1, &glassOutputs};
        roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[0].DescriptorTable = {ctx.DualRasterNormals() ? 2u : 1u, input};
        constexpr UINT registers[]{4, 5, 6, 7, 8, 9, 11, 12};
        for (UINT i = 0; i < std::size(registers); ++i)
        {
            roots[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            roots[1 + i].Descriptor = {registers[i], 0};
        }
        roots[9].ParameterType = roots[11].ParameterType = roots[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[11].Descriptor = {2, 0};
        roots[9].Descriptor = {0, 0};
        roots[12].Descriptor = {1, 0};
        roots[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        roots[10].Descriptor = {20, 0};
        RadianceCache::DescribeRootParameters(roots + 13);
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC signature{};
        signature.NumParameters = UINT(std::size(roots));
        signature.pParameters = roots;
        signature.NumStaticSamplers = 1;
        signature.pStaticSamplers = &sampler;
        signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                          D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        rootSig = ctx.CreateRootSignature(signature);
#if ENABLE_NRD
        const wchar_t *options = L"CACHED_PATH_OPTIONS=64";
#else
        const wchar_t *options = L"CACHED_PATH_OPTIONS=0";
#endif
        auto bytecode = [&](const wchar_t *entry, const wchar_t *stage)
        {
            auto *blob = ctx.Shader(shaderFile, entry, stage, options, vrrt::SharcFlags);
            return D3D12_SHADER_BYTECODE{blob->GetBufferPointer(), blob->GetBufferSize()};
        };
        const auto &layout = MeshVertexLayout();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.InputLayout = {layout, UINT(std::size(layout))};
        desc.VS = bytecode(L"VSGlass", L"vs_6_6");
        desc.PS = bytecode(L"PSGlassDepth", L"ps_6_6");
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.SampleDesc = {1, 0};
        desc.SampleMask = UINT_MAX;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc =
            ctx.ReversedCameraDepth() ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        // Keep both MRTs bound across the depth and color draws. The prepass
        // has zero color writes, so only surviving front interfaces are shaded.
        desc.NumRenderTargets = 2;
        desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        depthPipeline_ = ctx.CreateGraphicsPipeline(desc);
        desc.PS = {};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
        glassShadingDesc_ = desc;
        rasterVariants_.clear();
        computeVariants_.clear();
        const auto outputFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        output_ =
            ctx.CreateTexture("Glass.Composed", TextureDesc{.format = desc.RTVFormats[0], .flags = outputFlags});
        motion_ =
            ctx.CreateTexture("Glass.Motion", TextureDesc{.format = desc.RTVFormats[1], .flags = outputFlags});
        depth_ = ctx.CreateTexture("Glass.Depth", TextureDesc{.format = DXGI_FORMAT_R32_TYPELESS,
                                                              .flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                                              .depthClear = ctx.CameraDepthClear()});

        desc.PS = bytecode(L"PSGlassVisibility", L"ps_6_6");
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc =
            ctx.ReversedCameraDepth() ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS;
        desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
        visibilityPipeline_ = ctx.CreateGraphicsPipeline(desc);
    }

    void Execute(RenderContext &ctx) override
    {
        if (!ctx.Settings().glassTransport || ctx.Scene().Tables().GlassInstances().empty())
            return;
        const ViewFrustum frustum(ctx.view * ctx.proj);
        GlassMaterialProof optics;
        visible_.clear();
        for (UINT index : ctx.Scene().Tables().GlassInstances())
        {
            const auto &obj = ctx.scene->ObjectAt(index);
            const auto &m = ctx.scene->materials[obj.materialIndex];
            // Re-read the current material/texture metadata while walking the
            // draw list. Managed writes invalidate a uniform texel immediately.
            optics.Include(obj.materialIndex, m, (m.flags & 2u) ? ctx.renderer->rm.TryGet(m.mr) : nullptr);
            if (frustum.Intersects(obj.worldBounds))
                visible_.push_back(index);
        }
        if (visible_.empty())
            return;
        if (ctx.profiler)
            ctx.profiler->BeginSection(ctx.commandList, GpuSection::GlassTransport);
        const auto &pf = *static_cast<const PerFrameData *>(ctx.cbPtr);
        // A ray that hits an opaque surface can read its diffuse, specular and
        // emission inputs directly. Draw the glass over the existing opaque image.
        const bool composed = ctx.opaqueLighting.diffuse.Valid();
        const auto opaqueColor = ctx.color;
        const bool worldSpace = trace_.Lighting().AllInstanceTransformsIdentity();
        UINT permutation =
            ctx.scene->NativeGeometryMayDiffer() ? 0u : optics.Permutation() | (worldSpace ? 4u : 0u);
        if (optics.fullTransmission && !ctx.scene->MeshDataMayDiffer())
            permutation |= 2u;
        const auto mode = trace_.ActiveOpacityMode();
        const auto bounce = ctx.Settings().vrrtInterobjectBounce;
        const ShaderKey key{permutation, mode, bounce};
        GpuTexture target;
        if (ctx.Settings().glassComputeShading)
        {
            const auto writable = opaqueColor->res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            target = composed && writable ? opaqueColor : output_;
            if (!composed || !writable)
                ctx.CopyTexture(opaqueColor, target);
            ShadeCompute(ctx, pf, key, target);
        }
        else
        {
            target = composed ? opaqueColor : output_;
            if (!composed)
                ctx.CopyTexture(opaqueColor, target);
            ShadeRaster(ctx, pf, key, target);
        }
        ctx.SetColor(target, ColorDomain::SceneLinear);
        ctx.glassMotion = motion_;
        ctx.glassDepth = depth_;
        if (ctx.profiler)
            ctx.profiler->EndSection(ctx.commandList, GpuSection::GlassTransport);
    }

  private:
    struct ShaderKey
    {
        UINT material;
        opacity::Mode opacityMode;
        VrrtInterobjectBounce bounce;
        auto operator<=>(const ShaderKey &) const = default;

        std::wstring Definitions() const
        {
            const UINT options = (material << 8) | (ENABLE_NRD ? 64u : 0u);
            auto define =
                L"GLASS_TRANSPORT_OPTIONS=" + std::to_wstring(options) + opacity::shaderSuffix(opacityMode);
            if (bounce == VrrtInterobjectBounce::Off)
                define += L";VRRT_NO_INTEROBJECT_BOUNCE=1";
            return define;
        }
    };

    void DrawFrontFaces(RenderContext &ctx, const PerFrameData &pf, const GpuTexture &target,
                        ID3D12PipelineState *pipeline)
    {
        const GpuTexture targets[]{target, motion_};
        ctx.SetRenderTargets(targets, depth_);
        ctx.ClearDepth(depth_, ctx.CameraDepthClear());
        ctx.ClearRenderTarget(motion_, std::array<float, 4>{0, 0, 0, -1});
        ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.SetPipeline(pipeline, rootSig.Get());
        ctx.BindBuffer(2, ctx.Scene().Instances());
        ctx.BindBuffer(3, ctx.Scene().Materials());
        DrawVisible(ctx, pf);
    }

    void BindLighting(RenderContext &ctx, const PerFrameData &pf, opacity::Mode mode)
    {
        const bool composed = ctx.opaqueLighting.diffuse.Valid();
        const auto opaqueColor = ctx.color;
        const auto diffuse = composed ? ctx.opaqueLighting.diffuse : opaqueColor;
        const auto specular = composed ? ctx.opaqueLighting.specular : opaqueColor;
        const GpuTexture inputs[]{diffuse,
                                  ctx.gbuffer.depth,
                                  ctx.gbuffer.PrimaryIdentity(),
                                  diffuse,
                                  specular,
                                  ctx.gbuffer.emission,
                                  ctx.gbuffer.normal,
                                  ctx.gbuffer.material};
        ctx.BindTextures(0, {inputs, ctx.DualRasterNormals() ? 8u : 7u});
        auto *top = opacity::usesMicromaps(mode) ? ctx.Scene().accelerationStructures.OpacityTlas() : nullptr;
        ctx.BindBuffer(1, ctx.Resources().ImportBuffer(top ? top : ctx.Scene().Tlas(), 1));
        ctx.BindBuffer(2, ctx.Scene().Instances());
        ctx.BindBuffer(3, ctx.Scene().Materials());
        trace_.Lighting().BindSecondaryLighting(ctx, 4);
        ctx.BindConstants(9, trace_.FrameLighting());
        struct Frame
        {
            DirectX::XMFLOAT4X4 viewProj;
            DirectX::XMUINT4 compose;
            DirectX::XMFLOAT4X4 previousViewProj;
            DirectX::XMFLOAT4 eyeInPreviousClip;
        };
        const UINT frame = ctx.Settings().rtgiFreezeSeed ? 0u : UINT(ctx.renderer->frameNumber);
        const auto eye = DirectX::XMVectorSetW(DirectX::XMLoadFloat4(&pf.cameraPos), 1.f);
        const bool translated = ctx.Settings().fastTaa && ctx.renderer->havePrevFrame &&
                                !DirectX::XMVector3Equal(eye, DirectX::XMLoadFloat4(&ctx.renderer->prevCameraPos));
        Frame constants{
            pf.viewProj, {UINT(composed), frame, UINT(translated), UINT(ctx.Settings().fastTaa)}, pf.prevViewProj};
        DirectX::XMStoreFloat4(&constants.eyeInPreviousClip,
                               DirectX::XMVector4Transform(eye, DirectX::XMLoadFloat4x4(&pf.prevViewProj)));
        ctx.BindConstants(12, constants);
        trace_.Cache().Bind(ctx, 13);
        const ResourceUse environment{ctx.envMap->res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false};
        ctx.UseNative({&environment, 1});
    }

    void ShadeCompute(RenderContext &ctx, const PerFrameData &pf, const ShaderKey &key, const GpuTexture &target)
    {
        auto &pipeline = computeVariants_[key];
        if (!pipeline)
        {
            auto *cs = ctx.Shader(shaderFile, L"CSGlass", L"cs_6_6", key.Definitions(), vrrt::SharcFlags);
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = rootSig.Get();
            desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            if (opacity::usesMicromaps(key.opacityMode))
                opacity::enable(desc, key.opacityMode);
            pipeline = ctx.CreateComputePipeline(desc);
        }
        if (!visibility_.Valid())
            visibility_ = ctx.CreateTexture("Glass.Visibility", {.format = DXGI_FORMAT_R32G32B32A32_UINT});
        DrawFrontFaces(ctx, pf, visibility_, visibilityPipeline_.Get());
        ctx.SetRenderTargets({});
        ctx.SetComputePipeline(pipeline.Get(), rootSig.Get());
        BindLighting(ctx, pf, key.opacityMode);
        const GpuTexture surface[]{depth_, visibility_};
        const GpuTexture outputs[]{target, motion_};
        ctx.BindTextures(kSurfaceInputs, surface);
        ctx.BindUavs(kGlassOutputs, outputs);
        DrawConstants draw{};
        for (UINT i : visible_)
        {
            const UINT material = ctx.scene->ObjectAt(i).materialIndex;
            if (SmoothVolume(ctx, ctx.scene->materials[material], draw.instance.w))
            {
                draw.instance.y = 1;
                draw.instance.z = material;
                break;
            }
        }
        ctx.BindConstants(11, draw);
        ctx.Dispatch((ctx.Width() + 7) / 8, (ctx.Height() + 7) / 8);
    }

    void ShadeRaster(RenderContext &ctx, const PerFrameData &pf, const ShaderKey &key, const GpuTexture &target)
    {
        auto &pipeline = rasterVariants_[key];
        if (!pipeline)
        {
            auto *ps = ctx.Shader(shaderFile, L"PSGlass", L"ps_6_6", key.Definitions(), vrrt::SharcFlags);
            auto desc = glassShadingDesc_;
            desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            opacity::enableGlass(desc, key.opacityMode);
            pipeline = ctx.CreateGraphicsPipeline(desc);
        }
        if (visibility_.Valid())
        {
            ctx.Resources().Destroy(visibility_);
            visibility_ = {};
        }
        DrawFrontFaces(ctx, pf, target, depthPipeline_.Get());
        ctx.SetPipeline(pipeline.Get(), rootSig.Get());
        BindLighting(ctx, pf, key.opacityMode);
        DrawVisible(ctx, pf);
    }

    static constexpr UINT kSurfaceInputs = 13 + RadianceCache::RootParameterCount;
    static constexpr UINT kGlassOutputs = kSurfaceInputs + 1;
    struct DrawConstants
    {
        DirectX::XMFLOAT4X4 mvp, previousMvp;
        DirectX::XMUINT4 instance;
    };
    // A closed, smooth dielectric uses only its normal and the two media at
    // each interface. Keep the general material path for textured or tinted sheets.
    static bool SmoothVolume(RenderContext &ctx, const Material &m, UINT &normal)
    {
        if (ctx.scene->MeshDataMayDiffer() || m.dielectric.transmission != 1 || m.dielectric.thickness <= 0 ||
            m.transmissionMap.Valid())
            return false;
        // Keep full vertex-color validation for exceptional material factors.
        constexpr float colorLimit = (std::numeric_limits<float>::max)() / 4;
        if (!(std::abs(m.baseColorFactor.x) <= colorLimit && std::abs(m.baseColorFactor.y) <= colorLimit &&
              std::abs(m.baseColorFactor.z) <= colorLimit))
            return false;
        float roughness = m.roughness, metallic = m.metallic;
        if (m.flags & 2)
        {
            const Texture *mr = ctx.renderer->rm.TryGet(m.mr);
            if (!mr || mr->uniformTexelVersion != mr->contentVersion)
                return false;
            roughness *= float((mr->uniformTexel >> 8) & 255) / 255.f;
            metallic *= float((mr->uniformTexel >> 16) & 255) / 255.f;
        }
        if (roughness != 0 || metallic != 0)
            return false;
        if (m.flags & 4)
        {
            const Texture *map = ctx.renderer->rm.TryGet(m.normal);
            if (!map || map->uniformTexelVersion != map->contentVersion)
                return false;
            normal = map->uniformTexel;
        }
        return true;
    }

    void DrawVisible(RenderContext &ctx, const PerFrameData &pf)
    {
        using namespace DirectX;
        const XMMATRIX vp = ctx.view * ctx.proj;
        const XMMATRIX prevVp = XMLoadFloat4x4(&pf.prevViewProj);
        for (UINT i : visible_)
        {
            const auto &obj = ctx.scene->ObjectAt(i);
            const auto &prev = ctx.renderer->prevModelMats;
            const XMFLOAT4X4 &prevModel = i < prev.size() ? prev[i] : obj.mesh.modelMat;
            DrawConstants draw{};
            XMStoreFloat4x4(&draw.mvp, XMLoadFloat4x4(&obj.mesh.modelMat) * vp);
            XMStoreFloat4x4(&draw.previousMvp, XMLoadFloat4x4(&prevModel) * prevVp);
            draw.instance.x = i;
            draw.instance.y = SmoothVolume(ctx, ctx.scene->materials[obj.materialIndex], draw.instance.w);
            draw.instance.z = obj.materialIndex;
            ctx.BindConstants(11, draw);
            ctx.BindVertexBuffer(0, ctx.Resources().ImportBuffer(obj.vb.Get(), sizeof(Vertex)));
            ctx.BindIndexBuffer(ctx.Resources().ImportBuffer(obj.ib.Get(), sizeof(uint32_t)), obj.ibv.Format);
            ctx.DrawIndexed(obj.ibv.SizeInBytes / sizeof(uint32_t));
        }
    }
    CachedPathTracingPass &trace_;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC glassShadingDesc_{};
    std::map<ShaderKey, ComPtr<ID3D12PipelineState>> computeVariants_, rasterVariants_;
    GpuTexture output_, motion_, depth_, visibility_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> depthPipeline_, visibilityPipeline_;
    std::vector<UINT> visible_;
};
