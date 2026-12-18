// renderer/Camera.h
#pragma once
#include <DirectXMath.h>
using namespace DirectX;

constexpr float PI = 3.14159265f;

struct Camera
{
    XMVECTOR eye = XMVectorSet(-0.5117f, -0.0512f, -0.1347f, 1);
    float yaw = 1.1640f, pitch = 0.0715f;
    float moveSpeed = 1.0f; // World units per second.
    bool useTarget = false;
    XMVECTOR target;
    float fovY = PI / 4.f, nearZ = 0.05f, farZ = 50.f;

    XMMATRIX View() const
    {
        if (useTarget)
            return XMMatrixLookAtLH(eye, target, XMVectorSet(0, 1, 0, 1));
        XMVECTOR forward = XMVectorSet(cosf(pitch) * sinf(yaw), sinf(pitch), cosf(pitch) * cosf(yaw), 0);
        return XMMatrixLookToLH(eye, forward, XMVectorSet(0, 1, 0, 1));
    }

    XMMATRIX Proj(float aspectRatio) const { return XMMatrixPerspectiveFovLH(fovY, aspectRatio, nearZ, farZ); }
    XMMATRIX ReversedProj(float aspectRatio) const
    {
        return XMMatrixPerspectiveFovLH(fovY, aspectRatio, farZ, nearZ);
    }

    // Gaussian projection needs focal lengths in pixels.
    static float FocalFromProj(const XMMATRIX &proj, float width)
    {
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, proj);
        return m.m[0][0] * (width * 0.5f);
    }
};
