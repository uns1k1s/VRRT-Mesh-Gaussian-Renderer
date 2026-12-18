#include "SceneEditor.h"
#include "../renderer/core/Renderer.h"
#include "../renderer/pipeline/Pipeline.h"
#include "../renderer/scene/ShadowCapacity.h"
#include "imgui.h"
#include "ImGuizmo.h"
#include <algorithm>
#include <cfloat>
#include <cctype>
#include <cmath>

using namespace DirectX;
namespace
{
const char *LightName(LightType type, bool zh)
{
    switch (type)
    {
    case LightType::Point:
        return zh ? "点光" : "Point";
    case LightType::Spot:
        return zh ? "聚光" : "Spot";
    case LightType::Directional:
        return zh ? "方向光" : "Directional";
    case LightType::RectArea:
        return zh ? "矩形光" : "Rect";
    }
    return "";
}
bool DeletePressed()
{
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput &&
           !ImGui::IsAnyItemActive() && !ImGuizmo::IsUsing() &&
           !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && ImGui::IsKeyPressed(ImGuiKey_Delete, false);
}

constexpr LightType lightTypes[]{LightType::Point, LightType::Spot, LightType::RectArea, LightType::Directional};

// Mirror the renderer's shadow allocation preflight before committing a GUI edit.
bool CanCast(const Scene &scene, const RenderSettings &settings, const LightDesc &next, const Light *editing)
{
    if (!next.enabled || !next.castShadows || settings.shadowMode == 2)
        return true;
    const bool point = next.type == LightType::Point && settings.PointShadowMapsNeeded();
    const bool spot = next.type == LightType::Spot && settings.SpotShadowMapsNeeded();
    const bool sun = next.type == LightType::Directional && settings.DirectionalShadowsNeeded();
    if (!point && !spot && !sun)
        return true;
    uint32_t count = 1;
    scene.Lights().ForEach(
        [&](const Light &light)
        {
            const auto d = light.GetDesc();
            if (&light != editing && d.type == next.type && d.enabled && d.castShadows)
                ++count;
        });
    try
    {
        PlanShadowArray("Editor", sun ? settings.shadowMapResolution : settings.localShadowMapResolution, count,
                        point ? 6 : 1);
    }
    catch (const ShadowCapacityError &)
    {
        return false;
    }
    return true;
}

struct EditorView
{
    Camera const &camera;
    ImVec2 size;
    XMMATRIX view, projection, viewProjection, inverse;
    EditorView(const Camera &cam, ImVec2 viewport)
        : camera(cam), size(viewport), view(cam.View()), projection(cam.Proj(viewport.x / viewport.y)),
          viewProjection(view * projection), inverse(XMMatrixInverse(nullptr, viewProjection))
    {
    }
    bool Screen(FXMVECTOR p, ImVec2 &screen) const
    {
        auto h = XMVector4Transform(XMVectorSetW(p, 1), viewProjection);
        if (XMVectorGetW(h) <= 0 || XMVectorGetZ(h) < .001f || XMVectorGetZ(h) > XMVectorGetW(h))
            return false;
        h /= XMVectorGetW(h);
        screen = {(1 + XMVectorGetX(h)) * size.x * .5f, (1 - XMVectorGetY(h)) * size.y * .5f};
        return true;
    }
    XMVECTOR Direction(ImVec2 mouse) const
    {
        const auto nearPoint =
            XMVector3TransformCoord(XMVectorSet(2 * mouse.x / size.x - 1, 1 - 2 * mouse.y / size.y, 0, 1), inverse);
        return XMVector3Normalize(nearPoint - camera.eye);
    }
    void Line(ImDrawList *draw, FXMVECTOR a, FXMVECTOR b, ImU32 color) const
    {
        ImVec2 p, q;
        if (Screen(a, p) && Screen(b, q))
            draw->AddLine(p, q, color, 1.6f);
    }
};

void DirectionalGuide(const EditorView &view, ImDrawList *draw, const LightDesc &light, const XMFLOAT4 &base,
                      float length)
{
    const auto origin = XMLoadFloat3(&light.position);
    const auto offset = XMVectorSet(0, 0, -length, 0);
    const auto forward = XMVector3Rotate(offset, XMLoadFloat4(&base));
    const auto color = IM_COL32(255, 208, 115, 245);
    auto previous = origin + XMVector3TransformNormal(forward, XMMatrixRotationY(XMConvertToRadians(-10.f)));
    for (int i = -8; i <= 10; i += 2)
    {
        const auto point =
            origin + XMVector3TransformNormal(forward, XMMatrixRotationY(XMConvertToRadians(float(i))));
        view.Line(draw, previous, point, color);
        previous = point;
    }
    view.Line(draw, origin, origin + XMVector3Rotate(offset, XMLoadFloat4(&light.rotation)), color);
}

void LightIcon(ImDrawList *draw, ImVec2 p, float r, LightType type, ImU32 color, bool selected)
{
    const auto pt = [&](float x, float y) { return ImVec2(p.x + x * r, p.y + y * r); };
    draw->AddCircleFilled(p, r, IM_COL32(19, 24, 30, 228));
    draw->AddCircle(p, r, selected ? IM_COL32_WHITE : color, 24, selected ? 2.5f : 1.5f);
    if (type == LightType::Spot)
    {
        draw->AddTriangle(pt(-.45f, -.42f), pt(.69f, -.14f), pt(.02f, .63f), color, 1.8f);
        draw->AddLine(pt(-.55f, -.02f), pt(-.15f, -.55f), color, 2);
    }
    else if (type == LightType::RectArea)
        draw->AddRect(pt(-.56f, -.36f), pt(.56f, .36f), color, 0.f, 2.f);
    else if (type == LightType::Directional)
    {
        draw->AddCircle(p, r * .31f, color, 14, 1.8f);
        for (int i = 0; i < 8; ++i)
        {
            const float x = cosf(i * XM_PIDIV4), y = sinf(i * XM_PIDIV4);
            draw->AddLine(pt(x * .48f, y * .48f), pt(x * .72f, y * .72f), color, 1.4f);
        }
    }
    else
    {
        draw->AddCircle(pt(0, -.14f), r * .36f, color, 16, 1.8f);
        draw->AddLine(pt(-.17f, .22f), pt(-.13f, .46f), color, 1.6f);
        draw->AddLine(pt(.17f, .22f), pt(.13f, .46f), color, 1.6f);
        draw->AddLine(pt(-.16f, .48f), pt(.16f, .48f), color, 1.8f);
    }
}

void SpotGuide(const EditorView &view, ImDrawList *draw, const LightDesc &d, float scale)
{
    const auto origin = XMLoadFloat3(&d.position);
    const auto rotation = XMMatrixRotationQuaternion(XMLoadFloat4(&d.rotation));
    const float z = XMVectorGetZ(XMVector3TransformCoord(origin, view.view));
    const float length = (std::min)(d.range, 150.f * scale * z / (view.size.y * view.projection.r[1].m128_f32[1]));
    if (length <= 0)
        return;
    const auto center = origin - rotation.r[2] * length;
    const float radius = length * tanf(XMConvertToRadians(d.outerConeAngle));
    constexpr ImU32 color = IM_COL32(255, 202, 110, 220);
    auto ring = [&](int i)
    {
        float a = i * XM_2PI / 32;
        return center + (rotation.r[0] * cosf(a) + rotation.r[1] * sinf(a)) * radius;
    };
    for (int i = 0; i < 32; ++i)
    {
        view.Line(draw, ring(i), ring(i + 1), color);
        if (i % 8 == 0)
            view.Line(draw, origin, ring(i), color);
    }
}
} // namespace

