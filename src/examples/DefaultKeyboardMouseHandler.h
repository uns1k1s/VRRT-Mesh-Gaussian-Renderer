#pragma once
#include "../app/Window.h"
#include "../renderer/core/Renderer.h"
#include "../renderer/denoising/NrdBridge.h"
struct KeyboardMouseContext
{
    Renderer &renderer;
    Scene &scene;
    Pipeline &pipeline;
    const WindowInteractionState &windowInteraction;
    float deltaSeconds = 0;
};
struct RendererControlAccess
{
    static RendererState &State(Renderer &renderer)
    {
        if (!renderer.state_)
            throw std::runtime_error("Renderer is not initialized");
        return *renderer.state_;
    }
};
class DefaultKeyboardMouseHandler
{
  public:
    explicit DefaultKeyboardMouseHandler(const std::vector<Scene *> &scenes) : scenes_(scenes) {}
    const std::vector<Scene *> &Scenes() const { return scenes_; }
    void NextScene(Pipeline &pipeline, int step = 1)
    {
        if (scenes_.empty())
            return;
        auto it = std::find(scenes_.begin(), scenes_.end(), &pipeline.Scene());
        const auto count = static_cast<int>(scenes_.size());
        size_t index = it == scenes_.end() ? 0 : (int(it - scenes_.begin()) + count + step) % count;
        pipeline.SetScene(*scenes_[index]);
    }
    void Update(KeyboardMouseContext &frame)
    {
        auto &r = RendererControlAccess::State(frame.renderer);
        UpdateBindings(r, frame.windowInteraction);
        auto &camera = frame.scene.cam;
        camera.yaw += frame.windowInteraction.mouseDx * mouseSensitivity;
        camera.pitch =
            std::clamp(camera.pitch + frame.windowInteraction.mouseDy * mouseSensitivity * (invertY ? 1.f : -1.f),
                       -1.55f, 1.55f);
        XMVECTOR forward = XMVectorSet(cosf(camera.pitch) * sinf(camera.yaw), sinf(camera.pitch),
                                       cosf(camera.pitch) * cosf(camera.yaw), 0);
        XMVECTOR right = XMVector3Normalize(XMVector3Cross(forward, XMVectorSet(0, 1, 0, 0)));
        XMVECTOR up = XMVectorSet(0, 1, 0, 0);
        const float distance = camera.moveSpeed * frame.deltaSeconds *
                               (frame.windowInteraction.keys[VK_SHIFT] ? sprintMultiplier : 1.f);
        if (frame.windowInteraction.keys['W'])
            camera.eye += forward * distance;
        if (frame.windowInteraction.keys['S'])
            camera.eye -= forward * distance;
        if (frame.windowInteraction.keys['D'])
            camera.eye -= right * distance;
        if (frame.windowInteraction.keys['A'])
            camera.eye += right * distance;
        if (frame.windowInteraction.keys[VK_SPACE])
            camera.eye += up * distance;
        if (frame.windowInteraction.keys[VK_CONTROL])
            camera.eye -= up * distance;
    }
    float mouseSensitivity = 0.003f;
    float sprintMultiplier = 3.f;
    bool invertY = false;

  private:
    const std::vector<Scene *> &scenes_;
    bool prevF6_ = false, prevF7_ = false, prevV_ = false;
    void UpdateBindings(RendererState &r, const WindowInteractionState &windowInteraction)
    {
        const bool f6 = windowInteraction.keys[VK_F6];
        if (f6 && !prevF6_)
        {
            auto &s = r.Settings();
            if (windowInteraction.keys[VK_SHIFT])
            {
                s.fastHistoryView = FastHistoryView::Off;
                s.nrdDebugView = NrdDebugView((uint32_t(s.nrdDebugView) + 1) % uint32_t(NrdDebugView::Count));
            }
            else if (NrdBridge::Compiled())
                s.nrdMode = NrdMode((uint32_t(s.nrdMode) + 1) % 3);
            else
                fprintf(stderr, "[NRD] unavailable: configure ENABLE_NRD=ON with the external SDK\n");
        }
        prevF6_ = f6;
        const bool vDown = windowInteraction.keys['V'];
        if (vDown && !prevV_)
        {
            r.temporalResetPending = true;
            r.temporalSceneHash = 0;
            ++r.Settings().nrdResetEpoch; // NRD and both radiance caches use this epoch.
            printf("[temporal] history reset (manual)\n");
            fflush(stdout);
        }
        prevV_ = vDown;
        const bool f7Down = windowInteraction.keys[VK_F7];
        if (f7Down && !prevF7_)
            NextScene(*r.activePipeline);
        prevF7_ = f7Down;
    }
};
