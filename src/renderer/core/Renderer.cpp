#include "Renderer.h"
#include "../passes/GeometryPass.h"
#include "../passes/GaussianPass.h"
#include "../pipeline/Pipeline.h"
#include "../diagnostics/VrrtSppFrame.h"
#ifdef APP_AGILITY_VERSION
extern "C"
{
    __declspec(dllexport) extern const UINT D3D12SDKVersion = APP_AGILITY_VERSION;
    __declspec(dllexport) extern const char *D3D12SDKPath = ".\\D3D12\\";
}
#endif
namespace
{
using FrameClock = std::chrono::steady_clock;
DXGI_FORMAT ActiveRasterNormalFormat(const RendererState &r)
{
    return r.activePipeline && r.activePipeline->VrrtGBufferPrimary() ? DXGI_FORMAT_R16G16B16A16_UNORM
                                                                      : DXGI_FORMAT_R16G16B16A16_FLOAT;
}
void CheckRasterNormalFormat(RendererState &r, DXGI_FORMAT format)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    CHECK_HR(NativeDevice(r.device)->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
    constexpr auto required =
        D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
    if ((support.Support1 & required) != required)
        throw std::runtime_error("Active raster Normal format lacks RTV/SRV support");
}
D3D12_CLEAR_VALUE CameraDepthClearValue(const RendererState &r)
{
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = r.cameraDepthReversed ? 0.f : 1.f;
    return clear;
}
// Caller owns the graph-switch or resize fence. Preserve logical handles and cached descriptor slots.
void ReplaceFrameTarget(RendererState &r, Texture &t, UINT width, UINT height, DXGI_FORMAT format,
                        D3D12_RESOURCE_FLAGS flags, const D3D12_CLEAR_VALUE *optimized)
{
    auto replacement =
        r.dev.CreateTexture2DBuffer(width, height, format, flags, D3D12_RESOURCE_STATE_COMMON, optimized);
    auto previous = t.res;
    t.res = std::move(replacement.res);
    t.state = D3D12_RESOURCE_STATE_COMMON;
    t.width = width;
    t.height = height;
    ReplaceTextureStorage(t, previous.Get());
    if (t.rtv >= 0)
        CreateRtv(NativeDevice(r.device), t.res.Get(), nullptr, r.dev.rtvSlots.Cpu(t.rtv));
    if (t.dsv >= 0)
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC view = {};
        view.Format = DXGI_FORMAT_D32_FLOAT;
        view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        CreateDsv(NativeDevice(r.device), t.res.Get(), &view, r.dev.dsvSlots.Cpu(t.dsv));
    }
    if (t.srv >= 0)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        CreateSrv(NativeDevice(r.device), t.res.Get(), &view, r.dev.srvSlots.Cpu(t.srv));
    }
}
void EnsureRasterTargets(RendererState &r)
{
    if (r.cameraDepthReversed != r.activePipeline->ReversedCameraDepth())
    {
        r.cameraDepthReversed = r.activePipeline->ReversedCameraDepth();
        const auto clear = CameraDepthClearValue(r);
        auto &depth = r.rm.Get(r.hDepth);
        ReplaceFrameTarget(r, depth, r.width, r.height, DXGI_FORMAT_R32_TYPELESS,
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, &clear);
        const auto srv = TextureSrvDesc(depth, DXGI_FORMAT_R32_FLOAT, 1);
        for (int offset : {0, 2, 5})
            CreateSrv(NativeDevice(r.device), depth.res.Get(), &srv, r.dev.srvSlots.Cpu(r.frameTableBase + offset));
    }
    auto &normal = r.rm.Get(r.hNormalRT);
    const auto format = ActiveRasterNormalFormat(r);
    if (normal.res->GetDesc().Format != format)
    {
        CheckRasterNormalFormat(r, format);
        ReplaceFrameTarget(r, normal, r.width, r.height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, nullptr);
        const auto srv = TextureSrvDesc(normal, format, 1);
        CreateSrv(NativeDevice(r.device), normal.res.Get(), &srv, r.dev.srvSlots.Cpu(r.frameTableBase + 1));
    }
}

// The NRD sample uses the base-2/base-3 Halton sequence in pixel units.
DirectX::XMFLOAT2 CameraJitter(uint32_t frame)
{
    auto radicalInverse = [frame](uint32_t base)
    {
        float value = 0.f, weight = 1.f;
        for (uint32_t n = frame; n; n /= base)
        {
            weight /= float(base);
            value += weight * float(n % base);
        }
        return value - .5f;
    };
    return {radicalInverse(2), radicalInverse(3)};
}
double Milliseconds(FrameClock::time_point start, FrameClock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

void ResolveDisplay(RenderContext &frame, const GpuTexture &color, const PipelineOutputSettings &options)
{
    auto &r = *frame.renderer;
    frame.Commands().BeginPass();
    frame.cl = CommandListRef(&frame.Commands());
    ID3D12DescriptorHeap *heap = r.dev.srvHeap.Get();
    frame.Commands().SetDescriptorHeaps(1, &heap);
    r.profiler.BeginPass(frame.cl, 8);
    r.displayOutput.Present(frame, color, r.managedResources->ImportTexture(*frame.backBuffer),
                            options.MeshExposure(frame.scene->acesInputScale));
    r.profiler.EndPass(frame.cl, 8);
}

void ValidateShadowSettings(const RenderSettings &settings)
{
    const auto size = settings.shadowMapResolution;
    if (size < 128 || size > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || (size & (size - 1)))
        throw std::invalid_argument("Shadow map resolution must be a power of two between 128 and 16384");
    const auto localSize = settings.localShadowMapResolution;
    if (localSize < 128 || localSize > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || (localSize & (localSize - 1)))
        throw std::invalid_argument("Local shadow map resolution must be a power of two between 128 and 16384");
    if (!std::isfinite(settings.shadowBiasTexels) || settings.shadowBiasTexels < 0 ||
        !std::isfinite(settings.directionalShadowBiasScale) || settings.directionalShadowBiasScale < 0)
        throw std::invalid_argument("Invalid shadow filter or receiver bias");
}
} // namespace
RendererState::RendererState(Scene &value) : currentScene(&value) {}
RendererState::~RendererState()
{
    if (fenceEvent)
        CloseHandle(fenceEvent);
}
Renderer::Renderer() = default;
Renderer::~Renderer()
{
    // During stack unwinding the borrowed pass objects may already be gone.
    if (state_)
        state_->activePipeline = nullptr;
    try
    {
        Finish();
    }
    catch (const std::exception &e)
    {
        fprintf(stderr, "[shutdown] %s\n", e.what());
    }
}
void Renderer::Finish()
{
    if (!state_)
        return;
    auto &r = *state_;
    if (r.finished)
        return;
    r.finished = true;
    if (!r.fence || !r.dev.queue)
        return;
    r.WaitIdle();
    for (auto &cleanup : r.idleCleanup)
        cleanup();
    r.idleCleanup.clear();
    if (r.capture.Pending())
        r.capture.Save(r.config.capture);
    r.dev.CollectUploads(r.fence->GetCompletedValue());
    r.gpuDeferred.FlushAll();
    PollRendererValidation(r);
    PrintPerformanceSummary(r);
    r.currentScene = nullptr;
    r.scenePreparation.scene = nullptr;
    r.activePipeline = nullptr;
    r.lastPasses = nullptr;
    r.renderContext.scene = nullptr;
    r.renderContext.pipeline = nullptr;
    r.renderContext.settings = nullptr;
    r.renderContext.pass = nullptr;
    printf("[Validation] errors=%llu warnings=%llu\n", r.validationErrors, r.validationWarnings);
    if (r.validationErrors)
        throw std::runtime_error("D3D12 validation reported errors");
}
void Renderer::Initialize(HWND window, ::Pipeline &pipeline, const AppConfig &config)
{
    if (state_)
        throw std::runtime_error("Renderer already initialized");
    ValidateShadowSettings(pipeline.Settings());
    auto &scene = pipeline.Scene();
    scene.Initialize();
    state_ = std::make_unique<RendererState>(scene);
    state_->activePipeline = &pipeline;
    state_->config = config;
    if (config.gpuValidation)
    {
        ComPtr<ID3D12Debug1> debug;
        CHECK_HR(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        debug->EnableDebugLayer();
        debug->SetEnableGPUBasedValidation(TRUE);
        printf("[Validation] GPU-based validation enabled\n");
    }
    if (InitializeRenderer(*state_, state_->GetScene(), window) != 0)
        throw std::runtime_error("Renderer initialization failed");
    auto &r = *state_;
    if (config.deterministic)
    {
        r.bunnyAnimPaused = true;
        XMStoreFloat4x4(&r.frozenBunnyMat, XMMatrixIdentity());
    }
}
::Pipeline &Renderer::Queue()
{
    if (!state_ || !state_->activePipeline)
        throw std::runtime_error("Initialize Renderer before accessing its Pipeline");
    return *state_->activePipeline;
}
void Renderer::Render(::Pipeline &pipeline, PresentationOverlay *overlay)
{
    if (!state_ || state_->finished)
        throw std::runtime_error("Cannot render outside an active session");
    ValidateShadowSettings(pipeline.Settings());
    pipeline.ApplyPending();
    auto &scene = pipeline.Scene();
    scene.Initialize();
    auto &r = *state_;
    if (&r.GetScene() != &scene)
    {
        r.WaitIdle();
        r.currentScene = &scene;
        r.scenePreparation.SetScene(scene);
        r.reflSceneDirty = true;
        r.temporalResetPending = true;
        r.havePrevFrame = false;
        r.prevModelByHandle.clear();
        r.prevModelMats.clear();
    }
    r.activePipeline = &pipeline;
    r.renderContext.scene = &scene;
    if (r.environmentScene != scene.Identity() || r.environmentPath != scene.environment ||
        r.environmentRequest != scene.EnvironmentRevision() || r.environmentYaw != scene.environmentYaw ||
        r.environmentIntensity != scene.environmentIntensity || r.environmentSunSplit != scene.environmentSunSplit)
    {
        r.WaitIdle();
        UploadEnvironment(r);
        r.temporalResetPending = true;
    }
    if (!scene.pendingAdd.empty() || scene.materialCloudDirty)
    {
        r.WaitIdle();
        CHECK_HR(r.commandList->Reset(r.allocator[r.frameIndex].Get(), nullptr));
        scene.FlushPending(r.scenePreparation, r.commandList.Get());
        r.SubmitInitializationUploads(r.dev);
        r.reflSceneDirty = true;
    }
    auto &passes = pipeline.GetPasses();
    if (r.lastPasses != &passes || r.lastPassRevision != passes.Revision())
    {
        r.WaitIdle();
        EnsureRasterTargets(r);
        r.havePrevFrame = false;
        r.temporalResetPending = true;
        r.reflSceneDirty = true;
        pipeline.SetOutputResolver(ResolveDisplay);
        r.lastPasses = &passes;
        r.lastPassRevision = passes.Revision();
    }
    EnsureObjectCapacity(r, static_cast<UINT>(scene.ObjectCount()));
    pipeline.Initialize(r.renderContext);
    if (auto *gaussian = pipeline.TryFind<GaussianPass>();
        gaussian && gaussian->CloudCount() != scene.GaussianCapacity())
    {
        r.WaitIdle();
        gaussian->RebuildForCount(scene.GaussianCapacity());
    }
    if (r.scenePreparation.NeedsAccelerationStructures() && !r.scenePreparation.Tlas())
    {
        r.WaitIdle();
        if (!r.scenePreparation.accelerationStructures.Build(
                r.device.Get(), nullptr, r.dev.queue.Get(), r.commandList.Get(), r.dxrCommandList.Get(),
                r.fence.Get(), r.fenceEvent, &r.fenceValue, scene, r.rm))
            throw std::runtime_error("Cannot build scene acceleration structures");
    }
    const auto cpuStart = std::chrono::steady_clock::now();
    CollectRendererResources(r);
    RenderFrame(&r, r.GetScene(), overlay);
    PollRendererValidation(r);
    if (r.frameNumber >= 30)
    {
        const auto cpuMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cpuStart).count();
        if (r.cpuTimes.size() < 8192)
            r.cpuTimes.push_back(cpuMs);
        else
            r.cpuTimes[r.cpuHistoryCursor++ % r.cpuTimes.size()] = cpuMs;
        if (r.profiler.HasResults())
        {
            ++r.gpuSamples;
            r.queuePrepareCpuSum += r.renderContext.queuePrepareCpuMs;
            r.queueRecordCpuSum += r.renderContext.queueRecordCpuMs;
            r.lightPrepareCpuSum += r.scenePreparation.lightPrepareCpuMs;
            r.gpuFrameSum += r.profiler.FrameMs();
            r.geometryMs += r.profiler.PassMs(2);
            r.traceMs += r.profiler.SectionMs(GpuSection::CachedTrace);
            r.denoiseMs += r.profiler.PassMs(17);
            r.composeMs += r.profiler.PassMs(5);
            r.tonemapMs += r.profiler.PassMs(8);
        }
    }
    ++r.frameNumber;
    if (++r.infoQueuePoll % 120 == 0)
        PrintRendererDiagnostics(r);
}

