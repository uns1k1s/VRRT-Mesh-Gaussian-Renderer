#include "SceneEditorObjects.h"
#include "../renderer/core/Renderer.h"
#include <DirectXCollision.h>
#include <filesystem>
#include <map>
#include <tuple>

using namespace DirectX;
namespace
{
std::string AssetName(const std::string &path)
{
    const auto name = std::filesystem::u8path(path).stem().u8string();
    return {name.begin(), name.end()};
}

// Only an animated object that was actually edited needs this additional transform.
struct EditedAnimation
{
    std::function<void(float, XMFLOAT4X4 &)> original;
    XMFLOAT4X4 offset;
    void operator()(float time, XMFLOAT4X4 &pose) const
    {
        original(time, pose);
        XMStoreFloat4x4(&pose, XMLoadFloat4x4(&pose) * XMLoadFloat4x4(&offset));
    }
};

const DisplayCloudPart *CloudPart(const Scene &scene, uint64_t id)
{
    for (const auto &part : scene.displayCloudParts)
        if (part.id == id)
            return &part;
    return nullptr;
}

float PickCloud(const Scene &scene, const DisplayCloudPart &part, FXMVECTOR origin, FXMVECTOR direction,
                float closest)
{
    const auto placement = XMLoadFloat4x4(&part.placement);
    const auto bounds = part.bounds.Transform(placement);
    float entry;
    if (!bounds.Valid() || !BoundingBox(bounds.center, bounds.extents).Intersects(origin, direction, entry) ||
        entry > closest)
        return closest;
    const auto &cloud = scene.gaussians.front();
    const float scale = cloud.materialSurfels ? 1.f : kDisplayGaussianScale;
    // Standalone material surfels are stored in world space for G-buffer intersection.
    const auto inv = cloud.materialSurfels ? XMMatrixIdentity() : XMMatrixInverse(nullptr, placement);
    const auto start = XMVector3TransformCoord(origin, inv) / scale;
    const auto ray = XMVector3Normalize(XMVector3TransformNormal(direction, inv));
    auto dot = [](FXMVECTOR a, FXMVECTOR b) { return XMVectorGetX(XMVector3Dot(a, b)); };
    for (size_t i = part.first; i < size_t(part.first) + part.count; ++i)
    {
        if (cloud.opacity[i] < 1.f / 255.f)
            continue;
        const auto v = start - XMLoadFloat4(&cloud.pos[i]);
        const float *c = cloud.cov3d.data() + i * 9;
        const float radius2 = 9 * (c[0] + c[4] + c[8]);
        const float along = -dot(v, ray);
        if (radius2 <= 0 || (along < 0 && dot(v, v) > radius2) || dot(v + ray * along, v + ray * along) > radius2)
            continue;
        const float e = (std::max)(radius2 * 1e-8f, 1e-15f);
        const XMMATRIX covariance{XMVectorSet(c[0] + e, c[1], c[2], 0), XMVectorSet(c[3], c[4] + e, c[5], 0),
                                  XMVectorSet(c[6], c[7], c[8] + e, 0), XMVectorSet(0, 0, 0, 1)};
        const auto metric = XMMatrixInverse(nullptr, covariance);
        const auto weighted = XMVector3TransformNormal(ray, metric);
        const float a = dot(ray, weighted), b = dot(v, weighted),
                    k = dot(v, XMVector3TransformNormal(v, metric)) - 9;
        const float discriminant = b * b - a * k;
        if (!(a > 0 && discriminant >= 0))
            continue;
        const float root = sqrtf(discriminant);
        if (-b + root >= 0)
            closest = (std::min)(closest, (std::max)(0.f, (-b - root) * scale / a));
    }
    return closest;
}

MeshBounds LocalBounds(const MeshObject &mesh, int range)
{
    if (range < 0)
        return mesh.geometry ? mesh.geometry->bounds : MeshBounds{};
    const auto &part = mesh.mesh.sourceParts[range];
    return MeshBounds::FromMinMax(part.minimum, part.maximum);
}

MeshData EmptyBatch(const MeshData &source)
{
    MeshData mesh;
    mesh.modelMat = source.modelMat;
    mesh.pairedGlassShell = source.pairedGlassShell;
    mesh.assetTangents = source.assetTangents;
    return mesh;
}

void AppendTriangles(MeshData &mesh, const MeshData &source, size_t index)
{
    const uint32_t firstVertex = index ? source.sourceParts[index - 1].vertexEnd : 0;
    const uint32_t firstTriangle = index ? source.sourcePartEnds[index - 1] : 0;
    const auto offset = static_cast<uint32_t>(mesh.vertices.size());
    mesh.vertices.insert(mesh.vertices.end(), source.vertices.begin() + firstVertex,
                         source.vertices.begin() + source.sourceParts[index].vertexEnd);
    for (size_t k = size_t(firstTriangle) * 3; k < size_t(source.sourcePartEnds[index]) * 3; ++k)
        mesh.indicies.push_back(source.indicies[k] - firstVertex + offset);
    mesh.sourcePartEnds.push_back(static_cast<uint32_t>(mesh.indicies.size() / 3));
}

void AppendBatchPart(MeshData &mesh, const MeshData &source, size_t index)
{
    AppendTriangles(mesh, source, index);
    mesh.sourceParts.push_back(source.sourceParts[index]);
    mesh.sourceParts.back().vertexEnd = static_cast<uint32_t>(mesh.vertices.size());
}

void UpdateBatchBounds(MeshData &mesh)
{
    XMFLOAT3 low, high;
    VertexBounds(mesh, low, high);
    SetBoundsFromAABB(mesh, low, high);
}

void DetachAndMove(Scene &scene, ObjectHandle old, int node, XMFLOAT4X4 newModel)
{
    scene.RequestAdd(
        [=](Scene &s, ScenePreparation &builder, ID3D12GraphicsCommandList *commands)
        {
            const auto *batch = s.TryGetObject(old);
            if (!batch || !s.models.at(batch->modelHandle) || s.models[batch->modelHandle]->removed)
                return;
            auto &members = s.Model(batch->modelHandle).objects;
            const auto &source = batch->mesh;
            MeshData selected = EmptyBatch(source);
            MeshData remaining = EmptyBatch(source);
            size_t first = source.sourceParts.size();
            for (size_t i = 0; i < source.sourceParts.size(); ++i)
            {
                if (source.sourceParts[i].node == node)
                {
                    first = (std::min)(first, i);
                    AppendTriangles(selected, source, i);
                }
                else
                    AppendBatchPart(remaining, source, i);
            }
            if (selected.indicies.empty() || remaining.indicies.empty())
                return;
            UpdateBatchBounds(selected);
            UpdateBatchBounds(remaining);
            auto moved = builder.CreateObjectWithMaterial(std::move(selected), batch->materialIndex, commands);
            auto rest = builder.CreateObjectWithMaterial(std::move(remaining), batch->materialIndex, commands);
            moved.modelHandle = rest.modelHandle = batch->modelHandle;
            moved.rayProxy = rest.rayProxy = batch->rayProxy;
            rest.animate = batch->animate;
            moved.sourceNode = node;
            moved.sourceName = source.sourceParts[first].name;
            moved.mesh.modelMat = newModel;
            const auto movedHandle = s.AddObject(std::move(moved));
            const auto restHandle = s.AddObject(std::move(rest));
            std::replace(members.begin(), members.end(), old, restHandle);
            members.push_back(movedHandle);
            s.RequestRemoveObject(old); // existing frame-boundary path retires BLAS and material references
        });
}

void RemoveBatchedNode(Scene &scene, ObjectHandle batchHandle, int node)
{
    // A material batch may also contain triangles of unselected nodes.
    scene.RequestAdd(
        [batchHandle, node](Scene &s, ScenePreparation &builder, ID3D12GraphicsCommandList *commands)
        {
            const auto *batch = s.TryGetObject(batchHandle);
            if (!batch || batch->modelHandle >= s.models.size() || s.models[batch->modelHandle]->removed)
                return;
            auto &members = s.Model(batch->modelHandle).objects;
            auto it = std::find(members.begin(), members.end(), batchHandle);
            if (it == members.end())
                return;
            const auto &source = batch->mesh;
            MeshData remaining = EmptyBatch(source);
            for (size_t i = 0; i < source.sourceParts.size(); ++i)
                if (source.sourceParts[i].node != node)
                    AppendBatchPart(remaining, source, i);
            if (remaining.indicies.empty() || remaining.sourceParts.size() == source.sourceParts.size())
                return;
            UpdateBatchBounds(remaining);
            auto keep = builder.CreateObjectWithMaterial(std::move(remaining), batch->materialIndex, commands);
            keep.modelHandle = batch->modelHandle;
            keep.animate = batch->animate;
            keep.rayProxy = batch->rayProxy;
            *it = s.AddObject(std::move(keep));
            s.RequestRemoveObject(batchHandle);
        });
}
} // namespace

