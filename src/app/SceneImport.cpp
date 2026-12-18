#include "SceneImport.h"
#include "imgui.h"
#include <windows.h>
#include <commdlg.h>
#include <chrono>

namespace fs = std::filesystem;
namespace
{
std::string Utf8(const fs::path &p)
{
    auto text = p.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};
}
struct FilePicker
{
    explicit FilePicker(const wchar_t *filter, const fs::path &hint)
        : name(32768), folder(hint.parent_path().wstring())
    {
        const auto initial = hint.filename().wstring();
        if (initial.size() < name.size())
            std::copy(initial.begin(), initial.end(), name.begin());
        info.hwndOwner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
        info.lpstrFilter = filter;
        info.lpstrFile = name.data();
        info.nMaxFile = DWORD(name.size());
        info.lpstrInitialDir = folder.empty() ? nullptr : folder.c_str();
        info.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
    }
    fs::path Result(BOOL accepted) const
    {
        if (!accepted && CommDlgExtendedError())
            throw std::runtime_error("Windows file picker failed");
        return accepted ? fs::path(name.data()) : fs::path{};
    }
    std::vector<wchar_t> name;
    std::wstring folder;
    OPENFILENAMEW info{sizeof(OPENFILENAMEW)};
};

fs::path OpenFile(const wchar_t *filter, const fs::path &hint = {})
{
    FilePicker picker(filter, hint);
    picker.info.Flags |= OFN_FILEMUSTEXIST;
    return picker.Result(GetOpenFileNameW(&picker.info));
}
constexpr wchar_t objectsFilter[] =
    L"Renderable objects (*.glb;*.gltf;*.obj;*.ply;*.surfels)\0*.glb;*.gltf;*.obj;*.ply;*.surfels\0";