void Renderer::Resize(unsigned width, unsigned height)
{
    if (!state_ || state_->finished)
        throw std::runtime_error("Cannot resize outside an active session");
    ResizeRenderer(*state_, width, height);
}

ComPtr<ID3D12Device10> CreateRendererDevice(IDXGIFactory6 *factory)
{
    ComPtr<ID3D12Device10> device;
    // Prefer the highest DXR tier. A virtual or integrated adapter may enumerate first.
    ComPtr<IDXGIAdapter1> chosenAdapter;
    int chosenTier = 0;
    wchar_t chosenName[128] = L"(none)";
    for (UINT aidx = 0;; ++aidx)
    {
        ComPtr<IDXGIAdapter1> cand;
        if (factory->EnumAdapters1(aidx, &cand) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 ad = {};
        if (FAILED(cand->GetDesc1(&ad)))
            continue;
        ComPtr<ID3D12Device> devTry;
        if (FAILED(D3D12CreateDevice(cand.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&devTry))))
        {
            printf("[DXR] 适配器 #%u %ls : 无法创建 FL12_0 device（跳过）\n", aidx, ad.Description);
            continue;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
        if (FAILED(devTry->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))))
            continue;
        const int tier = (int)o5.RaytracingTier;
        printf("[DXR] 适配器 #%u %ls : RaytracingTier = %d\n", aidx, ad.Description, tier);
        if (tier > chosenTier)
        {
            chosenTier = tier;
            chosenAdapter = cand;
            wcscpy_s(chosenName, ad.Description);
        }
    }
    if (!chosenAdapter)
    {
        printf("[DXR] 没有找到支持硬件光线追踪的适配器\n");
        throw std::runtime_error("No DXR capable adapter");
    }
    printf("[DXR] 选用适配器: %ls（RaytracingTier = %d）\n", chosenName, chosenTier);
    switch (chosenTier)
    {
    case (int)D3D12_RAYTRACING_TIER_1_1:
        printf("[DXR] Raytracing Tier 1.1 supported\n");
        break;
    case (int)D3D12_RAYTRACING_TIER_1_0:
        printf("[DXR] Raytracing Tier 1.0 supported\n");
        break;
    default:
        printf("[DXR] Raytracing Tier = %d\n", chosenTier);
        break;
    }
    fflush(stdout);
    CHECK_HR(D3D12CreateDevice(chosenAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));

#if defined(_DEBUG)
    {
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (SUCCEEDED(device.As(&infoQueue)))
        {
            infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, IsDebuggerPresent());
            infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, IsDebuggerPresent());
            infoQueue->SetMuteDebugOutput(FALSE);
            ComPtr<ID3D12InfoQueue1> immediate;
            if (SUCCEEDED(infoQueue.As(&immediate)))
            {
                DWORD cookie = 0;
                CHECK_HR(immediate->RegisterMessageCallback(
                    [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR text,
                       void *)
                    {
                        if (severity <= D3D12_MESSAGE_SEVERITY_ERROR)
                        {
                            fprintf(stderr, "[D3D12][IMMEDIATE] sev=%d id=%d %s\n", int(severity), int(id), text);
                            fflush(stderr);
                        }
                    },
                    D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie));
            }

            printf("[D3D12] InfoQueue OK\n");
        }
        else
        {
            printf("[D3D12] InfoQueue unavailable\n");
        }
        fflush(stdout);
    }
#endif
    return device;
}

