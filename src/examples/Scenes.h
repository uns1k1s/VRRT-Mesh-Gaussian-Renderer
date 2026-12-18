#pragma once
#include "../renderer/scene/Scene.h"
#include <cfloat>
#include "BistroGeometry.h"

// Presets contain CPU content only; constructing these objects does not load files or create a GPU.
namespace preset
{
inline DirectX::XMFLOAT4 LightRotationFromAxes(DirectX::XMVECTOR x, DirectX::XMVECTOR y, DirectX::XMVECTOR z)
{
    const DirectX::XMMATRIX basis{DirectX::XMVector3Normalize(x), DirectX::XMVector3Normalize(y),
                                  DirectX::XMVector3Normalize(z), DirectX::XMVectorSet(0, 0, 0, 1)};
    DirectX::XMFLOAT4 result;
    DirectX::XMStoreFloat4(&result, DirectX::XMQuaternionNormalize(DirectX::XMQuaternionRotationMatrix(basis)));
    return result;
}

inline DirectX::XMFLOAT4 LightRotationFromForward(DirectX::XMVECTOR forward)
{
    const auto z = DirectX::XMVector3Normalize(-forward);
    const auto worldUp = DirectX::XMVectorSet(0, 1, 0, 0);
    const auto fallbackUp = DirectX::XMVectorSet(0, 0, 1, 0);
    const auto up =
        DirectX::XMVectorAbs(DirectX::XMVector3Dot(z, worldUp)).m128_f32[0] > .999f ? fallbackUp : worldUp;
    const auto x = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(up, z));
    return LightRotationFromAxes(x, DirectX::XMVector3Cross(z, x), z);
}

inline void SetBistroView(Scene &scene, const BistroBounds &world, const XMFLOAT3 &eye, const XMFLOAT3 &forward)
{
    const auto &mn = world.lo;
    const auto &mx = world.hi;
    scene.hasWorldBounds = true;
    scene.worldBoundsMin = mn;
    scene.worldBoundsMax = mx;
    const auto delta = XMVectorSubtract(XMLoadFloat3(&mx), XMLoadFloat3(&mn));
    scene.worldRadius = .5f * XMVectorGetX(XMVector3Length(delta));
    scene.areaTarget = {(mn.x + mx.x) * .5f, mn.y, (mn.z + mx.z) * .5f, 0};
    scene.cam.eye = XMVectorSet(eye.x, eye.y, -eye.z, 1);
    scene.cam.useTarget = false;
    const auto dir = XMVector3Normalize(XMVectorSet(forward.x, forward.y, -forward.z, 0));
    scene.cam.pitch = asinf(XMVectorGetY(dir));
    scene.cam.yaw = atan2f(XMVectorGetX(dir), XMVectorGetZ(dir));
    scene.cam.fovY = 33.9666136f * XM_PI / 180;
    scene.cam.nearZ = .05f;
    scene.environmentSunSplit = true;
}

