#pragma once
#include "../renderer/scene/Scene.h"
inline MeshData MakeBoxMesh()
{
    MeshData m;
    for (unsigned axis = 0; axis < 3; ++axis)
        for (float sign : {-1.f, 1.f})
        {
            const auto base = uint32_t(m.vertices.size());
            for (unsigned corner = 0; corner < 4; ++corner)
            {
                float p[3]{}, n[3]{};
                n[axis] = sign;
                p[axis] = .5f * sign;
                float u = float(corner & 1u), v = float(corner >> 1);
                p[(axis + 1) % 3] = sign * (u - .5f);
                p[(axis + 2) % 3] = v - .5f;
                m.vertices.push_back({{p[0], p[1], p[2]}, {n[0], n[1], n[2]}, {1, 1, 1}, {u, v}});
            }
            m.indicies.insert(m.indicies.end(), {base, base + 1, base + 2, base + 2, base + 1, base + 3});
        }
    m.raidus = .8660254f;
    ComputeTangents(m);
    return m;
}

inline void AddBlock(Scene &scene, XMFLOAT3 position, XMFLOAT3 size, XMFLOAT3 tint, float roughness, float metallic)
{
    GltfMaterial material;
    material.roughness = roughness;
    material.metallic = metallic;
    material.baseColorFactor[0] = tint.x;
    material.baseColorFactor[1] = tint.y;
    material.baseColorFactor[2] = tint.z;
    const auto block = scene.AddMesh(MakeBoxMesh(), material);
    XMFLOAT4X4 transform;
    XMStoreFloat4x4(&transform, XMMatrixScaling(size.x, size.y, size.z) *
                                    XMMatrixTranslation(position.x, position.y, position.z));
    scene.SetTransform(block, transform);
    scene.Model(block).psrPlanarX = metallic > 0;
}