void CreateFrameTargets(RendererState &r)
{
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = 256;
    CHECK_HR(NativeDevice(r.device)->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&r.dev.rtvHeap)));
    const UINT rtvStride = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    r.dev.rtvSlots.Init(r.dev.rtvHeap.Get(), 256, rtvStride);
    r.backBufferRtvBase = r.dev.rtvSlots.AllocRange(RendererState::kSwapChainBuffers);
    for (UINT i = 0; i < RendererState::kSwapChainBuffers; i++)
    {
        CHECK_HR(r.swapChain->GetBuffer(i, IID_PPV_ARGS(&r.backBuffer[i])));
        CreateRtv(NativeDevice(r.device), r.backBuffer[i].Get(), nullptr,
                  r.dev.rtvSlots.Cpu(r.backBufferRtvBase + i));
    }
    // Rebind the active swap-chain buffer each frame and update its extent on resize.
    r.backBufferTex.width = r.width;
    r.backBufferTex.height = r.height;
    // One camera DSV, with the hardware fast-clear value for the active projection.
    r.cameraDepthReversed = r.activePipeline && r.activePipeline->ReversedCameraDepth();
    const auto cameraClear = CameraDepthClearValue(r);
    r.hDepth =
        r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &cameraClear);
    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc = {};
    dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_desc.NumDescriptors = 64;
    CHECK_HR(NativeDevice(r.device)->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&r.dev.dsvHeap)));
    r.dev.dsvSlots.Init(r.dev.dsvHeap.Get(), 64,
                        r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
    r.dev.CreateDSV(r.rm.Get(r.hDepth), DXGI_FORMAT_D32_FLOAT);

    // VRRT stores two octahedral normals in UNORM16.
    CheckRasterNormalFormat(r, ActiveRasterNormalFormat(r));
    r.hNormalRT = r.rm.CreateTarget(r.width, r.height, ActiveRasterNormalFormat(r),
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.dev.CreateRTV(r.rm.Get(r.hNormalRT));

    // Linear HDR input to Gaussian compositing.
    D3D12_CLEAR_VALUE hdrClear = {};
    hdrClear.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    hdrClear.Color[3] = 1;
    r.hSceneColorHDR =
        r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &hdrClear);
    r.dev.CreateRTV(r.rm.Get(r.hSceneColorHDR));

    // Composited HDR input to tone mapping.
    r.hSceneColorHDR2 =
        r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.dev.CreateRTV(r.rm.Get(r.hSceneColorHDR2));

    r.hAlbedo = r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.hMat = r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R8G8B8A8_UNORM,
                               D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.dev.CreateRTV(r.rm.Get(r.hAlbedo));
    r.dev.CreateRTV(r.rm.Get(r.hMat));
    r.hObjectId = r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R32_UINT,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.dev.CreateRTV(r.rm.Get(r.hObjectId));

    // Copy after rendering. The reset frame never samples these uninitialized textures.
    r.hPrevDepth = r.rm.CreateTarget(r.width, r.height, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    EnsureObjectCapacity(r, 1);
}

void EnsureObjectCapacity(RendererState &r, UINT required)
{
    required = (std::max)(required, 1u);
    if (r.constantBuffer && r.objectCapacity >= required)
        return;
    UINT capacity = r.objectCapacity ? r.objectCapacity : 1;
    while (capacity < required)
    {
        if (capacity > (UINT_MAX - 2u) / 4u)
            throw std::overflow_error("Scene constant buffer capacity overflow");
        capacity *= 2;
    }
    r.WaitIdle();
    const UINT slots = kMainObjCbSlotBase + capacity + 2u; // separate preprocess CBs for trained and display clouds
    auto replacement = r.dev.CreateCommonBuffer(UINT64(kCbStride) * slots * RendererState::kFrames,
                                                D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *mapped = nullptr;
    CHECK_HR(replacement->Map(0, nullptr, &mapped));
    if (r.constantBuffer && r.cbPtr)
        r.constantBuffer->Unmap(0, nullptr);
    r.constantBuffer = std::move(replacement);
    r.cbPtr = mapped;
    r.objectCapacity = capacity;
    r.gaussianCbSlot = kMainObjCbSlotBase + capacity;
    r.frameCbSlots = slots;
}

void UploadFallbackTextures(RendererState &r)
{
    CHECK_HR(r.commandList->Reset(r.allocator[0].Get(), nullptr));
    uint8_t white[4] = {255, 255, 255, 255};
    D3D12_SUBRESOURCE_DATA data{white, 4, 4};
    r.hWhite1x1 = r.rm.LoadTexture(r.commandList.Get(), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1, &data);
    r.SubmitInitializationUploads(r.dev);
}

int InitializeRenderer(RendererState &r, Scene &scene, HWND hwnd)
{
    ComPtr<IDXGIFactory6> factory;
    CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    r.device = CreateRendererDevice(factory.Get());
    r.dev.device = r.device;
    r.dev.EnableResourceStates();
    r.rm.dev = &r.dev;

    scene.Initialize();
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    r.width = UINT(bounds.right - bounds.left);
    r.height = UINT(bounds.bottom - bounds.top);
    r.InitializeFrameLifecycle(r.dev, factory.Get(), hwnd, r.width, r.height);
    ComPtr<ID3D12Device5> dxrDevice;
    CHECK_HR(r.device.As(&dxrDevice));
    r.profiler.Setup(r.device.Get(), r.dev.queue.Get(), r.fence.Get());

    CreateFrameTargets(r);

    UploadFallbackTextures(r);

    UploadEnvironment(r);

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc = {};
    srv_desc.NodeMask = 0;
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    // Fixed built-in views occupy the prefix; scene and Pass views use the
    // growable remainder. This is the initial heap size, not a scene limit.
    constexpr UINT kSrvHeapCapacity = kInitialSrvCapacity;
    constexpr UINT kSrvDynamicBase = kMainSrvStaticCapacity;
    constexpr UINT kSrvDynamicCapacity = kSrvHeapCapacity - kSrvDynamicBase;
    constexpr UINT srvSlotCount = kFrameTableSlots + 16;
    static_assert(kSrvDynamicBase >= srvSlotCount,
                  "static region is too small for current static descriptor layout");
    const UINT srvCapacity = kSrvHeapCapacity;
    srv_desc.NumDescriptors = srvCapacity;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    NativeDevice(r.device)->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&r.dev.srvHeap));
    const UINT srvStride = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    r.dev.srvSlots.Init(r.dev.srvHeap.Get(), srvCapacity, srvStride);
    // Reserve the tail of the shader-visible heap for dynamic allocations.
    r.dev.srvSlots.staticLimit = kSrvDynamicBase;
    r.srvDynamic = std::make_unique<D3D12DescriptorHeapAdapter>(r.device.Get(), r.dev.srvHeap.Get(),
                                                                kSrvDynamicBase, kSrvDynamicCapacity);
    r.srvDynamic->SetGrowthHandler(
        [&r](ID3D12DescriptorHeap *heap)
        {
            r.dev.srvHeap = heap;
            r.dev.srvSlots.cpuBase = heap->GetCPUDescriptorHandleForHeapStart();
            r.dev.srvSlots.gpuBase = heap->GetGPUDescriptorHandleForHeapStart();
            r.dev.srvSlots.capacity = heap->GetDesc().NumDescriptors;
            r.renderContext.srvHeap = heap;
            r.renderContext.frameTable = r.dev.srvSlots.Gpu(r.frameTableBase);
            r.renderContext.envIblTable = r.dev.srvSlots.Gpu(r.envIblSrvBase);
        });
    r.srvDynamic->SetCapacityHandler(
        [&r](UINT count)
        {
            if (count > UINT_MAX - r.srvDynamic->Capacity())
                throw std::runtime_error("Descriptor capacity overflow");
            r.srvDynamic->EnsureCapacity(r.srvDynamic->Capacity() + count);
        });
    printf("[Descriptors] SRV heap capacity=%u static=[0,%u) dynamic=[%u,%u) dynamicCapacity=%u increment=%u "
           "adapterOwner=%llu\n",
           srvCapacity, kSrvDynamicBase, kSrvDynamicBase, kSrvDynamicBase + kSrvDynamicCapacity,
           kSrvDynamicCapacity, r.srvDynamic->IncrementSize(), (unsigned long long)r.srvDynamic->OwnerId());
    fflush(stdout);

    // Allocation order defines the contiguous frame table, t0 through t6.
    r.frameTableBase = r.dev.srvSlots.used;
    r.dev.CreateSRV(r.rm.Get(r.hDepth), DXGI_FORMAT_R32_FLOAT, 1);          // t0 depth
    r.dev.CreateSRV(r.rm.Get(r.hNormalRT), ActiveRasterNormalFormat(r), 1); // t1 normal
    r.dev.CreateSRV(r.rm.Get(r.hDepth), DXGI_FORMAT_R32_FLOAT, 1);          // t2 reserved in the frame table
    r.dev.CreateSRV(r.rm.Get(r.hAlbedo), DXGI_FORMAT_R8G8B8A8_UNORM, 1);    // t3 albedo
    r.dev.CreateSRV(r.rm.Get(r.hMat), DXGI_FORMAT_R8G8B8A8_UNORM, 1);       // t4 material
    r.dev.CreateSRV(r.rm.Get(r.hDepth), DXGI_FORMAT_R32_FLOAT, 1);          // t5 reserved in the frame table
    auto &environment = r.rm.Get(r.hEnvMap);
    r.dev.CreateSRV(environment, DXGI_FORMAT_R32G32B32A32_FLOAT, environment.mipLevels);
    // Keep prefiltered radiance and the BRDF LUT adjacent at t10 and t11.
    r.envIblSrvBase = r.dev.srvSlots.used;
    r.dev.CreateSRV(r.rm.Get(r.hIblPrefiltered), DXGI_FORMAT_R32G32B32A32_FLOAT,
                    (UINT)IblPrecompute::kPrefilterMipCount);
    r.dev.CreateSRV(r.rm.Get(r.hIblBrdfLut), DXGI_FORMAT_R32G32_FLOAT, 1);
    printf("[IBL] IBL SRV static slots: base=%u (t10=prefiltered, t11=brdfLUT)\n", r.envIblSrvBase);
    fflush(stdout);

    // Allocate independent pass tables only after the complete frame table.
    r.dev.CreateSRV(r.rm.Get(r.hSceneColorHDR), DXGI_FORMAT_R16G16B16A16_FLOAT, 1);
    r.dev.CreateSRV(r.rm.Get(r.hSceneColorHDR2), DXGI_FORMAT_R16G16B16A16_FLOAT, 1);

    r.scenePreparation.dev = &r.dev;
    r.scenePreparation.srvDynamic = r.srvDynamic.get();
    r.scenePreparation.rm = &r.rm;
    r.scenePreparation.scene = &scene;
    r.scenePreparation.hPlaceholder = r.hWhite1x1;
    r.scenePreparation.hEnvMap = r.hEnvMap;
    CHECK_HR(r.commandList->Reset(r.allocator[0].Get(), nullptr));
    scene.FlushPending(r.scenePreparation, r.commandList.Get());
    // Finish all startup uploads before building BLAS. Staging buffers live until this fence.
    printf("[Scene] startup upload batch: submit and collect completed uploads\n");
    fflush(stdout);
    r.SubmitInitializationUploads(r.dev);
    printf("[D3D12] Startup mesh VB/IB uploaded to DEFAULT heap (shared with DXR BLAS)\n");
    fflush(stdout);

    // The blur needs adjacent depth and raw AO descriptors. The frame table separates them.
    r.managedResources->Initialize(r.dev, *r.srvDynamic, r.width, r.height);
    r.dev.renderResources = r.managedResources;
    r.scenePreparation.Initialize(r.dev, scene, r.rm, *r.srvDynamic, r.rm.Get(r.hWhite1x1), *r.managedResources);
    auto &context = r.renderContext;
    context.renderer = &r;
    context.device = &r.dev;
    context.resources = r.managedResources;
    context.shaders = &r.shaders;
    context.scenePreparation = &r.scenePreparation;
    context.settings = &r.Settings();
    context.scene = &scene;
    r.activePipeline->Initialize(r.renderContext);
    r.displayOutput.Setup(
        r.device.Get(), r.shaders.Compile(L"shaders/tonemapping.hlsl", L"VSFullscreen", L"vs_6_0"),
        r.shaders.Compile(L"shaders/tonemapping.hlsl", L"PSMain", L"ps_6_0"),
        r.shaders.Compile(L"shaders/tonemapping.hlsl", L"PSMain", L"ps_6_0", L"OUTPUT_TONEMAPPING=0"));
    r.startTick = GetTickCount64();

    // BLAS construction reuses the command list after the startup upload fence.

    if (r.scenePreparation.NeedsAccelerationStructures() &&
        !r.scenePreparation.accelerationStructures.Build(r.device.Get(), dxrDevice.Get(), r.dev.queue.Get(),

                                                         r.commandList.Get(), r.dxrCommandList.Get(), r.fence.Get(),
                                                         r.fenceEvent, &r.fenceValue, scene, r.rm))
    {
        printf("[DXR][Scene] Multi-mesh acceleration structures build FAILED\n");
        return -1;
    }

    WaitGpuIdleBeforeSceneDataRebuild(r);
    r.scenePreparation.Synchronize(GpuIdleToken(r.fence.Get(), r.fenceValue));
    r.reflLastObjectCount = (UINT)scene.ObjectCount();
    r.reflLastMaterialCount = (UINT)scene.materials.size();
    r.reflSceneDirty = false;

    // Seed previous transforms from the current frame and suppress history until the first submission.
    r.prevModelMats.resize(scene.ObjectCount());
    r.prevModelByHandle.clear();
    for (size_t i = 0; i < scene.ObjectCount(); ++i)
    {
        r.prevModelMats[i] = scene.ObjectAt(i).mesh.modelMat;
        r.prevModelByHandle[scene.HandleAt(i)] = scene.ObjectAt(i).mesh.modelMat;
    }
    r.havePrevFrame = false;
    r.cameraMoved = false;
    r.anyObjectDynamic = false;

    // With a monotonic allocator, startup usage gives the initial high-water mark.
    r.srvStaticUsedAfterInit = r.dev.srvSlots.used;
    r.srvStaticPeak = r.srvStaticUsedAfterInit;
    printf("[Descriptors] static SRV descriptors used after init = %u\n", r.srvStaticUsedAfterInit);
    fflush(stdout);

    return 0;
}