inline void ConfigureExterior(Scene &scene)
{
    auto &model = scene.Model(0).data.model;
    BistroBatches batches;
    for (auto &part : model.parts)
        batches.AddExterior(part);
    SetBistroView(scene, batches.Finish(model), {14.6120712f, 4.2931479f, -41.8092818f},
                  {-.00509033065f, -.00111111021f, .01512792015f});
    scene.cam.farZ = 1000.f;
    scene.cam.moveSpeed = 6.f;
    scene.environment = "assets/Bistro_v5_2/exterior-native.hdr";
    // The mirrored native HDR uses +X at u=.5. Falcor centers its map on
    // -Z (RH), or +Z in this LH scene. Rotate the mirrored map a quarter turn.
    scene.environmentYaw = XM_PIDIV2;
    scene.environmentIntensity = 10.f;
    scene.acesInputScale = .6f; // Falcor's ACES input scale, independent of camera exposure.
    // No source point-light duplicates of the emissive fixtures are added.
    LightDesc sun;
    sun.type = LightType::Directional;
    sun.rotation = LightRotationFromForward(XMVectorSet(0, -.8763663f, .4816452f, 0));
    sun.color = {.734f, .5827655f, .376542f};
    sun.intensity = 150.f;
    sun.castShadows = true;
    scene.Lights().Create(sun);
    printf("[Bistro] %s: %zu parts; source camera; source directional + oriented HDR x10 + mesh emitters\n",
           scene.config.name.c_str(), model.parts.size());
}
struct BistroExteriorScene final : Scene
{
    BistroExteriorScene()
        : Scene(SceneConfig{.name = "bistro-exterior",
                            .models = {"assets/Bistro_v5_2/BistroExterior.gltf"},
                            .build = ConfigureExterior})
    {
    }
};
inline constexpr auto kBistroInterior = "assets/Bistro_v5_2/BistroInterior.gltf";
inline void ConfigureInterior(Scene &scene)
{
    auto &model = scene.Model(0).data.model;
    BistroBatches batches;
    for (auto &part : model.parts)
        batches.AddInterior(part);
    SetBistroView(scene, batches.Finish(model), {.05216281f, 1.44432861f, -1.42984406f},
                  {.00992681025f, -.0003731263f, -.00114857087f});
    scene.cam.farZ = 150.f;
    scene.cam.moveSpeed = 2.f;
    scene.environment = "assets/Bistro_v5_2/interior-black.hdr";
    printf("[Bistro] %s: %zu parts; source camera; mesh-emitter lighting (emission x1000), black environment\n",
           scene.config.name.c_str(), model.parts.size());
}
struct BistroInteriorScene final : Scene
{
    BistroInteriorScene()
        : Scene(SceneConfig{.name = "bistro-interior", .models = {kBistroInterior}, .build = ConfigureInterior})
    {
    }
};
inline constexpr auto kAngelAsset = "assets/MaterialRefGS/angel.glb";
inline void AimAtAngel(Scene &s)
{
    s.cam.eye = XMVectorSet(7.14f, 2.32f, .89f, 1);
    const auto dir = XMVector3Normalize(XMVectorSet(7.83f, 1.99f, 2.65f, 1) - s.cam.eye);
    s.cam.pitch = asinf(XMVectorGetY(dir));
    s.cam.yaw = atan2f(XMVectorGetX(dir), XMVectorGetZ(dir));
}
inline void AddBistroAngel(Scene &s)
{
    ConfigureInterior(s);
    auto angel = s.Load(kAngelAsset);
    XMFLOAT4X4 placement;
    XMStoreFloat4x4(&placement, XMMatrixScaling(.34f, .34f, .34f) * XMMatrixRotationY(.5f) *
                                    XMMatrixTranslation(7.68f, 1.975f, 2.80f));
    s.SetTransform(angel, placement);
    AimAtAngel(s);
}
struct BistroAngelScene final : Scene
{
    BistroAngelScene()
        : Scene(SceneConfig{.name = "bistro-angel", .models = {kBistroInterior}, .build = AddBistroAngel})
    {
    }
};
struct HybridGardenScene final : Scene
{
    HybridGardenScene()
        : Scene(SceneConfig{
              .name = "hybrid-garden", .models = {"assets/MaterialRefGS/gardenspheres.glb"}, .build = Build})
    {
    }

