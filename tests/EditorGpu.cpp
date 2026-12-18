#include "app/RenderPanel.h"
#include "app/SceneEditorObjects.h"
#include "examples/DefaultKeyboardMouseHandler.h"
#include "examples/DemoScene.h"
#include "examples/FastVrrtGraph.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <filesystem>
#include <iostream>

namespace
{
void Check(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

void Report(RendererState &r)
{
    auto &as = r.scenePreparation.accelerationStructures;
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter3> gpu;
    CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    CHECK_HR(factory->EnumAdapterByLuid(r.device->GetAdapterLuid(), IID_PPV_ARGS(&gpu)));
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    CHECK_HR(gpu->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory));
    printf("[Editor] objects=%zu instances=%u BLAS=%u textures=%zu retiring=%zu resident=%llu KiB\n",
           r.GetScene().ObjectCount(), as.InstanceCount(), as.BlasCount(), r.rm.TextureCount(),
           r.gpuDeferred.PendingCount(), memory.CurrentUsage / 1024);
    Check(r.GetScene().ObjectCount() == as.InstanceCount(), "stale TLAS");
}

LoadedModel Cloud(float x)
{
    LoadedModel asset;
    asset.gaussian = true;
    auto &cloud = asset.gaussians;
    cloud.count = 1;
    cloud.pos.push_back({x, .5f, 0, 1});
    cloud.cov3d = {.01f, 0, 0, 0, .01f, 0, 0, 0, .01f};
    cloud.shDC.push_back({1, 0, 0, 0});
    cloud.shRest.resize(45);
    cloud.opacity.push_back(.8f);
    return asset;
}

// Inject only into this test's ImGui context, after the Win32 backend samples the desktop cursor.
struct EditorPointer
{
    ImGuiContext *context = ImGui::GetCurrentContext();
    ImGuiID hook{};
    ImVec2 pos{};
    bool down{};

    EditorPointer()
    {
        ImGuiContextHook input;
        input.Type = ImGuiContextHookType_NewFramePre;
        input.UserData = this;
        input.Callback = [](ImGuiContext *ctx, ImGuiContextHook *event)
        {
            const auto &pointer = *static_cast<const EditorPointer *>(event->UserData);
            auto &io = ctx->IO;
            io.ClearEventsQueue();
            io.AddMousePosEvent(pointer.pos.x, pointer.pos.y);
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, pointer.down);
        };
        hook = ImGui::AddContextHook(context, &input);
    }
    ~EditorPointer() { ImGui::RemoveContextHook(context, hook); }
};