void EditorObjects::Remove(Scene &scene, const EditorObject &object)
{
    if (object.id.cloud)
    {
        if (const auto *part = CloudPart(scene, object.id.cloud))
        {
            if (part->owner == UINT32_MAX)
                scene.RemoveDisplayCloud(part->id);
            else
                scene.Remove(part->owner);
        }
        return;
    }
    if (object.id.model != UINT32_MAX)
    {
        const auto &model = scene.Model(object.id.model);
        if (object.id.root || model.data.materialRef)
        {
            scene.Remove(object.id.model);
            return;
        }
    }
    ObjectHandle previous;
    for (const auto &part : object.parts)
    {
        if (part.object == previous)
            continue;
        previous = part.object;
        auto *mesh = scene.TryGetObject(part.object);
        if (!mesh)
            continue;
        const auto &parts = mesh->mesh.sourceParts;
        if (part.range >= 0 &&
            std::any_of(parts.begin(), parts.end(), [&](const auto &p) { return p.node != object.id.node; }))
            RemoveBatchedNode(scene, part.object, object.id.node);
        else
            scene.RequestRemoveObject(part.object);
    }
}

bool EditorObjects::Refresh(const Scene &scene)
{
    if (scene_ == scene.Identity() && topology_ == scene.topologyVersion &&
        cloudLayout_ == scene.displayCloudLayout)
        return false;
    scene_ = scene.Identity();
    topology_ = scene.topologyVersion;
    cloudLayout_ = scene.displayCloudLayout;
    objects_.clear();
    std::map<std::tuple<ModelHandle, int, uint32_t>, size_t> groups;
    std::map<ModelHandle, size_t> children;
    for (size_t dense = 0; dense < scene.ObjectCount(); ++dense)
    {
        const auto handle = scene.HandleAt(dense);
        const auto &mesh = scene.ObjectAt(dense);
        auto add = [&](int node, const std::string &name, int range)
        {
            const bool standalone = mesh.modelHandle == UINT32_MAX;
            auto [it, inserted] =
                groups.try_emplace({mesh.modelHandle, node, standalone ? handle.index : 0u}, objects_.size());
            if (inserted)
            {
                if (!standalone)
                    ++children[mesh.modelHandle];
                std::string label = name;
                if (label.empty() && !standalone)
                    label = AssetName(scene.models[mesh.modelHandle]->path);
                if (label.empty())
                    label = handle == scene.floorHandle ? "Floor" : "Mesh";
                if (name.empty() && node >= 0)
                    label += " / " + std::to_string(node);
                if (standalone)
                    label += " #" + std::to_string(mesh.renderId);
                objects_.push_back(
                    {{mesh.modelHandle, node, standalone ? handle : ObjectHandle{}}, std::move(label), {}});
            }
            objects_[it->second].parts.push_back({handle, range});
        };
        if (mesh.rayProxy && mesh.modelHandle < scene.models.size() &&
            scene.models[mesh.modelHandle]->data.materialRef)
            add(-1, AssetName(scene.models[mesh.modelHandle]->path), -1);
        else if (mesh.mesh.sourceParts.empty())
            add(mesh.sourceNode, mesh.sourceName, -1);
        else
            for (size_t i = 0; i < mesh.mesh.sourceParts.size(); ++i)
            {
                const auto &part = mesh.mesh.sourceParts[i];
                add(part.node, part.name, static_cast<int>(i));
            }
    }
    for (const auto &[model, count] : children)
    {
        if (count < 2)
            continue;
        const auto &source = *scene.models[model];
        EditorObject root{{model, -1, {}, 0, true}, AssetName(source.path), {}, count};
        for (auto h : source.objects)
            if (scene.AliveObject(h))
                root.parts.push_back({h, -1});
        objects_.push_back(std::move(root));
    }
    for (const auto &part : scene.displayCloudParts)
        objects_.push_back({{UINT32_MAX, -1, {}, part.id}, AssetName(part.path), {}});

    std::unordered_map<std::string, unsigned> counts;
    for (const auto &item : objects_)
        ++counts[item.name];
    for (auto &item : objects_)
    {
        const auto &id = item.id;
        if (counts.at(item.name) > 1)
        {
            if (id.cloud)
                item.name += " [GS " + std::to_string(id.cloud) + "]";
            else if (id.model != UINT32_MAX)
            {
                item.name += " #" + std::to_string(id.model + 1);
                if (id.node >= 0)
                    item.name += "." + std::to_string(id.node);
            }
        }
        if (id.root)
            item.name = "[+] " + item.name + " (" + std::to_string(item.childCount) + ")";
    }
    return true;
}

