#pragma once
#include <DirectXMath.h>
#include <array>
#include <cmath>
#include <cstdint>

// CPU-only conservative bounds, shared by camera and shadow submission.
// Missing/invalid bounds always keep an object; this is not occlusion culling.
struct MeshBounds
{
    DirectX::XMFLOAT3 center{}, extents{};
    bool valid = false;

    static bool Finite(DirectX::XMFLOAT3 v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }
    bool Valid() const
    {
        return valid && Finite(center) && Finite(extents) && extents.x >= 0 && extents.y >= 0 && extents.z >= 0;
    }
    static MeshBounds FromMinMax(DirectX::XMFLOAT3 low, DirectX::XMFLOAT3 high)
    {
        if (!Finite(low) || !Finite(high) || low.x > high.x || low.y > high.y || low.z > high.z)
            return {};
        MeshBounds result;
        result.center = {low.x * .5f + high.x * .5f, low.y * .5f + high.y * .5f, low.z * .5f + high.z * .5f};
        result.extents = {high.x * .5f - low.x * .5f, high.y * .5f - low.y * .5f, high.z * .5f - low.z * .5f};
        result.valid = true;
        if (!result.Valid())
            return {};
        return result;
    }
    MeshBounds Transform(DirectX::FXMMATRIX matrix) const
    {
        using namespace DirectX;
        if (!Valid())
            return {};
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, matrix);
        for (const auto &row : m.m)
            for (float value : row)
                if (!std::isfinite(value))
                    return {};
        // Mesh transforms are affine. Unknown/projective deformations fail open.
        if (m._14 != 0 || m._24 != 0 || m._34 != 0 || m._44 != 1)
            return {};
        MeshBounds result;
        XMStoreFloat3(&result.center, XMVector3TransformCoord(XMLoadFloat3(&center), matrix));
        const auto e = XMVectorAbs(matrix.r[0]) * extents.x + XMVectorAbs(matrix.r[1]) * extents.y +
                       XMVectorAbs(matrix.r[2]) * extents.z;
        XMStoreFloat3(&result.extents, e);
        result.valid = true;
        if (!result.Valid())
            return {};
        return result;
    }
    float Margin() const
    {
        return 1e-4f * (1.f + std::abs(center.x) + std::abs(center.y) + std::abs(center.z) + extents.x + extents.y +
                        extents.z);
    }
    bool IntersectsSphere(DirectX::XMFLOAT3 position, float radius) const
    {
        using namespace DirectX;
        if (!Valid() || !Finite(position) || !std::isfinite(radius) || radius < 0)
            return true;
        const auto d = XMVectorMax(
            XMVectorAbs(XMLoadFloat3(&position) - XMLoadFloat3(&center)) - XMLoadFloat3(&extents), XMVectorZero());
        const float r = radius + Margin();
        return XMVectorGetX(XMVector3LengthSq(d)) <= r * r;
    }
};

class ViewFrustum
{
  public:
    explicit ViewFrustum(DirectX::FXMMATRIX viewProjection)
    {
        using namespace DirectX;
        // Row-vector matrix convention. D3D clip volume: -w<=x,y<=w and 0<=z<=w.
        const auto c = XMMatrixTranspose(viewProjection);
        planes_ = {c.r[3] + c.r[0], c.r[3] - c.r[0], c.r[3] + c.r[1], c.r[3] - c.r[1], c.r[2], c.r[3] - c.r[2]};
        for (auto &plane : planes_)
        {
            const float lengthSquared = XMVectorGetX(XMVector3LengthSq(plane));
            if (!(lengthSquared > 1e-20f) || !std::isfinite(lengthSquared))
                return;
            plane = XMPlaneNormalize(plane);
            XMFLOAT4 p;
            XMStoreFloat4(&p, plane);
            if (!MeshBounds::Finite({p.x, p.y, p.z}) || !std::isfinite(p.w))
                return;
        }
        valid_ = true;
    }
    bool Intersects(const MeshBounds &bounds) const
    {
        using namespace DirectX;
        if (!valid_ || !bounds.Valid())
            return true;
        const auto center = XMLoadFloat3(&bounds.center);
        const auto extents = XMLoadFloat3(&bounds.extents);
        const float margin = bounds.Margin();
        for (const auto plane : planes_)
        {
            const float distance = XMVectorGetX(XMPlaneDotCoord(plane, center));
            const float radius = XMVectorGetX(XMVector3Dot(XMVectorAbs(plane), extents));
            if (distance + radius < -margin)
                return false;
        }
        return true;
    }

  private:
    std::array<DirectX::XMVECTOR, 6> planes_{};
    bool valid_ = false;
};

struct MeshDrawStats
{
    uint64_t candidates = 0, submitted = 0, triangles = 0;
};
