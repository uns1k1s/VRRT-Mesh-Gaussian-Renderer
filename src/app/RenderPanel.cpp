#include "RenderPanel.h"
#include "../renderer/passes/CachedPathTracingPass.h"
#include "SceneEditor.h"
#include "../examples/DefaultKeyboardMouseHandler.h"
#include "../renderer/passes/FastTaaPass.h"
#include "../renderer/passes/GlassTransportPass.h"
#include "../renderer/passes/NrdDenoiserPass.h"
#include "imgui.h"
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_win32.h"
#include <array>
#include <filesystem>
#include <fstream>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace
{
std::filesystem::path LanguagePath()
{
    wchar_t local[MAX_PATH];
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!length || length >= MAX_PATH)
        return {};
    return std::filesystem::path(local) / L"FastVRRT" / L"language.txt";
}

bool LoadChinese()
{
    std::ifstream settings(LanguagePath());
    std::string value;
    return settings >> value && value == "zh-CN";
}

bool SaveLanguage(bool chinese)
{
    const auto path = LanguagePath();
    std::error_code error;
    if (path.empty())
        return false;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error)
        return false;
    std::ofstream settings(path);
    settings << (chinese ? "zh-CN\n" : "en\n");
    settings.close();
    return settings.good();
}

ImVec4 Color(int r, int g, int b, int a = 255)
{
    return ImGui::ColorConvertU32ToFloat4(IM_COL32(r, g, b, a));
}

struct PanelText
{
    const char *zh;
    const char *en;
};

constexpr PanelText tabs[] = {{"相机", "Camera"}, {"光照", "Lighting"}, {"降噪", "Denoising"}, {"显示", "Display"}};
constexpr PanelText tabButtons[] = {{"相机###tab", "Camera###tab"},
                                    {"光照###tab", "Lighting###tab"},
                                    {"降噪###tab", "Denoising###tab"},
                                    {"显示###tab", "Display###tab"}};
constexpr PanelText sections[][2] = {{{"取景", "View"}, {"采样与反射", "Sampling & reflections"}},
                                     {{"光照缓存", "Radiance cache"}, {"采样", "Sampling"}},
                                     {{"时间累积", "History"}, {"空间滤波", "Filtering"}},
                                     {{"输出", "Output"}, {"诊断视图", "Inspection"}}};

struct Layout
{
    float scale;
    bool chinese;
    float rowSpacing = 28.f;
    const char *Name(PanelText text) const { return chinese ? text.zh : text.en; }
    void At(float x, float y) const { ImGui::SetCursorPos({x * scale, y * scale}); }
    void Label(PanelText label) const
    {
        ImGui::SameLine(214.f * scale);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(Name(label));
    }
    void Row(int row, PanelText label) const
    {
        At(10, 151.f + row * rowSpacing);
        ImGui::PushID(label.en);
        ImGui::SetNextItemWidth(192.f * scale);
    }
    void EndRow(PanelText label) const
    {
        Label(label);
        ImGui::PopID();
    }
    bool Check(int row, PanelText label, bool &value) const
    {
        Row(row, label);
        const bool changed = ImGui::Checkbox("##value", &value);
        ImGui::SameLine();
        ImGui::TextUnformatted(value ? Name({"开", "On"}) : Name({"关", "Off"}));
        EndRow(label);
        return changed;
    }
    bool Number(int row, PanelText label, float &value, float low, float high, const char *format) const
    {
        Row(row, label);
        const bool changed = ImGui::SliderFloat("##value", &value, low, high, format, ImGuiSliderFlags_NoInput);
        EndRow(label);
        return changed;
    }
    bool Integer(int row, PanelText label, int &value, int low, int high, const char *format) const
    {
        Row(row, label);
        const bool changed = ImGui::SliderInt("##value", &value, low, high, format, ImGuiSliderFlags_NoInput);
        EndRow(label);
        return changed;
    }
    template <class NameAt>
    int Choose(int row, PanelText label, const char *current, int count, NameAt nameAt, int selected) const
    {
        Row(row, label);
        int choice = selected;
        if (ImGui::BeginCombo("##choose", current, ImGuiComboFlags_HeightLarge))
        {
            for (int i = 0; i < count; ++i)
            {
                ImGui::PushID(i);
                if (ImGui::Selectable(nameAt(i), i == selected))
                    choice = i;
                if (i == selected)
                    ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        EndRow(label);
        return choice;
    }
    int Cycle(int row, PanelText label, const char *value) const
    {
        Row(row, label);
        int step = 0;
        if (ImGui::Button("<", {23 * scale, 0}))
            step = -1;
        ImGui::SameLine(0, scale);
        if (ImGui::Button(value, {144 * scale, 0}))
            step = 1;
        ImGui::SameLine(0, scale);
        if (ImGui::Button(">", {23 * scale, 0}))
            step = 1;
        EndRow(label);
        return step;
    }
};

void SectionBar(const Layout &l, float y, const char *left, const char *right, ImU32 bg, ImU32 ink)
{
    const auto base = ImGui::GetWindowPos();
    const float s = l.scale;
    auto *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled({base.x + 7 * s, base.y + y * s}, {base.x + 398 * s, base.y + (y + 22) * s}, bg);
    draw->AddText({base.x + 13 * s, base.y + (y + 2) * s}, ink, left);
    draw->AddText({base.x + 392 * s - ImGui::CalcTextSize(right).x, base.y + (y + 2) * s}, ink, right);
}
} // namespace

struct RenderPanel::Impl
{
    SceneEditor editor;
    Window *window = nullptr;
    bool chineseFont = false;
    bool saveFailed = false;
    ImGuiContext *context = nullptr;
    ImFont *readoutFont = nullptr;
    ComPtr<ID3D12DescriptorHeap> heap;
    std::array<bool, 32> descriptors{};
    UINT stride = 0;
    bool win32 = false, dx12 = false, chinese = false, visible = true, graph = true;
    int tab = 2, page = 0;
    std::array<float, 160> samples{};
    size_t next = 0, count = 0;
    double bucketSeconds = 0;
    unsigned bucketFrames = 0;
    float displayedMs = 0;
    std::chrono::steady_clock::time_point previousPresent{};

