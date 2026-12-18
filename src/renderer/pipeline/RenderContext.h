#pragma once
#include <d3d12.h>
#include <DirectXMath.h>
#include "../scene/Scene.h"
#include "../resources/Texture.h"
#include "../resources/Descriptors.h"
#include "../resources/GpuResources.h"
#include "Settings.h"
#include <array>
#include <functional>
#include <map>
#include <span>
#include <type_traits>
#include <vector>
#include "../resources/CommandContext.h"
using namespace DirectX;
enum class ColorDomain
{
    SceneLinear,
    DisplayLinear,
    DisplayPalette
};

class GpuProfiler;
class D3D12DescriptorHeapAdapter;

struct Device;
struct RendererState;
class Pipeline;
class RenderPass;
class VrrtSppFrame;
class FrameCapture;
class ScenePreparation;
class D3D12ShaderCompiler;
struct RasterTextureStamp
{
    ID3D12Resource *resource = nullptr;
    uint64_t allocation = 0, writes = 0;
    bool operator==(const RasterTextureStamp &) const = default;
    static RasterTextureStamp Read(const GpuTexture &h)
    {
        if (!h.Valid() || !h.ContentsValid())
            return {};
        return {h->res.Get(), h.Version(), h->contentVersion};
    }
};
struct GBuffer
{
    GpuTexture depth, normal, albedo, material, motion, objectId, surface, emission;
    // VRRT packs the owner and payload into a single R32 target.
    const GpuTexture &PrimaryIdentity() const { return surface.Valid() ? surface : objectId; }
    UINT RasterTargets(std::array<GpuTexture, 8> &targets) const
    {
        targets = {albedo, normal, material, motion, objectId};
        UINT count = 5;
        if (surface.Valid())
            targets[count++] = surface;
        targets[count++] = emission;
        return count;
    }
    bool reused = false;
    bool nrdMotion = false; // motion.xy is unjittered previous-minus-current UV, z is the change in view depth.
};
struct ReflectionOutput
{
    GpuTexture radiance, nrdAux; // RGB=P0 sun specular, A=actual-path lobe HitT
};
struct RtgiOutput
{
    GpuTexture indirectDiffuse, materialDiffuse, hitDistance;
    uint64_t lightingRevision = 0;          // Shared cache and NRD epoch.
    bool perSurfaceLightingChanges = false; // VRRT replay measures local lighting changes for NRD.
};
struct NrdPreparedInputs
{
    GpuTexture diffuse, specular, normalRoughness, viewZ;
};
struct NrdSignalOutput
{
    GpuTexture diffuse, specular, normalRoughness, viewZ, albedoMetalness, motion, distances, flags;
    bool reset = true;
    NrdPreparedInputs prepared;
    GpuTexture packedPath; // Cached trace's path length, lobe and validity for physical NRD output.
    bool remodulateInCompose = false;
    bool dualPathDistances = false;
};
struct NrdOutput
{
    GpuTexture diffuse, specular, validation, debug;
    GpuTexture packedDiffuse, packedSpecular, normalRoughness, viewZ;
    bool reset = true;
    bool available = false;
    GpuTexture filteredDiffuse, filteredSpecular; // Unpacked by the adjacent stock compose pass when present.
    GpuTexture spatialSupportDiffuse, spatialSupportSpecular;
};
struct RenderContext
{
    UINT frameIndex = 0;
    UINT gaussianCbSlot = 0;
    ID3D12GraphicsCommandList *commandList = nullptr;
    double queuePrepareCpuMs = 0, queueRecordCpuMs = 0;
    CommandListRef cl;
    ::Scene *scene = nullptr;

    // Optional. Omit section timestamps when no profiler is attached.
    GpuProfiler *profiler = nullptr;

    DescriptorAlloc *srvSlots;
    DescriptorAlloc *rtvSlots;
    DescriptorAlloc *dsvSlots;
    ID3D12DescriptorHeap *srvHeap;
    // Shared growable region for scene tables and Pass resource views.
    D3D12DescriptorHeapAdapter *srvDynamic = nullptr;

    D3D12_GPU_DESCRIPTOR_HANDLE frameTable;
    // Adjacent prefiltered radiance and BRDF LUT views plus a separate SH constant buffer.
    D3D12_GPU_DESCRIPTOR_HANDLE envIblTable = {};
    D3D12_GPU_VIRTUAL_ADDRESS envShIblCbGpu = 0;
    UINT64 cbGpu;
    void *cbPtr;

    Texture *backBuffer;
    Texture *depth;
    Texture *normalRT;
    Texture *albedo;
    Texture *mat;
    Texture *envMap;

    // Gaussian compositing reads the original HDR target and writes a separate output.
    Texture *sceneColorHDR = nullptr;
    Texture *sceneColorHDR2 = nullptr;

