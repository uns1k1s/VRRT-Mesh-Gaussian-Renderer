#pragma once
#include <optional>
#include <memory>
#include <windows.h>
#include "../../app/Window.h"
#include "../../app/AppConfig.h"
#include "PresentationOverlay.h"
struct RendererState;
class Pipeline;
struct Scene;
class Renderer
{
  public:
    Renderer();
    ~Renderer();
    void Initialize(HWND, Pipeline &, const AppConfig & = {});
    void Render(Pipeline &, PresentationOverlay *overlay = nullptr);
    void Resize(unsigned width, unsigned height);
    void Finish();
    ::Pipeline &Queue();

  private:
    friend struct RendererControlAccess;
    std::unique_ptr<RendererState> state_;
};

// Renderer implementation state; all storage has one owner.

#include <shellapi.h> // DragAcceptFiles / DragQueryFileW / DragFinish
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <DirectXMath.h>
#include <d3dx12.h>
#include <dxcapi.h>
#include <iostream>
#include <fstream>
#include <windowsx.h>
#include "../resources/Descriptors.h"
#include "../scene/Scene.h"
#include "../pipeline/Settings.h"
#include "../pipeline/ShaderData.h"
#include "../scene/environment/IblPrecompute.h"
#include "../scene/environment/EnvironmentSampling.h"
#include "../resources/Device.h"
#include "../resources/Texture.h"
#include "../resources/GpuResources.h"
#include "../pipeline/DisplayOutput.h"
#include "../gpu/GpuProfiler.h"
#include <vector>
#include <set>
#include <unordered_set>
#include <functional>
#include <chrono>
#include <string>

#include "../loaders/MeshLoader.h"
#include "../scene/ScenePreparation.h"
#include "../resources/GpuDeferredRelease.h"
#include "../raytracing/AccelerationStructureManager.h"

using Microsoft::WRL::ComPtr;
using namespace DirectX;

#include "../pipeline/Pipeline.h"
#include "../diagnostics/FrameCapture.h"
#include "../backend/d3d12/ShaderCompiler.h"

class Pipeline;
struct RendererState
{
    // The device, queue and descriptor allocator outlive every resource they back.
    ComPtr<ID3D12Device10> device;
    Device dev;
    std::unique_ptr<D3D12DescriptorHeapAdapter> srvDynamic;
    static constexpr UINT kFrames = 2;
    // Presentation can queue a buffer while the two GPU frame-resource slots rotate.
    static constexpr UINT kSwapChainBuffers = 3;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain;
    Microsoft::WRL::ComPtr<ID3D12Resource> backBuffer[kSwapChainBuffers];
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0, fenceCount[kFrames] = {};
    HANDLE fenceEvent = nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator[kFrames];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commandList;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> dxrCommandList;
    UINT frameIndex = 0; // GPU frame-resource slot, independent of the swapchain buffer index.
    void InitializeFrameLifecycle(Device &, IDXGIFactory2 *, HWND, UINT, UINT);
    void BeginFrame();
    void Submit();
    void SubmitInitializationUploads(Device &);
    void WaitIdle();

    explicit RendererState(Scene &);
    ~RendererState();
    D3D12ShaderCompiler shaders;
    FrameCapture capture;
    uint64_t frameNumber = 0;
    std::vector<double> cpuTimes;
    double sceneUpdateCpuMs = 0, frameWaitCpuMs = 0, submitCpuMs = 0, presentCpuMs = 0;
    std::chrono::steady_clock::time_point presentReturned{};
    std::chrono::steady_clock::time_point lastFrameStart{};
    float smoothedFrameMs = 1000.f / 60.f;
    DirectX::XMFLOAT2 previousPixelJitter{};
    HRESULT lastPresentResult = S_OK;
    bool measureCulling = false;
    size_t cpuHistoryCursor = 0;
    double queuePrepareCpuSum = 0, queueRecordCpuSum = 0, lightPrepareCpuSum = 0;
    double geometryMs = 0, traceMs = 0, denoiseMs = 0, composeMs = 0, tonemapMs = 0;
    double gpuFrameSum = 0;
    uint64_t gpuSamples = 0;
    AppConfig config;
    std::string lastPipelineDump;
    UINT64 validationErrors = 0, validationWarnings = 0;
    Scene *currentScene = nullptr;
    Scene &GetScene() const { return *currentScene; }
    RenderContext renderContext = {};
    std::vector<ResourceUse> sceneReads;
    Pipeline *activePipeline = nullptr;
    std::vector<std::function<void()>>
        idleCleanup; // Weak external integrations; valid even if a local Pass is gone.
    Passes *lastPasses = nullptr;
    uint64_t lastPassRevision = ~uint64_t(0);
    template <class T> T &GetPass() const
    {
        if (!activePipeline)
            throw std::runtime_error("No active Pipeline");
        return activePipeline->Find<T>();
    }
    bool finished = false;
    UINT64 lastJumpLogMs = 0;
    GpuResources rm;
    TexHandle hDepth, hNormalRT, hAlbedo, hMat, hEnvMap, hSceneColorHDR, hSceneColorHDR2;
    TexHandle hSkySunRows;
    XMFLOAT4 skySunRowsUV{}; // V interval and affine transform into the original sky radiance strip.
    ComPtr<ID3D12Resource> constantBuffer = nullptr;
    void *cbPtr = nullptr;
    UINT objectCapacity = 0;
    UINT frameCbSlots = 0, gaussianCbSlot = 0;
    UINT backBufferRtvBase = 0;