void ResizeRenderer(RendererState &r, UINT width, UINT height)
{
    if (!width || !height || (width == r.width && height == r.height))
        return;
    // Replace viewport storage after submitted frames complete; PSOs and logical handles survive.
    r.WaitIdle();
    r.dev.CollectUploads(r.fence->GetCompletedValue());
    r.dev.tracking.DetachTexture(r.backBufferTex);
    r.backBufferTex.res.Reset();
    for (auto &buffer : r.backBuffer)
        buffer.Reset();
    CHECK_HR(
        r.swapChain->ResizeBuffers(RendererState::kSwapChainBuffers, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, 0));
    r.width = width;
    r.height = height;
    r.frameIndex = 0;
    for (UINT i = 0; i < RendererState::kSwapChainBuffers; ++i)
    {
        CHECK_HR(r.swapChain->GetBuffer(i, IID_PPV_ARGS(&r.backBuffer[i])));
        CreateRtv(NativeDevice(r.device), r.backBuffer[i].Get(), nullptr,
                  r.dev.rtvSlots.Cpu(r.backBufferRtvBase + i));
    }
    r.backBufferTex.width = width;
    r.backBufferTex.height = height;
    const TexHandle targets[] = {r.hDepth,         r.hNormalRT,       r.hAlbedo,    r.hMat,
                                 r.hSceneColorHDR, r.hSceneColorHDR2, r.hPrevDepth, r.hObjectId};
    for (auto handle : targets)
    {
        auto &t = r.rm.Get(handle);
        const auto desc = t.res->GetDesc();
        D3D12_CLEAR_VALUE clear = {};
        const D3D12_CLEAR_VALUE *optimized = nullptr;
        if (handle == r.hDepth)
        {
            clear = CameraDepthClearValue(r);
            optimized = &clear;
        }
        else if (handle == r.hSceneColorHDR)
        {
            clear.Format = desc.Format;
            clear.Color[3] = 1;
            optimized = &clear;
        }
        ReplaceFrameTarget(r, t, width, height, desc.Format, desc.Flags, optimized);
    }
    const TexHandle frameTextures[] = {r.hDepth, r.hNormalRT, r.hDepth, r.hAlbedo, r.hMat, r.hDepth, r.hEnvMap};
    for (UINT i = 0; i < 7; ++i)
    {
        auto &t = r.rm.Get(frameTextures[i]);
        auto desc = t.res->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = desc.Format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : desc.Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = t.mipLevels;
        CreateSrv(NativeDevice(r.device), t.res.Get(), &view, r.dev.srvSlots.Cpu(r.frameTableBase + i));
    }
    const GpuIdleToken idle(r.fence.Get(), r.fenceValue);
    r.managedResources->Resize(width, height, idle);
    r.reflSceneDirty = true;
    r.havePrevFrame = false;
    r.temporalResetPending = true;
    r.temporalSceneHash = 0;
    r.prevModelByHandle.clear();
    r.prevModelMats.clear();
    r.lastPipelineDump.clear();
    printf("[Renderer] resized to %ux%u; history invalidated; descriptors=%u\n", width, height,
           r.dev.srvSlots.used);
}

void CollectRendererResources(RendererState &r)
{
    if (r.fence)
        r.dev.CollectUploads(r.fence->GetCompletedValue());
    if (r.srvDynamic && r.srvDynamic->PendingRetireCount() > 0)
    {
        const uint64_t completedFence = r.fence ? r.fence->GetCompletedValue() : 0;
        r.srvDynamic->Collect(completedFence);
    }

    if (r.gpuDeferred.PendingCount() > 0 && r.fence)
    {
        const uint64_t geomCompleted = r.fence->GetCompletedValue();
        const size_t geomReleased = r.gpuDeferred.Collect(geomCompleted);
        if (geomReleased > 0)
        {
            printf("[GeometryRetire] deferred collect: completedFence=%llu released=%zu pending=%zu\n",
                   (unsigned long long)geomCompleted, geomReleased, r.gpuDeferred.PendingCount());
            fflush(stdout);
        }
    }

    // Keep retired texture resources alive until their last submitted use completes.
    if (r.fence)
        r.rm.SweepTextureReleases(r.fence->GetCompletedValue());

    if (r.fence)
        r.scenePreparation.accelerationStructures.CollectRetiredBlas(r.fence->GetCompletedValue());
}
void PrintRendererDiagnostics(RendererState &r)
{
    if (!r.profiler.HasResults())
        return;
    printf("[GPU] frame %.3f ms | geometry %.3f | trace %.3f | NRD %.3f | compose %.3f | tonemap "
           "%.3f | dynamicDescriptors %u\n",
           r.profiler.FrameMs(), r.profiler.PassMs(2), r.profiler.SectionMs(GpuSection::CachedTrace),
           r.profiler.PassMs(17), r.profiler.PassMs(5), r.profiler.PassMs(8), r.srvDynamic->Used());
    fflush(stdout);
}

void PollRendererValidation(RendererState &r)
{
    ComPtr<ID3D12InfoQueue> queue;
    if (FAILED(r.device.As(&queue)))
        return;
    const auto count = queue->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T size = 0;
        CHECK_HR(queue->GetMessage(i, nullptr, &size));
        std::vector<char> storage(size);
        auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
        CHECK_HR(queue->GetMessage(i, message, &size));
        if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
            ++r.validationErrors;
        if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING)
            ++r.validationWarnings;
        printf("[D3D12][MSG] sev=%d id=%d: %s\n", int(message->Severity), int(message->ID), message->pDescription);
    }
    if (count)
    {
        queue->ClearStoredMessages();
        fflush(stdout);
    }
}