    void Record(std::chrono::steady_clock::time_point present)
    {
        if (present == previousPresent)
            return;
        const auto previous = std::exchange(previousPresent, present);
        if (previous == std::chrono::steady_clock::time_point{})
            return;
        const float seconds = std::chrono::duration<float>(present - previous).count();
        samples[next] = seconds * 1000.f;
        next = (next + 1) % samples.size();
        count = (std::min)(count + 1, samples.size());
        bucketSeconds += seconds;
        ++bucketFrames;
        if (bucketSeconds >= .5)
        {
            displayedMs = float(1000.0 * bucketSeconds / bucketFrames);
            bucketFrames = 0;
            bucketSeconds = 0;
        }
    }
    void Timing(const Layout &l, const RendererState &r) const
    {
        const float s = l.scale;
        const auto origin = ImGui::GetWindowPos();
        const ImVec2 a{origin.x + 7 * s, origin.y + 31 * s}, b{origin.x + 398 * s, origin.y + 87 * s};
        auto *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(a, b, IM_COL32(23, 42, 65, 255));
        draw->AddRect(a, b, IM_COL32(70, 82, 100, 255));
        char rate[32] = "-- FPS", timing[32] = "", resolution[40];
        if (displayedMs > 0)
        {
            snprintf(rate, sizeof(rate), "%.1f FPS", 1000.f / displayedMs);
            snprintf(timing, sizeof(timing), "%.2f ms", displayedMs);
        }
        snprintf(resolution, sizeof(resolution), "%u x %u", r.width, r.height);
        ImGui::PushFont(readoutFont, 16.f * s / ImGui::GetStyle().FontScaleMain);
        draw->AddText({a.x + 7 * s, a.y + 5 * s}, IM_COL32(187, 246, 117, 255), rate);
        const float rateWidth = ImGui::CalcTextSize(rate).x;
        ImGui::PopFont();
        draw->AddText({a.x + 16 * s + rateWidth, a.y + 6 * s}, IM_COL32(226, 235, 217, 255), timing);
        draw->AddText({b.x - 7 * s - ImGui::CalcTextSize(resolution).x, a.y + 5 * s}, IM_COL32(177, 194, 209, 255),
                      resolution);
        if (!graph || count < 2)
            return;
        const float center = displayedMs > 0 ? displayedMs : samples[(next + samples.size() - 1) % samples.size()];
        const float span = (std::max)(2.f, center * .45f);
        const size_t first = (next + samples.size() - count) % samples.size();
        const float x0 = a.x + 7 * s, x1 = b.x - 7 * s, mid = b.y - 16 * s;
        draw->AddLine({x0, mid}, {x1, mid}, IM_COL32(56, 77, 97, 255));
        for (size_t i = 0; i < count; ++i)
        {
            const float x = x1 - (x1 - x0) * float(count - 1 - i) / float(samples.size() - 1);
            const float d = std::clamp((samples[(first + i) % samples.size()] - center) / span, -1.f, 1.f);
            draw->PathLineTo({x, mid - d * 10.f * s});
        }
        draw->PathStroke(IM_COL32(168, 197, 216, 255), 1.f);
    }
};

RenderPanel::RenderPanel() = default;
RenderPanel::~RenderPanel()
{
    if (!ui_)
        return;
    if (ui_->window)
        ui_->window->SetEventSink(nullptr);
    if (ui_->dx12)
        ImGui_ImplDX12_Shutdown();
    if (ui_->win32)
        ImGui_ImplWin32_Shutdown();
    if (ui_->context)
        ImGui::DestroyContext(ui_->context);
}

void RenderPanel::OpenEditor()
{
    ui_->visible = true;
    ui_->editor.open = true;
}

void RenderPanel::Initialize(Window &window, RendererState &r)
{
    ui_ = std::make_unique<Impl>();
    auto &ui = *ui_;
    if (r.renderContext.Settings().vrrtDebug == 10 || r.renderContext.Settings().vrrtDebug == 11)
    {
        ui.tab = 3;
        ui.page = 1;
    }
    IMGUI_CHECKVERSION();
    ui.context = ImGui::CreateContext();
    auto &io = ImGui::GetIO();
    io.IniFilename = io.LogFilename = nullptr;
    wchar_t windows[MAX_PATH]{};
    if (GetWindowsDirectoryW(windows, MAX_PATH))
    {
        for (const wchar_t *name : {L"msyh.ttc", L"simsun.ttc"})
        {
            const auto path = std::filesystem::path(windows) / L"Fonts" / name;
            if (!std::filesystem::exists(path))
                continue;
            const auto utf8 = path.u8string();
            if (io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char *>(utf8.c_str()), 14.f))
            {
                ui.chineseFont = true;
                break;
            }
        }
        const auto mono = std::filesystem::path(windows) / L"Fonts" / L"consolab.ttf";
        if (std::filesystem::exists(mono))
        {
            if (!ui.chineseFont)
                io.Fonts->AddFontDefault();
            const auto utf8 = mono.u8string();
            ui.readoutFont = io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char *>(utf8.c_str()), 16.f);
        }
    }
    ui.chinese = ui.chineseFont && LoadChinese();
    auto &style = ImGui::GetStyle();
    style.FontSizeBase = 14;
    style.WindowPadding = {7, 6};
    style.FramePadding = {4, 2};
    style.WindowRounding = style.FrameRounding = style.GrabRounding = 0;
    style.FrameBorderSize = style.WindowBorderSize = 1;
    style.GrabMinSize = 6;
    style.Colors[ImGuiCol_WindowBg] = Color(15, 19, 23, 244);
    style.Colors[ImGuiCol_Border] = Color(77, 93, 110);
    style.Colors[ImGuiCol_Button] = style.Colors[ImGuiCol_FrameBg] = Color(36, 55, 77);
    style.Colors[ImGuiCol_ButtonHovered] = style.Colors[ImGuiCol_FrameBgHovered] = Color(51, 78, 106);
    style.Colors[ImGuiCol_ButtonActive] = style.Colors[ImGuiCol_FrameBgActive] = Color(56, 90, 128);
    style.Colors[ImGuiCol_SliderGrab] = style.Colors[ImGuiCol_CheckMark] = Color(114, 172, 233);
    const auto hwnd = window.Handle();
    const float dpi = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
    style.ScaleAllSizes(dpi);
    style.FontScaleMain = dpi;
    ui.win32 = ImGui_ImplWin32_Init(hwnd);
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    desc.NumDescriptors = static_cast<UINT>(ui.descriptors.size());
    CHECK_HR(r.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&ui.heap)));
    ui.stride = r.device->GetDescriptorHandleIncrementSize(desc.Type);
    ImGui_ImplDX12_InitInfo binding{};
    binding.Device = r.device.Get();
    binding.CommandQueue = r.dev.queue.Get();
    binding.NumFramesInFlight = RendererState::kFrames;
    binding.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    binding.SrvDescriptorHeap = ui.heap.Get();
    binding.UserData = &ui;
    binding.SrvDescriptorAllocFn =
        [](ImGui_ImplDX12_InitInfo *info, D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_GPU_DESCRIPTOR_HANDLE *gpu)
    {
        auto &pool = *static_cast<Impl *>(info->UserData);
        auto slot = std::find(pool.descriptors.begin(), pool.descriptors.end(), false);
        if (slot == pool.descriptors.end())
            throw std::runtime_error("Render panel texture descriptors exhausted");
        *slot = true;
        const size_t offset = size_t(slot - pool.descriptors.begin()) * pool.stride;
        *cpu = pool.heap->GetCPUDescriptorHandleForHeapStart();
        cpu->ptr += offset;
        *gpu = pool.heap->GetGPUDescriptorHandleForHeapStart();
        gpu->ptr += offset;
    };
    binding.SrvDescriptorFreeFn =
        [](ImGui_ImplDX12_InitInfo *info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
    {
        auto &pool = *static_cast<Impl *>(info->UserData);
        pool.descriptors[(cpu.ptr - pool.heap->GetCPUDescriptorHandleForHeapStart().ptr) / pool.stride] = false;
    };
    ui.dx12 = ImGui_ImplDX12_Init(&binding);
    if (!ui.win32 || !ui.dx12)
        throw std::runtime_error("Cannot initialize the Win32/D3D12 render panel");
    ui.window = &window;
    window.SetEventSink(this);
}

