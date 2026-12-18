#pragma once
#include "Registration.h"
#include "RenderLoop.h"
#include <imm.h>

// Declared before scene and pass owners, so their resources retire before the device.
struct GraphicsSession
{
    std::optional<Window> window;
    Renderer renderer;
};

class Application final : public Registration
{
  public:
    Application(GraphicsSession &graphics, LaunchOptions options)
        : graphics_(graphics), options_(std::move(options))
    {
    }

    using Registration::RegisterScene;
    void RegisterScene(MovingPanelScene &panel)
    {
        Registration::RegisterScene(panel);
        panel.roughness = options_.roughness;
        panel.metallic = options_.metallic;
        if (options_.replay && options_.replay->scene == panel.config.name)
        {
            panel.replay = true;
            options_.replay->panel = &panel;
        }
    }

    int Run()
    try
    {
        auto *replay = options_.replay ? &*options_.replay : nullptr;
        auto &pipeline = SelectScene(replay ? std::string_view(replay->scene) : options_.initialScene);
        const Assets assets(options_.assetRoot);
        if (!replay && options_.initialScene.empty())
        {
            try
            {
                assets.Load(pipeline.Scene());
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[Scene] %s. Opening the mesh demo. Run python tools/assets.py.\n",
                             error.what());
                SelectScene("demo");
            }
        }
        auto &settings = pipeline.Settings();
        settings = options_.settings;
        settings.vrrtOpacityMicromaps = opacity::configureViewerMip2() && options_.opacity;
        fastvrrt::writeReceipt = replay != nullptr;
        if (options_.profilingNoUi)
            ImmDisableIME(GetCurrentThreadId());
        SetProcessDPIAware();
        auto &window = graphics_.window.emplace(options_.width, options_.height);
        window.Show();
        window.SetClientSize(options_.width, options_.height);
        window.RequestFullscreen(options_.fullscreen);
        window.ApplyFullscreen();
        if (replay)
            window.LockSize();
        const bool showPanel = !options_.profilingNoUi && (!replay || replay->showPanel);
        std::printf("[Viewer] scene=%s pipeline=FastVRRT vsync=%s ui=%s\n", pipeline.Scene().config.name.c_str(),
                    options_.app.vsync ? "on" : "off", showPanel ? "on" : "off");
        std::printf("[VRRT] Interobject bounce=%s (startup) targetSpp=%.3f maxSpp=%d seed=%u\n",
                    settings.vrrtInterobjectBounce == VrrtInterobjectBounce::Off ? "off" : "on",
                    settings.vrrtTargetSpp, settings.vrrtMaxSpp, settings.rtgiSeed);

        std::optional<RenderPanel> panel;
        if (showPanel)
            panel.emplace();
        DefaultKeyboardMouseHandler input(Scenes());
        RenderLoop loop(window, graphics_.renderer, pipeline, input, assets);
        return loop.Run(options_.app, replay, panel ? &*panel : nullptr);
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[fatal] %s\n", error.what());
        return 1;
    }

  private:
    GraphicsSession &graphics_;
    LaunchOptions options_;
};