constexpr wchar_t plyFilter[] = L"Gaussian point cloud (*.ply)\0*.ply\0";
constexpr wchar_t meshFilter[] = L"UV mesh (*.obj)\0*.obj\0";
constexpr wchar_t imagesFilter[] = L"Material texture (*.png;*.jpg;*.tga;*.bmp)\0*.png;*.jpg;*.jpeg;*.tga;*.bmp\0";
constexpr wchar_t glbFilter[] = L"Gaussian + mesh (*.glb)\0*.glb\0";
fs::path SaveHybridFile(const fs::path &hint)
{
    FilePicker picker(glbFilter, hint);
    picker.info.Flags |= OFN_OVERWRITEPROMPT;
    picker.info.lpstrDefExt = L"glb";
    return picker.Result(GetSaveFileNameW(&picker.info));
}
void FindMaterials(hybrid::Inputs &inputs, const fs::path &dir)
{
    auto fill = [&](fs::path &p, std::initializer_list<const wchar_t *> names)
    {
        if (!p.empty())
            return;
        for (auto *n : names)
            if (fs::is_regular_file(dir / n))
            {
                p = dir / n;
                break;
            }
    };
    fill(inputs.albedo, {L"albedo_texture.png", L"albedo.png", L"basecolor.png", L"base_color.png"});
    fill(inputs.roughness, {L"roughness_texture.png", L"roughness.png"});
    fill(inputs.metallic, {L"metallic_texture.png", L"metallic.png", L"metalness.png"});
}
void FindProxy(hybrid::Inputs &in)
{
    auto dir = in.ply.parent_path();
    for (int i = 0; i < 4 && !dir.empty(); ++i, dir = dir.parent_path())
    {
        if (in.mesh.empty() && fs::is_regular_file(dir / "mesh.obj"))
            in.mesh = dir / "mesh.obj";
        FindMaterials(in, dir);
        if (!in.mesh.empty() && !in.albedo.empty() && !in.roughness.empty() && !in.metallic.empty())
            break;
        if (dir == dir.root_path())
            break;
    }
}
void FieldMenu(const char *component, std::string &field, const std::vector<std::string> &names, bool zh,
               float width)
{
    ImGui::PushID(component);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##field", field.empty() ? "-" : field.c_str(), ImGuiComboFlags_HeightLarge))
    {
        static char filter[80]{};
        if (ImGui::IsWindowAppearing())
        {
            filter[0] = 0;
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputTextWithHint("##filter", zh ? "搜索字段" : "Filter fields", filter, sizeof(filter));
        if (ImGui::Selectable(zh ? "无###None" : "None###None", field.empty()))
            field.clear();
        for (const auto &name : names)
            if ((!*filter || name.find(filter) != name.npos) && ImGui::Selectable(name.c_str(), field == name))
                field = name;
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s  %s", component, field.c_str());
    ImGui::PopID();
}
} // namespace
SceneImport::Result SceneImport::Load(const fs::path &asset)
{
    auto path = Utf8(asset);
    return {AssetLoader::Load(path), std::move(path)};
}

SceneImport::Result SceneImport::LoadInView(const fs::path &asset, const Camera &camera)
{
    auto result = Load(asset);
    auto &model = result.model;
    auto center = XMLoadFloat3(&model.model.center);
    float radius = model.model.raidus;
    const float unit = model.gaussian && !model.gaussians.materialSurfels ? kDisplayGaussianScale : 1.f;
    if (model.gaussian)
    {
        auto lo = XMVectorReplicate(FLT_MAX), hi = -lo;
        for (auto &p : model.gaussians.pos)
        {
            const auto v = XMLoadFloat4(&p) * unit;
            lo = XMVectorMin(lo, v);
            hi = XMVectorMax(hi, v);
        }
        center = (lo + hi) * .5f;
        radius = XMVectorGetX(XMVector3Length(hi - lo)) * .5f;
    }
    const auto forward = XMMatrixInverse(nullptr, camera.View()).r[2];
    const float distance =
        std::clamp((std::max)(radius / (std::max)(.12f, sinf(camera.fovY * .43f)), camera.moveSpeed),
                   camera.nearZ * 4, camera.farZ * .8f);
    const auto delta = XMVectorSetW(camera.eye + forward * distance - center, 0);
    if (model.gaussian)
        for (auto &p : model.gaussians.pos)
            XMStoreFloat4(&p, XMLoadFloat4(&p) + delta / unit);
    else
    {
        const auto transform = XMMatrixTranslationFromVector(delta);
        for (auto &part : model.model.parts)
            XMStoreFloat4x4(&part.mesh.modelMat, transform);
    }
    return result;
}

void SceneImport::RequireIdle() const
{
    if (Busy())
        throw std::runtime_error("Another import is running");
}

void SceneImport::Track(Scene &scene, std::future<Result> job)
{
    target_ = scene.Identity();
    notice_ = Notice::Loading;
    message_.clear();
    added_ = UINT32_MAX;
    job_ = std::move(job);
}

void SceneImport::Import(Scene &scene, const fs::path &asset)
{
    RequireIdle();
    Track(scene, std::async(std::launch::async, Load, asset));
}

void SceneImport::ImportInView(Scene &scene, const fs::path &asset)
{
    RequireIdle();
    Track(scene, std::async(std::launch::async, LoadInView, asset, scene.cam));
}

void SceneImport::BuildHybrid(Scene &scene, const fs::path &output)
{
    RequireIdle();
    Track(scene, std::async(std::launch::async,
                            [output, in = inputs_, schema = schema_]
                            {
                                hybrid::Write(in, schema, output);
                                return Load(output);
                            }));
}

void SceneImport::BuildHybridInView(Scene &scene, const fs::path &output)
{
    RequireIdle();
    Track(scene, std::async(std::launch::async,
                            [output, in = inputs_, schema = schema_, camera = scene.cam]
                            {
                                hybrid::Write(in, schema, output);
                                return LoadInView(output, camera);
                            }));
}

void SceneImport::Cancel()
{
    // Drain the worker in Poll. A cancelled insertion does not undo a requested file save.
    if (Busy())
        target_ = 0;
}

void SceneImport::Poll(Scene &active)
{
    using namespace std::chrono_literals;
    if (active.Identity() != selectionScene_)
        added_ = UINT32_MAX;
    if (!Busy())
        return;
    if (active.Identity() != target_)
        Cancel();
    if (job_.wait_for(0s) != std::future_status::ready)
        return;
    try
    {
        auto result = job_.get();
        if (target_ != active.Identity())
        {
            notice_ = Notice::Cancelled;
            return;
        }
        Scene *scene = &active;
        auto &model = result.model;
        if (model.gaussian && !scene->gaussians.empty() && scene->gaussians[0].count &&
            model.gaussians.materialSurfels != scene->gaussians[0].materialSurfels)
        {
            notice_ = Notice::Incompatible;
            return;
        }
        const auto handle = scene->AddLoaded(result.path, std::move(model));
        added_ = handle;
        selectionScene_ = scene->Identity();
        notice_ = Notice::Added;
        message_ = scene->config.name + " / " + Utf8(fs::u8path(result.path).filename());
    }
    catch (const std::exception &e)
    {
        notice_ = Notice::Failure;
        message_ = e.what();
    }
}
bool SceneImport::TakeSelection(const Scene &scene, ModelHandle &model, uint64_t &cloud)
{
    if (added_ == UINT32_MAX || scene.Identity() != selectionScene_ || !scene.pendingAdd.empty())
        return false;
    model = added_;
    cloud = 0;
    added_ = UINT32_MAX;
    const auto &asset = scene.models.at(model);
    if (asset->removed)
        return false;
    if (asset->data.gaussian)
    {
        const auto &parts = scene.displayCloudParts;
        auto latest = std::find_if(parts.rbegin(), parts.rend(), [&](const auto &p) { return p.owner == model; });
        if (latest == parts.rend())
            return false;
        cloud = latest->id;
        model = UINT32_MAX;
    }
    return true;
}
void SceneImport::Controls(Scene &scene, bool zh, float s)
{
    try
    {
        ImGui::BeginDisabled(Busy());
        const bool add = ImGui::Button(zh ? "添加对象…###Addobject" : "Add object...###Addobject");
        ImGui::SameLine();
        if (ImGui::Button(zh ? "合成高斯 + 网格…###BuildGaussianmesh"
                             : "Build Gaussian + mesh...###BuildGaussianmesh"))
        {
            error_.clear();
            ImGui::OpenPopup(zh ? "合成高斯 + 网格###HybridAsset" : "Build Gaussian + mesh###HybridAsset");
        }
        ImGui::Checkbox(zh ? "放在相机前方###Placeinfrontofcamera"
                           : "Place in front of camera###Placeinfrontofcamera",
                        &placeInView_);
        ImGui::EndDisabled();
        if (add)
        {
            const auto p = OpenFile(objectsFilter);
            if (!p.empty())
            {
                if (placeInView_)
                    ImportInView(scene, p);
                else
                    Import(scene, p);
            }
        }
    }
    catch (const std::exception &e)
    {
        notice_ = Notice::Failure;
        message_ = e.what();
    }
    Wizard(scene, zh, s);
    switch (notice_)
    {
    case Notice::None:
        break;
    case Notice::Loading:
        ImGui::TextUnformatted(zh ? "正在导入…" : "Importing...");
        ImGui::SameLine();
        if (target_ && ImGui::Button(zh ? "取消添加###CancelAdd" : "Cancel insertion###CancelAdd"))
            Cancel();
        break;
    case Notice::Added:
        ImGui::TextWrapped(zh ? "已添加到 %s" : "Added to %s", message_.c_str());
        break;
    case Notice::Failure:
        ImGui::TextWrapped(zh ? "无法导入，请检查文件及其格式。%s" : "Import failed. %s", message_.c_str());
        break;
    case Notice::Incompatible:
        ImGui::TextWrapped("%s", zh ? "高斯格式不兼容，请改用带代理网格的 GLB。"
                                    : "Gaussian formats differ. Use a hybrid GLB with a separate proxy.");
        break;
    case Notice::Cancelled:
        ImGui::TextWrapped("%s", zh ? "已取消添加到场景。" : "Scene insertion cancelled.");
        break;
    }
}
void SceneImport::Wizard(Scene &scene, bool zh, float s)
{
    const auto screen = ImGui::GetIO().DisplaySize;
    const float width = (std::min)(660 * s, screen.x * .94f);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {.5f, .5f});
    ImGui::SetNextWindowSizeConstraints({width, 0}, {width, screen.y * .91f});
    ImGui::SetNextWindowBgAlpha(.98f);
    if (!ImGui::BeginPopupModal(zh ? "合成高斯 + 网格###HybridAsset" : "Build Gaussian + mesh###HybridAsset",
                                nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    auto pathButton = [&](const char *english, const char *chinese, fs::path &path, const wchar_t *filter)
    {
        ImGui::PushID(english);
        const auto label = zh ? chinese : english;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(143 * s);
        const auto display = path.empty() ? (zh ? "选择文件…" : "Browse...") : Utf8(path.filename());
        const bool pressed = ImGui::Button(display.c_str(), {-1, 0});
        if (ImGui::IsItemHovered() && !path.empty())
            ImGui::SetTooltip("%s", Utf8(path).c_str());
        ImGui::PopID();
        if (!pressed)
            return false;
        auto p = OpenFile(filter, path);
        if (p.empty())
            return false;
        path = std::move(p);
        return true;
    };
    try
    {
        fs::path cloud = inputs_.ply;
        if (pathButton("Gaussian PLY", "高斯点云", cloud, plyFilter))
        {
            auto next = hybrid::Inspect(cloud);
            if (!inputs_.ply.empty())
                inputs_ = {};
            inputs_.ply = cloud;
            schema_ = std::move(next);
            inputs_.linearAlbedoTexture = schema_.materialRef;
            FindProxy(inputs_);
            error_.clear();
        }
        if (pathButton("Mesh with UVs", "带 UV 的网格", inputs_.mesh, meshFilter))
            FindMaterials(inputs_, inputs_.mesh.parent_path());
        pathButton("Albedo map", "反照率贴图", inputs_.albedo, imagesFilter);
        pathButton("Roughness map", "粗糙度贴图", inputs_.roughness, imagesFilter);
        pathButton("Metallic map", "金属度贴图", inputs_.metallic, imagesFilter);
        ImGui::Checkbox(zh ? "反照率贴图为线性 RGB###AlbedotexturecontainslinearRGB"
                           : "Albedo texture contains linear RGB###AlbedotexturecontainslinearRGB",
                        &inputs_.linearAlbedoTexture);
        ImGui::SameLine();
        ImGui::Checkbox(zh ? "点与网格一起翻转 Z###MirrorbothinputsonZ"
                           : "Mirror both inputs on Z###MirrorbothinputsonZ",
                        &inputs_.mirrorZ);
        if (schema_.points)
        {
            ImGui::SeparatorText(zh ? "点云字段" : "Point attributes");
            ImGui::Text("%s · %u %s", schema_.materialRef ? "MaterialRefGS" : "PLY", schema_.points,
                        zh ? "个高斯" : "Gaussians");
            const char *enc[] = {zh ? "线性" : "Linear", zh ? "exp（对数缩放）" : "exp (log scale)",
                                 "sigmoid (logit)",      "UNorm8",
                                 "sRGB 8-bit",           "SH DC"};
            for (size_t k = 0; k < schema_.bindings.size(); ++k)
            {
                const auto &ch = hybrid::channels[k];
                auto &b = schema_.bindings[k];
                ImGui::PushID(int(k));
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(zh ? ch.chinese : ch.label);
                const float width =
                    (std::max)(40.f, (ImGui::GetContentRegionAvail().x - 99 * s - 124 * s) / 4 - 4 * s);
                for (size_t j = 0; j < strlen(ch.components); ++j)
                {
                    if (!j)
                        ImGui::SameLine(99 * s);
                    else
                        ImGui::SameLine(0, 3 * s);
                    char name[]{ch.components[j], 0};
                    FieldMenu(name, b.field[j], schema_.properties, zh, width);
                }
                if (k != size_t(hybrid::Semantic::Position) && k != size_t(hybrid::Semantic::Normal) &&
                    k != size_t(hybrid::Semantic::Rotation))
                {
                    ImGui::SameLine(99 * s + 4 * (width + 3 * s));
                    ImGui::SetNextItemWidth(-1);
                    int e = int(b.encoding);
                    if (ImGui::Combo("##encoding", &e, enc, IM_ARRAYSIZE(enc)))
                        b.encoding = hybrid::Encoding(e);
                }
                ImGui::PopID();
            }
            ImGui::TextWrapped(
                "%s", zh ? "旋转按 W X Y Z。法线留空时使用高斯盘朝向。三轴尺度取最大的两个轴作为盘面。"
                         : "Quaternion order is W X Y Z. Empty normals use the splat plane. Three radii use "
                           "the two largest axes.");
            if (schema_.bindings[size_t(hybrid::Semantic::Albedo)].encoding == hybrid::Encoding::ShDC)
                ImGui::TextWrapped("%s", zh ? "SH DC 是外观颜色，用作反照率时是近似值。"
                                            : "SH DC is appearance color and only approximates material albedo.");
        }
        if (!error_.empty())
            ImGui::TextWrapped(zh ? "无法合成，请检查输入。%s" : "Cannot build hybrid asset. %s", error_.c_str());
        ImGui::Separator();
        bool ready = schema_.points && !inputs_.mesh.empty() && !inputs_.albedo.empty() &&
                     !inputs_.roughness.empty() && !inputs_.metallic.empty();
        for (size_t k = 0; ready && k < schema_.bindings.size(); ++k)
        {
            const auto &ch = hybrid::channels[k];
            const auto &names = schema_.bindings[k].field;
            if (ch.optional &&
                std::all_of(names.begin(), names.end(), [](const auto &name) { return name.empty(); }))
                continue;
            for (size_t j = 0; j < strlen(ch.components); ++j)
            {
                if (k == size_t(hybrid::Semantic::Scale) && j == 2)
                    continue;
                if (!names[j].empty())
                    continue;
                ImGui::Text("%s %s %c", zh ? "请选择字段" : "Select a field for", zh ? ch.chinese : ch.label,
                            ch.components[j]);
                ready = false;
                break;
            }
        }
        ImGui::BeginDisabled(!ready || Busy());
        bool save = ImGui::Button(zh ? "另存 GLB 并添加###SaveGLBandadd" : "Save GLB and add###SaveGLBandadd");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(zh ? "取消###Cancel" : "Cancel###Cancel"))
            ImGui::CloseCurrentPopup();
        if (save)
        {
            auto hint = inputs_.mesh.parent_path() / (inputs_.mesh.parent_path().filename().wstring() + L".glb");
            auto out = SaveHybridFile(hint);
            if (!out.empty())
            {
                if (placeInView_)
                    BuildHybridInView(scene, out);
                else
                    BuildHybrid(scene, out);
                ImGui::CloseCurrentPopup();
            }
        }
    }
    catch (const std::exception &e)
    {
        error_ = e.what();
    }
    ImGui::EndPopup();
}
