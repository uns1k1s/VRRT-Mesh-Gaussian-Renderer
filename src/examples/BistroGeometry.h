#pragma once
#include "../renderer/scene/Scene.h"
#include <map>

// The stock BistroInterior tableware FBX has only the outside of each cup.
// NRD-Sample adds a scaled inner instance in AddInnerGlassSurfaces. Build
// the matching air cavity before batching destroys per-cup bounds. At a stem
// the scaled copy can cross the outer wall, so its interior uses odd-even fill.
inline size_t AddBistroGlassCavity(GltfPart &part, const XMFLOAT3 &lo, const XMFLOAT3 &hi)
{
    const std::string_view name = part.sourceNodeName;
    if (part.material.dielectric.transmission <= 0 || !(name.starts_with("Bistro_Research_Interior_Glass_Wine_") ||
                                                        name.starts_with("Bistro_Research_Interior_Glass_Beer_") ||
                                                        name.starts_with("Bistro_Research_Interior_Glass_Water_")))
        return 0;
    constexpr float diameterReduction = .002f; // metres, NRD-Sample GLASS_THICKNESS
    const XMVECTOR size = XMLoadFloat3(&hi) - XMLoadFloat3(&lo);
    if ((std::min)({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z}) <= 2 * diameterReduction)
        return 0;
    const XMVECTOR scale = XMVectorDivide(size - XMVectorReplicate(diameterReduction), size);
    const XMVECTOR center = .5f * (XMLoadFloat3(&hi) + XMLoadFloat3(&lo));
    MeshData &mesh = part.mesh;
    const auto vertexCount = static_cast<uint32_t>(mesh.vertices.size());
    const auto indexCount = mesh.indicies.size();
    mesh.vertices.reserve(size_t(vertexCount) * 2);
    mesh.indicies.reserve(indexCount * 2);
    for (uint32_t i = 0; i < vertexCount; ++i)
    {
        Vertex inner = mesh.vertices[i];
        XMStoreFloat3(&inner.pos, XMVectorMultiplyAdd(XMLoadFloat3(&inner.pos) - center, scale, center));
        XMStoreFloat3(&inner.normal, -XMVector3Normalize(XMVectorDivide(XMLoadFloat3(&inner.normal), scale)));
        mesh.vertices.push_back(inner);
    }
    for (size_t i = 0; i < indexCount; i += 3)
    {
        mesh.indicies.push_back(mesh.indicies[i] + vertexCount);
        mesh.indicies.push_back(mesh.indicies[i + 2] + vertexCount);
        mesh.indicies.push_back(mesh.indicies[i + 1] + vertexCount);
    }
    mesh.pairedGlassShell = indexCount != 0;
    return indexCount / 3;
}

struct BistroBounds
{
    XMFLOAT3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    void Include(const XMFLOAT3 &p)
    {
        lo.x = (std::min)(lo.x, p.x);
        lo.y = (std::min)(lo.y, p.y);
        lo.z = (std::min)(lo.z, p.z);
        hi.x = (std::max)(hi.x, p.x);
        hi.y = (std::max)(hi.y, p.y);
        hi.z = (std::max)(hi.z, p.z);
    }
};

inline BistroBounds ConvertBistroMesh(MeshData &mesh)
{
    // Reflect positions, normals and winding together before raster and DXR upload.
    BistroBounds bounds;
    for (auto &v : mesh.vertices)
    {
        v.pos.z = -v.pos.z;
        v.normal.z = -v.normal.z;
        bounds.Include(v.pos);
    }
    for (size_t i = 0; i < mesh.indicies.size(); i += 3)
        std::swap(mesh.indicies[i + 1], mesh.indicies[i + 2]);
    SetBoundsFromAABB(mesh, bounds.lo, bounds.hi);
    return bounds;
}

class BistroBatches
{
    struct Group
    {
        GltfPart part;
        BistroBounds bounds;
    };
    std::map<std::array<int, 5>, Group> groups_;
    size_t sourceTriangles_ = 0;
    size_t innerTriangles_ = 0;
    size_t cups_ = 0;

  public:
    void AddInterior(GltfPart &part)
    {
        const auto bounds = ConvertBistroMesh(part.mesh);
        sourceTriangles_ += part.mesh.indicies.size() / 3;
        const auto added = AddBistroGlassCavity(part, bounds.lo, bounds.hi);
        innerTriangles_ += added;
        cups_ += added != 0;
        Append(part, bounds, 8.f);
    }

    void AddExterior(GltfPart &part)
    {
        const auto bounds = ConvertBistroMesh(part.mesh);
        sourceTriangles_ += part.mesh.indicies.size() / 3;
        Append(part, bounds, 64.f);
    }

    BistroBounds Finish(GltfModel &model)
    {
        const auto before = model.parts.size();
        size_t triangles = 0;
        BistroBounds world;
        model.parts.clear();
        for (auto &[key, group] : groups_)
        {
            auto &mesh = group.part.mesh;
            // Inner cup vertices lie inside the original part bounds.
            SetBoundsFromAABB(mesh, group.bounds.lo, group.bounds.hi);
            world.Include(group.bounds.lo);
            world.Include(group.bounds.hi);
            ComputeTangents(mesh);
            triangles += mesh.indicies.size() / 3;
            model.parts.push_back(std::move(group.part));
        }
        if (sourceTriangles_ + innerTriangles_ != triangles)
            throw std::runtime_error("Bistro batching changed triangle count");
        printf("[Bistro geometry] static batches %zu -> %zu; source triangles=%zu; inner surfaces=%zu (%zu "
               "triangles)\n",
               before, model.parts.size(), sourceTriangles_, cups_, innerTriangles_);
        return world;
    }

  private:
    void Append(const GltfPart &part, const BistroBounds &bounds, float cellSize)
    {
        const auto &mesh = part.mesh;
        const std::array key{part.materialIndex, int(std::floor(mesh.center.x / cellSize)),
                             int(std::floor(mesh.center.y / cellSize)), int(std::floor(mesh.center.z / cellSize)),
                             int(mesh.pairedGlassShell)};
        auto &group = groups_[key];
        group.bounds.Include(bounds.lo);
        group.bounds.Include(bounds.hi);
        auto &g = group.part;
        g.materialIndex = part.materialIndex;
        g.material = part.material;
        g.mesh.pairedGlassShell = mesh.pairedGlassShell;
        const uint32_t offset = uint32_t(g.mesh.vertices.size());
        g.mesh.vertices.insert(g.mesh.vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        for (auto index : mesh.indicies)
            g.mesh.indicies.push_back(offset + index);
        g.mesh.sourcePartEnds.push_back(uint32_t(g.mesh.indicies.size() / 3));
        g.mesh.sourceParts.push_back(
            {part.sourceNode, uint32_t(g.mesh.vertices.size()), bounds.lo, bounds.hi, part.sourceNodeName});
    }
};
