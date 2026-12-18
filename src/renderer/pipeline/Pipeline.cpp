#include "Pipeline.h"
#include "../resources/Device.h"
#include "../scene/ScenePreparation.h"
#include "../gpu/GpuProfiler.h"
#include "../backend/d3d12/ShaderCompiler.h"
#include <chrono>
#include <sstream>
namespace
{
[[noreturn]] void Fail(const std::string &text)
{
    throw std::runtime_error("Pipeline: " + text);
}
} // namespace

void Pipeline::Initialize(RenderContext &ctx)
{
    ctx.pipeline = this;
    ctx.settings = &settings_;
    if (initializedRevision_ == passes_.Revision())
        return;
    Prepare();
    for (auto *pass : passes_.Items())
        if (!pass->initialized_)
        {
            if (pass->name_.empty())
                pass->name_ = typeid(*pass).name();
            ctx.pass = pass;
            try
            {
                pass->Initialize(ctx);
                pass->initialized_ = true;
                pass->initializedDevice_ = ctx.device;
            }
            catch (const std::exception &error)
            {
                ctx.pass = nullptr;
                Fail("Initialize '" + pass->Name() + "': " + error.what());
            }
        }
    ctx.pass = nullptr;
    initializedRevision_ = passes_.Revision();
}
void Pipeline::Execute(RenderContext &ctx)
{
    if (executing_)
        Fail("Pipeline is already executing");
    ApplyPending();
    auto &list = GetPasses();
    list.Begin();
    executing_ = true;
    struct Finish
    {
        Pipeline &p;
        Passes &l;
        RenderContext &c;
        ~Finish()
        {
            p.executing_ = false;
            l.End();
            c.pass = nullptr;
        }
    } finish{*this, list, ctx};
    ctx.pipeline = this;
    ctx.settings = &settings_;
    ctx.ResetPublished();
    auto prepare = std::chrono::steady_clock::now();
    ctx.commands_.Reset(ctx.commandList, ctx.device ? &ctx.device->tracking : nullptr);
    Initialize(ctx);
    auto record = std::chrono::steady_clock::now();
    ctx.queuePrepareCpuMs = std::chrono::duration<double, std::milli>(record - prepare).count();
    for (auto *pass : list.Items())
    {
        if (!pass->enabled)
            continue;
        if (pass->initializedDevice_ != ctx.device)
            Fail("Pass belongs to a different GPU");
        ctx.pass = pass;
        ctx.commands_.BeginPass();
        ctx.outputs_.clear();
        ctx.bufferOutputs_.clear();
        ctx.bufferBindings_.clear();
        ctx.vertexBindings_.clear();
        ctx.indexBinding_ = {};
        ctx.nativeBindingsDirty_ = false;
        ctx.layoutRoot_ = nullptr;
        if (ctx.device)
        {
            ID3D12DescriptorHeap *heap = ctx.device->srvHeap.Get();
            ctx.srvHeap = heap;
            ctx.commands_.SetDescriptorHeaps(1, &heap);
            ctx.cl = CommandListRef(&ctx.commands_);
        }
        int slot = pass->ProfileSlot();
        if (ctx.profiler && slot >= 0)
            ctx.profiler->BeginPass(ctx.Native(), slot);
        try
        {
            pass->Execute(ctx);
        }
        catch (const std::exception &error)
        {
            Fail("Execute '" + pass->Name() + "': " + error.what());
        }
        if (ctx.profiler && slot >= 0)
            ctx.profiler->EndPass(ctx.Native(), slot);
    }
    ResolveOutput(ctx);
    ctx.queueRecordCpuMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - record).count();
}
void Pipeline::ResolveOutput(RenderContext &ctx)
{
    if (!resolve_ || ctx.resolvedVersion_ == ctx.colorVersion_)
        return;
    ctx.Require(ctx.color, "Color");
    resolve_(ctx, ctx.color, settings_.output);
    ctx.resolvedVersion_ = ctx.colorVersion_;
}
std::string Pipeline::Dump() const
{
    std::ostringstream text;
    text << "Pipeline (ordered)\n";
    for (auto *pass : passes_.Items())
        text << (pass->enabled ? "  enabled " : "  disabled ") << pass->Name() << '\n';
    return text.str();
}
Pipeline &RenderContext::Queue() const
{
    if (!pipeline)
        Fail("No active Pipeline");
    return *pipeline;
}
Device &RenderContext::Gpu() const
{
    if (!device)
        Fail("No GPU device in initialization context");
    return *device;
}
ScenePreparation &RenderContext::Scene() const
{
    if (!scenePreparation)
        Fail("No GPU scene");
    return *scenePreparation;
}
GpuResources &RenderContext::Resources() const
{
    if (!resources)
        Fail("No resource manager");
    return *resources;
}