void PointLightDrag(RendererState &r, ImGuiWindow *editor, const auto &frame, const auto &capture)
{
    auto &lights = r.GetScene().Lights();
    Light *point = nullptr;
    lights.ForEach(
        [&](Light &light)
        {
            if (light.GetDesc().type == LightType::Point)
                point = &light;
        });
    Check(lights.Count() == 1 && point, "expected demo point light");
    const auto tools = ImHashStr("EditorTools", 0, editor->ID);
    ImGui::ActivateItemByID(ImHashStr("###Lights", 0, tools));
    frame();
    frame();
    Check(!editor->DC.ChildWindows.empty(), "light list hidden");
    const auto lightId = "###Light" + std::to_string(point->Identity().id);
    ImGui::ActivateItemByID(ImHashStr(lightId.c_str(), 0, editor->DC.ChildWindows.front()->ID));
    frame();
    frame();

    const auto &ctx = r.renderContext;
    const auto &prepared = r.scenePreparation;
    const auto lighting = ctx.rtgi.lightingRevision;
    const auto history = prepared.LightFrameHistoryRevision();
    const auto baseline = point->GetDesc();
    const auto first = r.frameNumber;
    Check(ctx.rtgi.perSurfaceLightingChanges, "demo lacks per-surface light history");
    EditorPointer pointer;
    auto press = [&](ImGuiID item)
    {
        // Let the real control publish its DPI-scaled hit rectangle.
        ImGui::ActivateItemByID(item);
        frame();
        Check(pointer.context->NavId == item, "F2 light control not found");
        pointer.pos = ImGui::WindowRectRelToAbs(editor, editor->NavRectRel[ImGuiNavLayer_Main]).GetCenter();
        ImGui::ClearActiveID();
        frame();
        pointer.down = true;
        frame();
        Check(pointer.context->ActiveId == item && pointer.context->ActiveIdSource == ImGuiInputSource_Mouse,
              "F2 mouse press missed the drag control");
    };
    auto step = [&](const char *phase, float dx)
    {
        const auto previous = prepared.LightFrameRevision();
        pointer.pos.x += dx;
        frame();
        const auto d = point->GetDesc();
        const auto &gpu = prepared.LightFrame().lights.at(0);
        printf("[F2] frame=%llu phase=%s x=%.3f intensity=%.3f sample=%llu history=%llu lighting=%llu "
               "signalsReset=%u nrdReset=%u\n",
               (unsigned long long)(r.frameNumber - first), phase, d.position.x, d.intensity,
               (unsigned long long)prepared.LightFrameRevision(), (unsigned long long)history,
               (unsigned long long)ctx.rtgi.lightingRevision, unsigned(ctx.nrdSignals.reset),
               unsigned(ctx.nrd.reset));
        Check(gpu.position.x == d.position.x && gpu.intensity == d.intensity &&
                  prepared.LightFrame().sourceVersion == lights.Version(),
              "stale GPU light frame");
        Check(prepared.LightFrameRevision() == previous + (dx != 0), "wrong sampling revision during F2 drag");
        Check(prepared.LightFrameHistoryRevision() == history && ctx.rtgi.lightingRevision == lighting &&
                  ctx.nrd.available && !ctx.nrdSignals.reset && !ctx.nrd.reset,
              "continuous F2 motion reset temporal history");
    };
    const int x = 0;
    const auto position = ImHashStr("###Position", 0, tools);
    press(ImHashStr("", 0, ImHashData(&x, sizeof(x), position)));
    capture("f2-start");
    for (int i = 0; i < 12; ++i)
        step("move", 12);
    const auto stop = point->GetDesc().position.x;
    Check(stop > baseline.position.x + 1, "point light did not move");
    capture("f2-stop");
    for (int i = 0; i < 8; ++i)
        step("stop", 0);
    Check(point->GetDesc().position.x == stop, "light drifted after abrupt stop");
    capture("f2-hold");
    for (int i = 0; i < 24; ++i)
        step("reverse", -12);
    pointer.down = false;
    step("release", 0);
    Check(point->GetDesc().position.x < baseline.position.x - 1, "point light did not reverse");
    capture("f2-reverse");
    press(ImHashStr("###Intensity", 0, tools));
    for (int i = 0; i < 10; ++i)
        step("dim", -22);
    pointer.down = false;
    step("release", 0);
    Check(point->GetDesc().intensity < baseline.intensity * .5f, "F2 intensity did not change");
    capture("f2-dim");
    for (int i = 0; i < 40; ++i)
        step("settle", 0);
    capture("f2-settled");

    point->SetDesc(baseline);
    frame();
    Check(prepared.LightFrameHistoryRevision() == history + 1 && ctx.rtgi.lightingRevision != lighting &&
              ctx.nrdSignals.reset && ctx.nrd.reset,
          "discrete light edit did not reset history");
    frame();
    Check(!ctx.nrdSignals.reset && !ctx.nrd.reset, "discrete light reset repeated");
    ImGui::ActivateItemByID(ImHashStr("###Objects", 0, tools));
    frame();
    frame();
}

