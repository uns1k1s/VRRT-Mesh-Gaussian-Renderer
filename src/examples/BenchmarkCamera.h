#pragma once
#include "Scenes.h"

namespace BenchmarkCamera
{
inline Camera StartCamera(const Camera &presetCamera, std::string_view scene)
{
    if (scene == "bistro-exterior" || scene == "bistro-interior")
        return presetCamera;
    Camera c = presetCamera;
    XMVECTOR target =
        c.eye + XMVectorSet(cosf(c.pitch) * sinf(c.yaw), sinf(c.pitch), cosf(c.pitch) * cosf(c.yaw), 0);
    if (c.useTarget)
        target = c.target;
    const auto dir = XMVector3Normalize(target - c.eye);
    c.useTarget = false;
    c.pitch = asinf(XMVectorGetY(dir));
    c.yaw = atan2f(XMVectorGetX(dir), XMVectorGetZ(dir));
    return c;
}

inline void Cycle(Camera &cam, const Camera &start, unsigned frame)
{
    cam.eye = start.eye;
    cam.yaw = start.yaw;
    const unsigned segment = frame % 256 / 64;
    // Each 64-frame excursion begins and ends at rest at the reference camera.
    const float t = .5f * (1.f - cosf(float(frame % 64) * XM_2PI / 63.f));
    if (segment == 1)
        cam.eye += XMVectorSet(.09f * t, 0, 0, 0);
    if (segment == 2)
        cam.yaw += .24f * t;
    if (segment == 3)
        cam.eye += (.32f * t) * XMVectorSet(cosf(start.yaw), 0, -sinf(start.yaw), 0);
}
}