    // The Gaussian pass exposes color and transmittance only when it produced a frame.
    Texture *gaussianOutput = nullptr;

    XMMATRIX view, proj;
    XMFLOAT2 pixelJitter{}, previousPixelJitter{};
    uint32_t adaptiveHistoryFrames = 20;
    // Current-frame publications. The allocator and pass-private history survive frames.
    GpuTexture color, gaussian;
    bool splatHistory = false;
    GpuTexture glassMotion, glassDepth; // Glass guides are valid where motion.w >= 0.
    struct
    {
        GpuTexture diffuse, specular;
    } opaqueLighting;
    ColorDomain colorDomain = ColorDomain::SceneLinear;
    GBuffer gbuffer;
    ReflectionOutput reflection;
    RtgiOutput rtgi;
    NrdSignalOutput nrdSignals;
    GpuTexture vrrtNrdCount, vrrtResolvedDiffuse, vrrtResolvedSpecular;
    bool vrrtPsrActive = false; // Scene has an eligible plane and the raster variant can tag it.
    struct MirrorFace
    {
        D3D12_RECT rect;
        UINT owner;
    };
    std::vector<MirrorFace> mirrorFaces;
    GpuTexture mirrorDirect, mirrorDiffuse;
    bool mirrorMixed = false;
    UINT sharedConfidenceMode = 0;
    GpuTexture nrdHistoryConfidence;
    GpuTexture samplingGradient;
    GpuTexture fastHistoryInspection;
    // Copy two budget words after the end-of-frame timestamp.
    ID3D12Resource *replayBudgetSource = nullptr, *replayBudgetJournal = nullptr;
    VrrtSppFrame *sppCapture = nullptr;
    FrameCapture *recording = nullptr;
    FrameCapture *countRecording = nullptr;
    UINT64 replayBudgetOffset = 0;
    NrdOutput nrd;
    RendererState *renderer = nullptr; // Built-in algorithm state; ordinary passes do not need it.
    Device *device = nullptr;
    GpuResources *resources = nullptr;
    D3D12ShaderCompiler *shaders = nullptr;
    ScenePreparation *scenePreparation = nullptr;
    RenderSettings *settings = nullptr; // Borrowed from Pipeline.Settings(), with no parameter mirror.
    Pipeline *pipeline = nullptr;
    RenderPass *pass = nullptr;
    RenderSettings &Settings() const
    {
        if (!settings)
            throw std::runtime_error("No shader frame settings");
        return *settings;
    }
    Pipeline &Queue() const;
    void ResetPublished()
    {
        color = {};
        glassMotion = {};
        glassDepth = {};
        opaqueLighting = {};
        colorDomain = ColorDomain::SceneLinear;
        gaussian = {};
        splatHistory = false;
        gaussianOutput = nullptr;
        gbuffer = {};
        reflection = {};
        rtgi = {};
        nrdSignals = {};
        vrrtNrdCount = vrrtResolvedDiffuse = vrrtResolvedSpecular = {};
        vrrtPsrActive = false;
        mirrorFaces.clear();
        mirrorDirect = mirrorDiffuse = {};
        mirrorMixed = false;
        sharedConfidenceMode = 0;
        nrdHistoryConfidence = {};
        samplingGradient = {};
        fastHistoryInspection = {};
        replayBudgetSource = nullptr;
        nrd = {};
        colorVersion_ = 0;
        resolvedVersion_ = ~UINT64(0);
    }
    void Require(const GpuTexture &texture, const char *name) const
    {
        if (!texture.Valid())
            throw std::runtime_error(std::string("Required current-frame input is missing: ") + name);
    }
    Device &Gpu() const;
    ScenePreparation &Scene() const;
    GpuResources &Resources() const;
    ID3DBlob *Shader(const wchar_t *, const wchar_t *, const wchar_t *, std::wstring definitions = {},
                     std::span<const wchar_t *const> flags = {});
    ID3DBlob *TransientShader(const wchar_t *, const wchar_t *, const wchar_t *);
    Microsoft::WRL::ComPtr<ID3D12RootSignature> CreateRootSignature(const D3D12_ROOT_SIGNATURE_DESC &);
    Microsoft::WRL::ComPtr<ID3D12PipelineState> CreateGraphicsPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &);
    Microsoft::WRL::ComPtr<ID3D12PipelineState> CreateComputePipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC &);
    GpuTexture CreateTexture(const std::string &, TextureDesc = {});
    GpuBuffer CreateBuffer(const std::string &, BufferDesc = {});
    UINT Width() const;
    UINT Height() const;
    GpuTexture Color() const;
    GpuTexture Depth() const;
    void SetDepth(const GpuTexture &);
    // Ordinary filters/copies preserve the input domain. Producers changing the
    // domain (presentation boundary or Raw debug source) must state it explicitly.
    void SetColor(const GpuTexture &);
    void SetColor(const GpuTexture &, ColorDomain);
    void SetColor(Texture &);
    void SetPipeline(ID3D12PipelineState *, ID3D12RootSignature *);
    void SetComputePipeline(ID3D12PipelineState *, ID3D12RootSignature *);
    void BeginComputeStage()
    {
        commands_.BeginPass();
        layoutRoot_ = nullptr;
        outputs_.clear();
        bufferOutputs_.clear();
        bufferBindings_.clear();
    }
    void SetRenderTarget(const GpuTexture &, const GpuTexture &depth = {});
    void SetRenderTargets(std::span<const GpuTexture>, const GpuTexture &depth = {});
    void ClearRenderTarget(const GpuTexture &, const float color[4]);
    void ClearRenderTarget(const GpuTexture &, std::array<float, 4>);
    bool ReversedCameraDepth() const;
    bool VrrtGBufferPrimary() const;
    bool DualRasterNormals() const { return VrrtGBufferPrimary(); }
    DXGI_FORMAT RasterNormalFormat() const
    {
        return DualRasterNormals() ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    float CameraDepthClear() const { return ReversedCameraDepth() ? 0.f : 1.f; }
    void ClearDepth(const GpuTexture &, float depth = 1);
    void BindTexture(UINT, const GpuTexture &);
    void BindTextures(UINT, std::span<const GpuTexture>, std::span<const DXGI_FORMAT> formats = {});
    void BindUav(UINT, const GpuTexture &);
    void BindUavs(UINT, std::span<const GpuTexture>);
    void BindBuffer(UINT, const GpuBuffer &);
    void BindUav(UINT, const GpuBuffer &);
    void BindConstantsBytes(UINT, std::span<const std::byte>);
    template <class T> void BindConstants(UINT slot, const T &value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        BindConstantsBytes(slot, std::as_bytes(std::span(&value, 1)));
    }
    void BindVertexBuffer(UINT, const GpuBuffer &);
    void BindIndexBuffer(const GpuBuffer &, DXGI_FORMAT format = DXGI_FORMAT_R32_UINT);
    void SetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY);
    void Draw(UINT vertices, UINT instances = 1, UINT first = 0, UINT firstInstance = 0);
    void DrawIndexed(UINT indices, UINT instances = 1, UINT first = 0, INT base = 0, UINT firstInstance = 0);
    void Dispatch(UINT x, UINT y = 1, UINT z = 1);
    void DispatchMappedRays(ID3D12StateObject *, ID3D12Resource *, const D3D12_DISPATCH_RAYS_DESC &);
    void DispatchIndirect(ID3D12CommandSignature *signature, const GpuBuffer &arguments, UINT64 offset = 0);
    void DispatchRays(ID3D12StateObject *state, ID3D12Resource *record);
    void CopyTexture(const GpuTexture &source, const GpuTexture &destination);
    void EnsureCapacity(const GpuBuffer &, UINT64 count);
    void Upload(const GpuBuffer &, std::span<const std::byte>);
    template <class T, size_t N> void Upload(const GpuBuffer &buffer, std::span<T, N> values)
    {
        const auto bytes = std::as_bytes(values);
        Upload(buffer, std::span<const std::byte>(bytes.data(), bytes.size()));
    }
    void ResolveOutput();
    // Explicit low-level escape. Call UseNative before operations using resources
    // outside the normal binding API; report manual transitions via Commands().
    CommandContext &Commands() const;
    ID3D12GraphicsCommandList *Native() const { return Commands().Native(); }
    void UseNative(std::span<const ResourceUse> uses)
    {
        Commands().Use(uses);
        Commands().InvalidateNativeBindings();
        nativeBindingsDirty_ = true;
    }
    void FinishNative(std::span<const ResourceUse> finalStates);

  private:
    friend class Pipeline;
    mutable CommandContext commands_;
    bool compute_ = false;
    RootLayout layout_;
    ID3D12RootSignature *layoutRoot_ = nullptr;
    std::vector<GpuTexture> outputs_;
    std::vector<GpuBuffer> bufferOutputs_;
    struct BufferBinding
    {
        GpuBuffer buffer;
        UINT64 version = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool unorderedAccess = false;
    };
    std::map<UINT, BufferBinding> bufferBindings_, vertexBindings_;
    BufferBinding indexBinding_;
    bool nativeBindingsDirty_ = false;
    UINT64 colorVersion_ = 0, resolvedVersion_ = ~UINT64(0);
    std::vector<ResourceUse> &Table(UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    void Written();
    void RefreshBindings();
};
