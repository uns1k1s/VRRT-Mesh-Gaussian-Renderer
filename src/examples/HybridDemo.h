#pragma once
#include "BoxMesh.h"
#include <cmath>

// The proxy and material splats share one model transform. The pivot is the
// contact height in model space, before scaling.
class HybridDemo final : public Scene
{
  public:
    explicit HybridDemo(std::string name)
        : Scene(SceneConfig{.name = std::move(name),
                            .models = {"assets/MaterialRefGS/angel.glb", "assets/MaterialRefGS/teapot.glb"},
                            .build = Build})
    {
    }

  private:
    static float StoneNoise(float x, float y)
    {
        auto hash = [](int i, int j)
        {
            unsigned n = unsigned(i) * 0x9e3779b9u + unsigned(j) * 0x85ebca6bu;
            n = (n ^ (n >> 16)) * 0x7feb352du;
            n = (n ^ (n >> 15)) * 0x846ca68bu;
            return float(n >> 8) / 16777216.f - .5f;
        };
        int i = int(floorf(x)), j = int(floorf(y));
        float u = x - i, v = y - j;
        u *= u * (3 - 2 * u);
        v *= v * (3 - 2 * v);
        return std::lerp(std::lerp(hash(i, j), hash(i + 1, j), u), std::lerp(hash(i, j + 1), hash(i + 1, j + 1), u),
                         v);
    }

    static void MarbleFloor(Scene &scene)
    {
        constexpr int size = 2048;
        auto image = std::make_shared<GltfImageData>();
        image->w = image->h = size;
        image->rgba.resize(size * size * 4);
        for (int i = 0; i < size * size; ++i)
        {
            float x = (i % size) * (18.f / size), y = (i / size) * (18.f / size);
            float warp = 0;
            for (float f = 1; f <= 64; f *= 2)
                warp += StoneNoise(x * f, y * f) / f;
            float vein = fabsf(sinf(3.2f * x + 1.8f * y + 2.1f * warp));
            float tone = 193 + 30 * warp - 35 * expf(-vein * 22) - 15 * expf(-vein * 4);
            auto *rgb = image->rgba.data() + i * 4;
            rgb[0] = uint8_t(tone + 4);
            rgb[1] = uint8_t(tone + 2);
            rgb[2] = uint8_t(tone);
            rgb[3] = 255;
        }
        GltfMaterial stone;
        stone.metallic = 0;
        stone.roughness = .54f;
        stone.basecolor.w = stone.basecolor.h = size;
        stone.basecolor.image = image;
        auto floor = scene.AddMesh(MakeBoxMesh(), stone);
        XMFLOAT4X4 pose;
        XMStoreFloat4x4(&pose, XMMatrixScaling(18, .16f, 18) * XMMatrixTranslation(0, -.08f, 0));
        scene.SetTransform(floor, pose);
    }

    static void Place(Scene &scene, ModelHandle id, float floor, float scale, float yaw, float x, float z)
    {
        if (!scene.Model(id).data.materialRef)
            throw std::runtime_error("Expected a material Gaussian asset with a ray proxy");
        XMFLOAT4X4 pose;
        XMStoreFloat4x4(&pose, XMMatrixTranslation(0, -floor, 0) * XMMatrixScaling(scale, scale, scale) *
                                   XMMatrixRotationY(yaw) * XMMatrixTranslation(x, 0, z));
        scene.SetTransform(id, pose);
    }

    static void Build(Scene &scene)
    {
        scene.environmentIntensity = .46f;
        scene.environmentYaw = 2.31f;
        scene.cam.fovY = XMConvertToRadians(35.f);
        scene.cam.nearZ = .025f;
        scene.cam.farZ = 90.f;
        scene.cam.moveSpeed = 1.4f;
        MarbleFloor(scene);
        constexpr float roughness[] = {.025f, .155f, .285f};
        for (int i = 0; i < 3; ++i)
            AddBlock(scene, {1.25f, 1.52f, 2.7f * (1 - i)}, {.1f, 3.04f, i == 1 ? 3.16f : 2.16f},
                     {.87f, .89f, .94f}, roughness[i], 1.f);

        if (scene.config.name == "hybrid-demo-b")
        {
            scene.cam.eye = XMVectorSet(-5.6f, 1.84f, -1.85f, 1.f);
            scene.cam.yaw = 1.245f;
            scene.cam.pitch = -.15f;
            Place(scene, 0, -.753f, 1.12f, 1.18f, -.20f, 1.36f);
            Place(scene, 1, -.489258f, .98f, 1.3f, -1.15f, -.98f);
            AddBlock(scene, {-.36f, .44f, -.07f}, {.88f, .88f, .88f}, {.88f, .155f, .047f}, .3f, 0);
        }
        else
        {
            scene.cam.eye = XMVectorSet(-5.62f, 1.73f, -.56f, 1.f);
            scene.cam.yaw = 1.47f;
            scene.cam.pitch = -.133f;
            Place(scene, 0, -.753f, 1.36f, 1.28f, -.97f, -.04f);
            Place(scene, 1, -.489258f, .74f, 1.2f, -.26f, -1.78f);
            AddBlock(scene, {-.42f, .405f, 1.92f}, {.81f, .81f, .81f}, {.94f, .19f, .05f}, .29f, 0);
        }
        LightDesc key;
        key.position = {-2.7f, 3.6f, 2.8f};
        key.color = {1.f, .78f, .56f};
        key.intensity = 21.f;
        scene.Lights().Create(key);
        LightDesc fill;
        fill.position = {.38f, 2.68f, -2.2f};
        fill.color = {.45f, .72f, 1.f};
        fill.intensity = 9.f;
        scene.Lights().Create(fill);
    }
};