namespace
{
std::wstring ViewDefinitions(const RenderContext &ctx, std::wstring definitions)
{
    if (ctx.ReversedCameraDepth())
        definitions += L";VRRT_REVERSED_Z=1";
    if (ctx.VrrtGBufferPrimary())
        definitions += L";VRRT_GBUFFER_PRIMARY=1;VRRT_DUAL_NORMAL=1";
    return definitions;
}
}

ID3DBlob *RenderContext::Shader(const wchar_t *file, const wchar_t *entry, const wchar_t *target,
                                std::wstring definitions, std::span<const wchar_t *const> flags)
{
    if (!shaders)
        Fail("No shader compiler");
    return shaders->Compile(file, entry, target, ViewDefinitions(*this, std::move(definitions)), flags);
}
ID3DBlob *RenderContext::TransientShader(const wchar_t *file, const wchar_t *entry, const wchar_t *target)
{
    if (!shaders)
        Fail("No shader compiler");
    return shaders->CompileTransient(file, entry, target, ViewDefinitions(*this, {}));
}
bool RenderContext::ReversedCameraDepth() const
{
    return pipeline && pipeline->ReversedCameraDepth();
}
bool RenderContext::VrrtGBufferPrimary() const
{
    return pipeline && pipeline->VrrtGBufferPrimary();
}
GpuTexture RenderContext::CreateTexture(const std::string &name, TextureDesc desc)
{
    std::ostringstream key;
    key << reinterpret_cast<uintptr_t>(pipeline) << '/' << reinterpret_cast<uintptr_t>(pass) << '/' << name;
    return Resources().CreateTexture(key.str(), desc);
}
GpuBuffer RenderContext::CreateBuffer(const std::string &name, BufferDesc desc)
{
    std::ostringstream key;
    key << reinterpret_cast<uintptr_t>(pipeline) << '/' << reinterpret_cast<uintptr_t>(pass) << '/' << name;
    return Resources().CreateBuffer(key.str(), desc);
}
UINT RenderContext::Width() const
{
    return Resources().Width();
}
UINT RenderContext::Height() const
{
    return Resources().Height();
}
ComPtr<ID3D12RootSignature> RenderContext::CreateRootSignature(const D3D12_ROOT_SIGNATURE_DESC &desc)
{
    ComPtr<ID3DBlob> bytes, error;
    auto hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, &error);
    if (FAILED(hr))
        Fail(error ? std::string(static_cast<const char *>(error->GetBufferPointer()), error->GetBufferSize())
                   : "Root signature serialization failed");
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(::CreateRootSignature(NativeDevice(Gpu().device), 0, bytes->GetBufferPointer(),
                                     bytes->GetBufferSize(), IID_PPV_ARGS(&root))))
        Fail("Root signature creation failed");
    return root;
}
ComPtr<ID3D12PipelineState> RenderContext::CreateGraphicsPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc)
{
    ComPtr<ID3D12PipelineState> pso;
    CHECK_HR(NativeDevice(Gpu().device)->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
    return pso;
}
ComPtr<ID3D12PipelineState> RenderContext::CreateComputePipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc)
{
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(NativeDevice(Gpu().device)->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso))))
        Fail("Compute PSO creation failed");
    return pso;
}

GpuTexture RenderContext::Color() const
{
    if (!color.Valid())
        Fail("No preceding Pass published Color");
    return color;
}
GpuTexture RenderContext::Depth() const
{
    Require(gbuffer.depth, "Depth");
    return gbuffer.depth;
}
void RenderContext::SetDepth(const GpuTexture &sceneDepth)
{
    sceneDepth.Get();
    gbuffer.depth = sceneDepth;
}
void RenderContext::SetColor(const GpuTexture &sceneColor)
{
    SetColor(sceneColor, colorDomain);
}
void RenderContext::SetColor(const GpuTexture &sceneColor, ColorDomain domain)
{
    sceneColor.Get();
    opaqueLighting = {};
    this->color = sceneColor;
    colorDomain = domain;
    ++colorVersion_;
}
void RenderContext::SetColor(Texture &sceneColor)
{
    SetColor(Resources().ImportTexture(sceneColor));
}
CommandContext &RenderContext::Commands() const
{
    return commands_;
}