void SceneEditor::CancelDrag()
{
    ImGuizmo::Enable(false);
}

bool SceneEditor::SelectedPose(const Scene &scene, XMMATRIX &pose) const
{
    if (light_)
    {
        const auto desc = light_->GetDesc();
        pose = XMMatrixRotationQuaternion(XMLoadFloat4(&desc.rotation));
        pose.r[3] = XMVectorSetW(XMLoadFloat3(&desc.position), 1);
        return true;
    }
    const auto *object = objects_.Find(object_);
    if (object)
        pose = EditorObjects::Pose(scene, *object);
    return object != nullptr;
}

void SceneEditor::ApplyPose(Scene &scene, RendererState &renderer, FXMMATRIX before, CXMMATRIX after)
{
    if (XMMatrixIsNaN(after) || XMMatrixIsInfinite(after))
        return;
    const bool translationOnly = XMVector4Equal(before.r[0], after.r[0]) &&
                                 XMVector4Equal(before.r[1], after.r[1]) && XMVector4Equal(before.r[2], after.r[2]);
    if (light_)
    {
        auto d = light_->GetDesc();
        XMStoreFloat3(&d.position, after.r[3]);
        if (!translationOnly)
        {
            if (scene.sunMotion.light == light_)
                scene.sunMotion.playing = false;
            XMStoreFloat4(&d.rotation, XMQuaternionNormalize(XMQuaternionRotationMatrix(after)));
        }
        if (ImGuizmo::IsUsing() || (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::GetIO().WantTextInput))
            light_->Animate(d);
        else
            light_->SetDesc(d);
        return;
    }
    if (auto *object = objects_.Find(object_))
    {
        auto delta = XMMatrixTranslationFromVector(after.r[3] - before.r[3]);
        if (!translationOnly)
        {
            auto a = before, b = after;
            a.r[3] = b.r[3] = XMVectorSet(0, 0, 0, 1);
            XMVECTOR determinant;
            const auto inverse = XMMatrixInverse(&determinant, a);
            const float oldDet = XMVectorGetX(determinant), newDet = XMVectorGetX(XMMatrixDeterminant(b));
            if (!std::isfinite(oldDet) || !std::isfinite(newDet) || oldDet == 0.f || newDet == 0.f)
                return;
            delta = inverse * b;
            // Invert only the linear part. A general 4x4 inverse can round an affine w away from 1.
            for (int axis = 0; axis < 3; ++axis)
                delta.r[axis] = XMVectorSetW(delta.r[axis], 0.f);
            delta.r[3] = XMVectorSetW(after.r[3] - XMVector3TransformNormal(before.r[3], delta), 1.f);
            if (XMMatrixIsNaN(delta) || XMMatrixIsInfinite(delta))
                return;
        }
        EditorObjects::Transform(scene, renderer, *object, delta);
    }
}

