#pragma once
#include "Window.h"
#include "FrameLimiter.h"
#include "RenderPanel.h"
#include "AppConfig.h"
#include "Replay.h"
#include "Assets.h"
#include "../renderer/core/Renderer.h"
#include "../renderer/pipeline/Pipeline.h"
#include "../examples/DefaultKeyboardMouseHandler.h"
#include <chrono>
#include <filesystem>
#include <cstdio>
class RenderLoop
{
  public:
    RenderLoop(Window &window, Renderer &renderer, Pipeline &pipeline, DefaultKeyboardMouseHandler &keyboardMouse,
               const Assets &assets)
        : window_(window), pipeline_(pipeline), keyboardMouse_(keyboardMouse), renderer_(renderer), assets_(assets)
    {
    }
    int Run(const AppConfig &config = {}, Replay *replay = nullptr, RenderPanel *panel = nullptr)
    {
        SetConsoleOutputCP(CP_UTF8);
        try
        {
            auto &initialScene = pipeline_.Scene();
            assets_.Load(initialScene);
            if (replay)
                replay->InitializeCamera(initialScene);
            renderer_.Initialize(window_.Handle(), pipeline_, config);
            if (replay)
                replay->CheckWindow(window_.Handle(), RendererControlAccess::State(renderer_));
            auto &state = RendererControlAccess::State(renderer_);
            if (panel)
            {
                panel->Initialize(window_, state);
                if (replay && replay->showEditor)
                    panel->OpenEditor();
            }
            unsigned frames = 0;
            FrameLimiter limiter;
            auto previous = std::chrono::steady_clock::now();
            while (window_.Pump())
            {
                limiter.Wait(previous, state.config.fpsLimit);
                auto now = std::chrono::steady_clock::now();
                const float elapsed = std::chrono::duration<float>(now - previous).count();
                const float delta = (std::min)(.05f, elapsed);
                previous = now;
                const auto &interaction = window_.Interaction();
                if (interaction.resizeWidth && interaction.resizeHeight)
                {
                    if (replay &&
                        (interaction.resizeWidth != replay->width || interaction.resizeHeight != replay->height))
                        throw std::runtime_error("Window resized during Present replay");
                    renderer_.Resize(interaction.resizeWidth, interaction.resizeHeight);
                }
                const WindowInteractionState replayInput{};
                const auto &input = replay ? replayInput : interaction;
                for (const auto &path : input.droppedFiles)
                {
                    try
                    {
                        auto &scene = pipeline_.Scene();
                        const auto handle = scene.Load(path);
                        const auto &asset = scene.Model(handle).data;
                        if (asset.materialRef)
                        {
                            const auto &camera = scene.cam;
                            const auto viewToWorld = XMMatrixInverse(nullptr, camera.View());
                            const float radius = (std::max)(asset.model.raidus, .01f);
                            const auto focus =
                                camera.eye + viewToWorld.r[2] * (1.35f * radius / tanf(camera.fovY * .5f));
                            XMFLOAT4X4 pose;
                            XMStoreFloat4x4(
                                &pose, XMMatrixTranslationFromVector(focus - XMLoadFloat3(&asset.model.center)));
                            scene.SetTransform(handle, pose);
                        }
                    }
                    catch (const std::exception &e)
                    {
                        fprintf(stderr, "[Import] %s: %s\n", path.c_str(), e.what());
                    }
                }
                KeyboardMouseContext frame{renderer_, pipeline_.Scene(), pipeline_, input, delta};
                if (!replay)
                    keyboardMouse_.Update(frame);
                if (replay)
                    replay->Position(pipeline_.Scene().cam, frames);
                const bool drawPanel = panel && panel->Prepare(state, pipeline_, keyboardMouse_);
                if (&frame.scene != &pipeline_.Scene())
                {
                    try
                    {
                        assets_.Load(pipeline_.Scene());
                    }
                    catch (const std::exception &error)
                    {
                        std::fprintf(stderr, "[Scene] %s\n", error.what());
                        pipeline_.SetScene(frame.scene);
                    }
                }
                auto &advance = pipeline_.Scene().advanceInteractive;
                if (!replay && advance)
                    advance(delta);
                if (replay)
                    replay->PrepareBudgetJournal(frames, state);
                renderer_.Render(pipeline_, drawPanel ? panel : nullptr);
                if (replay)
                    replay->Record(frames, state, pipeline_.Scene().cam);
                window_.EndFrame();
                if (config.frames && ++frames >= config.frames)
                    break;
            }
            renderer_.Finish();
            if (replay)
                replay->Save(frames, window_.Handle(), state, pipeline_);
            return 0;
        }
        catch (const std::exception &error)
        {
            fprintf(stderr, "[fatal] %s\n", error.what());
            try
            {
                renderer_.Finish();
            }
            catch (...)
            {
            }
            return 1;
        }
    }

  private:
    Window &window_;
    Pipeline &pipeline_;
    DefaultKeyboardMouseHandler &keyboardMouse_;
    Renderer &renderer_;
    const Assets &assets_;
};
