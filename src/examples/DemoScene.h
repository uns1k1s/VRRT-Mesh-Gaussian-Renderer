#pragma once
#include "BoxMesh.h"

class DemoScene final : public Scene
{
  public:
    DemoScene() : Scene(SceneConfig{.name = "demo", .build = [this](Scene &) { Build(); }}) {}

  private:
    void Build()
    {
        environment.clear();
        environmentSunSplit = false;
        cam.eye = XMVectorSet(-5.8f, 2.1f, -1.25f, 1.f);
        cam.yaw = 1.36f;
        cam.pitch = -.16f;
        cam.useTarget = false;
        cam.nearZ = .05f;
        cam.farZ = 100;
        AddBlock(*this, {0, -.1f, 0}, {12, .2f, 12}, {.55f, .55f, .55f}, .6f, 0);
        AddBlock(*this, {-1, .5f, 1.4f}, {1, 1, 1}, {.85f, .22f, .07f}, .4f, 0);
        AddBlock(*this, {-1.5f, .31f, -.75f}, {.62f, .62f, .62f}, {.05f, .42f, .62f}, .36f, 0);
        for (int i = 0; i < 3; ++i)
            AddBlock(*this, {.8f, 1.3f, 1.72f * (i - 1)}, {.16f, 2.6f, 1.6f}, {.92f, .9f, .84f}, .025f + .13f * i,
                     1);
        LightDesc light;
        light.type = LightType::Point;
        light.position = {-2.7f, 4, -2};
        light.range = 30;
        light.color = {1, .94f, .84f};
        light.intensity = 36;
        Lights().Create(light);
    }
};