void PrintPerformanceSummary(RendererState &r)
{
    if (!r.gpuSamples || r.cpuTimes.empty())
        return;
    double cpu = 0;
    for (auto value : r.cpuTimes)
        cpu += value;
    cpu /= r.cpuTimes.size();
    auto sorted = r.cpuTimes;
    std::sort(sorted.begin(), sorted.end());
    printf("[Performance] samples=%llu cpuMeanMs=%.6f cpuP95Ms=%.6f gpuFrameMs=%.6f geometry=%.6f "
           "trace=%.6f nrd=%.6f compose=%.6f tonemap=%.6f staticDescriptors=%u/%u "
           "dynamicDescriptors=%u/%u targetRecords=%zu\n",
           r.gpuSamples, cpu, sorted[(sorted.size() * 95) / 100], r.gpuFrameSum / r.gpuSamples,
           r.geometryMs / r.gpuSamples, r.traceMs / r.gpuSamples, r.denoiseMs / r.gpuSamples,
           r.composeMs / r.gpuSamples, r.tonemapMs / r.gpuSamples, r.dev.srvSlots.used, r.dev.srvSlots.staticLimit,
           r.srvDynamic->Used(), r.srvDynamic->Capacity(), r.managedResources->TextureCount());
    printf("[CPUScopes] queuePrepareMs=%.6f queueRecordMs=%.6f cpuWindowSamples=%zu\n",
           r.queuePrepareCpuSum / r.gpuSamples, r.queueRecordCpuSum / r.gpuSamples, r.cpuTimes.size());
    if (const auto *geometry = r.activePipeline ? r.activePipeline->TryFind<GeometryPass>() : nullptr)
        printf("[Visibility] lastFrame submitted/candidates camera=%llu/%llu\n", geometry->drawStats.submitted,
               geometry->drawStats.candidates);
    printf("[Resources] lightPrepareCpuMs=%.6f resourcePoolMiB=%.3f retiredAllocationMiB=%.3f poolBudgetMiB=%.3f\n",
           r.lightPrepareCpuSum / r.gpuSamples, double(r.managedResources->PooledBytes()) / (1024 * 1024),
           double(r.managedResources->RetiredBytes()) / (1024 * 1024),
           double(r.managedResources->PoolBudget()) / (1024 * 1024));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(r.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
        if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
            printf("[Memory] localUsageMiB=%.3f localBudgetMiB=%.3f cachedTextureMiB=%.3f "
                   "retiredGeometry=%zu retiredBLAS=%zu pendingTextureRetire=%zu\n",
                   double(memory.CurrentUsage) / (1024 * 1024), double(memory.Budget) / (1024 * 1024),
                   double(r.rm.TextureCache().gpuBytes) / (1024 * 1024), r.gpuDeferred.PendingCount(),
                   r.scenePreparation.accelerationStructures.PendingRetiredBlas(),
                   r.rm.PendingTextureRetireCount());
    }
}

// Release object dependencies before invalidating the registry handle.
static bool RetireSceneObject(RendererState &r, Scene &scene, ObjectHandle h)
{
    MeshObject *obj = scene.TryGetObject(h);
    if (!obj)
        return false;
    const bool wasBunny = (h == scene.bunnyHandle);
    const bool wasFloor = (h == scene.floorHandle);
    const uint64_t lastUsedFence = r.fenceValue;
    const uint32_t removedMaterial = obj->materialIndex;
    for (auto th : obj->textureUsers)
        if (th.Valid())
        {
            r.rm.ReleaseTextureUser(th, lastUsedFence);
        }

    // Retire the last user's BLAS first. The cache and geometry share the same fence.
    std::shared_ptr<const GPUGeometry> geom = obj->geometry;
    size_t sceneUsers = 0;
    MeshObject *survivor = nullptr;
    scene.ForEachObject(
        [&](ObjectHandle other, MeshObject &o)
        {
            if (o.geometry != geom)
                return;
            ++sceneUsers;
            if (other != h)
                survivor = &o;
        });
    // The last CPU copy of shared triangles must remain available for picking.
    if (geom && survivor && survivor->mesh.vertices.empty() && !obj->mesh.vertices.empty())
    {
        survivor->mesh.vertices = std::move(obj->mesh.vertices);
        survivor->mesh.indicies = std::move(obj->mesh.indicies);
        survivor->mesh.sourcePartEnds = std::move(obj->mesh.sourcePartEnds);
        survivor->mesh.sourceParts = std::move(obj->mesh.sourceParts);
    }
    bool blasRetired = false;
    bool geometryQueued = false;
    if (geom && sceneUsers == 1)
    {
        blasRetired = r.scenePreparation.accelerationStructures.RetireGeometryBlas(geom, lastUsedFence);
        geometryQueued = r.gpuDeferred.Retire(geom, lastUsedFence, "scene-object-remove");
    }
    const bool removed = scene.RemoveObject(h);
    if (!removed)
        return false;
    scene.ReleaseUnusedMaterial(removedMaterial);
    if (wasBunny)
    {
        scene.bunnyHandle = ObjectHandle{};
        r.bunnyAnimPaused = false;
        r.frozenBunnyMat = {};
    }
    if (wasFloor)
        scene.floorHandle = ObjectHandle{};
    r.reflSceneDirty = true;
    r.temporalResetPending = true;
    printf("[SceneMutation] remove object: handle(slot=%u gen=%u) roleBunny=%d roleFloor=%d removed=%d "
           "sceneUsers=%zu blasRetired=%d geomQueued=%d count=%zu\n",
           h.index, h.generation, (int)wasBunny, (int)wasFloor, (int)removed, sceneUsers, (int)blasRetired,
           (int)geometryQueued, scene.ObjectCount());
    fflush(stdout);
    return true;
}

bool RemoveSceneObject(RendererState &r, Scene &scene, ObjectHandle h)
{
    if (!scene.AliveObject(h))
        return false;
    if (scene.ObjectCount() <= 1)
    {
        printf("[SceneMutation][warn] RemoveObject rejected: cannot remove last scene object (slot=%u)\n", h.index);
        fflush(stdout);
        return false;
    }
    return RetireSceneObject(r, scene, h);
}

static void TransformMaterialSurfels(GaussianCloud &cloud, size_t first, size_t end, FXMMATRIX transform)
{
    const auto normalTransform = XMMatrixTranspose(XMMatrixInverse(nullptr, transform));
    for (size_t i = first; i < end; ++i)
    {
        auto &center = cloud.pos[i];
        XMStoreFloat4(&center, XMVectorSetW(XMVector3TransformCoord(XMLoadFloat4(&center), transform), center.w));
        auto *axes = cloud.shRest.data() + 8 * i;
        if (axes[7] != 0)
        {
            XMFLOAT3 n;
            XMStoreFloat3(&n, XMVector3TransformNormal(UnpackSurfelNormal(axes[7]), normalTransform));
            axes[7] = PackSurfelNormal(n);
        }
        const auto localU = XMVectorSet(axes[0], axes[1], axes[2], 0);
        const auto localV = XMVectorSet(axes[4], axes[5], axes[6], 0);
        // A previous nonuniform scale may have made the two inverse tangents
        // oblique. Recover both primal tangents from their shared dual basis.
        const auto localCross = XMVector3Cross(localU, localV);
        const auto localDet = XMVector3LengthSq(localCross);
        const auto u = XMVector3TransformNormal(XMVector3Cross(localV, localCross) / localDet, transform);
        const auto v = XMVector3TransformNormal(XMVector3Cross(localCross, localU) / localDet, transform);
        // Dual tangent basis also handles a nonuniformly scaled, rotated surfel.
        const auto normal = XMVector3Cross(u, v);
        const auto determinant = XMVector3LengthSq(normal);
        XMFLOAT3 dualU, dualV, tangentU, tangentV;
        XMStoreFloat3(&dualU, XMVector3Cross(v, normal) / determinant);
        XMStoreFloat3(&dualV, XMVector3Cross(normal, u) / determinant);
        XMStoreFloat3(&tangentU, u);
        XMStoreFloat3(&tangentV, v);
        memcpy(axes, &dualU, sizeof(dualU));
        memcpy(axes + 4, &dualV, sizeof(dualV));
        const float a[]{tangentU.x, tangentU.y, tangentU.z}, b[]{tangentV.x, tangentV.y, tangentV.z};
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                cloud.cov3d[9 * i + row * 3 + col] = a[row] * a[col] + b[row] * b[col];
    }
}

static void EraseCloudPart(auto &values, const DisplayCloudPart &part, size_t stride)
{
    const size_t first = size_t(part.first) * stride;
    values.erase(values.begin() + first, values.begin() + first + size_t(part.count) * stride);
}

void Scene::RemoveDisplayCloud(uint64_t id)
{
    RequestAdd(
        [id](Scene &scene, ScenePreparation &builder, ID3D12GraphicsCommandList *commands)
        {
            auto &parts = scene.displayCloudParts;
            auto part = std::ranges::find(parts, id, &DisplayCloudPart::id);
            if (part == parts.end())
                return;

            // Keep world-space edits and stable IDs of other clouds when compacting the upload.
            auto &cloud = scene.gaussians.front();
            EraseCloudPart(cloud.pos, *part, 1);
            EraseCloudPart(cloud.shDC, *part, 1);
            EraseCloudPart(cloud.opacity, *part, 1);
            EraseCloudPart(cloud.cov3d, *part, 9);
            EraseCloudPart(cloud.shRest, *part, cloud.materialSurfels ? 8 : 45);
            cloud.count -= part->count;
            for (auto next = part + 1; next != parts.end(); ++next)
                next->first -= part->count;
            parts.erase(part);
            if (cloud.count)
            {
                scene.currentGaussianPly = parts.front().path;
                builder.CreateGaussianCloud(cloud, commands, scene.gaussianSrvBase);
            }
            else
            {
                builder.ClearGaussianViews(scene.gaussianSrvBase);
                scene.currentGaussianPly.clear();
                scene.gaussians.clear();
                scene.displayCloudsTransformed = false;
            }
            ++scene.displayCloudLayout;
            ++scene.materialCloudRevision;
            ++scene.visibilityRevision_;
            ++scene.visibilityContentRevision_;
        });
}

