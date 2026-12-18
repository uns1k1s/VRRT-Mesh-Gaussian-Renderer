// renderer/passes/GeometryPass.h
#pragma once
#include "../core/Renderer.h"
#include "../resources/GpuResources.h"
#include "../pipeline/RenderPass.h"
#include "../pipeline/ShaderData.h"
#include "MirrorRegion.h"

// Geometry writes albedo, normal, material, motion, integer identity and depth.

class GeometryPass : public RenderPass
{
  public:
    bool ReversedCameraDepth() const override { return true; }
    bool VrrtGBufferPrimary() const override { return true; }
    void TrustStockQueue(Passes &passes, const RenderPass &denoiser)
    {
        queue_ = &passes;
        denoiser_ = &denoiser;
        queueRevision_ = passes.Revision();
        cacheReady_ = false;
    }
    MeshDrawStats drawStats;
    double cullCpuMs = 0;
    void Initialize(RenderContext &context) override
    {
        auto &r = *context.renderer;
        CreateLayout(context);
        CreateMeshPipelines(context);
        CreateRectLightPipelines(context);
        CreateDecalPipelines(r.device.Get(), context.Shader(L"shaders/mesh_decal.hlsl", L"VSMain", L"vs_6_0"),
                             context.Shader(L"shaders/mesh_decal.hlsl", L"PSMain", L"ps_6_0"));
        if (!r.rasterEmission.Valid())
            r.rasterEmission =
                context.CreateTexture("GBuffer.Emission", {.format = DXGI_FORMAT_R16G16B16A16_FLOAT});
    }

    int ProfileSlot() const override { return 2; }

    // Previous model transforms are borrowed from the current Renderer.
    void SetPrevModelMats(const std::vector<XMFLOAT4X4> *prevModelMats) { prevModelMats_ = prevModelMats; }