void SharedGeometry(RendererState &r, const auto &frame)
{
    auto &scene = r.GetScene();
    auto &as = r.scenePreparation.accelerationStructures;
    const auto before = as.BlasCount();
    auto image = std::make_shared<GltfImageData>();
    image->w = image->h = 1;
    image->rgba = {103, 139, 197, 255};
    GltfMaterial material;
    material.basecolor.w = material.basecolor.h = 1;
    material.basecolor.image = image;
    auto model = scene.AddMesh(MakeBoxMesh(), material);
    frame();
    const auto original = scene.Model(model).objects.at(0);
    const auto *mesh = scene.TryGetObject(original);
    Check(mesh && mesh->geometry && as.BlasCount() == before + 1, "new box BLAS");
    const auto texture = scene.materials.at(mesh->materialIndex).basecolor;
    Check(r.rm.TextureUseCount(texture) == 1, "new box texture");
    auto instance = r.scenePreparation.CreateSharedInstance(*mesh, mesh->materialIndex);
    instance.mesh.modelMat._41 += 2.f;
    const auto shared = scene.AddObject(std::move(instance));
    frame();
    Check(r.rm.TextureUseCount(texture) == 2 && as.BlasCount() == before + 1 &&
              as.BlasIndexForObject(scene.DenseIndexOf(shared)) ==
                  as.BlasIndexForObject(scene.DenseIndexOf(original)),
          "shared box duplicated its geometry or lost its texture");

    Check(RemoveSceneObject(r, scene, original), "first shared removal");
    Check(r.rm.TextureUseCount(texture) == 1 && as.BlasCount() == before + 1 && scene.AliveObject(shared) &&
              !scene.TryGetObject(shared)->mesh.vertices.empty(),
          "first removal lost shared assets or picking data");
    frame();
    const auto fence = r.fenceValue;
    Check(fence > 0 && RemoveSceneObject(r, scene, shared), "last shared removal");
    Check(!r.rm.Alive(texture) && as.BlasCount() == before, "last removal kept live assets");
    const auto earlier = (std::min)(fence - 1, r.fence->GetCompletedValue());
    r.rm.SweepTextureReleases(earlier);
    r.gpuDeferred.Collect(earlier);
    as.CollectRetiredBlas(earlier);
    Check(r.rm.PendingTextureRetireCount() == 1 && r.gpuDeferred.PendingCount() == 1 &&
              as.PendingRetiredBlas() == 1,
          "premature release before the submit fence");
    r.WaitIdle();
    CollectRendererResources(r);
    Check(!r.rm.PendingTextureRetireCount() && r.gpuDeferred.Empty() && !as.PendingRetiredBlas(),
          "shared assets survived their completed fence");
    frame();
    Report(r);
}

void BeginTextLog(ImGuiContext *, ImGuiContextHook *)
{
    ImGui::LogToBuffer(0);
}

void EndTextLog(ImGuiContext *context, ImGuiContextHook *hook)
{
    *static_cast<std::string *>(hook->UserData) = context->LogBuffer.c_str();
    ImGui::LogFinish();
}