  private:
    static void Build(Scene &scene)
    {
        // Level the scanned paving. Scene's default HDR and environment settings apply here.
        const auto up = XMVector3Normalize(XMVectorSet(.008898f, -.649457f, .760347f, 0));
        const auto forward = XMVector3Normalize(XMVector3Cross(XMVectorSet(1, 0, 0, 0), up));
        const auto right = XMVector3Cross(up, forward);
        XMFLOAT4X4 transform;
        XMStoreFloat4x4(&transform, XMMatrixTranspose(XMMATRIX{right, up, forward, XMVectorSet(0, 0, 0, 1)}) *
                                        XMMatrixTranslation(.179f, 3.147f, .249f));
        scene.SetTransform(0, transform);

        struct Placement
        {
            const char *file;
            XMFLOAT3 localBase; // Visible base after the upright rotation.
            XMFLOAT3 paving;    // Contact point on the leveled scan.
            float scale, pitch, yaw;
        };
        constexpr Placement props[] = {
            {"car.glb", {.045f, -.232f, -.025f}, {-1.87f, -.009f, -1.23f}, .50f, XM_PIDIV2, -.90f},
            {"coffee.glb", {-.004f, -.309f, -.264f}, {-.92f, -.009f, -1.62f}, .41f, XM_PIDIV2, .20f},
            {"tbell.glb", {-.001f, -.512f, .001f}, {.05f, -.007f, -1.45f}, .49f, 0, 0},
            {"teapot.glb", {.001f, -.489258f, -.001f}, {1.02f, .002f, -1.67f}, .47f, 0, -.12f},
            {"cat.glb", {.001f, -.813f, -.002f}, {1.91f, -.010f, -1.22f}, .51f, 0, -.45f},

            {"ball.glb", {-.001f, -.989f, 0}, {-1.49f, .008f, -.18f}, .45f, 0, .30f},
            {"bell.glb", {.002f, -.699f, .001f}, {1.49f, -.002f, -.15f}, .59f, 0, -.12f},
            {"horse.glb", {0, -.792f, -.031f}, {-1.95f, -.018f, .75f}, .61f, 0, .98f},
            {"potion.glb", {0, -.687f, .001f}, {1.57f, -.006f, .69f}, .57f, 0, -.25f},

            {"toaster.glb", {.006f, -.613f, -.016f}, {-1.44f, -.018f, 1.61f}, .47f, XM_PIDIV2, .23f},
            {"angel.glb", {0, -.753f, -.001f}, {-.50f, -.008f, 1.30f}, .55f, 0, -.15f},
            {"luyu.glb", {0, -.736f, .013f}, {.44f, -.002f, 1.34f}, .53f, 0, .52f},
            {"helmet.glb", {.123f, -.854253f, 0}, {1.37f, -.012f, 1.61f}, .46f, XM_PIDIV2, 1.94f},
        };
        for (const auto &prop : props)
        {
            const auto path = std::string("assets/MaterialRefGS/") + prop.file;
            if (!std::filesystem::is_regular_file(path))
                throw std::runtime_error("Missing " + path + ". Run python tools/assets.py --garden");
            const auto handle = scene.Load(path);
            if (!scene.Model(handle).data.materialRef)
                throw std::runtime_error("Missing material Gaussian payload in " + path);
            XMStoreFloat4x4(&transform, XMMatrixRotationX(prop.pitch) *
                                            XMMatrixTranslationFromVector(-XMLoadFloat3(&prop.localBase)) *
                                            XMMatrixScaling(prop.scale, prop.scale, prop.scale) *
                                            XMMatrixRotationY(prop.yaw) *
                                            XMMatrixTranslationFromVector(XMLoadFloat3(&prop.paving)));
            scene.SetTransform(handle, transform);
        }

        scene.cam.eye = XMVectorSet(.08f, 4.08f, -4.72f, 1);
        const auto direction = XMVector3Normalize(XMVectorSet(-.04f, .27f, -.02f, 1) - scene.cam.eye);
        scene.cam.pitch = asinf(XMVectorGetY(direction));
        scene.cam.yaw = atan2f(XMVectorGetX(direction), XMVectorGetZ(direction));
        scene.cam.fovY = XMConvertToRadians(44.f);
        scene.cam.nearZ = .025f;
        scene.cam.farZ = 50.f;
        scene.cam.moveSpeed = 1.5f;
    }
};
} // namespace preset
