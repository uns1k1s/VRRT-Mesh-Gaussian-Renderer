#include "app/SceneEditor.h"
#include "renderer/core/Renderer.h"
#include "renderer/pipeline/Pipeline.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <iostream>
#include <thread>
#include <utility>

namespace
{
void Check(bool value, const char *error)
{
    if (!value)
        throw std::runtime_error(error);
}

void Retire(Scene &scene)
{
    for (auto handle : std::exchange(scene.pendingRemoves, {}))
        Check(scene.RemoveObject(handle), "queued an invalid handle");
}

void Nodes()
{
    Scene scene;
    auto &model = *scene.models.emplace_back(std::make_shared<SceneModel>());
    model.path = "group.glb";
    for (int i = 0; i < 3; ++i)
    {
        MeshObject mesh;
        mesh.modelHandle = 0;
        mesh.sourceNode = i;
        mesh.sourceName = "same";
        mesh.animate = [](float, DirectX::XMFLOAT4X4 &) {};
        model.objects.push_back(scene.AddObject(std::move(mesh)));
    }
    EditorObjects objects;
    objects.Refresh(scene);
    Check(objects.List().size() == 4 && objects.List().back().id.root, "missing group");
    const auto target = model.objects[1];
    const auto &middle = objects.List()[1];
    Check(middle.name != objects.List()[0].name, "ambiguous duplicate name");
    EditorObjects::Remove(scene, middle);
    EditorObjects::Remove(scene, middle);
    Check(scene.pendingRemoves.size() == 1 && scene.pendingRemoves.front() == target, "node scope or dedup");
    Retire(scene);
    scene.Update(1.f);
    objects.Refresh(scene);
    Check(!scene.AliveObject(target) && model.objects.size() == 2, "stale node");
    const auto &group = objects.List().back();
    Check(group.id.root && group.childCount == 2, "group membership");
    EditorObjects::Remove(scene, group);
    Retire(scene);
    Check(scene.Empty() && model.removed && model.objects.empty(), "partial group removal");
    auto replacement = scene.AddObject({});
    Check(scene.AliveObject(replacement) && !scene.RequestRemoveObject(target), "reused stale handle");
}

void Clouds()
{
    Scene scene;
    auto &cloud = scene.gaussians.emplace_back();
    cloud.count = 1;
    cloud.pos.resize(1);
    cloud.shDC.resize(1);
    cloud.opacity.resize(1);
    cloud.cov3d.resize(9);
    cloud.shRest.resize(45);
    scene.TrackDisplayCloud(cloud, "sample.ply", 0);
    EditorObjects objects;
    objects.Refresh(scene);
    EditorObjects::Remove(scene, objects.List().front());
    ScenePreparation builder;
    scene.FlushPending(builder, nullptr);
    objects.Refresh(scene);
    Check(objects.List().empty() && scene.gaussians.empty(), "cloud survived removal");

    auto &model = *scene.models.emplace_back(std::make_shared<SceneModel>());
    model.data.materialRef = true;
    for (int i = 0; i < 2; ++i)
    {
        MeshObject proxy;
        proxy.modelHandle = 0;
        proxy.rayProxy = true;
        proxy.sourceNode = i;
        model.objects.push_back(scene.AddObject(std::move(proxy)));
    }
    objects.Refresh(scene);
    Check(objects.List().size() == 1, "split hybrid proxy");
    EditorObjects::Remove(scene, objects.List().front());
    Retire(scene);
    Check(scene.Empty() && model.removed && scene.materialCloudDirty, "partial hybrid removal");
}

void Import()
{
    // Minimal scratch asset. Exercise actual async parsing, including a late
    // completion after switching away and back to the same scene.
    Scene original, other;
    SceneImport importer;
    const auto path =
        std::filesystem::temp_directory_path() / ("FastVRRT-" + std::to_string(GetCurrentProcessId()) + ".obj");
    Check(!std::filesystem::exists(path), "existing scratch OBJ");
    const char data[] = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    std::ofstream(path, std::ios::binary) << data;
    auto finish = [&]
    {
        while (importer.Busy())
        {
            importer.Poll(original);
            std::this_thread::yield();
        }
    };
    importer.Import(original, path);
    bool busyRejected = false;
    try
    {
        importer.ImportInView(other, path);
    }
    catch (const std::runtime_error &)
    {
        busyRejected = true;
    }
    Check(busyRejected && importer.Busy(), "busy importer replaced its job");
    importer.Poll(other);
    finish();
    Check(original.models.empty() && other.models.empty(), "import survived scene switch");
    importer.ImportInView(original, path);
    importer.Cancel();
    finish();
    Check(original.models.empty(), "cancelled import added an object");
    original.cam.eye = XMVectorSet(2, 3, 4, 1);
    original.cam.yaw = original.cam.pitch = 0;
    original.cam.moveSpeed = 10;
    ScenePreparation builder;
    for (ModelHandle i = 0; i != 2; ++i)
    {
        if (i == 0)
            importer.Import(original, path);
        else
        {
            importer.ImportInView(original, path);
            original.cam.eye = XMVectorSet(8, 9, 10, 1);
        }
        finish();
        Check(original.models.size() == size_t(i) + 1 && !original.models[i]->removed, "reimport");
        const auto &mesh = original.Model(i).data.model.parts.front().mesh;
        const auto placement = XMLoadFloat4x4(&mesh.modelMat);
        if (!i)
            Check(XMMatrixIsIdentity(placement), "authored placement changed");
        else
            Check(XMVector3NearEqual(XMVector3TransformCoord(XMLoadFloat3(&mesh.center), placement),
                                     XMVectorSet(2, 3, 14, 1), XMVectorReplicate(.0001f)),
                  "placement did not use the submission camera");
        original.Remove(i);
        original.FlushPending(builder, nullptr);
        Check(original.Empty() && original.models[i]->removed, "late upload revived a deleted object");
    }
    Check(std::filesystem::file_size(path) == sizeof(data) - 1, "source file changed");
    std::filesystem::remove(path);
}

void LightRevisions()
{
    Scene scene;
    auto &lights = scene.Lights();
    auto &light = lights.Create();
    const auto version = lights.Version(), history = lights.HistoryVersion();
    const auto identity = light.Identity();
    auto d = light.GetDesc();
    d.position.x = 2;
    light.Animate(d);
    d.rotation = {0, 1, 0, 1};
    light.Animate(d);
    d.color.z = .5f;
    light.Animate(d);
    d.intensity = 7;
    light.Animate(d);
    light.Animate(d);
    Check(lights.Version() == version + 4 && lights.HistoryVersion() == history &&
              identity.id == light.Identity().id && light.Identity().generation == identity.generation + 4,
          "continuous motion invalidated history or repeated an unchanged sample");
    light.SetPosition({1, 2, 3});
    light.SetRotation({0, 0, 0, 1});
    light.SetColor({1, 1, 1});
    light.SetIntensity(3);
    light.SetDesc(light.GetDesc());
    Check(lights.Version() == version + 8 && lights.HistoryVersion() == history + 4, "discrete edit history");
    auto invalid = light.GetDesc();
    invalid.intensity = -1;
    bool rejected = false;
    try
    {
        light.Animate(invalid);
    }
    catch (const std::invalid_argument &)
    {
        rejected = true;
    }
    Check(rejected && lights.Version() == version + 8 && light.GetDesc().intensity == 3, "invalid light changed");
    auto &sun = scene.sunMotion;
    auto energy = sun.SunEnergyRevision(), sky = sun.Revision();
    sun.elevationDelta = -.3f;
    Check(sky != sun.Revision() && energy == sun.SunEnergyRevision(), "elevation revision");
    sky = sun.Revision();
    sun.skyScale = {.1f, .2f, .3f};
    Check(sky != sun.Revision() && energy == sun.SunEnergyRevision(), "sky revision");
    sky = sun.Revision();
    sun.sunScale = {.5f, .5f, 1.f};
    Check(sky != sun.Revision() && energy != sun.SunEnergyRevision(), "sun energy revision");
}

void Inspector()
{
    Scene scene;
    const auto target = scene.AddObject({});
    auto renderer = std::make_unique<RendererState>(scene);
    Pipeline pipeline;
    pipeline.SetScene(scene);
    SceneEditor editor;
    editor.open = true;
    ImGui::CreateContext();
    auto &io = ImGui::GetIO();
    io.DisplaySize = {1280, 900};
    io.IniFilename = nullptr;
    unsigned char *pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    auto frame = [&]
    {
        ImGui::NewFrame();
        editor.Frame(pipeline, *renderer, false, 1.f);
        ImGui::Render();
    };
    auto key = [&](ImGuiKey keyCode)
    {
        io.AddKeyEvent(keyCode, true);
        frame();
        io.AddKeyEvent(keyCode, false);
        frame();
    };
    frame();
    frame();
    auto *window = ImGui::FindWindowByName("###SceneEditor");
    Check(window && window->DC.ChildWindows.Size, "object list hidden");
    const auto tools = ImHashStr("EditorTools", 0, window->ID);
    auto *list = window->DC.ChildWindows.front();
    const auto start = list->DC.CursorStartPos;
    io.AddMousePosEvent(start.x + 20, start.y + 6);
    frame();
    io.AddMouseButtonEvent(0, true);
    frame();
    io.AddMouseButtonEvent(0, false);
    frame();
    ImGui::ActivateItemByID(ImHashStr("###Delete", 0, tools));
    frame();
    frame();
    Check(ImGui::GetCurrentContext()->OpenPopupStack.Size == 1, "button failed to request confirmation");
    key(ImGuiKey_Escape);
    Check(scene.pendingRemoves.empty() && ImGui::GetCurrentContext()->OpenPopupStack.empty(), "escape");
    ImGui::ActivateItemByID(ImHashStr("##filter", 0, tools));
    frame();
    frame();
    Check(io.WantTextInput, "filter not focused");
    key(ImGuiKey_Delete);
    Check(ImGui::GetCurrentContext()->OpenPopupStack.empty(), "text edit triggered deletion");
    key(ImGuiKey_Escape);
    ImGui::FocusWindow(window);
    key(ImGuiKey_Delete);
    auto *popup = ImGui::FindWindowByName("###ConfirmDelete");
    Check(popup && popup->Active, "Delete shortcut");
    ImGui::ActivateItemByID(ImHashStr("###Remove", 0, popup->ID));
    frame();
    frame();
    Check(scene.pendingRemoves.size() == 1 && scene.pendingRemoves.front() == target && scene.AliveObject(target),
          "confirm must enqueue exactly once");
    Retire(scene);
    frame();
    Check(scene.Empty(), "final mesh");
    ImGui::ActivateItemByID(ImHashStr("###Lights", 0, tools));
    frame();
    ImGui::ActivateItemByID(ImHashStr("###AddLight1", 0, tools));
    frame();
    Check(scene.Lights().Count() == 1, "add point light");
    ImGui::FocusWindow(window);
    key(ImGuiKey_Delete);
    Check(scene.Lights().Count() == 0 && scene.pendingRemoves.empty() &&
              ImGui::GetCurrentContext()->OpenPopupStack.empty(),
          "light delete routed to object");
    ImGui::DestroyContext();
}
}

int main()
{
    try
    {
        Nodes();
        Clouds();
        Import();
        LightRevisions();
        Inspector();
        std::cout << "Editor deletion checks passed\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