bool RenderPanel::HandleMessage(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    auto &ui = *ui_;
    if (msg == WM_KILLFOCUS)
        ui.editor.CancelDrag();
    const bool modal = ui.visible && ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    if (modal && msg == WM_KEYDOWN && (w == VK_TAB || w == VK_F2 || w == VK_PRIOR || w == VK_NEXT))
        return true;
    if (msg == WM_KEYDOWN && w == VK_F2)
    {
        if (!(l & (1L << 30)))
        {
            ui.editor.CancelDrag();
            ui.editor.open = !ui.visible || !ui.editor.open;
            if (!ui.visible)
                ImGui::GetIO().AddFocusEvent(true);
            ui.visible = true;
        }
        return true;
    }
    const bool typing = ui.visible && ImGui::GetIO().WantTextInput;
    if (!typing && msg == WM_KEYDOWN && (w == VK_TAB || (ui.visible && (w == VK_PRIOR || w == VK_NEXT))))
    {
        if (!(l & (1L << 30)))
        {
            if (w == VK_TAB)
            {
                ui.editor.CancelDrag();
                ui.visible = !ui.visible;
                ImGui::GetIO().AddFocusEvent(ui.visible);
            }
            else
                ui.page ^= 1;
        }
        return true;
    }
    // A release can finish a drag started before Tab hid the panel. Avoid
    // queuing a long flight's worth of mouse motion while no UI frame is built.
    if (!ui.visible && msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP && msg != WM_XBUTTONUP &&
        msg != WM_KILLFOCUS)
        return false;
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, w, l) && ui.visible)
        return true;
    if ((typing || modal) && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN))
        return true;
    return ui.visible && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && ImGui::GetIO().WantCaptureMouse;
}

void RenderPanel::Draw(ID3D12GraphicsCommandList *commands)
{
    ID3D12DescriptorHeap *heap = ui_->heap.Get();
    commands->SetDescriptorHeaps(1, &heap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), commands);
}