void Scene::TransformDisplayCloud(uint64_t id, FXMMATRIX delta)
{
    auto part = std::ranges::find(displayCloudParts, id, &DisplayCloudPart::id);
    if (part == displayCloudParts.end())
        return;
    XMStoreFloat4x4(&part->placement, XMLoadFloat4x4(&part->placement) * delta);
    if (!gaussians.front().materialSurfels)
    {
        displayCloudsTransformed = true;
        return;
    }

    // The material G-buffer reads world-space centers and tangent axes directly.
    // RGB splats only require an updated camera transform at projection time.
    XMFLOAT4X4 change;
    XMStoreFloat4x4(&change, delta);
    RequestAdd(
        [id, change](Scene &scene, ScenePreparation &builder, ID3D12GraphicsCommandList *commands)
        {
            const auto &parts = scene.displayCloudParts;
            auto p = std::ranges::find(parts, id, &DisplayCloudPart::id);
            if (p == parts.end())
                return;
            auto &cloud = scene.gaussians.front();
            TransformMaterialSurfels(cloud, p->first, size_t(p->first) + p->count, XMLoadFloat4x4(&change));
            builder.CreateGaussianCloud(cloud, commands, scene.gaussianSrvBase);
            ++scene.materialCloudRevision;
        });
}

void Scene::RebuildMaterialCloud(ScenePreparation &builder, ID3D12GraphicsCommandList *list)
{
    GaussianCloud combined;
    for (const auto &instance : models)
    {
        if (instance->removed || !instance->data.materialRef)
            continue;
        const auto &source = instance->data.gaussians;
        if (source.count > UINT32_MAX - combined.count)
            throw std::overflow_error("MaterialRef surfel count overflow");
        const size_t first = combined.count;
        if (!AppendGaussianCloud(combined, source))
            throw std::runtime_error("Invalid MaterialRef surface");
        const uint32_t owner = TryGetObject(instance->objects.at(0))->renderId;
        for (size_t i = first; i < combined.count; ++i)
            memcpy(&combined.shRest[8 * i + 3], &owner, sizeof(owner));
        const auto transform = XMLoadFloat4x4(&instance->data.model.parts.at(0).mesh.modelMat);
        if (!XMMatrixIsIdentity(transform))
            TransformMaterialSurfels(combined, first, combined.count, transform);
    }
    if (combined.count)
    {
        builder.CreateGaussianCloud(combined, list, materialSrvBase);
        materialSrvBase = combined.srvPos;
    }
    else
        builder.ClearGaussianViews(materialSrvBase);
    materialCloud = std::move(combined);
    ++materialCloudRevision;
    materialCloudDirty = false;
}

void Scene::UploadModel(ModelHandle handle, ScenePreparation &builder, ID3D12GraphicsCommandList *list)
{
    if (handle >= models.size() || models[handle]->removed)
        return;
    auto &request = *models[handle];
    if (request.data.gaussian)
    {
        const uint32_t first = gaussians.empty() ? 0 : gaussians[0].count;
        if (gaussians.empty())
        {
            gaussians.push_back(request.data.gaussians);
            currentGaussianPly = request.path;
        }
        else if (!AppendGaussianCloud(gaussians[0], request.data.gaussians))
            throw std::runtime_error("Incompatible Gaussian cloud formats in one scene");
        TrackDisplayCloud(request.data.gaussians, request.path, first, handle);
        auto &cloud = gaussians[0];
        builder.CreateGaussianCloud(cloud, list, gaussianSrvBase);
        gaussianSrvBase = cloud.srvPos;
        return;
    }
    std::unordered_map<int, uint32_t> materialsBySource;
    for (const auto &source : request.data.model.parts)
    {
        uint32_t material;
        if (auto it = materialsBySource.find(source.materialIndex); it != materialsBySource.end())
            material = it->second;
        else
        {
            material = builder.CreateGltfMaterial(source.material, list);
            materialsBySource[source.materialIndex] = material;
        }
        MeshData mesh = source.mesh;
        auto object = builder.CreateObjectWithMaterial(std::move(mesh), material, list);
        object.modelHandle = handle;
        object.sourceNode = request.data.materialRef ? -1 : source.sourceNode;
        object.sourceName = source.sourceNodeName;
        object.rayProxy = request.rayProxy;
        object.animate = request.animate;
        auto identity = AddObject(std::move(object));
        request.objects.push_back(identity);
        if (request.role && request.objects.size() == 1)
            *request.role = identity;
    }
    if (request.role == &bunnyHandle && AliveObject(bunnyHandle))
        bunnyMaterialIndex = TryGetObject(bunnyHandle)->materialIndex;
}

void RendererState::InitializeFrameLifecycle(Device &dev, IDXGIFactory2 *factory, HWND window, UINT width,
                                             UINT height)
{
    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(dev.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&dev.queue)));
    for (auto &a : allocator)
        CHECK_HR(dev.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
    CHECK_HR(dev.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator[0].Get(), nullptr,
                                           IID_PPV_ARGS(&commandList)));
    CHECK_HR(commandList.As(&dxrCommandList));
    CHECK_HR(commandList->Close());
    CHECK_HR(dev.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent)
        throw std::runtime_error("Fence event creation failed");
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.BufferCount = kSwapChainBuffers;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Width = width;
    desc.Height = height;
    desc.SampleDesc.Count = 1;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap;
    CHECK_HR(factory->CreateSwapChainForHwnd(dev.queue.Get(), window, &desc, nullptr, nullptr, &swap));
    // Keep the swap chain windowed. The panel owns borderless monitor coverage.
    CHECK_HR(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER));
    CHECK_HR(swap.As(&swapChain));
    frameIndex = 0;
}
void RendererState::WaitIdle()
{
    if (!fence || fence->GetCompletedValue() >= fenceValue)
        return;
    CHECK_HR(fence->SetEventOnCompletion(fenceValue, fenceEvent));
    if (WaitForSingleObject(fenceEvent, INFINITE) != WAIT_OBJECT_0)
        throw std::runtime_error("Fence wait failed");
}
void RendererState::BeginFrame()
{
    frameWaitCpuMs = 0;
    if (fence->GetCompletedValue() < fenceCount[frameIndex])
    {
        const auto start = FrameClock::now();
        CHECK_HR(fence->SetEventOnCompletion(fenceCount[frameIndex], fenceEvent));
        if (WaitForSingleObject(fenceEvent, INFINITE) != WAIT_OBJECT_0)
            throw std::runtime_error("Frame fence wait failed");
        frameWaitCpuMs = Milliseconds(start, FrameClock::now());
    }
    CHECK_HR(allocator[frameIndex]->Reset());
    CHECK_HR(commandList->Reset(allocator[frameIndex].Get(), nullptr));
}
void RendererState::Submit()
{
    const auto start = FrameClock::now();
    CHECK_HR(commandList->Close());
    ID3D12CommandList *lists[] = {commandList.Get()};
    dev.queue->ExecuteCommandLists(1, lists);
    // Signal even if Present fails: all already submitted resources need a fence.
    const auto presentStart = FrameClock::now();
    const HRESULT presented = swapChain->Present(config.vsync ? 1 : 0, 0);
    const auto presentEnd = FrameClock::now();
    presentReturned = presentEnd;
    lastPresentResult = presented;
    CHECK_HR(dev.queue->Signal(fence.Get(), ++fenceValue));
    presentCpuMs = Milliseconds(presentStart, presentEnd);
    submitCpuMs = Milliseconds(start, presentStart) + Milliseconds(presentEnd, FrameClock::now());
    fenceCount[frameIndex] = fenceValue;
    CHECK_HR(presented);
}
void RendererState::SubmitInitializationUploads(Device &dev)
{
    CHECK_HR(commandList->Close());
    ID3D12CommandList *lists[] = {commandList.Get()};
    dev.queue->ExecuteCommandLists(1, lists);
    CHECK_HR(dev.queue->Signal(fence.Get(), ++fenceValue));
    dev.MarkUploadsSubmitted(fenceValue);
    WaitIdle();
    dev.CollectUploads(fence->GetCompletedValue());
}

void WaitGpuIdleBeforeSceneDataRebuild(RendererState &r)
{
    r.WaitIdle();
}

// Material, topology, lighting and feature changes invalidate reflection history.
// Motion and ordinary camera movement use reprojection; large jumps reset separately.