void SceneEditor::DeleteControls(Scene &scene, RendererState &renderer, bool zh, float scale)
{
    const char *title = zh ? "确认删除###ConfirmDelete" : "Confirm deletion###ConfirmDelete";
    const auto *item = objects_.Find(object_);
    const bool ready = !importer_.Busy() && scene.pendingAdd.empty() && scene.pendingRemoves.empty();
    if (!light_)
    {
        const bool enabled = item && ready && !ImGuizmo::IsUsing();
        ImGui::BeginDisabled(!enabled);
        const bool pressed = ImGui::Button(zh ? "删除物体###Delete" : "Delete Object###Delete");
        ImGui::EndDisabled();
        if (enabled && (pressed || DeletePressed()))
        {
            const auto anchor = item->parts.empty() ? ObjectHandle{} : item->parts.front().object;
            pendingDelete_ = {object_, anchor, scene.Identity(), scene.topologyVersion, scene.displayCloudLayout};
            ImGui::OpenPopup(title);
        }
    }
    if (!pendingDelete_.scene)
        return;
    const auto &request = pendingDelete_;
    const bool current =
        item && ready && !light_ && request.id == object_ && request.scene == scene.Identity() &&
        request.topology == scene.topologyVersion && request.clouds == scene.displayCloudLayout &&
        (request.id.cloud || (!item->parts.empty() && item->parts.front().object == request.anchor &&
                              scene.AliveObject(request.anchor)));
    const auto display = ImGui::GetIO().DisplaySize;
    const float width = (std::min)(400 * scale, display.x * .9f);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, {.5f, .5f});
    ImGui::SetNextWindowSizeConstraints({width, 0}, {width, display.y * .9f});
    if (!ImGui::BeginPopupModal(title, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
        return;

    bool cancel = !current || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (!cancel)
    {
        const auto model = item->id.model;
        const bool hybrid = model < scene.models.size() && scene.models[model]->data.materialRef;
        const char *type = item->id.cloud  ? (zh ? "高斯点云" : "Gaussian cloud")
                           : hybrid        ? (zh ? "高斯与代理网格" : "Gaussian and proxy mesh")
                           : item->id.root ? (zh ? "整个模型" : "Entire model")
                                           : (zh ? "网格实例或节点" : "Mesh instance or node");
        ImGui::TextWrapped("%s  /  %s", type, item->name.c_str());
        ImGui::Text(zh ? "子节点数量  %zu" : "Child nodes  %zu", item->childCount);
        if (!item->parts.empty())
            ImGui::Text(zh ? "涉及网格片段  %zu" : "Affected mesh parts  %zu", item->parts.size());
        ImGui::TextWrapped("%s", zh ? "仅从当前场景移除。源文件不会被更改。"
                                    : "Remove only from this scene. Source files stay untouched.");
        ImGui::Separator();
        cancel = ImGui::Button(zh ? "取消###Cancel" : "Cancel###Cancel", {120 * scale, 0});
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(147, 49, 54, 255));
        if (ImGui::Button(zh ? "确认删除###Remove" : "Delete###Remove", {120 * scale, 0}))
        {
            EditorObjects::Remove(scene, *item);
            object_ = {};
            feedback_ = Feedback::None;
            CancelDrag();
            renderer.temporalResetPending = true;
            cancel = true;
        }
        ImGui::PopStyleColor();
    }
    if (cancel)
    {
        pendingDelete_ = {};
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void SceneEditor::Inspector(Scene &scene, RendererState &renderer, const RenderSettings &settings, bool zh, float s)
{
    const ImVec2 viewport = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({viewport.x - 12 * s, 12 * s}, ImGuiCond_Appearing, {1, 0});
    ImGui::SetNextWindowSize({(std::min)(395 * s, viewport.x), 0}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({0, 0}, {viewport.x, viewport.y - 12 * s});
    ImGui::Begin(zh ? "场景编辑器###SceneEditor" : "Scene editor###SceneEditor", &open,
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse);
    ImGui::PushID("EditorTools");
    auto mode = [&](const char *label, bool active)
    {
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(64, 101, 146, 255));
        const bool pressed = ImGui::Button(label);
        if (active)
            ImGui::PopStyleColor();
        return pressed;
    };
    if (mode(zh ? "平移###Move" : "Move###Move", tool_ == Tool::Move || (light_ && tool_ == Tool::Scale)))
        tool_ = Tool::Move;
    ImGui::SameLine();
    if (mode(zh ? "旋转###Rotate" : "Rotate###Rotate", tool_ == Tool::Rotate))
        tool_ = Tool::Rotate;
    if (!light_)
    {
        ImGui::SameLine();
        if (mode(zh ? "缩放###Scale" : "Scale###Scale", tool_ == Tool::Scale))
            tool_ = Tool::Scale;
    }
    ImGui::SameLine();
    ImGui::Checkbox(zh ? "局部轴###Localaxes" : "Local axes###Localaxes", &local_);
    ImGui::SameLine();
    ImGui::Checkbox(zh ? "灯图标###Icons" : "Icons###Icons", &showLights_);
    ImGui::Separator();
    if (mode(zh ? "物体###Objects" : "Objects###Objects", !browseLights_))
        browseLights_ = false;
    ImGui::SameLine();
    if (mode(zh ? "光源###Lights" : "Lights###Lights", browseLights_))
        browseLights_ = true;
    if (browseLights_)
    {
        for (auto type : lightTypes)
        {
            if (type != LightType::Point)
                ImGui::SameLine();
            char label[64];
            std::snprintf(label, sizeof(label), "+ %s###AddLight%d", LightName(type, zh), int(type));
            if (!ImGui::Button(label))
                continue;
            LightDesc d;
            d.type = type;
            const auto cameraWorld = XMMatrixInverse(nullptr, scene.cam.View());
            const auto forward = cameraWorld.r[2];
            float distance = (std::clamp)(scene.cam.moveSpeed, 4 * scene.cam.nearZ, scene.cam.farZ * .5f);
            XMMATRIX selected;
            float z = 0;
            if (SelectedPose(scene, selected))
                z = XMVectorGetX(XMVector3Dot(selected.r[3] - scene.cam.eye, forward));
            else
                objects_.Pick(scene, scene.cam.eye, forward, &z);
            if (z > scene.cam.nearZ)
                distance = (std::clamp)(z * .75f, 2 * scene.cam.nearZ, scene.cam.farZ * .8f);
            XMStoreFloat3(&d.position, scene.cam.eye + forward * distance);
            auto basis = cameraWorld;
            basis.r[0] = -basis.r[0];
            basis.r[2] = -basis.r[2];
            basis.r[3] = XMVectorSet(0, 0, 0, 1);
            XMStoreFloat4(&d.rotation, XMQuaternionRotationMatrix(basis));
            d.range = (std::max)(distance * 5, .1f);
            d.intensity = type == LightType::Directional ? 3.f : (std::max)(.1f, 8 * distance * distance);
            d.castShadows = CanCast(scene, settings, d, nullptr);
            light_ = &scene.Lights().Create(d);
            object_ = {};
            feedback_ = d.castShadows ? Feedback::None : Feedback::NoShadow;
        }
        ImGui::BeginChild("LightList", {0, 93 * s}, ImGuiChildFlags_Borders);
        scene.Lights().ForEach(
            [&](Light &light)
            {
                char label[96];
                const auto id = static_cast<unsigned long long>(light.Identity().id);
                std::snprintf(label, sizeof(label), "%s #%llu###Light%llu", LightName(light.GetDesc().type, zh), id,
                              id);
                if (ImGui::Selectable(label, light_ == &light))
                {
                    light_ = &light;
                    object_ = {};
                    feedback_ = Feedback::None;
                }
            });
        ImGui::EndChild();
    }
    else
    {
        importer_.Controls(scene, zh, s);
        ImGui::SetNextItemWidth(-1);
        filterDirty_ |=
            ImGui::InputTextWithHint("##filter", zh ? "搜索物体" : "Filter objects", filter_, sizeof(filter_));
        ImGui::BeginChild("ObjectList", {0, 100 * s}, ImGuiChildFlags_Borders);
        ImGuiListClipper clip;
        const auto &objects = objects_.List();
        if (filterDirty_)
        {
            filterDirty_ = false;
            filteredObjects_.clear();
            const std::string_view filter(filter_);
            if (!filter.empty())
                for (size_t i = 0; i < objects.size(); ++i)
                {
                    const auto &name = objects[i].name;
                    if (std::search(name.begin(), name.end(), filter.begin(), filter.end(),
                                    [](unsigned char a, unsigned char b)
                                    { return std::tolower(a) == std::tolower(b); }) != name.end())
                        filteredObjects_.push_back(i);
                }
        }
        clip.Begin(static_cast<int>(*filter_ ? filteredObjects_.size() : objects.size()));
        while (clip.Step())
            for (int n = clip.DisplayStart; n < clip.DisplayEnd; ++n)
            {
                const size_t index = *filter_ ? filteredObjects_[n] : size_t(n);
                const auto &item = objects[index];
                const auto &id = item.id;
                ImGui::PushID(static_cast<int>(id.model));
                ImGui::PushID(id.node);
                ImGui::PushID(static_cast<int>(id.instance.index));
                ImGui::PushID(static_cast<int>(id.instance.generation));
                ImGui::PushID(static_cast<int>(id.cloud));
                ImGui::PushID(id.root);
                if (ImGui::Selectable(item.name.c_str(), item.id == object_))
                {
                    object_ = item.id;
                    light_ = nullptr;
                    feedback_ = Feedback::None;
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", item.name.c_str());
                for (int i = 0; i < 6; ++i)
                    ImGui::PopID();
            }
        ImGui::EndChild();
    }
    XMMATRIX pose;
    if (SelectedPose(scene, pose))
    {
        ImGui::Separator();
        const auto *object = light_ ? nullptr : objects_.Find(object_);
        if (object)
            ImGui::TextWrapped("%s", object->name.c_str());
        else
            ImGui::Text("%s #%llu", LightName(light_->GetDesc().type, zh),
                        (unsigned long long)light_->Identity().id);
        XMFLOAT4X4 matrix;
        XMStoreFloat4x4(&matrix, pose);
        float pos[3], angles[3], scale[3];
        ImGuizmo::DecomposeMatrixToComponents(&matrix._11, pos, angles, scale);
        const float oldAngles[]{angles[0], angles[1], angles[2]};
        ImGui::PushItemWidth(ImGui::GetWindowWidth() * .64f);
        const bool positionEdited =
            ImGui::DragFloat3(zh ? "位置###Position" : "Position###Position", pos, .01f, 0, 0, "%.3f");
        const bool angleEdited = ImGui::DragFloat3(zh ? "旋转 (°)###Rotationdeg" : "Rotation (deg)###Rotationdeg",
                                                   angles, .5f, 0, 0, "%.1f");
        bool scaleEdited = false;
        const float oldScale[]{scale[0], scale[1], scale[2]};
        if (object)
        {
            const float speed = (std::max)(.0001f, .01f * scale[0]);
            // DragFloat also accepts exact values with Ctrl+click.
            scaleEdited =
                uniformScale_
                    ? ImGui::DragFloat(zh ? "缩放比例###Scalefactor" : "Scale factor###Scalefactor", scale, speed,
                                       .0001f, FLT_MAX, "%.4g", ImGuiSliderFlags_AlwaysClamp)
                    : ImGui::DragFloat3(zh ? "缩放 XYZ###ScaleXYZ" : "Scale XYZ###ScaleXYZ", scale, speed, .0001f,
                                        FLT_MAX, "%.4g", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Checkbox(zh ? "等比输入###LinkXYZ" : "Link XYZ###LinkXYZ", &uniformScale_);
        }
        if (positionEdited || angleEdited || scaleEdited)
        {
            if (scaleEdited)
            {
                auto scaled = pose;
                for (int i = 0; i < 3; ++i)
                {
                    const int axis = uniformScale_ ? 0 : i;
                    if (oldScale[axis] > 0)
                        scaled.r[i] *= scale[axis] / oldScale[axis];
                }
                XMStoreFloat4x4(&matrix, scaled);
            }
            else if (angleEdited)
            {
                // Rotate the existing basis to preserve authored scale, shear and handedness.
                constexpr float origin[]{0, 0, 0}, unit[]{1, 1, 1};
                XMFLOAT4X4 oldRotation, newRotation;
                ImGuizmo::RecomposeMatrixFromComponents(origin, oldAngles, unit, &oldRotation._11);
                ImGuizmo::RecomposeMatrixFromComponents(origin, angles, unit, &newRotation._11);
                auto rotated =
                    pose * XMMatrixTranspose(XMLoadFloat4x4(&oldRotation)) * XMLoadFloat4x4(&newRotation);
                rotated.r[3] = pose.r[3];
                XMStoreFloat4x4(&matrix, rotated);
            }
            else
            {
                matrix._41 = pos[0];
                matrix._42 = pos[1];
                matrix._43 = pos[2];
            }
            ApplyPose(scene, renderer, pose, XMLoadFloat4x4(&matrix));
        }
        if (light_)
        {
            auto d = light_->GetDesc();
            bool emission =
                ImGui::ColorEdit3(zh ? "颜色###Color" : "Color###Color", &d.color.x, ImGuiColorEditFlags_Float);
            constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
            emission |= ImGui::DragFloat(zh ? "强度###Intensity" : "Intensity###Intensity", &d.intensity, .1f, 0.f,
                                         1e9f, "%.3f", clamp);
            bool edit = false;
            if (d.type != LightType::Directional)
                edit |= ImGui::DragFloat(zh ? "范围###Range" : "Range###Range", &d.range, .05f, .0001f, 1e6f,
                                         "%.3f", clamp);
            if (d.type == LightType::Spot)
            {
                edit |= ImGui::DragFloat(zh ? "外锥角###Outercone" : "Outer cone###Outercone", &d.outerConeAngle,
                                         .2f, .1f, 89.9f, "%.1f", clamp);
                d.innerConeAngle = (std::min)(d.innerConeAngle, d.outerConeAngle);
                edit |= ImGui::DragFloat(zh ? "内锥角###Innercone" : "Inner cone###Innercone", &d.innerConeAngle,
                                         .2f, 0, d.outerConeAngle, "%.1f", clamp);
            }
            if (d.type == LightType::RectArea)
            {
                edit |= ImGui::DragFloat2(zh ? "宽 / 高###Size" : "Size###Size", &d.size.x, .02f, .001f, 1e5f,
                                          "%.3f", clamp);
                edit |= ImGui::Checkbox(zh ? "双面###Twosided" : "Two-sided###Twosided", &d.twoSided);
            }
            if (d.type == LightType::Directional)
            {
                edit |= ImGui::DragFloat(zh ? "角直径###Angulardiameter" : "Angular diameter###Angulardiameter",
                                         &d.angularDiameterDegrees, .05f, 0, 179.f, "%.2f", clamp);
                bool moving = scene.sunMotion.playing && scene.sunMotion.light == light_;
                if (ImGui::Checkbox(zh ? "播放太阳轨迹###Animatesun" : "Animate sun###Animatesun", &moving))
                {
                    if (moving)
                        scene.sunMotion.StartLight(*light_);
                    else
                        scene.sunMotion.playing = false;
                }
            }
            edit |= ImGui::Checkbox(zh ? "启用###Enabled" : "Enabled###Enabled", &d.enabled);
            ImGui::SameLine();
            edit |= ImGui::Checkbox(zh ? "投射阴影###Castshadows" : "Cast shadows###Castshadows", &d.castShadows);
            if (edit || emission)
            {
                if (CanCast(scene, settings, d, light_))
                {
                    try
                    {
                        if (!edit && ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::GetIO().WantTextInput)
                            light_->Animate(d);
                        else
                            light_->SetDesc(d);
                        feedback_ = Feedback::None;
                    }
                    catch (const std::invalid_argument &)
                    {
                        feedback_ = Feedback::Invalid;
                    }
                }
                else
                    feedback_ = Feedback::Full;
            }
            if (ImGui::Button(zh ? "删除光源###DeleteLight" : "Delete light###DeleteLight") || DeletePressed())
            {
                CancelDrag();
                if (scene.sunMotion.light == light_)
                {
                    scene.sunMotion.playing = false;
                    scene.sunMotion.light = nullptr;
                }
                scene.Lights().Remove(*light_);
                light_ = nullptr;
                feedback_ = Feedback::None;
            }
        }
        ImGui::PopItemWidth();
    }
    else
        ImGui::TextDisabled("%s",
                            zh ? "点选画面中的物体或灯图标" : "Click an object or light icon in the viewport");
    DeleteControls(scene, renderer, zh, s);
    if (feedback_ == Feedback::Invalid)
        ImGui::TextWrapped("%s", zh ? "请输入有效的灯光数值" : "Enter a valid light value");
    if (feedback_ == Feedback::Full)
        ImGui::TextWrapped("%s", zh ? "已达当前阴影贴图容量" : "Shadow map capacity reached");
    if (feedback_ == Feedback::NoShadow)
        ImGui::TextWrapped("%s",
                           zh ? "灯已创建，阴影贴图容量已满" : "Light created with shadows off (shadow maps full)");
    ImGui::PopID();
    ImGui::End();
}

void SceneEditor::Viewport(Scene &scene, RendererState &renderer, float scale)
{
    const auto &io = ImGui::GetIO();
    const EditorView view(scene.cam, io.DisplaySize);
    auto *draw = ImGui::GetBackgroundDrawList();
    const float radius = 11.f * scale;
    Light *hoverLight = nullptr;
    float best = FLT_MAX, bestDepth = FLT_MAX;
    if (showLights_)
        scene.Lights().ForEach(
            [&](Light &light)
            {
                const auto d = light.GetDesc();
                const auto origin = XMLoadFloat3(&d.position);
                ImVec2 p;
                if (!view.Screen(origin, p) || p.x < -radius || p.x > view.size.x + radius || p.y < -radius ||
                    p.y > view.size.y + radius)
                    return;
                const float dx = p.x - io.MousePos.x, dy = p.y - io.MousePos.y;
                const float distance = dx * dx + dy * dy,
                            z = XMVectorGetZ(XMVector3TransformCoord(origin, view.view));
                if (distance <= radius * radius && (distance < best || (distance == best && z < bestDepth)))
                {
                    hoverLight = &light;
                    best = distance;
                    bestDepth = z;
                }
                auto color = ImGui::ColorConvertFloat4ToU32(
                    {.35f + .65f * d.color.x, .35f + .65f * d.color.y, .35f + .65f * d.color.z, 1});
                LightIcon(draw, p, radius, d.type, d.enabled ? color : IM_COL32(135, 139, 144, 255),
                          light_ == &light);
                if (light_ == &light && d.type == LightType::Spot)
                    SpotGuide(view, draw, d, scale);
                if (light_ == &light && d.type == LightType::Directional)
                {
                    const auto &orbit = scene.sunMotion;
                    const auto base = orbit.playing && orbit.light == light_ ? orbit.initialRotation : d.rotation;
                    const float length = 180 * scale * z / (view.size.y * view.projection.r[1].m128_f32[1]);
                    DirectionalGuide(view, draw, d, base, length);
                }
            });
    const auto op = tool_ == Tool::Rotate             ? ImGuizmo::ROTATE
                    : tool_ == Tool::Scale && !light_ ? ImGuizmo::SCALE
                                                      : ImGuizmo::TRANSLATE;
    XMMATRIX pose;
    bool handleHit = false;
    ImVec2 center;
    if (SelectedPose(scene, pose) && view.Screen(pose.r[3], center))
    {
        XMFLOAT4X4 v, p, m;
        XMStoreFloat4x4(&v, view.view);
        XMStoreFloat4x4(&p, view.projection);
        XMStoreFloat4x4(&m, pose);
        ImGuizmo::SetRect(0, 0, view.size.x, view.size.y);
        ImGuizmo::SetOrthographic(false);
        if (ImGuizmo::Manipulate(&v._11, &p._11, op,
                                 local_ || op == ImGuizmo::SCALE ? ImGuizmo::LOCAL : ImGuizmo::WORLD, &m._11))
            ApplyPose(scene, renderer, pose, XMLoadFloat4x4(&m));
        handleHit = ImGuizmo::IsUsing() || ImGuizmo::IsOver(op);
    }
    if (!handleHit && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) && !ImGui::IsAnyItemActive() &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        light_ = hoverLight;
        object_ = {};
        feedback_ = Feedback::None;
        if (light_)
        {
            browseLights_ = true;
            ImGui::SetWindowFocus("###SceneEditor");
        }
        else if (auto *hit = objects_.Pick(scene, scene.cam.eye, view.Direction(io.MousePos)))
        {
            object_ = hit->id;
            browseLights_ = false;
            ImGui::SetWindowFocus("###SceneEditor");
        }
    }
}

void SceneEditor::Frame(Pipeline &pipeline, RendererState &renderer, bool zh, float scale)
{
    if (!open)
        return;
    auto &scene = pipeline.Scene();
    if (scene_ != scene.Identity())
    {
        scene_ = scene.Identity();
        light_ = nullptr;
        object_ = {};
        filter_[0] = 0;
        feedback_ = Feedback::None;
        CancelDrag();
    }
    if (light_ && !light_->IsAlive())
        light_ = nullptr;
    if (objects_.Refresh(scene))
    {
        filterDirty_ = true;
        if (!objects_.Find(object_))
            object_ = {};
    }
    ModelHandle imported;
    uint64_t cloud;
    if (importer_.TakeSelection(scene, imported, cloud))
    {
        const auto &list = objects_.List();
        const auto it = std::find_if(list.rbegin(), list.rend(), [&](const auto &entry)
                                     { return cloud ? entry.id.cloud == cloud : entry.id.model == imported; });
        if (it != list.rend())
        {
            object_ = it->id;
            light_ = nullptr;
            browseLights_ = false;
            filter_[0] = 0;
            filterDirty_ = true;
        }
    }
    ImGuizmo::BeginFrame();
    ImGuizmo::Enable(true);
    Inspector(scene, renderer, pipeline.Settings(), zh, scale);
    if (open && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))
        Viewport(scene, renderer, scale);
    else
        CancelDrag();
}
