#ifndef CAMERA_DEPTH_HLSLI
#define CAMERA_DEPTH_HLSLI
// Compile-time main-camera contract. Shadow maps retain their own forward Z.
#if VRRT_REVERSED_Z
static const float CameraFarDeviceZ = 0;
bool CameraDepthHasSurface(float d)
{
    return d > 0 && d <= 1;
}
bool CameraDepthIsBackground(float d)
{
    return !(d > 0 && d <= 1);
}
bool CameraDepthBefore(float a, float b)
{
    return a > b;
}
bool CameraDepthBehindOrEqual(float a, float b)
{
    return a <= b;
}
// With identity available, zero is a legal far-plane depth. Never use an epsilon
// near the clear value: it would reject distant, but valid, geometry.
bool CameraSurfaceValid(float d, uint identity)
{
    return identity != 0 && d >= 0 && d <= 1;
}
#else
static const float CameraFarDeviceZ = 1;
bool CameraDepthHasSurface(float d)
{
    return d < 1;
}
bool CameraDepthIsBackground(float d)
{
    return d >= 1;
}
bool CameraDepthBefore(float a, float b)
{
    return a < b;
}
bool CameraDepthBehindOrEqual(float a, float b)
{
    return a >= b;
}
bool CameraSurfaceValid(float d, uint identity)
{
    return d < 1 && identity != 0;
}
#endif
#endif
