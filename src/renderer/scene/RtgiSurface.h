#pragma once
#include "Scene.h"

// A dense GPU table index is deliberately absent from the persistent key.
struct RtgiSurfaceKey
{
    ObjectHandle instance;
    uint64_t geometry = 0; // Immutable allocation identity doubles as geometry revision.
    uint32_t primitive = 0;
    XMFLOAT2 barycentrics{};
    XMFLOAT3 localPosition{};
    uint32_t material = 0;
    uint64_t materialRevision = 0, transformRevision = 0;
};

struct RtgiSceneRevisions
{
    uint64_t scene, topology, visibility, lights, environment;
};

enum class RtgiSurfaceChange
{
    Reject,
    Unchanged,
    Reevaluate,
    Reconnect
};

struct RtgiReconstructedPoint
{
    XMFLOAT3 position{}, geometricNormal{};
    uint32_t material = 0;
};

// Debug readback of a production key and direction sample for a single pixel.
// Byte layout is written by RtgiWriteSurfaceRecord in rtgi.hlsl.
struct RtgiSurfaceRecord
{
    uint64_t scene, geometry, materialRevision, transformRevision;
    uint32_t instance, generation, primitive, material;
    XMFLOAT2 barycentrics;
    XMFLOAT3 localPosition, geometricNormal, shadingNormal, outgoing, estimate;
    float connectionPdf;
    uint32_t flags;
};
static_assert(sizeof(RtgiSurfaceRecord) == 128 && offsetof(RtgiSurfaceRecord, connectionPdf) == 116);

inline RtgiSurfaceChange ReconstructRtgiPoint(const Scene &scene, const RtgiSurfaceKey &key,
                                              const RtgiSceneRevisions &previous, const RtgiSceneRevisions &current,
                                              RtgiReconstructedPoint &point)
{
    if (key.instance.ownerId != scene.Identity() || previous.scene != current.scene ||
        current.scene != scene.Identity())
        return RtgiSurfaceChange::Reject;
    const auto *object = scene.TryGetObject(key.instance);
    if (!object || !object->geometry || object->geometry->identity != key.geometry ||
        key.primitive >= object->mesh.indicies.size() / 3)
        return RtgiSurfaceChange::Reject;
    const auto &mesh = object->mesh;
    const size_t triangle = size_t(key.primitive) * 3;
    if (mesh.indicies[triangle] >= mesh.vertices.size() || mesh.indicies[triangle + 1] >= mesh.vertices.size() ||
        mesh.indicies[triangle + 2] >= mesh.vertices.size())
        return RtgiSurfaceChange::Reject;
    const auto a = XMLoadFloat3(&mesh.vertices[mesh.indicies[triangle]].pos);
    const auto b = XMLoadFloat3(&mesh.vertices[mesh.indicies[triangle + 1]].pos);
    const auto c = XMLoadFloat3(&mesh.vertices[mesh.indicies[triangle + 2]].pos);
    const auto bary = key.barycentrics;
    if (!std::isfinite(bary.x) || !std::isfinite(bary.y) || bary.x < 0 || bary.y < 0 || bary.x + bary.y > 1)
        return RtgiSurfaceChange::Reject;
    const auto model = XMLoadFloat4x4(&mesh.modelMat);
    const auto inverseTranspose = XMMatrixTranspose(XMMatrixInverse(nullptr, model));
    const auto e1 = b - a, e2 = c - a;
    XMStoreFloat3(&point.position, XMVector3TransformCoord(a + e1 * bary.x + e2 * bary.y, model));
    const auto normal = XMVector3TransformNormal(XMVector3Cross(e1, e2), inverseTranspose);
    XMStoreFloat3(&point.geometricNormal, XMVector3Normalize(normal));
    if (!MeshBounds::Finite(point.position) || !MeshBounds::Finite(point.geometricNormal) ||
        XMVectorGetX(XMVector3LengthSq(XMLoadFloat3(&point.geometricNormal))) == 0)
        return RtgiSurfaceChange::Reject;
    point.material = object->materialIndex;
    if (previous.topology != current.topology || previous.visibility != current.visibility ||
        key.transformRevision != object->transformRevision || previous.lights != current.lights ||
        key.materialRevision != scene.materialVersion || key.material != point.material)
        return RtgiSurfaceChange::Reconnect; // Material edits may alter MASK and require fresh visibility.
    if (previous.environment != current.environment)
        return RtgiSurfaceChange::Reevaluate;
    return RtgiSurfaceChange::Unchanged; // A changed outgoing direction still requires reevaluation.
}