void RenderFrame(RendererState *r, Scene &scene, PresentationOverlay *overlay)
{
    // Reject unsupported shadow demand before opening the command list. The
    // caller may select another mode after this exception and render again.
    r->scenePreparation.PrepareLights(r->Settings());
    r->BeginFrame();

    // Remove before scene update. Additions need an open command list later in the frame.
    const bool removing = !scene.pendingRemoves.empty();
    if (removing)
    {
        std::vector<ObjectHandle> removes = std::move(scene.pendingRemoves);
        scene.pendingRemoves.clear();
        // Confirmed removals can empty the scene. The next TLAS build accepts zero instances.
        for (ObjectHandle h : removes)
            if (!RetireSceneObject(*r, scene, h))
                fprintf(stderr, "[SceneMutation][warn] Stale queued object (slot=%u gen=%u)\n", h.index,
                        h.generation);
    }

    // The wrapper follows alternating swapchain resources. Detach its previous association
    // so an old resource record cannot read the current backbuffer's state through it.
    r->dev.tracking.DetachTexture(r->backBufferTex);
    const UINT backBufferIndex = r->swapChain->GetCurrentBackBufferIndex();
    r->backBufferTex.Reset(r->backBuffer[backBufferIndex], D3D12_RESOURCE_STATE_PRESENT);
    r->dev.tracking.Register(r->backBufferTex.res.Get(), D3D12_RESOURCE_STATE_PRESENT);
    RegisterTextureStorage(r->backBufferTex);
    r->backBufferTex.rtv = (int)(r->backBufferRtvBase + backBufferIndex);

    float t = (GetTickCount64() - r->startTick) / 1000.f;

    const auto sceneStart = FrameClock::now();
    scene.Update(t, std::chrono::duration<double>(sceneStart.time_since_epoch()).count());
    const auto &orbit = scene.sunMotion;
    const auto &source = r->originalEnvSunDirCosR;
    r->envSunDirCosR = source;
    if (orbit.skyYaw != 0 || orbit.elevationDelta != 0)
    {
        XMMATRIX motion = XMMatrixRotationY(-orbit.skyYaw);
        if (orbit.elevationDelta != 0)
        {
            const auto axis =
                source.x || source.z ? XMVectorSet(-source.z, 0, source.x, 0) : XMVectorSet(0, 0, 1, 0);
            motion = XMMatrixRotationAxis(axis, orbit.elevationDelta) * motion;
            XMStoreFloat3x3(&r->skyToSource, XMMatrixTranspose(motion));
        }
        XMStoreFloat4(&r->envSunDirCosR, XMVector3TransformNormal(XMLoadFloat4(&source), motion));
        r->envSunDirCosR.w = source.w;
    }
    const auto &sun = r->originalEnvSunIrradiance;
    r->envSunIrradiance = {sun.x * orbit.sunScale.x, sun.y * orbit.sunScale.y, sun.z * orbit.sunScale.z, sun.w};
    r->sceneUpdateCpuMs = Milliseconds(sceneStart, FrameClock::now());

    // Override the animation update so a paused model keeps its temporal history.
    if (r->bunnyAnimPaused)
    {
        MeshObject *frozen = scene.TryGetObject(scene.bunnyHandle);
        if (frozen)
            frozen->mesh.modelMat = r->frozenBunnyMat;
    }
    r->scenePreparation.PrepareLights(r->Settings());
    const float aspect = float(r->width) / r->height;
    XMMATRIX proj =
        r->activePipeline->ReversedCameraDepth() ? scene.cam.ReversedProj(aspect) : scene.cam.Proj(aspect);
    const auto jitter =
        r->Settings().fastTaa && r->Settings().cameraJitter ? CameraJitter(uint32_t(r->frameNumber)) : XMFLOAT2{};
    proj.r[2] += XMVectorSet(-2.f * jitter.x / r->width, 2.f * jitter.y / r->height, 0.f, 0.f);
    XMMATRIX view = scene.cam.View();
    const XMMATRIX viewProj = view * proj;

    // Compare with the last submitted state. Commit the new snapshot only after submission.
    {
        DirectX::XMFLOAT4X4 vp;
        DirectX::XMStoreFloat4x4(&vp, viewProj);
        r->cameraMoved = !r->havePrevFrame || (memcmp(&vp, &r->prevViewProj, sizeof(XMFLOAT4X4)) != 0);
        r->anyObjectDynamic = false;
        // Resolve stable handles into this frame's dense order. New objects start with zero motion.
        r->prevModelMats.resize(scene.ObjectCount());
        bool historyMissing = false;
        for (size_t i = 0; i < scene.ObjectCount(); ++i)
        {
            ObjectHandle h = scene.HandleAt(i);
            auto it = r->prevModelByHandle.find(h);
            if (it == r->prevModelByHandle.end())
            {
                r->prevModelMats[i] = scene.ObjectAt(i).mesh.modelMat;
                historyMissing = true;
            }
            else
            {
                r->prevModelMats[i] = it->second;
                if (memcmp(&scene.ObjectAt(i).mesh.modelMat, &it->second, sizeof(XMFLOAT4X4)) != 0)
                    r->anyObjectDynamic = true;
            }
        }
        if (historyMissing)
        {
            r->anyObjectDynamic = true;
            r->temporalResetPending = true;
        }

        // A camera cut can pass local depth checks while invalidating the entire reflection history.
        if (r->havePrevFrame)
        {
            const DirectX::XMVECTOR fc =
                DirectX::XMVector3Normalize(DirectX::XMVectorSet(vp.m[2][0], vp.m[2][1], vp.m[2][2], 0.0f));
            const DirectX::XMVECTOR fp = DirectX::XMVector3Normalize(DirectX::XMVectorSet(
                r->prevViewProj.m[2][0], r->prevViewProj.m[2][1], r->prevViewProj.m[2][2], 0.0f));
            const float angDelta = DirectX::XMVectorGetX(DirectX::XMVector3AngleBetweenNormals(fc, fp));
            const DirectX::XMVECTOR eyeCur = scene.cam.eye;
            const DirectX::XMVECTOR eyePrev = DirectX::XMLoadFloat4(&r->prevCameraPos);
            const float posDelta = DirectX::XMVectorGetX(DirectX::XMVector3Length(eyeCur - eyePrev));
            if (angDelta > 0.35f || posDelta > 2.0f)
            {
                r->temporalResetPending = true;
                auto &lastJumpLogMs = r->lastJumpLogMs;
                const UINT64 nowMs = GetTickCount64();
                if (nowMs - lastJumpLogMs > 500)
                {
                    printf("[temporal] history reset (camera jump: %.2f rad, %.2f unit)\n", angDelta, posDelta);
                    fflush(stdout);
                    lastJumpLogMs = nowMs;
                }
            }
        }
    }

    const auto &lightFrame = r->scenePreparation.LightFrame();
    PerFrameData frameData = {};
    DirectX::XMStoreFloat4x4(&frameData.view, view);
    DirectX::XMStoreFloat4x4(&frameData.proj, proj);
    DirectX::XMStoreFloat4x4(&frameData.invViewProj, DirectX::XMMatrixInverse(nullptr, view * proj));
    if (lightFrame.firstDirectional != kInvalidLightIndex)
    {
        const auto &light = lightFrame.lights[lightFrame.firstDirectional];
        frameData.lightVP = light.shadowViewProj;
        frameData.lightDir = DirectX::XMFLOAT4(-light.direction.x, -light.direction.y, -light.direction.z, 0.f);
    }
    else
    {
        DirectX::XMStoreFloat4x4(&frameData.lightVP, DirectX::XMMatrixIdentity());
        frameData.lightDir = DirectX::XMFLOAT4(0, 1, 0, 0);
    }
    DirectX::XMStoreFloat4(&frameData.cameraPos, scene.cam.eye);
    frameData.time = t;
    frameData.shadowMode = scene.Empty() ? 2u : r->Settings().shadowMode;
    frameData.shadowParams = DirectX::XMFLOAT4(.005f, 0.f, 1.f / (float)r->Settings().shadowMapResolution, 0.f);
    if (lightFrame.primaryRtDirectional != kInvalidLightIndex)
    {
        const auto &shadow = lightFrame.lights[lightFrame.primaryRtDirectional];
        frameData.shadowParams = DirectX::XMFLOAT4(shadow.shadowParams0.w, shadow.shadowParams1.x,
                                                   shadow.shadowParams0.z, shadow.shadowParams1.y);
    }
    DirectX::XMStoreFloat4x4(&frameData.viewProj, viewProj);
    if (r->havePrevFrame)
    {
        frameData.prevViewProj = r->prevViewProj;
    }
    else
    {
        DirectX::XMStoreFloat4x4(
            &frameData.prevViewProj,
            viewProj); // Seed previous transforms with the current frame for zero initial motion.
    }
    // This slice shares the frame allocator's fence.
    const UINT64 frameCbOffset = (UINT64)r->frameIndex * ((UINT64)kCbStride * (UINT64)r->frameCbSlots);
    memcpy((char *)r->cbPtr + frameCbOffset + kCbStride * kFrameCbSlot, &frameData, sizeof(frameData));

    const UINT64 cbGpu = r->constantBuffer->GetGPUVirtualAddress() + frameCbOffset;
    const D3D12_GPU_DESCRIPTOR_HANDLE frameTable = r->dev.srvSlots.Gpu(r->frameTableBase);

    RenderContext &ctx = r->renderContext;
    ctx.ResetPublished();
    ctx.frameIndex = r->frameIndex;
    ctx.commandList = r->commandList.Get();
    ctx.cl = r->commandList.Get();
    ctx.scene = &scene;
    ctx.srvSlots = &r->dev.srvSlots;
    ctx.rtvSlots = &r->dev.rtvSlots;
    ctx.dsvSlots = &r->dev.dsvSlots;
    ctx.srvHeap = r->dev.srvHeap.Get();
    ctx.srvDynamic = r->srvDynamic.get();
    ctx.frameTable = frameTable;
    ctx.envIblTable = r->dev.srvSlots.Gpu(r->envIblSrvBase);
    ctx.envShIblCbGpu = r->envShIblCbGpu;
    ctx.cbGpu = cbGpu;
    ctx.gaussianCbSlot = r->gaussianCbSlot;
    ctx.cbPtr = (void *)((char *)r->cbPtr + frameCbOffset);
    ctx.backBuffer = &r->backBufferTex;
    ctx.depth = &r->rm.Get(r->hDepth);
    ctx.normalRT = &r->rm.Get(r->hNormalRT);
    ctx.albedo = &r->rm.Get(r->hAlbedo);
    ctx.mat = &r->rm.Get(r->hMat);
    ctx.envMap = &r->rm.Get(r->hEnvMap);
    ctx.sceneColorHDR = &r->rm.Get(r->hSceneColorHDR);
    ctx.sceneColorHDR2 = &r->rm.Get(r->hSceneColorHDR2);
    // Publish the output only after recording the splat. An empty cloud must never reuse stale color.
    ctx.gaussianOutput = nullptr;
    ctx.view = view;
    ctx.proj = proj;
    ctx.pixelJitter = jitter;
    ctx.previousPixelJitter = r->havePrevFrame ? r->previousPixelJitter : jitter;
    const auto frameStart = FrameClock::now();
    if (r->lastFrameStart != FrameClock::time_point{})
    {
        const float frameMs = float(Milliseconds(r->lastFrameStart, frameStart));
        // NRD's recommended 0.2 second EMA for adaptive accumulation.
        r->smoothedFrameMs += (frameMs - r->smoothedFrameMs) / (1.f + 200.f / r->smoothedFrameMs);
    }
    r->lastFrameStart = frameStart;
    const float historyFps = r->config.fixedCaptureHistory ? 60.f : (std::min)(121.f, 1000.f / r->smoothedFrameMs);
    ctx.adaptiveHistoryFrames = (std::max)(1u, uint32_t(.33f * historyFps + .5f));
    ctx.profiler = &r->profiler;

    // Runtime upload batches retain staging until their submission Fence completes.
    r->dev.CollectUploads(r->fence->GetCompletedValue());

    // Resolve object handles before recording passes. Dense indices only last for this frame.
    scene.BuildRenderHandles();

    // A changed scene or material table may still be in flight when the upload buffer is rewritten.
    {
        const UINT objCount = (UINT)scene.ObjectCount();
        const UINT matCount = (UINT)scene.materials.size();
        if (r->reflSceneDirty || scene.materialVersion != r->lastMaterialVersion ||
            objCount != r->reflLastObjectCount || matCount != r->reflLastMaterialCount)
        {
            // Ordinary deletions can retire the previous scene bindings with their geometry.
            if (!removing || !r->scenePreparation.TryReplaceTables(r->fence.Get(), r->fenceValue))
            {
                WaitGpuIdleBeforeSceneDataRebuild(*r);
                r->scenePreparation.Synchronize(GpuIdleToken(r->fence.Get(), r->fenceValue));
            }
            ctx.srvHeap = r->dev.srvHeap.Get();
            ctx.frameTable = r->dev.srvSlots.Gpu(r->frameTableBase);
            ctx.envIblTable = r->dev.srvSlots.Gpu(r->envIblSrvBase);
            r->reflLastObjectCount = objCount;
            r->reflLastMaterialCount = matCount;
            r->reflSceneDirty = false;
            r->lastMaterialVersion = scene.materialVersion;
        }
    }

    r->managedResources->BeginFrame(r->frameIndex, r->fence->GetCompletedValue(), r->fenceValue + 1);
    r->profiler.BeginFrame(ctx.cl, r->frameIndex); // Must precede the TLAS update.
    // Refresh instance transforms after animation. Unchanged geometry reuses its BLAS.
    ExecutePipeline(*r, ctx, overlay);

    // Resolve timestamps before closing the list and tag them with the upcoming submission fence.
    r->profiler.EndFrameAndResolve(ctx.cl, r->frameIndex, r->fenceValue + 1);
    if (ctx.replayBudgetJournal)
    {
        if (!ctx.replayBudgetSource)
            throw std::runtime_error("Replay did not execute the VRRT budget");
        CommandContext journal;
        journal.Reset(ctx.commandList, &r->dev.tracking);
        journal.CopyBufferRegion(ctx.replayBudgetJournal, ctx.replayBudgetOffset, ctx.replayBudgetSource,
                                 2 * sizeof(UINT), 2 * sizeof(UINT));
    }

    PollRendererValidation(*r);
    if (r->validationErrors)
        throw std::runtime_error("D3D12 validation rejected frame recording");
    r->Submit();
    r->dev.MarkUploadsSubmitted(r->fenceValue);

    // Save the exact submitted pose by object handle before the next scene update changes it.
    r->prevModelByHandle.clear();
    r->prevModelMats.resize(scene.ObjectCount());
    for (size_t i = 0; i < scene.ObjectCount(); ++i)
    {
        r->prevModelMats[i] = scene.ObjectAt(i).mesh.modelMat;
        r->prevModelByHandle[scene.HandleAt(i)] = scene.ObjectAt(i).mesh.modelMat;
    }
    DirectX::XMStoreFloat4x4(&r->prevViewProj, viewProj);
    r->previousPixelJitter = jitter;
    DirectX::XMStoreFloat4(&r->prevCameraPos, scene.cam.eye);
    r->havePrevFrame = true;
    // Render submissions remain asynchronous unless explicit Gaussian verification needs this frame.
    if (auto *gaussian = r->activePipeline->TryFind<GaussianPass>())
    {
        gaussian->MarkSortMetaSubmitted(r->fenceValue);
        if (r->config.verifyGaussian && gaussian->HasPendingCapture())
        {
            r->WaitIdle();
            gaussian->ReadbackAndVerify();
        }
    }

    r->frameIndex = (r->frameIndex + 1) % RendererState::kFrames;
}