    // DXR shares the graphics command list.
    ScenePreparation scenePreparation;

    // Refresh GPU tables only when instance membership or material parameters change.
    UINT reflLastObjectCount = 0;
    UINT reflLastMaterialCount = 0;
    uint64_t lastMaterialVersion = 0;
    bool reflSceneDirty = true;

    UINT64 temporalSceneHash = 0;
    bool temporalResetPending = true;
    bool bunnyAnimPaused = false;
    DirectX::XMFLOAT4X4 frozenBunnyMat = {};
    // Capture after submission. By the start of the next frame, animation has already updated models.
    std::vector<DirectX::XMFLOAT4X4> prevModelMats; // Dense draw order for the current frame.
    std::unordered_map<ObjectHandle, DirectX::XMFLOAT4X4, ObjectHandleHash>
        prevModelByHandle; // Keyed by stable object handles.
    DirectX::XMFLOAT4X4 prevViewProj = {};
    DirectX::XMFLOAT4 prevCameraPos = {};
    bool havePrevFrame = false;
    bool anyObjectDynamic = false;
    bool cameraMoved = false;
    // Previous depth, world normal and roughness validate reprojection.
    bool cameraDepthReversed = false;
    TexHandle hPrevDepth, hObjectId;
    GpuTexture rasterMotion, rasterEmission;
    unsigned infoQueuePoll = 0;
    // xyz points toward the sun. w is the cosine of its angular radius.
    // Irradiance integrates radiance over the solar disk.
    DirectX::XMFLOAT4 envSunDirCosR = {};
    DirectX::XMFLOAT4 originalEnvSunDirCosR = {};
    DirectX::XMFLOAT4 envSunIrradiance = {};
    DirectX::XMFLOAT4 originalEnvSunIrradiance = {};
    DirectX::XMFLOAT3X3 skyToSource{};
    RtgiEnvironment::SamplingData rtgiEnvironment;
    uint64_t environmentVersion = 0, environmentScene = 0, environmentRequest = 0;
    std::string environmentPath;
    float environmentIntensity = 1.f;
    float environmentYaw = 0;
    bool environmentSunSplit = true;

    ComPtr<ID3D12RootSignature> rtSignature = nullptr;

    DisplayOutput displayOutput;

    // Retire before dropping the object's last reference. Collect only after fence completion.
    GpuDeferredReleaseQueue gpuDeferred;

    Texture backBufferTex;
    TexHandle hWhite1x1;               // White fallback for untextured reflection materials.
    TexHandle hIblPrefiltered;         // GGX environment (512x256, 8 mips, RGBA32F).
    TexHandle hIblBrdfLut;             // BRDF integration LUT (128x128, RG32F).
    UINT envIblSrvBase = 0;            // Adjacent SRVs for the prefiltered environment and LUT.
    ComPtr<ID3D12Resource> envShIblCb; // SH irradiance and IBL parameters in one 256-byte constant buffer.
    D3D12_GPU_VIRTUAL_ADDRESS envShIblCbGpu = 0;

    // One timestamp range per frame in flight avoids stalling for readback.
    GpuProfiler profiler;

    UINT width = 1280, height = 720;
    RenderSettings &Settings() { return activePipeline->Settings(); }
    const RenderSettings &Settings() const { return activePipeline->Settings(); }
    UINT frameTableBase = 0;

    ULONGLONG startTick;

    UINT srvStaticUsedAfterInit = 0; // Monotonic static usage after startup.
    UINT srvStaticPeak = 0;          // Growth here indicates a static allocation during rendering.
    GpuResources *managedResources = &rm;
};

void RenderFrame(RendererState *, Scene &, PresentationOverlay *overlay = nullptr);
int InitializeRenderer(RendererState &, Scene &, HWND);
void CollectRendererResources(RendererState &);
void PrintRendererDiagnostics(RendererState &);
bool RemoveSceneObject(RendererState &, Scene &, ObjectHandle);
void WaitGpuIdleBeforeSceneDataRebuild(RendererState &);

void ExecutePipeline(RendererState &, RenderContext &, PresentationOverlay *overlay = nullptr);

void PollRendererValidation(RendererState &);

void PrintPerformanceSummary(RendererState &);

void ResizeRenderer(RendererState &, UINT, UINT);

void UploadEnvironment(RendererState &);

void CreateFrameTargets(RendererState &);
void UploadFallbackTextures(RendererState &);

void EnsureObjectCapacity(RendererState &, UINT required);