void RenderContext::SetPipeline(ID3D12PipelineState *pso, ID3D12RootSignature *root)
{
    if (compute_ || layoutRoot_ != root)
    {
        bufferBindings_.clear();
        layout_ = device->tracking.Layout(root);
        layoutRoot_ = root;
    }
    compute_ = false;
    Commands().SetPipelineState(pso);
    Commands().SetGraphicsRootSignature(root);
}
void RenderContext::SetComputePipeline(ID3D12PipelineState *pso, ID3D12RootSignature *root)
{
    if (!compute_ || layoutRoot_ != root)
    {
        bufferBindings_.clear();
        layout_ = device->tracking.Layout(root);
        layoutRoot_ = root;
    }
    compute_ = true;
    Commands().SetPipelineState(pso);
    Commands().SetComputeRootSignature(root);
}
void RenderContext::SetRenderTarget(const GpuTexture &colorTarget, const GpuTexture &depthTarget)
{
    SetRenderTargets(std::span(&colorTarget, 1), depthTarget);
}
void RenderContext::SetRenderTargets(std::span<const GpuTexture> colors, const GpuTexture &depthTarget)
{
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> rtvs;
    std::vector<ResourceUse> uses;
    outputs_.assign(colors.begin(), colors.end());
    for (auto &colorTarget : colors)
    {
        rtvs.push_back(Resources().Rtv(colorTarget));
        uses.push_back({colorTarget.Get().res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, true});
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
    if (depthTarget.Valid())
    {
        outputs_.push_back(depthTarget); // A draw can change only the DSV, including depth-only passes.
        dsv = Resources().Dsv(depthTarget);
        uses.push_back({depthTarget.Get().res.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, true});
    }
    Native()->OMSetRenderTargets(static_cast<UINT>(rtvs.size()), rtvs.data(), FALSE,
                                 depthTarget.Valid() ? &dsv : nullptr);
    Commands().RecordTargets(std::move(uses));
    if (!colors.empty())
    {
        auto &texture = colors.front().Get();
        D3D12_VIEWPORT vp{0, 0, float(texture.width), float(texture.height), 0, 1};
        D3D12_RECT rect{0, 0, LONG(texture.width), LONG(texture.height)};
        Native()->RSSetViewports(1, &vp);
        Native()->RSSetScissorRects(1, &rect);
    }
}
void RenderContext::ClearRenderTarget(const GpuTexture &texture, const float clearValue[4])
{
    ResourceUse use{texture.Get().res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, true};
    Commands().Use({&use, 1});
    Native()->ClearRenderTargetView(Resources().Rtv(texture), clearValue, 0, nullptr);
    Resources().MarkWritten(texture);
}
void RenderContext::ClearRenderTarget(const GpuTexture &texture, std::array<float, 4> clearValue)
{
    ClearRenderTarget(texture, clearValue.data());
}
void RenderContext::ClearDepth(const GpuTexture &texture, float depthValue)
{
    ResourceUse use{texture.Get().res.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, true};
    Commands().Use({&use, 1});
    Native()->ClearDepthStencilView(Resources().Dsv(texture), D3D12_CLEAR_FLAG_DEPTH, depthValue, 0, 0, nullptr);
    Resources().MarkWritten(texture);
}
std::vector<ResourceUse> &RenderContext::Table(UINT slot, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    auto *heap = device->srvHeap.Get();
    Commands().SetDescriptorHeaps(1, &heap);
    srvHeap = heap;
    if (compute_)
        return Commands().SetComputeRootDescriptorTable(slot, handle);
    return Commands().SetGraphicsRootDescriptorTable(slot, handle);
}
void RenderContext::BindTexture(UINT slot, const GpuTexture &texture)
{
    bufferBindings_.erase(slot);
    Table(slot, Resources().Srv(texture))
        .push_back({texture.Get().res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false});
}
void RenderContext::BindTextures(UINT slot, std::span<const GpuTexture> textures,
                                 std::span<const DXGI_FORMAT> formats)
{
    bufferBindings_.erase(slot);
    auto &uses = Table(slot, Resources().SrvTable(textures, formats));
    uses.reserve(textures.size());
    for (const auto &texture : textures)
        uses.push_back({texture.Get().res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, false});
}
void RenderContext::BindUav(UINT slot, const GpuTexture &texture)
{
    bufferBindings_.erase(slot);
    Table(slot, Resources().Uav(texture))
        .push_back({texture.Get().res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true});
    outputs_.push_back(texture);
}
void RenderContext::BindUavs(UINT slot, std::span<const GpuTexture> textures)
{
    bufferBindings_.erase(slot);
    auto &uses = Table(slot, Resources().UavTable(textures));
    uses.reserve(textures.size());
    for (const auto &texture : textures)
        uses.push_back({texture.Get().res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true});
    outputs_.insert(outputs_.end(), textures.begin(), textures.end());
}
void RenderContext::BindBuffer(UINT slot, const GpuBuffer &buffer)
{
    bufferBindings_[slot] = {buffer, buffer.Version()};
    if (slot >= layout_.parameters.size())
        Fail("Buffer root parameter index out of bounds");
    const auto type = layout_.parameters[slot].type;
    auto state = type == D3D12_ROOT_PARAMETER_TYPE_CBV ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
                                                       : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    if (device->tracking.State(buffer.Native()) == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
        state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    const ResourceUse use{buffer.Native(), state, false};
    if (type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        Table(slot, Resources().Srv(buffer)).push_back(use);
    else if (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
    {
        const auto address = use.resource->GetGPUVirtualAddress();
        auto &uses = compute_ ? Commands().SetComputeRootConstantBufferView(slot, address)
                              : Commands().SetGraphicsRootConstantBufferView(slot, address);
        uses.assign(1, use);
    }
    else if (type == D3D12_ROOT_PARAMETER_TYPE_SRV)
    {
        const auto address = use.resource->GetGPUVirtualAddress();
        auto &uses = compute_ ? Commands().SetComputeRootShaderResourceView(slot, address)
                              : Commands().SetGraphicsRootShaderResourceView(slot, address);
        uses.assign(1, use);
    }
    else
        Fail("Buffer binding requires an SRV/CBV or descriptor table");
}
void RenderContext::BindUav(UINT slot, const GpuBuffer &buffer)
{
    bufferBindings_[slot] = {buffer, buffer.Version(), DXGI_FORMAT_UNKNOWN, true};
    if (slot >= layout_.parameters.size())
        Fail("UAV root parameter index out of bounds");
    const ResourceUse use{buffer.Native(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true};
    if (layout_.parameters[slot].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        Table(slot, Resources().Uav(buffer)).push_back(use);
    else
    {
        const auto address = use.resource->GetGPUVirtualAddress();
        auto &uses = compute_ ? Commands().SetComputeRootUnorderedAccessView(slot, address)
                              : Commands().SetGraphicsRootUnorderedAccessView(slot, address);
        uses.assign(1, use);
    }
    if (std::none_of(bufferOutputs_.begin(), bufferOutputs_.end(),
                     [&](const GpuBuffer &other) { return other.Native() == buffer.Native(); }))
        bufferOutputs_.push_back(buffer);
}
void RenderContext::BindConstantsBytes(UINT slot, std::span<const std::byte> bytes)
{
    bufferBindings_.erase(slot);
    if (slot >= layout_.parameters.size())
        Fail("Constant root parameter index out of bounds");
    if (layout_.parameters[slot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
    {
        if (bytes.size() % 4)
            Fail("Root constants must contain complete DWORDs");
        if (compute_)
            Native()->SetComputeRoot32BitConstants(slot, static_cast<UINT>(bytes.size() / 4), bytes.data(), 0);
        else
            Native()->SetGraphicsRoot32BitConstants(slot, static_cast<UINT>(bytes.size() / 4), bytes.data(), 0);
        return;
    }
    if (layout_.parameters[slot].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
    {
        const auto &ranges = layout_.parameters[slot].ranges;
        if (ranges.size() != 1 || ranges[0].RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV ||
            ranges[0].NumDescriptors != 1)
            Fail("Constant binding requires a single CBV table");
        Table(slot, Resources().ConstantTable(bytes));
        return;
    }
    if (layout_.parameters[slot].type != D3D12_ROOT_PARAMETER_TYPE_CBV)
        Fail("Constant block requires a root CBV or root constants");
    auto address = Resources().Constants(bytes);
    if (compute_)
        Commands().SetComputeRootConstantBufferView(slot, address);
    else
        Commands().SetGraphicsRootConstantBufferView(slot, address);
}

void RenderContext::BindVertexBuffer(UINT slot, const GpuBuffer &buffer)
{
    vertexBindings_[slot] = {buffer, buffer.Version()};
    auto bytes = buffer.Capacity() * buffer.Stride();
    if (bytes > UINT_MAX)
        Fail("Vertex view size overflow");
    D3D12_VERTEX_BUFFER_VIEW bufferView{buffer.Native()->GetGPUVirtualAddress(), static_cast<UINT>(bytes),
                                        buffer.Stride()};
    Commands().IASetVertexBuffers(slot, 1, &bufferView);
    Commands().RecordVertex(slot, buffer.Native());
}
void RenderContext::BindIndexBuffer(const GpuBuffer &buffer, DXGI_FORMAT format)
{
    indexBinding_ = {buffer, buffer.Version(), format};
    auto bytes = buffer.Capacity() * buffer.Stride();
    if (bytes > UINT_MAX)
        Fail("Index view size overflow");
    D3D12_INDEX_BUFFER_VIEW bufferView{buffer.Native()->GetGPUVirtualAddress(), static_cast<UINT>(bytes), format};
    Commands().IASetIndexBuffer(&bufferView);
    Commands().RecordIndex(buffer.Native());
}
void RenderContext::SetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY topology)
{
    Native()->IASetPrimitiveTopology(topology);
}
void RenderContext::Written()
{
    for (auto &texture : outputs_)
        Resources().MarkWritten(texture);
    for (auto &buffer : bufferOutputs_)
        Resources().MarkWritten(buffer);
}
void RenderContext::Draw(UINT vertices, UINT instances, UINT first, UINT firstInstance)
{
    RefreshBindings();
    Commands().DrawInstanced(vertices, instances, first, firstInstance);
    Written();
}
void RenderContext::DrawIndexed(UINT indices, UINT instances, UINT first, INT base, UINT firstInstance)
{
    RefreshBindings();
    Commands().DrawIndexedInstanced(indices, instances, first, base, firstInstance);
    Written();
}
void RenderContext::Dispatch(UINT x, UINT y, UINT z)
{
    RefreshBindings();
    Commands().Dispatch(x, y, z);
    Written();
}
void RenderContext::DispatchRays(ID3D12StateObject *state, ID3D12Resource *record)
{
    RefreshBindings();
    Commands().DispatchRays(state, record, Width(), Height());
    Written();
}
void RenderContext::DispatchMappedRays(ID3D12StateObject *state, ID3D12Resource *table,
                                       const D3D12_DISPATCH_RAYS_DESC &desc)
{
    RefreshBindings();
    Commands().DispatchMappedRays(state, table, desc);
    Written();
}
void RenderContext::DispatchIndirect(ID3D12CommandSignature *signature, const GpuBuffer &arguments, UINT64 offset)
{
    RefreshBindings();
    Commands().ExecuteIndirect(signature, 1, arguments.Native(), offset, nullptr, 0);
    Written();
}
void RenderContext::CopyTexture(const GpuTexture &source, const GpuTexture &destination)
{
    const auto a = source.Get().res->GetDesc(), b = destination.Get().res->GetDesc();
    if (a.Dimension != b.Dimension || a.Width != b.Width || a.Height != b.Height ||
        a.DepthOrArraySize != b.DepthOrArraySize || a.Format != b.Format || a.MipLevels != b.MipLevels ||
        a.SampleDesc.Count != b.SampleDesc.Count || a.SampleDesc.Quality != b.SampleDesc.Quality)
        Fail("Incompatible texture copy");
    Commands().CopyResource(destination.Get().res.Get(), source.Get().res.Get());
    Resources().MarkWritten(destination);
}
void RenderContext::EnsureCapacity(const GpuBuffer &buffer, UINT64 count)
{
    Resources().EnsureCapacity(buffer, count, Commands());
}
void RenderContext::Upload(const GpuBuffer &buffer, std::span<const std::byte> bytes)
{
    Resources().Upload(buffer, bytes, Commands());
}
void RenderContext::ResolveOutput()
{
    if (pipeline)
        pipeline->ResolveOutput(*this);
}

void RenderContext::FinishNative(std::span<const ResourceUse> states)
{
    for (const auto &state : states)
        device->tracking.ReportState(state);
    Commands().InvalidateNativeBindings();
    nativeBindingsDirty_ = true;
}

void RenderContext::RefreshBindings()
{
    // Logical handles survive growth. Re-record only when their allocation
    // changes, or when native commands may have overwritten the bindings.
    const bool dirty = std::exchange(nativeBindingsDirty_, false);
    for (auto &[slot, binding] : bufferBindings_)
        if (dirty || binding.version != binding.buffer.Version())
        {
            if (binding.unorderedAccess)
                BindUav(slot, binding.buffer);
            else
                BindBuffer(slot, binding.buffer);
        }
    for (auto &[slot, binding] : vertexBindings_)
        if (dirty || binding.version != binding.buffer.Version())
            BindVertexBuffer(slot, binding.buffer);
    if (indexBinding_.version && (dirty || indexBinding_.version != indexBinding_.buffer.Version()))
        BindIndexBuffer(indexBinding_.buffer, indexBinding_.format);
}