void PostShortcut(HWND window, UINT key)
{
    // Include an auto-repeat while the key is down. The panel must toggle only once.
    const LPARAM press = 1 | (LPARAM(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16);
    const LPARAM repeat = press | (LPARAM(1) << 30);
    Check(PostMessageW(window, WM_KEYDOWN, key, press) && PostMessageW(window, WM_KEYDOWN, key, repeat) &&
              PostMessageW(window, WM_KEYUP, key, repeat | (LPARAM(1) << 31)),
          "cannot queue editor shortcut");
}

void Run(unsigned width, unsigned height)
{
    Window window(width, height);
    const unsigned oversizedWidth = GetSystemMetrics(SM_CXSCREEN) + 32;
    const unsigned oversizedHeight = GetSystemMetrics(SM_CYSCREEN) + 32;
    window.SetClientSize(oversizedWidth, oversizedHeight);
    Check(!IsWindowVisible(window.Handle()), "oversized client became visible");
    printf("[Editor] hidden client %ux%u exceeds monitor size\n", oversizedWidth, oversizedHeight);
    window.SetClientSize(width, height);
    Check(!IsWindowVisible(window.Handle()), "client resize showed a hidden window");
    window.Show();
    window.SetClientSize(width, height);
    Check(IsWindowVisible(window.Handle()) && !IsIconic(window.Handle()), "first show did not restore window");
    window.RequestFullscreen(true);
    window.ApplyFullscreen();
    Check(window.Fullscreen(), "enter fullscreen");
    window.RequestFullscreen(false);
    window.ApplyFullscreen();
    RECT client{};
    Check(!window.Fullscreen() && GetClientRect(window.Handle(), &client) && client.right == LONG(width) &&
              client.bottom == LONG(height),
          "fullscreen round trip changed the client size");
    Renderer renderer;
    DemoScene scene;
    std::vector<Scene *> presets{&scene};
    DefaultKeyboardMouseHandler input(presets);
    SkyPass sky;
    GeometryPass geometry;
    GaussianPass gaussian;
    CachedPathTracingPass trace;
    NrdSignalPass signals{trace.Lighting()};
    NrdDenoiserPass nrd;
    CachedLightingComposePass compose{trace};
    GlassTransportPass glass{trace};
    GaussianCompositePass composite;
    FastTaaPass taa;
    DebugOverlayPass debugViews;
    DiagnosticViewPass inspect{trace};

    FastVrrtPipeline fastVrrt;
    fastVrrt.AddPass(sky);
    fastVrrt.AddPass(geometry);
    fastVrrt.AddPass(gaussian);
    fastVrrt.AddPass(trace);
    fastVrrt.AddPass(signals);
    fastVrrt.AddPass(nrd);
    fastVrrt.AddPass(compose);
    fastVrrt.AddPass(glass);
    fastVrrt.AddPass(composite);
    fastVrrt.AddPass(taa);
    fastVrrt.AddPass(debugViews);
    fastVrrt.AddPass(inspect);

    fastVrrt.SetScene(scene);
    fastVrrt.Settings() = preset::DefaultRenderSettings();
    renderer.Initialize(window.Handle(), fastVrrt, {.vsync = false, .deterministic = true});
    auto &r = RendererControlAccess::State(renderer);
    std::optional<RenderPanel> panel;
    auto frame = [&]
    {
        Check(window.Pump(), "window closed");
        Check(panel->Prepare(r, fastVrrt, input), "panel hidden");
        renderer.Render(fastVrrt, &*panel);
        window.EndFrame();
    };
    auto capture = [&](const char *name)
    {
        r.config.capture = std::string(name) + "-" + std::to_string(width) + ".png";
        r.config.frames = static_cast<unsigned>(r.frameNumber + 1);
        frame();
        r.WaitIdle();
        Check(r.capture.Pending(), "missing screenshot");
        r.capture.Save(r.config.capture);
        r.config.capture.clear();
    };
    auto initializePanel = [&]
    {
        panel.emplace().Initialize(window, r);
        if (width == 2560)
        {
            auto &style = ImGui::GetStyle();
            style.ScaleAllSizes(1.5f / style.FontScaleMain);
            style.FontScaleMain = 1.5f;
        }
    };
    auto openMenu = [&](ImGuiID id)
    {
        ImGui::ActivateItemByID(id);
        frame();
        frame();
        const auto &popups = ImGui::GetCurrentContext()->OpenPopupStack;
        Check(popups.Size == 1 && popups.back().Window, "missing panel menu");
        return popups.back().Window->ID;
    };
    auto language = [&](const char *value)
    {
        auto *mainPanel = ImGui::FindWindowByName("###MainPanel");
        const auto popup = openMenu(ImHashStr("###Language", 0, mainPanel->ID));
        ImGui::ActivateItemByID(ImHashStr(value, 0, popup));
        frame();
        frame();
    };
    auto reflections = [&](VrrtPsr mode, const char *label)
    {
        const auto *mainPanel = ImGui::FindWindowByName("###MainPanel");
        const auto row = ImHashStr("Reflections", 0, mainPanel->ID);
        const auto popup = openMenu(ImHashStr("##choose", 0, row));
        const auto &settings = fastVrrt.Settings();
        const auto &ctx = r.renderContext;
        const auto epoch = settings.nrdResetEpoch;
        const auto lighting = ctx.rtgi.lightingRevision;
        Check(ctx.nrd.available && !ctx.nrd.reset && !ctx.nrdSignals.reset,
              "history was not stable before switching");
        const int index = int(mode);
        ImGui::ActivateItemByID(ImHashStr(label, 0, ImHashData(&index, sizeof(index), popup)));
        frame();
        printf("[Editor] mode=%s active=%u faces=%zu epoch=%u->%u signalsReset=%u nrdReset=%u\n", label,
               unsigned(ctx.vrrtPsrActive), ctx.mirrorFaces.size(), epoch, settings.nrdResetEpoch,
               unsigned(ctx.nrdSignals.reset), unsigned(ctx.nrd.reset));
        Check(settings.vrrtPsr == mode, "reflection selection failed");
        Check(ctx.vrrtPsrActive == (mode == VrrtPsr::Approx) &&
                  ctx.mirrorFaces.size() == (mode == VrrtPsr::Approx ? 1u : 0u),
              "incorrect demo reflection routing");
        Check(settings.nrdResetEpoch == epoch + 1 && ctx.rtgi.lightingRevision != lighting, "stale lighting epoch");
        Check(ctx.nrd.available && ctx.nrdSignals.motion.Valid() && ctx.nrdSignals.reset && ctx.nrd.reset,
              "missing reflection history reset");
        const auto nextLighting = ctx.rtgi.lightingRevision;
        frame();
        Check(settings.nrdResetEpoch == epoch + 1 && ctx.rtgi.lightingRevision == nextLighting &&
                  ctx.nrd.available && !ctx.nrdSignals.reset && !ctx.nrd.reset,
              "repeated reflection history reset");
        printf("[Editor] mode=%s history resumed on next frame\n", label);
    };
    auto editor = [] { return ImGui::FindWindowByName("###SceneEditor"); };
    auto checkLanguage = [&](const char *title, const char *tool)
    {
        // With a stable ###ID, ImGui caches the original window name. Log the title
        // and tool label submitted for this frame instead of reading that cache.
        auto *ctx = ImGui::GetCurrentContext();
        std::string text;
        ImGuiContextHook hook;
        hook.Type = ImGuiContextHookType_NewFramePost;
        hook.Callback = BeginTextLog;
        const auto start = ImGui::AddContextHook(ctx, &hook);
        hook = {};
        hook.Type = ImGuiContextHookType_EndFramePre;
        hook.UserData = &text;
        hook.Callback = EndTextLog;
        const auto end = ImGui::AddContextHook(ctx, &hook);
        frame();
        ImGui::RemoveContextHook(ctx, start);
        ImGui::RemoveContextHook(ctx, end);
        Check(editor() && editor()->Active, "editor inactive");
        printf("[Editor] expected=%s cached=%s title=%u tool=%u\n", title, editor()->Name,
               unsigned(text.find(title) != std::string::npos), unsigned(text.find(tool) != std::string::npos));
        Check(text.find(title) != std::string::npos && text.find(tool) != std::string::npos, title);
    };
    try
    {
        initializePanel();
        PostShortcut(window.Handle(), VK_F2);
        frame();
        frame();
        Check(editor() && editor()->Active, "F2 did not open the editor");
        PostShortcut(window.Handle(), VK_TAB);
        Check(window.Pump(), "window closed before Tab");
        Check(!panel->Prepare(r, fastVrrt, input), "Tab did not hide the panel");
        renderer.Render(fastVrrt);
        window.EndFrame();
        PostShortcut(window.Handle(), VK_TAB);
        frame();
        Check(editor() && editor()->Active, "Tab did not restore the editor");
        printf("[Editor] Win32 F2 opened, Tab hid and restored, repeated keydown ignored\n");
        checkLanguage("Scene editor", "Rotate");
        const auto *mainPanel = ImGui::FindWindowByName("###MainPanel");
        Check(mainPanel && mainPanel->Active, "missing main panel");
        const auto &style = ImGui::GetStyle();
        printf("[Editor] client=%ux%u UI scale=%.2f panelWidth=%.0f\n", width, height, style.FontScaleMain,
               mainPanel->Size.x);
        if (width == 2560)
            Check(style.FontScaleMain == 1.5f && mainPanel->Size.x >= 607.f, "150% panel scale");
        capture("english");

        const auto initialObjects = scene.ObjectCount();
        const auto exposure = fastVrrt.Settings().output.exposure;
        const auto reset = fastVrrt.Settings().nrdResetEpoch;
        const auto &fonts = ImGui::GetIO().Fonts->Fonts;
        const auto initialFonts = fonts.Size;
        if (fonts.front()->IsGlyphInFont(0x4e2d))
        {
            language("简体中文");
            checkLanguage("场景编辑器", "旋转");
            Check(fonts.Size == initialFonts, "language switch rebuilt fonts");
            capture("chinese");
            panel.reset();
            initializePanel();
            panel->OpenEditor();
            frame();
            frame();
            checkLanguage("场景编辑器", "旋转");
            language("English");
            checkLanguage("Scene editor", "Rotate");
        }
        else
        {
            openMenu(ImHashStr("###Language", 0, mainPanel->ID));
            capture("font-fallback");
            checkLanguage("Scene editor", "Rotate");
            printf("[Editor] No Chinese glyphs. English fallback captured.\n");
        }
        r.WaitIdle();
        panel.reset();
        initializePanel();
        panel->OpenEditor();
        frame();
        frame();
        checkLanguage("Scene editor", "Rotate");
        Check(scene.ObjectCount() == initialObjects && fastVrrt.Settings().output.exposure == exposure &&
                  fastVrrt.Settings().nrdResetEpoch == reset,
              "language switch changed scene or lighting");

        Check(fastVrrt.Settings().vrrtPsr == VrrtPsr::Approx && r.renderContext.vrrtPsrActive,
              "demo should start with PSR + D1R");
        // The default tab is Denoising. Reflections is on the second Camera page.
        const auto panelId = ImGui::FindWindowByName("###MainPanel")->ID;
        const int camera = 0;
        ImGui::ActivateItemByID(ImHashStr("###tab", 0, ImHashData(&camera, sizeof(camera), panelId)));
        frame();
        ImGui::ActivateItemByID(ImHashStr(">##next", 0, panelId));
        frame();
        frame();
        reflections(VrrtPsr::Off, "M0 / GGX");
        capture("m0");
        reflections(VrrtPsr::Approx, "PSR + D1R");
        capture("psr-d1r");
        PointLightDrag(r, editor(), frame, capture);
        SharedGeometry(r, frame);

        for (int i = 0; i < 3; ++i)
        {
            if (scene.Empty())
            {
                GltfMaterial material;
                material.emissiveFactor = {1, .7f, .4f};
                scene.AddMesh(MakeBoxMesh(), material);
                frame();
                frame();
            }
            Report(r);
            if (i > 0)
                Check(trace.FrameLighting().meshLights.x != 0, "emitter was not registered");
            // The Win32 backend can replace queued cursor positions. Activate the
            // actual list row by its stable ImGui ID, then focus the editor for Delete.
            Check(!editor()->DC.ChildWindows.empty(), "object list hidden");
            EditorObjects objects;
            objects.Refresh(scene);
            Check(!objects.List().empty(), "object list empty");
            const auto &first = objects.List().front();
            const auto &id = first.id;
            auto row = editor()->DC.ChildWindows.front()->ID;
            for (int key : {int(id.model), id.node, int(id.instance.index), int(id.instance.generation),
                            int(id.cloud), int(id.root)})
                row = ImHashData(&key, sizeof(key), row);
            ImGui::ActivateItemByID(ImHashStr(first.name.c_str(), 0, row));
            frame();
            frame();
            Check(!first.parts.empty() && scene.AliveObject(first.parts.front().object), "missing selected mesh");
            const auto target = first.parts.front().object;
            if (scene.ObjectCount() == 1)
                Check(!RemoveSceneObject(r, scene, target) && scene.AliveObject(target),
                      "ordinary removal bypassed the last-object guard");
            if (i == 0)
            {
                auto seed = ImHashStr("EditorTools", 0, editor()->ID);
                ImGui::ActivateItemByID(ImHashStr("###Delete", 0, seed));
                frame();
            }
            else
            {
                ImGui::FocusWindow(editor());
                auto &io = ImGui::GetIO();
                io.AddKeyEvent(ImGuiKey_Delete, true);
                frame();
                io.AddKeyEvent(ImGuiKey_Delete, false);
            }
            frame();
            auto *popup = ImGui::FindWindowByName("###ConfirmDelete");
            Check(popup && popup->Active, "missing delete confirmation");
            if (i == 0)
                capture("confirm");
            const auto before = scene.ObjectCount();
            const auto oldBase = r.scenePreparation.DescriptorBase();
            ImGui::ActivateItemByID(ImHashStr("###Remove", 0, popup->ID));
            frame();
            Check(scene.ObjectCount() + 1 == before && !scene.AliveObject(target), "wrong deletion scope");
            Check(trace.FrameLighting().meshLights.x == 0, "deleted emitter still sampled");
            printf("[Editor] table replacement=%u\n", unsigned(oldBase != r.scenePreparation.DescriptorBase()));
            if (i == 0)
                for (ModelHandle model = 0; model < scene.models.size(); ++model)
                    if (!scene.models[model]->removed)
                        scene.Remove(model);
            for (unsigned k = 0; k != 8; ++k)
                frame();
            Check(scene.Empty(), "last mesh");
            Report(r);
        }
        capture("empty");
        auto a = scene.AddLoaded("test.ply", Cloud(-.5f));
        auto b = scene.AddLoaded("test.ply", Cloud(.5f));
        frame();
        frame();
        Check(scene.displayCloudParts.size() == 2, "cloud-only scene");
        scene.Remove(a);
        frame();
        frame();
        const auto &parts = scene.displayCloudParts;
        Check(parts.size() == 1 && parts.front().owner == b && parts.front().first == 0 &&
                  scene.gaussians.front().pos.front().x == .5f,
              "removed wrong cloud");
        scene.Remove(b);
        for (int i = 0; i < 8; ++i)
            frame();
        Check(scene.gaussians.empty() && scene.displayCloudParts.empty(), "cloud survived");
        Report(r);
        renderer.Finish();
    }
    catch (...)
    {
        r.WaitIdle();
        throw;
    }
}
} // namespace

int main(int argc, char **argv)
try
{
    // Isolate preferences from the interactive renderer.
    SetProcessDPIAware();
#ifdef _DEBUG
    ComPtr<ID3D12Debug> debug;
    CHECK_HR(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
    debug->EnableDebugLayer();
    printf("[Editor] D3D12 debug layer enabled\n");
#endif
    const auto profile = std::filesystem::current_path() / ("editor-" + std::to_string(GetCurrentProcessId()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", profile.c_str()) != FALSE, "set test profile");
    const bool fullSize = argc == 2 && std::string_view(argv[1]) == "--1440p";
    Run(fullSize ? 2560 : 1280, fullSize ? 1440 : 720);
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << "[Editor] " << error.what() << '\n';
    return 1;
}
