#pragma once
#include "../examples/BenchmarkCamera.h"
#include "../examples/MovingPanel.h"
#include "AppConfig.h"
#include "../renderer/passes/CachedPathTracingPass.h"
#include "../renderer/core/Renderer.h"
#include "../renderer/pipeline/Pipeline.h"
#include <array>
#include <filesystem>
#include <map>
#include <fstream>
#include <optional>
#include <string_view>

// Replays drive the same camera, animation and pipeline as the interactive application.
class Replay
{
  public:
    std::string scene, motion = "cycle";
    unsigned width{}, height{}, warmup = 256, count = 256;
    bool showPanel = false, showEditor = false, timingOnly = false, captureAll = false;
    std::filesystem::path output;
    MovingPanelScene *panel = nullptr;

    unsigned TimingStart() const { return 1 + warmup; }
    unsigned TotalPresents() const { return TimingStart() + count + RendererState::kFrames; }
    bool CapturesSpp() const { return !sppFrames_.empty(); }
    void PrepareBudgetJournal(unsigned submitted, RendererState &state);

    void InitializeCamera(Scene &s);

    void Position(Camera &camera, unsigned submitted) const;

    void CheckWindow(HWND window, const RendererState &state) const;

    void Record(unsigned submitted, const RendererState &r, const Camera &camera);

    void Save(unsigned submitted, HWND window, const RendererState &r, const Pipeline &pipeline) const;

  private:
    friend struct LaunchOptions;
    std::map<unsigned, VrrtSppFrame> sppFrames_;
    std::array<FrameCapture, RendererState::kFrames + 1> recording_;
    std::array<FrameCapture, RendererState::kFrames + 1> countViews_;
    std::ofstream rgba_, counts_;
    unsigned lightFrames_ = 0;
    Scene::SunMotion *sun_ = nullptr;
    Light *lantern_ = nullptr;
    float sunsetHeading_ = 0.f;
    float lanternTravel_ = 0.f;
    void AnimateSunset(float seconds) const;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> memoryAdapter_;
    static constexpr UINT kBudgetJournalWords = 2;
    Microsoft::WRL::ComPtr<ID3D12Resource> budgetJournal_;
    std::vector<std::array<uint64_t, 3>> residency_;
    using Pose = std::array<float, 5>;
    std::vector<Pose> cameraTrack_;

    static void SetTrackedPose(Camera &camera, const Pose &pose);

    void SelectFrames(std::string_view list);
    void ReadCameraTrack(const std::filesystem::path &path);
    struct Sample
    {
        int64_t previous{}, current{};
        uint64_t fence{};
        double wait{}, present{}, gpu{};
        std::array<double, 23> passes{};
        std::array<double, 7> gaussian{};
        XMFLOAT3 eye{};
        float yaw{}, pitch{}, sunYaw{};
        bool historyReset{};
        float panelZ{}, elevation{}, lanternIntensity{}, lanternX{};
        XMFLOAT3 sunScale{}, skyScale{};
    };
    Camera start_;
    int64_t lastReturn_{};
    std::vector<Sample> samples_;
};

struct LaunchOptions
{
    AppConfig app;
    bool fullscreen = false;
    bool profilingNoUi = false;
    bool opacity = true;
    unsigned width = 2560, height = 1440;
    float roughness = .025f + .13f;
    float metallic = 1.f;
    std::filesystem::path assetRoot, ply;
    std::optional<Replay> replay;
    std::string_view initialScene;
    RenderSettings settings = preset::DefaultRenderSettings();

    static LaunchOptions Parse(int argc, char **argv);
};
