#pragma once
#include "../renderer/scene/Scene.h"

class SplatScene final : public Scene
{
  public:
    explicit SplatScene(const std::filesystem::path &ply)
        : Scene(SceneConfig{.name = "truck", .models = {ply.string()}, .build = Build})
    {
    }

  private:
    static void Build(Scene &scene)
    {
        if (!scene.Model(0).data.gaussian)
            throw std::runtime_error("Use --ply with a standard 3DGS point cloud");
        scene.environment.clear();
        scene.environmentSunSplit = false;
        scene.cam.eye = XMVectorSet(-3.65f, .13f, -1.81f, 1.f);
        scene.cam.yaw = 1.04f;
        scene.cam.pitch = -.20f;
        scene.cam.fovY = XMConvertToRadians(50.5f);
        scene.cam.farZ = 200.f;
        // Convert the dataset's down axis to camera up without changing SH coefficients.
        scene.RequestAdd(
            [](Scene &s, ScenePreparation &, ID3D12GraphicsCommandList *)
            {
                const float unit = 1.f / kDisplayGaussianScale;
                // Level the street in the Truck reconstruction after the Y flip.
                const auto up = XMVector3Normalize(XMVectorSet(.06488f, .98339f, -.16953f, 0));
                const auto axis = XMVector3Cross(up, XMVectorSet(0, 1, 0, 0));
                const auto level = XMMatrixRotationAxis(axis, acosf(XMVectorGetY(up)));
                s.TransformDisplayCloud(s.displayCloudParts.front().id, XMMatrixScaling(unit, -unit, unit) * level);
            });
    }
};