namespace
{
bool RestoreBounceIfUnavailable(Pipeline &pipeline, const RendererState &r)
{
    auto &s = pipeline.Settings();
    if (s.vrrtInterobjectBounce != VrrtInterobjectBounce::Off)
        return false;
    const auto *trace = pipeline.TryFind<CachedPathTracingPass>();
    if (trace && trace->CanPreviewWithoutBounce(pipeline, r.width, r.height))
        return false;
    s.vrrtInterobjectBounce = VrrtInterobjectBounce::On;
    std::printf("[VRRT] Interobject bounce=on (preview became unavailable)\n");
    return true;
}

void ResetLightingHistory(RenderSettings &settings, RendererState &r)
{
    ++settings.nrdResetEpoch;
    r.temporalResetPending = true;
}

bool CameraPage(Layout l, int page, Pipeline &pipeline, DefaultKeyboardMouseHandler &input, Window &window,
                const RendererState &r)
{
    auto &settings = pipeline.Settings();
    bool resetHistory = false;
    const bool haveTaa = pipeline.TryFind<FastTaaPass>() != nullptr;
    auto &scene = pipeline.Scene();
    auto &cam = scene.cam;
    if (page == 0)
    {
        const auto &scenes = input.Scenes();
        const auto it = std::find(scenes.begin(), scenes.end(), &scene);
        const int current = it == scenes.end() ? -1 : int(it - scenes.begin());
        const int selected = l.Choose(
            0, {"场景", "Scene"}, scene.config.name.c_str(), int(scenes.size()),
            [&](int i) { return scenes[i]->config.name.c_str(); }, current);
        float fov = XMConvertToDegrees(cam.fovY);
        if (l.Number(1, {"垂直视野", "Vertical FOV"}, fov, 20, 110, "%.1f deg"))
        {
            cam.fovY = XMConvertToRadians(fov);
            resetHistory = true;
        }
        l.Number(2, {"曝光", "Exposure"}, settings.output.exposure, .1f, 4.f, "%.2f x");
        l.Number(3, {"漫游速度", "Move speed"}, cam.moveSpeed, .05f, (std::max)(20.f, cam.moveSpeed), "%.2f m/s");
        ImGui::BeginDisabled(!haveTaa || !settings.fastTaa);
        resetHistory |= l.Check(4, {"亚像素抖动", "Camera jitter"}, settings.cameraJitter);
        ImGui::EndDisabled();
        if (selected != current)
            pipeline.SetScene(*scenes[selected]);
    }
    else
    {
        l.rowSpacing = 23.f;
        const auto *trace = pipeline.TryFind<CachedPathTracingPass>();
        {
            const auto opacityMode = trace ? trace->ActiveOpacityMode() : opacity::Mode::Off;
            if (opacity::viewerMip2())
            {
                ImGui::BeginDisabled(window.FixedSize());
                const PanelText opacityLabel =
                    opacityMode == opacity::Mode::Mip2    ? PanelText{"OMM2 · 生效", "OMM2 active"}
                    : opacityMode == opacity::Mode::Mixed ? PanelText{"OMM2 · 部分覆盖", "OMM2 / partial"}
                                                          : PanelText{"OMM2 · 软件兼容", "OMM2 / software"};
                if (l.Check(5, opacityLabel, settings.vrrtOpacityMicromaps))
                    resetHistory = true;
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip(
                        "%s", l.Name({"OMM2 需要 DXR 1.2。未覆盖的几何使用软件透明度测试。",
                                      "OMM2 requires DXR 1.2. Uncovered geometry uses software alpha tests."}));
                ImGui::EndDisabled();
            }
            float target = settings.vrrtTargetSpp;
            int maximum = settings.vrrtMaxSpp;
            if (l.Number(0, {"有效表面 SPP", "Active surface SPP"}, target, .0625f, 16.f, "%.2f"))
                settings.vrrtTargetSpp = target;
            if (l.Integer(1, {"每像素上限", "Max SPP"}, maximum, 1, 16, "%d"))
                settings.vrrtMaxSpp = maximum;
        }
        bool fullscreen = window.Fullscreen();
        ImGui::BeginDisabled(window.FixedSize());
        if (l.Check(3, {"全屏", "Fullscreen"}, fullscreen))
            window.RequestFullscreen(fullscreen);
        if (window.FixedSize() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", l.Name({"回放期间锁定", "Locked during replay"}));
        ImGui::EndDisabled();
        {
            const bool available =
                !window.FixedSize() && trace && trace->CanPreviewWithoutBounce(pipeline, r.width, r.height);
            bool bounce = settings.vrrtInterobjectBounce == VrrtInterobjectBounce::On;
            ImGui::BeginDisabled(!available || settings.vrrtPsr != VrrtPsr::Off);
            if (l.Check(4, {"物体间反弹", "Interobject bounce"}, bounce))
            {
                settings.vrrtInterobjectBounce = bounce ? VrrtInterobjectBounce::On : VrrtInterobjectBounce::Off;
                settings.fastHistoryView = FastHistoryView::Off;
                std::printf("[VRRT] Interobject bounce=%s (panel)\n", bounce ? "on" : "off");
                resetHistory = true;
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s",
                                  l.Name(available ? PanelText{"关闭后保留天空、首跳发光和直接光",
                                                               "Off keeps sky, first-hit emission and direct light"}
                                                   : PanelText{"请在交互模式中启用 REBLUR 并切换到 M0",
                                                               "Use REBLUR and M0 in the interactive view"}));
            ImGui::EndDisabled();
            const bool psrAvailable = !window.FixedSize() && trace &&
                                      settings.vrrtInterobjectBounce == VrrtInterobjectBounce::On &&
                                      settings.nrdMode == NrdMode::Reblur;
            ImGui::BeginDisabled(!psrAvailable && settings.vrrtPsr == VrrtPsr::Off);
            const char *psrNames[]{"M0 / GGX", l.Name({"严格 PSR", "Strict PSR"}), "PSR + D1R"};
            const int activePsr = int(settings.vrrtPsr);
            const int nextPsr = l.Choose(
                2, {"反射模式", "Reflections"}, psrNames[activePsr], 3, [&](int i) { return psrNames[i]; },
                activePsr);
            if (nextPsr != activePsr && (psrAvailable || nextPsr == 0))
            {
                settings.vrrtPsr = VrrtPsr(nextPsr);
                resetHistory = true;
            }
            ImGui::EndDisabled();
        }
    }
    return resetHistory;
}

bool LightingPage(const Layout &l, int page, Pipeline &pipeline, const RendererState &renderer)
{
    auto &settings = pipeline.Settings();
    bool resetHistory = false;
    ImGui::BeginDisabled(!settings.cachedPathTracing);
    if (page == 0)
    {
        resetHistory |= l.Check(0, {"L1 上一帧光照", "L1 frame cache"}, settings.cachedL1);
        resetHistory |= l.Check(1, {"L2 世界光照 · SHARC", "L2 world cache / SHARC"}, settings.cachedL2);
        resetHistory |= l.Check(2, {"发光体方向采样", "Emitter BVH"}, settings.cachedEmitterBvh);
        ImGui::BeginDisabled(!pipeline.TryFind<GlassTransportPass>());
        resetHistory |= l.Check(3, {"玻璃反射与透射", "Glass transport"}, settings.glassTransport);
        ImGui::EndDisabled();
    }
    else
    {
        ImGui::BeginDisabled(settings.cachedEmitterBvh);
        int candidates = int(settings.cachedMeshCandidates);
        if (l.Integer(0, {"发光面候选点", "Mesh light candidates"}, candidates, 1, 16, "%d"))
        {
            settings.cachedMeshCandidates = unsigned(candidates);
            resetHistory = true;
        }
        ImGui::EndDisabled();
        l.Check(1, {"同组计算反射分量", "Group diffuse / specular"}, settings.cachedGroupLobes);
        l.Check(2, {"复用置信度测量", "Reuse confidence replay"}, settings.cachedReuseConfidenceMeasurement);
    }
    ImGui::EndDisabled();
    if (page == 0)
    {
        auto &scene = pipeline.Scene();
        auto &sun = scene.sunMotion;
        Light *directional = scene.PrimaryDirectional();
        const auto energy = renderer.envSunIrradiance;
        ImGui::BeginDisabled(!sun.playing && !directional && !(energy.x || energy.y || energy.z));
        bool playing = sun.playing;
        if (l.Check(4, {"播放太阳轨迹", "Animate sun"}, playing))
        {
            if (!playing)
                sun.playing = false;
            else if (!directional)
                sun.StartSky();
            else if (energy.x || energy.y || energy.z)
                sun.StartLightAndSky(*directional);
            else
                sun.StartLight(*directional);
        }
        if (sun.playing)
        {
            l.At(63, 151.f + 4 * 28.f);
            const auto start = ImGui::GetCursorScreenPos();
            auto *draw = ImGui::GetWindowDrawList();
            auto point = [&](float t)
            { return ImVec2(start.x + (t + 1) * 54 * l.scale, start.y + (6 + 6 * t * t) * l.scale); };
            for (int i = 0; i < 16; ++i)
                draw->AddLine(point(i / 8.f - 1), point((i + 1) / 8.f - 1), IM_COL32(151, 174, 198, 255));
            draw->AddCircleFilled(point(sun.angle / XMConvertToRadians(10.f)), 3 * l.scale,
                                  IM_COL32(255, 207, 110, 255));
        }
        ImGui::EndDisabled();
    }
    return resetHistory;
}

bool DenoisingPage(const Layout &l, int page, Pipeline &pipeline)
{
    auto &settings = pipeline.Settings();
    bool resetHistory = false;
    const bool haveNrd = NrdBridge::Compiled() && pipeline.TryFind<NrdDenoiserPass>();
    ImGui::BeginDisabled(!haveNrd);
    if (page == 0)
    {
        const char *modes[] = {l.Name({"关闭", "Off"}), "RELAX", "REBLUR"};
        const auto mode = int(settings.nrdMode);
        const int selected = l.Choose(
            0, {"降噪器", "Denoiser"}, haveNrd ? modes[mode] : l.Name({"未编译 NRD", "NRD unavailable"}), 3,
            [&](int i) { return modes[i]; }, mode);
        if (selected != mode)
        {
            settings.nrdMode = NrdMode(selected);
            if (settings.nrdMode == NrdMode::Off && !IsRawInspectionView(settings.nrdDebugView))
            {
                using V = NrdDebugView;
                if (settings.nrdDebugView == V::DenoisedSpecular)
                    settings.nrdDebugView = V::RawSpecular;
                else if (settings.nrdDebugView == V::DenoisedDiffuse)
                    settings.nrdDebugView = V::RawDiffuse;
                else
                    settings.nrdDebugView = V::Off;
            }
            resetHistory = true;
        }
        ImGui::BeginDisabled(settings.nrdMode == NrdMode::Off);
        const char *automatic = l.Name({"自动", "Auto"});
        resetHistory |= l.Integer(1, {"累积上限", "History cap"}, settings.nrdHistoryLimit, 0, 63,
                                  settings.nrdHistoryLimit ? l.Name({"%d 帧", "%d frames"}) : automatic);
        resetHistory |= l.Integer(2, {"快速历史上限", "Fast history cap"}, settings.nrdFastHistoryLimit, 0, 32,
                                  settings.nrdFastHistoryLimit ? l.Name({"%d 帧", "%d frames"}) : automatic);
        ImGui::BeginDisabled(!settings.cachedPathTracing);
        resetHistory |= l.Check(3, {"历史置信度", "History confidence"}, settings.cachedHistoryConfidence);
        ImGui::EndDisabled();
        resetHistory |= l.Check(4, {"抑制亮点", "Anti-firefly"}, settings.nrdAntiFirefly);
        ImGui::EndDisabled();
    }
    else
    {
        ImGui::BeginDisabled(settings.nrdMode != NrdMode::Reblur);
        l.Number(0, {"漫反射预滤半径", "Diffuse prepass"}, settings.reblurDiffusePrepassRadius, 0, 64, "%.1f px");
        l.Number(1, {"镜面预滤半径", "Specular prepass"}, settings.reblurSpecularPrepassRadius, 0, 64, "%.1f px");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(settings.nrdMode == NrdMode::Off);
        l.Check(2, {"抗拖影", "Anti-lag"}, settings.nrdAntilag);
        ImGui::EndDisabled();
    }
    ImGui::EndDisabled();
    return resetHistory;
}

constexpr ImU32 integerColors[] = {
#define SPP_COLOR(r, g, b) IM_COL32(r, g, b, 255),
#include "../../shaders/vrrt/spp_palette.inc"
};
constexpr ImU32 fractionColors[] = {
#include "../../shaders/vrrt/request_palette.inc"
#undef SPP_COLOR
};

void DrawSppChip(const Layout &l, float x, float y, float width, ImU32 color, const char *text)
{
    const auto origin = ImGui::GetWindowPos();
    const float s = l.scale;
    auto *draw = ImGui::GetWindowDrawList();
    const ImVec2 top{origin.x + x * s, origin.y + y * s};
    draw->AddRectFilled(top, {top.x + width * s, top.y + 14 * s}, color);
    const unsigned luminance = (color & 255u) * 3 + ((color >> 8) & 255u) * 6 + ((color >> 16) & 255u);
    draw->AddText(ImGui::GetFont(), 10.f * s, {top.x + 2 * s, top.y + s},
                  luminance > 1370 ? IM_COL32_BLACK : IM_COL32_WHITE, text);
}

void DrawPositiveSpp(const Layout &l)
{
    for (int value = 1; value < int(std::size(integerColors)); ++value)
    {
        char label[3];
        std::snprintf(label, sizeof(label), "%d", value);
        DrawSppChip(l, 205.f + (value % 9) * 17.f, 258.f + (value / 9) * 16.f, 16.f, integerColors[value], label);
    }
}

void DrawRequestedSpp(const Layout &l)
{
    DrawPositiveSpp(l);
    constexpr const char *labels[]{"1/16", "1/8", "1/4", "1/2"};
    for (int index = 0; index < int(std::size(labels)); ++index)
        DrawSppChip(l, 91.f + index * 27.f, 274.f, 26.f, fractionColors[index], labels[index]);
}

void DrawAllocatedSpp(const Layout &l)
{
    DrawSppChip(l, 205.f, 258.f, 16.f, integerColors[0], "0");
    DrawPositiveSpp(l);
}

bool DisplayPage(const Layout &l, int page, Pipeline &pipeline, RendererState &r, bool &graph)
{
    auto &settings = pipeline.Settings();
    bool resetHistory = false;
    const bool haveTaa = pipeline.TryFind<FastTaaPass>() != nullptr;
    if (page == 0)
    {
        ImGui::BeginDisabled(!haveTaa);
        resetHistory |= l.Check(0, {"时间抗锯齿 · TAA", "Temporal AA"}, settings.fastTaa);
        ImGui::EndDisabled();
        l.Check(1, {"色调映射", "Tone mapping"}, settings.output.toneMapping);
        const char *curves[] = {"Reinhard", "ACES", "Uncharted"};
        const int curve = int(settings.output.toneMapper) - 1;
        ImGui::BeginDisabled(!settings.output.toneMapping);
        const int step = l.Cycle(2, {"映射曲线", "Tone curve"}, curves[curve]);
        if (step)
            settings.output.toneMapper = ToneMapper(1 + (curve + step + 3) % 3);
        ImGui::EndDisabled();
        l.Check(3, {"垂直同步", "VSync"}, r.config.vsync);
        constexpr unsigned limits[]{0, 30, 60, 90, 120, 144, 165, 240};
        auto rate = std::find(std::begin(limits), std::end(limits), r.config.fpsLimit);
        char limitText[32];
        if (r.config.fpsLimit)
            std::snprintf(limitText, sizeof(limitText), "%u FPS", r.config.fpsLimit);
        else
            std::snprintf(limitText, sizeof(limitText), "%s", l.Name({"不限", "Unlimited"}));
        const int rateStep = l.Cycle(4, {"帧率上限", "Frame rate cap"}, limitText);
        if (rateStep)
            r.config.fpsLimit =
                limits[(int(rate - limits) + rateStep + int(std::size(limits))) % int(std::size(limits))];
    }
    else
    {
        using View = NrdDebugView;
        struct Entry
        {
            View view;
            PanelText label;
            int vrrt = 0;
            FastHistoryView fast = FastHistoryView::Off;
            VrrtPsrView psr = VrrtPsrView::Off;
        };
        const Entry views[]{
            {View::Off, {"最终画面", "Final"}},
            {View::Off, {"原始相对梯度", "Raw relative gradient"}, 1},
            {View::Off, {"单轮梯度（重投影）", "Reprojected gradient"}, 2},
            {View::Normal, {"法线", "Normals"}},
            {View::Roughness, {"粗糙度", "Roughness"}},
            {View::ViewZ, {"视图深度", "Depth"}},
            {View::Motion, {"运动矢量", "Motion"}},
            {View::RawDiffuse, {"原始漫反射", "Raw diffuse"}},
            {View::DenoisedDiffuse, {"降噪漫反射", "Filtered diffuse"}},
            {View::RawSpecular, {"原始镜面", "Raw specular"}},
            {View::DenoisedSpecular, {"降噪镜面", "Filtered specular"}},
            {View::DiffuseHitT, {"漫反射命中距离", "Diffuse hit distance"}},
            {View::SpecularHitT, {"镜面命中距离", "Specular hit distance"}},
            {View::SplitScreen, {"漫反射对照", "Diffuse split screen"}},
            {View::HistoryReset, {"历史重置", "History reset"}},
            {View::Validation, {"NRD 验证", "NRD validation"}},
            {View::Off, {"原始时域梯度", "Raw temporal gradient"}, 0, FastHistoryView::RawGradient},
            {View::Off, {"滤波后时域梯度", "Filtered temporal gradient"}, 0, FastHistoryView::FilteredGradient},
            {View::Off, {"NRD 输入历史置信度", "NRD input confidence"}, 0, FastHistoryView::Confidence},
            {View::Off,
             {"PSR 替换 / 退回", "PSR replacement / fallback"},
             0,
             FastHistoryView::Off,
             VrrtPsrView::Mask},
            {View::Off, {"PSR 虚像运动", "PSR virtual motion"}, 0, FastHistoryView::Off, VrrtPsrView::Motion},
            {View::Off, {"PSR 虚像深度", "PSR virtual depth"}, 0, FastHistoryView::Off, VrrtPsrView::Depth},
            {View::Off,
             {"PSR 虚像法线与粗糙度", "PSR virtual normal / roughness"},
             0,
             FastHistoryView::Off,
             VrrtPsrView::Normal},
            {View::Off, {"PSR 仅 Guide", "PSR guide only"}, 0, FastHistoryView::Off, VrrtPsrView::GuideOnly}};
        const auto &ctx = r.renderContext;
        const bool hasVrrt = settings.vrrtMode == 3 && ctx.vrrtNrdCount.Valid();
        const int activeVrrt = hasVrrt ? settings.vrrtDebug : 0;
        const bool denoising =
            NrdBridge::Compiled() && pipeline.TryFind<NrdDenoiserPass>() && settings.nrdMode != NrdMode::Off;
        const bool hasFastHistory = denoising && settings.cachedL2 && settings.cachedHistoryConfidence;
        const auto activeFast = hasFastHistory ? settings.fastHistoryView : FastHistoryView::Off;
        std::array<const Entry *, std::size(views)> choices{};
        const auto activePsr = ctx.vrrtPsrActive ? settings.vrrtPsrView : VrrtPsrView::Off;
        const auto active = settings.nrdDebugView == View::FinalHdr ? View::Off : settings.nrdDebugView;
        int count = 0, current = -1;
        for (const auto &entry : views)
        {
            if (entry.psr != VrrtPsrView::Off && !ctx.vrrtPsrActive)
                continue;
            if (entry.vrrt && !hasVrrt)
                continue;
            if (entry.fast != FastHistoryView::Off && !hasFastHistory)
                continue;
            if (!denoising && entry.view != View::Off)
            {
                if (!IsRawInspectionView(entry.view) || !ctx.gbuffer.depth.Valid())
                    continue;
                if (entry.view == View::RawDiffuse && !ctx.rtgi.indirectDiffuse.Valid())
                    continue;
                if (entry.view == View::RawSpecular && !ctx.reflection.radiance.Valid())
                    continue;
            }
            if (entry.psr == activePsr && entry.vrrt == activeVrrt && entry.fast == activeFast &&
                (entry.vrrt || entry.view == active))
                current = count;
            choices[count++] = &entry;
        }
        const char *preview = current >= 0 ? l.Name(choices[current]->label)
                              : activeVrrt ? l.Name({"采样诊断", "Sampling view"})
                                           : l.Name({"选择分量", "Select view"});
        const int selected = l.Choose(
            0, {"检查分量", "Debug view"}, preview, count, [&](int i) { return l.Name(choices[i]->label); },
            current);
        if (selected != current)
        {
            settings.nrdDebugView = choices[selected]->view;
            settings.vrrtDebug = choices[selected]->vrrt;
            settings.fastHistoryView = choices[selected]->fast;
            settings.vrrtPsrView = choices[selected]->psr;
        }
        l.At(10, 180);
        if (ImGui::Button(l.Name({"重置时间历史###ResetHistory", "Reset temporal history###ResetHistory"}),
                          {192 * l.scale, 0}))
            resetHistory = true;
        l.Check(2, {"帧时曲线", "Frame time plot"}, graph);
        if (hasVrrt)
        {
            // IDs match the VRRT debug shader. IDs 1 and 2 are in the main view picker.
            struct Guide
            {
                int id;
                PanelText label;
            };
            constexpr Guide guides[]{{0, {"关闭", "Off"}},
                                     {4, {"通过检查的历史点", "Accepted history taps"}},
                                     {5, {"无有效历史", "Invalid history"}},
                                     {6, {"历史置信度", "Confidence"}},
                                     {10, {"请求 SPP", "Requested SPP"}},
                                     {11, {"SPP 分配（Count）", "Allocated SPP (Count)"}},
                                     {12, {"预算空间环", "Budget ring"}},
                                     {13, {"实际漫反射 / 镜面", "Measured lobes"}},
                                     {14, {"命中距离", "Hit distances"}},
                                     {15, {"网格 / 高斯", "Mesh / Gaussian"}},
                                     {17, {"预算完成度", "Filled budget"}},
                                     {18, {"梯度有效区域", "Gradient validity"}},
                                     {19, {"前帧被遮挡的表面", "Previously occluded"}},
                                     {20, {"预算阈值与方向", "Budget threshold"}}};
            std::array<const Guide *, std::size(guides)> available{};
            int count = 0, guide = 0;
            for (const Guide &item : guides)
            {
                if (item.id == settings.vrrtDebug)
                    guide = count;
                available[count++] = &item;
            }
            if (settings.vrrtDebug > 2 && !guide)
                settings.vrrtDebug = 0;
            const int chosen = l.Choose(
                3, {"采样诊断", "Sampling view"}, l.Name(available[guide]->label), count,
                [&](int i) { return l.Name(available[i]->label); }, guide);
            if (chosen != guide)
            {
                settings.vrrtDebug = available[chosen]->id;
                settings.vrrtPsrView = VrrtPsrView::Off;
                settings.fastHistoryView = FastHistoryView::Off;
                settings.nrdDebugView = View::Off;
            }
            const bool spp = settings.vrrtDebug == 10 || settings.vrrtDebug == 11;
            l.At(10, spp ? 253.f : 263.f);
            if (ImGui::Button(l.Name({"采样参数…###SamplingControls", "Sampling controls...###SamplingControls"}),
                              {192 * l.scale, 0}))
                ImGui::OpenPopup("vrrtSettings");
            if (ImGui::BeginPopup("vrrtSettings"))
            {
                ImGui::SliderInt(l.Name({"蓝噪声相位###StbnPhase", "STBN phase###StbnPhase"}),
                                 &settings.vrrtStbnPhase, 0, 63);
                ImGui::EndPopup();
            }
            if (settings.vrrtDebug == 10)
                DrawRequestedSpp(l);
            else if (settings.vrrtDebug == 11)
                DrawAllocatedSpp(l);
        }
    }
    return resetHistory;
}
} // namespace

bool RenderPanel::Prepare(RendererState &r, Pipeline &pipeline, DefaultKeyboardMouseHandler &input)
{
    auto &ui = *ui_;
    ui.Record(r.presentReturned);
    ui.editor.PollImport(pipeline.Scene());
    if (!ui.visible)
    {
        if (RestoreBounceIfUnavailable(pipeline, r))
            ResetLightingHistory(pipeline.Settings(), r);
        return false;
    }
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    const float dpi = ImGui::GetStyle().FontScaleMain;
    const auto available = ImGui::GetIO().DisplaySize;
    const float s = (std::min)({dpi, available.x / 429.f, available.y / (352.f)});
    if (s <= 0)
    {
        ImGui::EndFrame();
        if (RestoreBounceIfUnavailable(pipeline, r))
            ResetLightingHistory(pipeline.Settings(), r);
        return false;
    }
    const Layout l{s, ui.chinese};
    ImGui::SetNextWindowPos({12 * s, 12 * s});
    ImGui::SetNextWindowSize({405 * s, (326) * s});
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::Begin("Renderer settings###MainPanel", nullptr, flags);
    ImGui::PushFont(nullptr, 14.f * s / dpi);
    auto &settings = pipeline.Settings();
    bool resetHistory = false;

    const auto at = ImGui::GetWindowPos();
    auto *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled({at.x + s, at.y + s}, {at.x + 404 * s, at.y + 24 * s}, IM_COL32(40, 72, 117, 255));
    ImGui::PushFont(ui.readoutFont, 15.f * s / dpi);
    draw->AddText({at.x + 7 * s, at.y + 3 * s}, IM_COL32_WHITE, "FastVRRT  [Tab]");
    ImGui::PopFont();
    l.At(153, 3);
    if (ImGui::Button(ui.chineseFont ? "Language / 语言###Language" : "Language###Language", {144 * s, 19 * s}))
        ImGui::OpenPopup("LanguageMenu");
    if (ImGui::BeginPopup("LanguageMenu"))
    {
        const bool english = ImGui::Selectable("English", !ui.chinese);
        const bool chinese = ui.chineseFont && ImGui::Selectable("简体中文", ui.chinese);
        if (english || chinese)
        {
            ui.chinese = chinese;
            ui.saveFailed = !SaveLanguage(chinese);
        }
        if (!ui.chineseFont)
            ImGui::TextDisabled("Install Microsoft YaHei or SimSun for Chinese.");
        if (ui.saveFailed)
            ImGui::TextWrapped("%s", l.Name({"语言偏好保存失败", "Could not save the language preference."}));
        ImGui::EndPopup();
    }
    l.At(350, 3);
    ImGui::PushStyleColor(ImGuiCol_Button, Color(113, 49, 53));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Color(163, 54, 61));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Color(95, 36, 41));
    if (ImGui::Button(l.Name({"退出###Exit", "Exit###Exit"}), {48 * s, 19 * s}))
        PostMessageW(ui.window->Handle(), WM_CLOSE, 0, 0);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", l.Name({"关闭渲染器", "Close the renderer"}));
    ImGui::PopStyleColor(3);
    ui.Timing(l, r);
    for (int i = 0; i < 4; ++i)
    {
        l.At(7.f + i * 98.f, 94);
        const bool selected = i == ui.tab;
        ImGui::PushStyleColor(ImGuiCol_Button, selected ? Color(47, 78, 114) : Color(31, 45, 57));
        ImGui::PushID(i);
        if (ImGui::Button(l.Name(tabButtons[i]), {96 * s, 24 * s}) && !selected)
        {
            ui.tab = i;
            ui.page = 0;
        }
        ImGui::PopID();
        ImGui::PopStyleColor();
    }
    SectionBar(l, 122, l.Name(tabs[ui.tab]), l.Name(sections[ui.tab][ui.page]), IM_COL32(44, 65, 49, 255),
               IM_COL32(182, 234, 169, 255));
    switch (ui.tab)
    {
    case 0:
    {
        resetHistory = CameraPage(l, ui.page, pipeline, input, *ui.window, r);
        break;
    }
    case 1:
        resetHistory = LightingPage(l, ui.page, pipeline, r);
        break;
    case 2:
        resetHistory = DenoisingPage(l, ui.page, pipeline);
        break;
    case 3:
        resetHistory = DisplayPage(l, ui.page, pipeline, r, ui.graph);
        break;
    }
    if (!ui.window->FixedSize())
        resetHistory |= RestoreBounceIfUnavailable(pipeline, r);
    if (resetHistory)
        ResetLightingHistory(settings, r);
    draw->AddLine({at.x + 7 * s, at.y + (294) * s}, {at.x + 398 * s, at.y + (294) * s}, IM_COL32(73, 87, 97, 255));
    l.At(7, 298);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", pipeline.Scene().config.name.c_str());
    l.At(194, 298);
    if (ImGui::Button(l.Name({"编辑 [F2]###Editor", "Edit [F2]###Editor"})))
    {
        ui.editor.CancelDrag();
        ui.editor.open = !ui.editor.open;
    }
    l.At(303, 298);
    if (ImGui::Button("<##previous", {24 * s, 0}))
        ui.page ^= 1;
    ImGui::SameLine(0, 4 * s);
    ImGui::Text("%d / 2", ui.page + 1);
    ImGui::SameLine(0, 4 * s);
    if (ImGui::Button(">##next", {24 * s, 0}))
        ui.page ^= 1;
    ImGui::PopFont();
    ImGui::End();
    ui.editor.Frame(pipeline, r, l.chinese, s);
    ImGui::Render();
    return true;
}