const EditorObject *EditorObjects::Find(EditorObjectId id) const
{
    if (id.model == UINT32_MAX && !id.instance.IsValid() && !id.cloud)
        return nullptr;
    auto it = std::find_if(objects_.begin(), objects_.end(), [&](const auto &object) { return object.id == id; });
    return it == objects_.end() ? nullptr : &*it;
}

const EditorObject *EditorObjects::Pick(const Scene &scene, FXMVECTOR origin, FXMVECTOR direction,
                                        float *hitDistance) const
{
    float closest = FLT_MAX;
    const EditorObject *hit = nullptr;
    for (const auto &object : objects_)
    {
        if (object.id.root)
            continue;
        if (const auto *cloud = object.id.cloud ? CloudPart(scene, object.id.cloud) : nullptr)
        {
            const float distance = PickCloud(scene, *cloud, origin, direction, closest);
            if (distance < closest)
            {
                closest = distance;
                hit = &object;
            }
        }
        for (const auto &part : object.parts)
        {
            const auto *mesh = scene.TryGetObject(part.object);
            if (!mesh)
                continue;
            const auto matrix = XMLoadFloat4x4(&mesh->mesh.modelMat);
            const auto bounds = LocalBounds(*mesh, part.range).Transform(matrix);
            float entry;
            if (!bounds.Valid() ||
                !BoundingBox(bounds.center, bounds.extents).Intersects(origin, direction, entry) || entry > closest)
                continue;
            const MeshData *data = &mesh->mesh;
            if (data->vertices.empty() && mesh->geometry)
                scene.ForEachObject(
                    [&](ObjectHandle, const MeshObject &other)
                    {
                        if (other.geometry == mesh->geometry && !other.mesh.vertices.empty())
                            data = &other.mesh;
                    });
            if (data->vertices.empty())
                continue;
            XMVECTOR determinant;
            const auto inverse = XMMatrixInverse(&determinant, matrix);
            if (XMVectorGetX(determinant) == 0)
                continue;
            const auto start = XMVector3TransformCoord(origin, inverse);
            const auto localVector = XMVector3TransformNormal(direction, inverse);
            const float length = XMVectorGetX(XMVector3Length(localVector));
            if (!(length > 0))
                continue;
            const auto ray = localVector / length;
            const size_t first = part.range > 0 ? size_t(data->sourcePartEnds[part.range - 1]) * 3 : 0;
            const size_t last =
                part.range >= 0 ? size_t(data->sourcePartEnds[part.range]) * 3 : data->indicies.size();
            for (size_t i = first; i + 2 < last; i += 3)
            {
                auto vertex = [&](size_t at) { return XMLoadFloat3(&data->vertices[data->indicies[at]].pos); };
                float distance;
                if (TriangleTests::Intersects(start, ray, vertex(i), vertex(i + 1), vertex(i + 2), distance) &&
                    distance / length < closest)
                {
                    closest = distance / length;
                    hit = &object;
                }
            }
        }
    }
    if (hit && hitDistance)
        *hitDistance = closest;
    return hit;
}

