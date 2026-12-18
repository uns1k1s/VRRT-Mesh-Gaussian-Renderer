#pragma once
#include "Scenes.h"
#include "BoxMesh.h"
#include <cmath>

class MovingPanelScene final : public Scene
{
  public:
    MovingPanelScene()
        : Scene(SceneConfig{.name = "moving-panel",
                            .models = {"assets/intel-sponza/NewSponza_Main_glTF_003.gltf"},
                            .build = [this](Scene &) { Build(); }})
    {
    }

    float roughness = .025f + .13f;
    float metallic = 1.f;
    bool replay = false;

    float BlockerZ() const { return last_.blocker.z; }

    // Only the position parameter reverses. The renderer and motion history advance normally.
    void ApplyRoundTrip(unsigned frame)
    {
        const unsigned leg = frame < 30    ? 0
                             : frame < 150 ? frame - 30
                             : frame < 180 ? 119
                             : frame < 300 ? 299 - frame
                                           : 0;
        ApplyFrame(leg);
    }

    void ApplyFrame(unsigned frame)
    {
        const auto next = Track(frame);
        SetCamera(next);
        if (last_.blocker.z != next.blocker.z && !models[panel_]->removed)
            Move(panel_, next.blocker, kPanelScale);
        last_ = next;
    }

  private:
    struct State
    {
        XMFLOAT3 eye{-5.5f, 1.55f, 0}, blocker{-1.85f, 1.1f, 0};
        float yaw = XM_PIDIV2, pitch = -.09f;
    };
    static constexpr XMFLOAT3 kPanelScale{.09f, 2.1f, 1.12f};
    State last_;
    ModelHandle panel_{};
    double frame_ = 0;

    State Track(unsigned tick, float subframe = 0.f) const
    {
        State s;
        const unsigned f = tick % 360;
        const float leg = (std::min)(float(f % 120) + subframe, 119.f);
        const float travel = f < 120   ? .5f - .5f * cosf(XM_PI * leg / 119.f)
                             : f < 240 ? .5f + .5f * cosf(XM_PI * leg / 119.f)
                                       : 0.f;
        if (replay)
        {
            s.eye = {-3.11681f, 1.64396f, -2.79359f};
            s.yaw = 1.03926f;
            s.pitch = -.11104f;
        }
        else
        {
            s.eye.z += 1.1f * travel;
            s.yaw += .21f * travel;
        }
        s.blocker.z = -1.6f + 2.8f * (replay && tick >= 119 ? 1.f : travel);
        return s;
    }

    void SetCamera(const State &s)
    {
        cam.eye = XMVectorSet(s.eye.x, s.eye.y, s.eye.z, 1);
        cam.useTarget = false;
        cam.yaw = s.yaw;
        cam.pitch = s.pitch;
    }

    void Advance(float dt)
    {
        frame_ = std::fmod(frame_ + 60.0 * dt, 360.0);
        const auto tick = static_cast<unsigned>(frame_);
        const auto next = Track(tick, static_cast<float>(frame_ - tick));
        // Add motion to the edited pose instead of replacing it.
        cam.eye += XMLoadFloat3(&next.eye) - XMLoadFloat3(&last_.eye);
        cam.yaw += next.yaw - last_.yaw;
        const float dz = next.blocker.z - last_.blocker.z;
        if (dz != 0.f && !models[panel_]->removed)
        {
            auto &parts = Model(panel_).data.model.parts;
            if (!parts.empty())
            {
                auto pose = parts.front().mesh.modelMat;
                pose._43 += dz;
                SetTransform(panel_, pose);
            }
        }
        last_ = next;
    }

    void Move(ModelHandle handle, XMFLOAT3 position, XMFLOAT3 scale)
    {
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, XMMatrixScaling(scale.x, scale.y, scale.z) *
                                XMMatrixTranslation(position.x, position.y, position.z));
        SetTransform(handle, m);
    }
    void Build()
    {
        environmentSunSplit = false;
        environmentIntensity = .14f;
        cam.fovY = XMConvertToRadians(55.f);
        cam.nearZ = .05f;
        cam.farZ = 100;
        GltfMaterial matte;
        matte.metallic = 0;
        matte.roughness = .72f;
        matte.baseColorFactor[0] = .35f;
        matte.baseColorFactor[1] = .48f;
        matte.baseColorFactor[2] = .65f;
        panel_ = AddMesh(MakeBoxMesh(), matte);

        LightDesc key;
        key.type = LightType::Point;
        key.range = 40;
        auto &light = Lights().Create(key);
        for (unsigned i = 0; i < 4; ++i)
        {
            GltfMaterial mirror;
            mirror.metallic = i == 1 ? metallic : 1.f;
            mirror.roughness = i == 1 ? roughness : .025f + i * .13f;
            const auto plate = AddMesh(MakeBoxMesh(), mirror);
            Move(plate, {.05f, 1.2f, -1.65f + i * 1.1f}, {.06f, 1.8f, 1.f});
            Model(plate).psrPlanarX = true;
        }
        last_ = Track(0);
        SetCamera(last_);
        Move(panel_, last_.blocker, kPanelScale);
        auto d = light.GetDesc();
        d.intensity = 45.f;
        d.position = {-3, 3.8f, -2};
        d.color = {1, .94f, .84f};
        light.SetDesc(d);
        if (!replay)
            advanceInteractive = [this](float dt) { Advance(dt); };
    }
};