  private:
    void CreateLayout(RenderContext &context)
    {
        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = kObjTableSlots;
        range.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER root_params[4] = {};
        root_params[0].Descriptor = {0, 0};
        root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        root_params[1].Descriptor = {1, 0};
        root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        root_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[2].DescriptorTable = {1, &range};
        root_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        root_params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        root_params[3].Descriptor = {7, 0};
        root_params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

        D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
        samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samplers[0].ShaderRegister = 0;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        samplers[1].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
        samplers[1].ShaderRegister = 1;
        samplers[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        samplers[1].MaxLOD = D3D12_FLOAT32_MAX;

        D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
        rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        rs_desc.NumParameters = _countof(root_params);
        rs_desc.pParameters = root_params;
        rs_desc.NumStaticSamplers = 2;
        rs_desc.pStaticSamplers = samplers;

        rootSig = context.CreateRootSignature(rs_desc);
    }

    static D3D12_SHADER_BYTECODE Bytecode(ID3DBlob *shader)
    {
        return {shader->GetBufferPointer(), shader->GetBufferSize()};
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC RasterState() const
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};
        desc.SampleMask = UINT_MAX;
        // Independent blending is disabled, so target zero controls every output.
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        return desc;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC SurfaceState() const
    {
        auto desc = RasterState();
        desc.NumRenderTargets = 6;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_UNORM;
        desc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.RTVFormats[3] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.RTVFormats[4] = DXGI_FORMAT_R32_UINT;
        desc.RTVFormats[5] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        return desc;
    }

    static void CreateMeshFaces(RenderContext &ctx, D3D12_GRAPHICS_PIPELINE_STATE_DESC desc,
                                std::span<ComPtr<ID3D12PipelineState>, 4> faces)
    {
        // Draw lookup uses 2 * mirrored + doubleSided.
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        faces[0] = ctx.CreateGraphicsPipeline(desc);
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        faces[1] = ctx.CreateGraphicsPipeline(desc);
        desc.RasterizerState.FrontCounterClockwise = TRUE;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        faces[2] = ctx.CreateGraphicsPipeline(desc);
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        faces[3] = ctx.CreateGraphicsPipeline(desc);
    }

    void CreateMeshPipelines(RenderContext &ctx)
    {
        const auto &layout = MeshVertexLayout();
        auto mesh = SurfaceState();
        mesh.InputLayout = {layout, UINT(std::size(layout))};
        mesh.VS = Bytecode(ctx.Shader(L"shaders/triangle_vs.hlsl", L"VSMain", L"vs_6_0"));
        mesh.PS = Bytecode(ctx.Shader(L"shaders/triangle_ps.hlsl", L"PSMain", L"ps_6_1"));
        CreateMeshFaces(ctx, mesh, meshPso_);
        pso = meshPso_[0];
        auto nrd = mesh;
        nrd.RTVFormats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        CreateMeshFaces(ctx, nrd, nrdMotionPso_);
        mesh.PS = nrd.PS =
            Bytecode(ctx.Shader(L"shaders/triangle_ps.hlsl", L"PSMain", L"ps_6_1", L"VRRT_PSR_RASTER=1"));
        CreateMeshFaces(ctx, mesh, std::span(psrPso_).first<4>());
        CreateMeshFaces(ctx, nrd, std::span(psrPso_).last<4>());
    }

    void CreateRectLightPipelines(RenderContext &ctx)
    {
        auto surface = SurfaceState();
        surface.VS = Bytecode(ctx.Shader(L"shaders/rect_light_surface.hlsl", L"VSMain", L"vs_6_0"));
        surface.PS = Bytecode(ctx.Shader(L"shaders/rect_light_surface.hlsl", L"PSMain", L"ps_6_0"));
        rectSurfacePso_ = ctx.CreateGraphicsPipeline(surface);
        surface.RTVFormats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nrdPanelPso_ = ctx.CreateGraphicsPipeline(surface);

        auto color = RasterState();
        color.VS = surface.VS;
        color.PS = Bytecode(ctx.Shader(L"shaders/rect_light_surface.hlsl", L"PSColor", L"ps_6_0"));
        color.NumRenderTargets = 1;
        color.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rectColorPso_ = ctx.CreateGraphicsPipeline(color);
    }

  public:
    void Execute(RenderContext &context) override
    {
        auto &ctx = context;
        drawStats = {};
        cullCpuMs = 0;
        const XMMATRIX viewProjection = ctx.view * ctx.proj;
        const ViewFrustum frustum(viewProjection);

        auto &r = *context.renderer;
        SetPrevModelMats(&r.prevModelMats);
        auto &resources = ctx.Resources();
        context.SetDepth(resources.ImportTexture(*ctx.depth));
        auto &g = context.gbuffer;
        g.normal = resources.ImportTexture(*ctx.normalRT);
        g.albedo = resources.ImportTexture(*ctx.albedo);
        g.material = resources.ImportTexture(*ctx.mat);
        const auto psr = ctx.Settings().vrrtPsr;
        const auto psrEligible = [&](const MeshObject &obj, const Material &material)
        {
            if (obj.modelHandle == UINT32_MAX)
                return false;
            const auto &model = ctx.scene->Model(obj.modelHandle);
            if (obj.animate || obj.rayProxy || material.normal.Valid() || material.mr.Valid() ||
                material.transmissionMap.Valid() || material.dielectric.transmission > 0 || material.Emits() ||
                material.alphaMode != 0)
                return false;
            if (psr == VrrtPsr::Strict)
                return model.psrPlanarX && material.roughness == 0.f && material.metallic == 1.f;
            return material.roughness < .25f && !material.colorDecal &&
                   (model.psrPlanarX || mirror::FlatSheet(obj.boundsSource));
        };
        if (psr != VrrtPsr::Off && ctx.VrrtGBufferPrimary() && ctx.Settings().vrrtMode == 3 &&
            mirror::SupportsReflection(ctx))
            for (size_t i = 0; i < ctx.scene->ObjectCount() && !ctx.vrrtPsrActive; ++i)
            {
                const auto &object = ctx.scene->ObjectAt(i);
                ctx.vrrtPsrActive = psrEligible(object, ctx.scene->materials[object.materialIndex]);
            }
        g.nrdMotion = VrrtGBufferPrimary() && queue_ == &ctx.Queue().GetPasses() &&
                      queueRevision_ == queue_->Revision() && denoiser_->IsEnabled() &&
                      ctx.Settings().cachedRasterMotion && ctx.Settings().cachedPathTracing &&
                      ctx.Settings().nrdMode == NrdMode::Reblur && !ctx.Settings().nrdSignalsEnabled;
        auto &motion = r.rasterMotion;
        const auto motionFormat = g.nrdMotion ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT;
        if (motion.Valid() && motion->res->GetDesc().Format != motionFormat)
            resources.Destroy(motion);
        if (!motion.Valid())
        {
            // REBLUR consumes FP16 motion as SRV/UAV. Raw diagnostics keep FP32 previous depth.
            const TextureDesc desc = g.nrdMotion ? TextureDesc{.format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                               .flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS}
                                                 : TextureDesc{.format = DXGI_FORMAT_R32G32B32A32_FLOAT};
            motion = ctx.CreateTexture(g.nrdMotion ? "GBuffer.NrdMotion" : "GBuffer.RawMotion", desc);
        }
        g.motion = motion;
        g.objectId = resources.ImportTexture(r.rm.Get(r.hObjectId));
        ctx.scene->ValidateCompactRasterIdentity();
        g.surface = {};
        g.emission = r.rasterEmission;
        g.depth = resources.ImportTexture(*ctx.depth);
        const bool stationary =
            ctx.Settings().reuseStationaryGeometry && queue_ == &ctx.Queue().GetPasses() &&
            queueRevision_ == queue_->Revision() && r.havePrevFrame && !r.cameraMoved && !r.anyObjectDynamic &&
            ctx.scene->gaussians.empty() && !ctx.scene->materialCloud.count &&
            !(ctx.scene->Empty() && ctx.Settings().showRectLightSurfaces && ctx.Scene().LightFrame().rectAreaCount);
        if (stationary && !ctx.vrrtPsrActive && !cachedPsr_ && CompareInputs(ctx) && cacheReady_ &&
            cachedFrame_ + 1 == r.frameNumber && stamp_ == OutputStamp(g) && SourcesUnchanged(r))
        {
            g.reused = true;
            cachedFrame_ = r.frameNumber;
            return;
        }
        cacheReady_ = false;
        cachedPsr_ = ctx.vrrtPsrActive;
        sourceHandles_.clear();
        {

            std::array<GpuTexture, 8> storage;
            const std::span<const GpuTexture> targets{storage.data(), g.RasterTargets(storage)};
            auto depth = g.depth;
            ctx.SetRenderTargets(targets, depth);
            ctx.ClearDepth(depth, ctx.CameraDepthClear());
            for (auto &target : targets)
                ctx.ClearRenderTarget(target, std::array<float, 4>{0, 0, 0, 0});
            ctx.SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            lastPso = g.nrdMotion ? nrdMotionPso_[0].Get() : pso.Get();
            ctx.SetPipeline(lastPso, rootSig.Get());
            auto frame = *static_cast<const PerFrameData *>(ctx.cbPtr);
            frame.rasterNrdMotion = g.nrdMotion;
            frame.motionJitterUv = {(ctx.previousPixelJitter.x - ctx.pixelJitter.x) / ctx.Width(),
                                    (ctx.previousPixelJitter.y - ctx.pixelJitter.y) / ctx.Height()};
            ctx.BindConstants(0, frame);

            decals_.clear();
            for (int i = 0; i < (int)ctx.scene->ObjectCount(); i++)
            {
                MeshObject &obj = ctx.scene->ObjectAt((size_t)i);
                if (obj.rayProxy)
                    continue;
                if (ctx.Settings().glassTransport &&
                    ctx.scene->materials[obj.materialIndex].dielectric.transmission > 0)
                    continue; // Composited through traced dielectric interfaces after opaque lighting.
                ++drawStats.candidates;
                if (ctx.Settings().cameraFrustumCulling)
                {
                    std::chrono::steady_clock::time_point start;
                    if (r.measureCulling)
                        start = std::chrono::steady_clock::now();
                    const bool visible = frustum.Intersects(obj.worldBounds);
                    if (r.measureCulling)
                        cullCpuMs +=
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                                .count();
                    if (!visible)
                        continue;
                }
                const Material &mat = ctx.scene->materials[obj.materialIndex];
                if (mat.colorDecal)
                {
                    decals_.push_back(&obj);
                    continue;
                }
                XMMATRIX m = XMLoadFloat4x4(&obj.mesh.modelMat);
                PerObjectData od = {};
                XMStoreFloat4x4(&od.model, m);
                XMStoreFloat4x4(&od.mvp, m * ctx.view * ctx.proj);
                // Seed new objects with the current transform for zero motion.
                if (prevModelMats_ != nullptr && i < (int)prevModelMats_->size())
                {
                    od.prevModel = (*prevModelMats_)[i];
                }
                else
                {
                    od.prevModel = obj.mesh.modelMat;
                }
                od.metallic = mat.metallic;
                od.roughness = mat.roughness;
                od.useTexture = mat.basecolor.Valid() ? 1.f : 0.f;
                od.hasMRMap = mat.mr.Valid() ? 1.f : 0.f;
                od.hasNormalMap = mat.normal.Valid() ? 1.f : 0.f;
                od.baseColorFactor = mat.baseColorFactor; // Linear multiplier.
                // Double-sided shading flips the tangent frame on back faces.
                od.alphaParams = XMFLOAT4((float)mat.alphaMode, mat.alphaCutoff, mat.doubleSided ? 1.f : 0.f,
                                          ctx.vrrtPsrActive && psrEligible(obj, mat) &&
                                                  std::memcmp(&od.model, &od.prevModel, sizeof(od.model)) == 0
                                              ? 1.f
                                              : 0.f);
                od.objectID = obj.renderId;
                if (od.alphaParams.w)
                {
                    if (!ctx.scene->Model(obj.modelHandle).psrPlanarX)
                        od.alphaParams.w = 3.f;
                    // Base color multiplies both the texture and vertex-color paths.
                    // A black dielectric still reflects but needs no P0 diffuse layer.
                    const auto &base = mat.baseColorFactor;
                    ctx.mirrorMixed |= mat.metallic < 1.f && (base.x != 0 || base.y != 0 || base.z != 0);
                    if (mat.roughness >= .05f)
                    {
                        const auto rect = mirror::Bounds(obj.boundsSource, od.mvp, ctx.Width(), ctx.Height());
                        if (rect.right > rect.left && rect.bottom > rect.top)
                            ctx.mirrorFaces.push_back({rect, obj.renderId});
                    }
                }
                od.instanceIndex = static_cast<uint32_t>(i);
                const bool mirrored = XMVectorGetX(XMMatrixDeterminant(m)) < 0;
                od.transformSign = mirrored ? -1.f : 1.f;
                od.emissiveParams = {mat.emissiveRadiance.x, mat.emissiveRadiance.y, mat.emissiveRadiance.z,
                                     r.rm.Alive(mat.emissive) ? 1.f : 0.f};
                const UINT face = 2u * mirrored + mat.doubleSided;
                auto *wantPso = (g.nrdMotion ? nrdMotionPso_ : meshPso_)[face].Get();
                if (od.alphaParams.w != 0)
                    wantPso = psrPso_[4u * g.nrdMotion + face].Get();
                if (wantPso != lastPso)
                {
                    ctx.SetPipeline(wantPso, rootSig.Get());
                    lastPso = wantPso;
                }
                ctx.BindConstants(1, od);
                auto pick = [&](TexHandle handle)
                {
                    if (stationary)
                        sourceHandles_.push_back(handle);
                    return resources.ImportTexture(r.rm.Get(r.rm.Alive(handle) ? handle : r.hWhite1x1));
                };
                const GpuTexture inputs[] = {pick(mat.basecolor),
                                             pick(mat.mr),
                                             pick(mat.normal),
                                             pick(mat.ao),
                                             pick(mat.emissive),
                                             resources.ImportTexture(r.rm.Get(r.hPrevDepth)),
                                             resources.ImportTexture(*ctx.envMap)};
                const DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                                               DXGI_FORMAT_R8G8B8A8_UNORM,      DXGI_FORMAT_R8G8B8A8_UNORM,
                                               DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R32_FLOAT,
                                               DXGI_FORMAT_R32G32B32A32_FLOAT};
                ctx.BindTextures(2, inputs, formats);
                DrawMesh(ctx, obj);
            }
            const auto &lights = ctx.Scene().LightFrame();
            if (ctx.Settings().showRectLightSurfaces && lights.rectAreaCount)
            {
                // With no mesh receivers deferred lighting is skipped; draw into the sky color directly.
                const bool colorOnly = ctx.scene->Empty();
                if (colorOnly)
                    ctx.SetRenderTarget(ctx.Color(), depth);
                auto *surfacePso = g.nrdMotion ? nrdPanelPso_.Get() : rectSurfacePso_.Get();
                ctx.SetPipeline(colorOnly ? rectColorPso_.Get() : surfacePso, rootSig.Get());
                ctx.BindBuffer(3, ctx.Scene().LightBuffer());
                ctx.Draw(6, static_cast<UINT>(lights.lights.size()));
            }
            if (!decals_.empty())
                DrawDecals(ctx, viewProjection);
        }
        if (stationary && immutable_)
        {
            for (const auto *decal : decals_)
                sourceHandles_.push_back(ctx.scene->materials[decal->materialIndex].basecolor);
            StoreSources(r);
            stamp_ = OutputStamp(g);
            cacheReady_ = std::all_of(stamp_.begin(), stamp_.end(), [](auto &s) { return s.resource != nullptr; });
            cachedFrame_ = r.frameNumber;
        }
    }