XMMATRIX EditorObjects::Pose(const Scene &scene, const EditorObject &object)
{
    if (const auto *cloud = object.id.cloud ? CloudPart(scene, object.id.cloud) : nullptr)
    {
        auto pose = XMLoadFloat4x4(&cloud->placement);
        pose.r[3] = XMVector3TransformCoord(XMLoadFloat3(&cloud->bounds.center), pose);
        return pose;
    }
    XMVECTOR low = XMVectorReplicate(FLT_MAX), high = -low;
    XMFLOAT3 localLow{FLT_MAX, FLT_MAX, FLT_MAX}, localHigh{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    const MeshObject *first = nullptr;
    bool sameModel = true, hasBounds = false;
    for (const auto &part : object.parts)
    {
        auto *mesh = scene.TryGetObject(part.object);
        if (!mesh)
            continue;
        if (!first)
            first = mesh;
        else
            sameModel &= memcmp(&first->mesh.modelMat, &mesh->mesh.modelMat, sizeof(XMFLOAT4X4)) == 0;
        const auto local = LocalBounds(*mesh, part.range);
        if (!local.Valid())
            continue;
        hasBounds = true;
        auto c = XMLoadFloat3(&local.center), e = XMLoadFloat3(&local.extents);
        XMStoreFloat3(&localLow, XMVectorMin(XMLoadFloat3(&localLow), c - e));
        XMStoreFloat3(&localHigh, XMVectorMax(XMLoadFloat3(&localHigh), c + e));
        const auto bounds = local.Transform(XMLoadFloat4x4(&mesh->mesh.modelMat));
        c = XMLoadFloat3(&bounds.center);
        e = XMLoadFloat3(&bounds.extents);
        low = XMVectorMin(low, c - e);
        high = XMVectorMax(high, c + e);
    }
    if (!first)
        return XMMatrixIdentity();
    const auto matrix = XMLoadFloat4x4(&first->mesh.modelMat);
    auto frame = matrix;
    auto pivot = matrix.r[3];
    if (hasBounds)
        pivot = sameModel
                    ? XMVector3TransformCoord((XMLoadFloat3(&localLow) + XMLoadFloat3(&localHigh)) * .5f, matrix)
                    : (low + high) * .5f;
    frame.r[3] = XMVectorSetW(pivot, 1);
    return frame;
}

void EditorObjects::Transform(Scene &scene, RendererState &renderer, const EditorObject &object, FXMMATRIX delta)
{
    if (object.id.cloud)
    {
        scene.TransformDisplayCloud(object.id.cloud, delta);
        renderer.temporalResetPending = true;
        return;
    }
    if (object.id.model != UINT32_MAX && scene.Model(object.id.model).data.materialRef)
    {
        auto &source = scene.Model(object.id.model).data.model.parts.front().mesh;
        XMFLOAT4X4 pose;
        XMStoreFloat4x4(&pose, XMLoadFloat4x4(&source.modelMat) * delta);
        scene.SetTransform(object.id.model, pose);
        return;
    }
    ObjectHandle previous;
    for (const auto &part : object.parts)
    {
        // Refresh visits pieces of each draw batch consecutively.
        if (part.object == previous)
            continue;
        previous = part.object;
        auto *mesh = scene.TryGetObject(part.object);
        if (!mesh)
            continue;
        XMFLOAT4X4 pose;
        XMStoreFloat4x4(&pose, XMLoadFloat4x4(&mesh->mesh.modelMat) * delta);
        const auto &parts = mesh->mesh.sourceParts;
        if (part.range >= 0 &&
            std::any_of(parts.begin(), parts.end(), [&](const auto &p) { return p.node != object.id.node; }))
        {
            DetachAndMove(scene, part.object, object.id.node, pose);
            continue;
        }
        mesh->mesh.modelMat = pose;
        if (mesh->animate)
        {
            if (auto *edit = mesh->animate.target<EditedAnimation>())
                XMStoreFloat4x4(&edit->offset, XMLoadFloat4x4(&edit->offset) * delta);
            else
            {
                XMFLOAT4X4 offset;
                XMStoreFloat4x4(&offset, delta);
                mesh->animate = EditedAnimation{std::move(mesh->animate), offset};
            }
        }
        if (renderer.bunnyAnimPaused && part.object == scene.bunnyHandle)
            renderer.frozenBunnyMat = pose;
    }
}