void ExecutePipeline(RendererState &r, RenderContext &frame, PresentationOverlay *overlay)
{
    // Scene updates and imports are complete before instance transforms enter the TLAS.
    r.GetScene().UpdateWorldBounds();
    // Scene preparation is framework work, not a user-registered upload pass.
    CommandContext lightUpload;
    lightUpload.Reset(frame.commandList, &r.dev.tracking);
    r.scenePreparation.UploadLights(lightUpload);
    r.profiler.BeginPass(frame.cl, 9);
    if (r.scenePreparation.NeedsAccelerationStructures() &&
        !r.scenePreparation.accelerationStructures.UpdateTlasInstances(r.dxrCommandList.Get(), r.frameIndex,
                                                                       r.GetScene()))
        throw std::runtime_error("Scene acceleration structure update failed");
    r.profiler.EndPass(frame.cl, 9);
    auto &sceneReads = r.sceneReads;
    sceneReads.clear();
    r.GetScene().ForEachObject(
        [&](ObjectHandle, const MeshObject &object)
        {
            sceneReads.push_back({object.geometry->vb.Get(), D3D12_RESOURCE_STATE_GENERIC_READ, false});
            sceneReads.push_back({object.geometry->ib.Get(), D3D12_RESOURCE_STATE_GENERIC_READ, false});
            for (auto handle : object.textureUsers)
                if (r.rm.Alive(handle))
                    sceneReads.push_back(
                        {r.rm.Get(handle).res.Get(),
                         static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                         false});
        });
    r.dev.tracking.Use(frame.cl, sceneReads);
    auto &pipeline = *r.activePipeline;
    pipeline.Execute(frame);
    if (overlay)
    {
        const ResourceUse target{frame.backBuffer->res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, true};
        frame.UseNative({&target, 1});
        const auto rtv = r.dev.rtvSlots.Cpu(frame.backBuffer->rtv);
        frame.Native()->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        overlay->Draw(frame.Native());
        frame.FinishNative({&target, 1});
    }
    if (auto *capture = frame.sppCapture)
    {
        const auto &camera = *static_cast<const PerFrameData *>(frame.cbPtr);
        capture->viewProjection = camera.viewProj;
        capture->previousViewProjection = camera.prevViewProj;
        capture->inverseViewProjection = camera.invViewProj;
        capture->Texture(frame, "final", r.managedResources->ImportTexture(*frame.backBuffer));

        if (capture->audit)
        {
            capture->Texture(frame, "nrd-flags",
                             frame.nrdSignals.packedPath.Valid() ? frame.nrdSignals.packedPath
                                                                 : frame.nrdSignals.flags);
            capture->Texture(frame, "material", frame.gbuffer.material);
            capture->Texture(frame, "raster-base", frame.gbuffer.albedo);
            capture->Texture(frame, "raster-normals", frame.gbuffer.normal);
            capture->Texture(frame, "owner", frame.gbuffer.objectId);
            capture->Texture(frame, "nrd-diffuse", frame.nrd.filteredDiffuse);
            capture->Texture(frame, "nrd-specular", frame.nrd.filteredSpecular);
        }
    }
    auto *recorder = frame.recording;
    if (!r.config.capture.empty() && r.frameNumber + 1 == r.config.frames)
        recorder = &r.capture;
    if (recorder)
    {
        ResourceUse use{frame.backBuffer->res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, false};
        r.dev.tracking.Use(frame.cl, {&use, 1});
        recorder->Record(r.dev, frame.cl, frame.backBuffer->res.Get());
    }
    ResourceUse present{frame.backBuffer->res.Get(), D3D12_RESOURCE_STATE_PRESENT, false};
    r.dev.tracking.Use(frame.cl, {&present, 1});
    if (r.config.dumpPipeline)
    {
        auto dump = pipeline.Dump();
        if (dump != r.lastPipelineDump)
        {
            std::ofstream("build/current-pipeline.txt") << dump;
            r.lastPipelineDump = std::move(dump);
        }
    }
}