  private:
    void CreateDecalPipelines(ID3D12Device *device, ID3DBlob *vs, ID3DBlob *ps)
    {
        auto &layout = MeshVertexLayout();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig.Get();
        desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        desc.InputLayout = {layout, _countof(layout)};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc.Count = 1;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        auto &blend = desc.BlendState.RenderTarget[0];
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.RenderTargetWriteMask =
            D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.DepthClipEnable = TRUE;
        for (unsigned i = 0; i < decalPso_.size(); ++i)
        {
            desc.RasterizerState.CullMode = i == 2 ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
            desc.RasterizerState.FrontCounterClockwise = i == 1;
            if (FAILED(NativeDevice(device)->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&decalPso_[i]))))
                throw std::runtime_error("Failed to create mesh decal pipeline");
        }
    }

    void DrawMesh(RenderContext &ctx, const MeshObject &obj)
    {
        auto &resources = ctx.Resources();
        auto *g = obj.geometry.get();
        const UINT count = g ? g->indexCount : UINT(obj.mesh.indicies.size());
        ctx.BindVertexBuffer(0, resources.ImportBuffer(g ? g->vb.Get() : obj.vb.Get(), sizeof(Vertex)));
        ctx.BindIndexBuffer(resources.ImportBuffer(g ? g->ib.Get() : obj.ib.Get(), sizeof(uint32_t)),
                            g ? g->ibv.Format : obj.ibv.Format);
        ctx.DrawIndexed(count);
        ++drawStats.submitted;
        drawStats.triangles += count / 3;
    }

    void DrawDecals(RenderContext &ctx, FXMMATRIX viewProjection)
    {
        // Only the receiver's linear albedo changes. Never replace its depth, identity or motion.
        ctx.SetRenderTarget(ctx.gbuffer.albedo);
        auto &r = *ctx.renderer;
        for (const auto *obj : decals_)
        {
            const Material &mat = ctx.scene->materials[obj->materialIndex];
            const auto model = XMLoadFloat4x4(&obj->mesh.modelMat);
            const bool mirrored = XMVectorGetX(XMMatrixDeterminant(model)) < 0;
            ctx.SetPipeline(decalPso_[mat.doubleSided ? 2 : unsigned(mirrored)].Get(), rootSig.Get());
            PerObjectData od{};
            XMStoreFloat4x4(&od.mvp, model * viewProjection);
            od.baseColorFactor = mat.baseColorFactor;
            ctx.BindConstants(1, od);
            const auto texture = r.rm.Alive(mat.basecolor) ? mat.basecolor : r.hWhite1x1;
            const GpuTexture inputs[] = {ctx.Resources().ImportTexture(r.rm.Get(texture)), ctx.gbuffer.depth};
            const DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R32_FLOAT};
            ctx.BindTextures(2, inputs, formats);
            DrawMesh(ctx, *obj);
        }
    }

    std::vector<const MeshObject *> decals_;
    std::array<ComPtr<ID3D12PipelineState>, 3> decalPso_;
    static std::array<RasterTextureStamp, 8> OutputStamp(const GBuffer &g)
    {
        using R = RasterTextureStamp;
        return {R::Read(g.depth),
                R::Read(g.normal),
                R::Read(g.albedo),
                R::Read(g.material),
                R::Read(g.motion),
                R::Read(g.objectId),
                R::Read(g.PrimaryIdentity()),
                R::Read(g.emission)};
    }
    // Material inputs come from the draws that survived frustum culling. Verify the
    // requested handle and its resolved resource, including the renderer's white fallback.
    struct SourceStamp
    {
        TexHandle resolved;
        ID3D12Resource *resource;
        uint64_t writes;
        UINT mipLevels, arraySize;
        bool arrayView, cube;
        bool operator==(const SourceStamp &) const = default;
    };
    static SourceStamp Source(RendererState &r, TexHandle requested)
    {
        const TexHandle h = r.rm.Alive(requested) ? requested : r.hWhite1x1;
        const auto &t = r.rm.Get(h);
        return {h, t.res.Get(), t.contentVersion, t.mipLevels, t.arraySize, t.arrayView, t.cube};
    }
    void StoreSources(RendererState &r)
    {
        std::sort(sourceHandles_.begin(), sourceHandles_.end(), [](TexHandle a, TexHandle b)
                  { return a.index != b.index ? a.index < b.index : a.generation < b.generation; });
        sourceHandles_.erase(std::unique(sourceHandles_.begin(), sourceHandles_.end()), sourceHandles_.end());
        sourceStamps_.clear();
        for (auto h : sourceHandles_)
            sourceStamps_.push_back(Source(r, h));
    }
    bool SourcesUnchanged(RendererState &r) const
    {
        for (size_t i = 0; i < sourceHandles_.size(); ++i)
            if (Source(r, sourceHandles_[i]) != sourceStamps_[i])
                return false;
        return true;
    }
    std::vector<TexHandle> sourceHandles_;
    std::vector<SourceStamp> sourceStamps_;
    struct ObjectKey
    {
        const GPUGeometry *geometry;
        uint32_t renderId, material;
        bool proxy, validBounds;
        std::array<float, 6> bounds;
        bool operator==(const ObjectKey &) const = default;
    };
    struct FrameKey
    {
        XMFLOAT4X4 view, proj, viewProj, prevViewProj, invViewProj;
        XMFLOAT4 camera;
        uint64_t scene, visibility, lights, materials;
        uint32_t width, height, cull, panels, glass, padding;
    };
    bool CompareInputs(RenderContext &ctx)
    {
        auto &scene = *ctx.scene;
        auto &pf = *static_cast<const PerFrameData *>(ctx.cbPtr);
        auto &s = ctx.Settings();
        FrameKey now{pf.view,
                     pf.proj,
                     pf.viewProj,
                     pf.prevViewProj,
                     pf.invViewProj,
                     pf.cameraPos,
                     scene.Identity(),
                     scene.VisibilityRevision(),
                     ctx.Scene().LightFrameRevision(),
                     scene.materialVersion,
                     ctx.Width(),
                     ctx.Height(),
                     s.cameraFrustumCulling,
                     s.showRectLightSurfaces,
                     s.glassTransport,
                     0};
        bool same = !std::memcmp(&now, &key_, sizeof(now));
        key_ = now;
        static_assert(std::is_trivially_copyable_v<Material>);
        const auto materials = std::as_bytes(std::span(scene.materials));
        if (materials.size() != materialBytes_.size() ||
            !std::equal(materials.begin(), materials.end(), materialBytes_.begin()))
        {
            materialBytes_.assign(materials.begin(), materials.end());
            same = false;
        }
        immutable_ = true;
        if (objects_.size() != scene.ObjectCount())
        {
            objects_.resize(scene.ObjectCount());
            same = false;
        }
        for (size_t i = 0; i < objects_.size(); ++i)
        {
            auto &obj = scene.ObjectAt(i);
            auto &b = obj.worldBounds;
            ObjectKey current{obj.geometry.get(),
                              obj.renderId,
                              obj.materialIndex,
                              obj.rayProxy,
                              b.valid,
                              {b.center.x, b.center.y, b.center.z, b.extents.x, b.extents.y, b.extents.z}};
            if (!obj.geometry && !obj.rayProxy)
                immutable_ = false;
            if (objects_[i] != current)
            {
                objects_[i] = current;
                same = false;
            }
        }
        return same && immutable_;
    }
    const RenderPass *denoiser_ = nullptr;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 4> nrdMotionPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> nrdPanelPso_;
    Passes *queue_ = nullptr;
    uint64_t queueRevision_ = 0, cachedFrame_ = 0;
    bool cacheReady_ = false, immutable_ = false;
    bool cachedPsr_ = false;
    std::array<ComPtr<ID3D12PipelineState>, 8> psrPso_;
    FrameKey key_{};
    std::vector<ObjectKey> objects_;
    std::vector<std::byte> materialBytes_;
    std::array<RasterTextureStamp, 8> stamp_{};
    const std::vector<XMFLOAT4X4> *prevModelMats_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> rectSurfacePso_, rectColorPso_;
    std::array<ComPtr<ID3D12PipelineState>, 4> meshPso_;
    ID3D12PipelineState *lastPso = nullptr;
};
