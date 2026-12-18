#pragma once
#include "../loaders/MeshLoader.h"
#include <climits>
#include <cmath>
#include <limits>

// Matches glass_boundary.hlsli. Keep all interface geometry in source FP32 so
// a primitive ID can directly address a block without first fetching three indices.
struct GlassBoundaryTriangle
{
    DirectX::XMFLOAT3 positions[3], normals[3];
    DirectX::XMFLOAT4 tangents[3];
    uint32_t padding[2];
};
static_assert(sizeof(GlassBoundaryTriangle) == 128 && offsetof(GlassBoundaryTriangle, normals) == 36 &&
              offsetof(GlassBoundaryTriangle, tangents) == 72);

inline std::vector<GlassBoundaryTriangle> MakeGlassBoundaryTriangles(const MeshData &mesh)
{
    const size_t count = mesh.indicies.size() / 3;
    if (!count || count > UINT_MAX / sizeof(GlassBoundaryTriangle))
        return {};
    // UV and vertex color do not affect a fully transmissive closed interface.
    // Retain the general hit validation for unusual input where interpolation
    // could produce nonfinite UV or color even though the boundary ignores it.
    constexpr float uvLimit = (std::numeric_limits<float>::max)() / 4;
    for (const Vertex &v : mesh.vertices)
        if (!(std::abs(v.uv.x) <= uvLimit && std::abs(v.uv.y) <= uvLimit && v.color.x >= 0 && v.color.x <= 1 &&
              v.color.y >= 0 && v.color.y <= 1 && v.color.z >= 0 && v.color.z <= 1))
            return {};

    std::vector<GlassBoundaryTriangle> triangles(count);
    for (size_t i = 0; i < count; ++i)
        for (size_t j = 0; j < 3; ++j)
        {
            const size_t index = mesh.indicies[3 * i + j];
            if (index >= mesh.vertices.size())
                return {};
            const Vertex &v = mesh.vertices[index];
            triangles[i].positions[j] = v.pos;
            triangles[i].normals[j] = v.normal;
            triangles[i].tangents[j] = v.tangent;
        }
    return triangles;
}
