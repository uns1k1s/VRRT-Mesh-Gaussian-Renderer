#include "LightGpuData.h"

#include "Scene.h"
#include "../pipeline/Settings.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace
{
using namespace DirectX;

XMVECTOR Load(const XMFLOAT3 &value)
{
    return XMLoadFloat3(&value);
}

XMFLOAT3 Store(XMVECTOR value)
{
    XMFLOAT3 result;
    XMStoreFloat3(&result, value);
    return result;
}

XMVECTOR Normalized(XMVECTOR value)
{
    return XMVector3Normalize(value);
}

XMVECTOR Forward(const LightDesc &desc)
{
    return Normalized(XMVector3Rotate(XMVectorSet(0, 0, -1, 0), XMLoadFloat4(&desc.rotation)));
}

XMVECTOR UpForDirection(XMVECTOR direction)
{
    const XMVECTOR worldUp = XMVectorSet(0, 1, 0, 0);
    return std::abs(XMVectorGetX(XMVector3Dot(direction, worldUp))) > .999f ? XMVectorSet(0, 0, 1, 0) : worldUp;
}

void FillDirectionalShadow(Scene &scene, const RenderSettings &settings, GpuLight &light)
{
    const MeshObject *lightObject = scene.TryGetObject(scene.bunnyHandle);
    if (!lightObject && scene.ObjectCount() > 0)
        lightObject = &scene.ObjectAt(0);
    XMFLOAT3 center = lightObject ? lightObject->mesh.center : XMFLOAT3{};
    float radius = lightObject && std::isfinite(lightObject->mesh.raidus) && lightObject->mesh.raidus > 0
                       ? lightObject->mesh.raidus
                       : 1.f;
    if (scene.hasWorldBounds)
    {
        center = {(scene.worldBoundsMin.x + scene.worldBoundsMax.x) * .5f,
                  (scene.worldBoundsMin.y + scene.worldBoundsMax.y) * .5f,
                  (scene.worldBoundsMin.z + scene.worldBoundsMax.z) * .5f};
        if (std::isfinite(scene.worldRadius) && scene.worldRadius > 0)
            radius = scene.worldRadius;
    }

    const XMVECTOR direction = Load(light.direction);
    const XMVECTOR lightCenter = Load(center);
    const XMVECTOR eye = lightCenter - direction * (radius * 10.f);
    const XMMATRIX view = XMMatrixLookAtLH(eye, lightCenter, UpForDirection(direction));
    const float mapSize = static_cast<float>(settings.shadowMapResolution);

    float nearZ = .1f;
    float farZ = radius * 30.f;
    float biasNdc = .005f;
    float biasWorld = 0.f;
    float texelWorld = 0.f;
    XMMATRIX projection = XMMatrixIdentity();
    bool tightFit = false;

    const bool validBounds = scene.hasWorldBounds && scene.worldBoundsMax.x > scene.worldBoundsMin.x &&
                             scene.worldBoundsMax.y > scene.worldBoundsMin.y &&
                             scene.worldBoundsMax.z > scene.worldBoundsMin.z;
    if (validBounds)
    {
        XMFLOAT3 corners[8];
        const float xs[2] = {scene.worldBoundsMin.x, scene.worldBoundsMax.x};
        const float ys[2] = {scene.worldBoundsMin.y, scene.worldBoundsMax.y};
        const float zs[2] = {scene.worldBoundsMin.z, scene.worldBoundsMax.z};
        int corner = 0;
        for (int x = 0; x < 2; ++x)
            for (int y = 0; y < 2; ++y)
                for (int z = 0; z < 2; ++z)
                    corners[corner++] = {xs[x], ys[y], zs[z]};

        float minX = FLT_MAX, maxX = -FLT_MAX;
        float minY = FLT_MAX, maxY = -FLT_MAX;
        float minZ = FLT_MAX, maxZ = -FLT_MAX;
        for (const auto &point : corners)
        {
            const XMFLOAT3 local = Store(XMVector3Transform(Load(point), view));
            minX = (std::min)(minX, local.x);
            maxX = (std::max)(maxX, local.x);
            minY = (std::min)(minY, local.y);
            maxY = (std::max)(maxY, local.y);
            minZ = (std::min)(minZ, local.z);
            maxZ = (std::max)(maxZ, local.z);
        }
        const float width = maxX - minX;
        const float height = maxY - minY;
        const float depth = maxZ - minZ;
        if (width > 1e-6f && height > 1e-6f && depth > 1e-6f)
        {
            const float texelX = width / mapSize;
            const float texelY = height / mapSize;
            const float marginXY = 2.f * (std::max)(texelX, texelY);
            const float marginZ = (std::max)(.1f, .02f * depth);
            const float left = minX - marginXY;
            const float right = maxX + marginXY;
            const float bottom = minY - marginXY;
            const float top = maxY + marginXY;
            nearZ = (std::max)(.01f, minZ - marginZ);
            farZ = (std::max)(nearZ + 1e-3f, maxZ + marginZ);
            texelWorld = (std::max)(right - left, top - bottom) / mapSize;
            biasWorld = texelWorld * settings.shadowBiasTexels * settings.directionalShadowBiasScale;
            biasNdc = biasWorld / (farZ - nearZ);
            projection = XMMatrixOrthographicOffCenterLH(left, right, bottom, top, nearZ, farZ);
            tightFit = true;
        }
    }
    if (!tightFit)
    {
        nearZ = .1f;
        farZ = radius * 30.f;
        projection = XMMatrixOrthographicLH(radius * 12.f, radius * 12.f, nearZ, farZ);
        texelWorld = radius * 12.f / mapSize;
        biasWorld = 0.f;
        biasNdc = .005f;
    }

    XMStoreFloat4x4(&light.shadowViewProj, view * projection);
    light.shadowParams0 = {nearZ, farZ, 1.f / mapSize, biasNdc};
    light.shadowParams1 = {texelWorld, biasWorld, 0.f, 0.f};
}

void FillLocalShadow(const LightDesc &desc, const RenderSettings &settings, GpuLight &light)
{
    const float nearZ = LocalShadowNear(desc.range);
    const float farZ = desc.range;
    const float inverseResolution = 1.f / static_cast<float>(settings.localShadowMapResolution);
    light.shadowParams0 = {nearZ, farZ, inverseResolution, settings.shadowBiasTexels};

    if (desc.type == LightType::Spot)
    {
        const XMVECTOR eye = Load(desc.position);
        const XMVECTOR forward = Forward(desc);
        const XMVECTOR up = Normalized(XMVector3Rotate(XMVectorSet(0, 1, 0, 0), XMLoadFloat4(&desc.rotation)));
        const XMMATRIX view = XMMatrixLookToLH(eye, forward, up);
        const float outerRadians = XMConvertToRadians(desc.outerConeAngle);
        // Equivalent perspective matrix without XMMatrixPerspectiveFovLH's
        // near-zero-FOV assertion. Narrow valid cones still have finite cotangent.
        const float cotangent = 1.f / std::tan(outerRadians);
        const float depthScale = farZ / (farZ - nearZ);
        const XMMATRIX projection(cotangent, 0, 0, 0, 0, cotangent, 0, 0, 0, 0, depthScale, 1, 0, 0,
                                  -nearZ * depthScale, 0);
        XMStoreFloat4x4(&light.shadowViewProj, view * projection);
        light.shadowParams1.x = std::tan(outerRadians);
    }
}
} // namespace

float LocalShadowNear(float range)
{
    return (std::min)(.05f, range * .01f);
}

XMMATRIX PointLightFaceView(const XMFLOAT3 &position, uint32_t face)
{
    static const XMFLOAT3 directions[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const XMFLOAT3 ups[6] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
    if (face >= 6)
        throw std::out_of_range("Point light cubemap face must be in [0, 6)");
    return DirectX::XMMatrixLookToLH(Load(position), Load(directions[face]), Load(ups[face]));
}

void BuildLightFrame(Scene &scene, const RenderSettings &settings, LightFrameData &frame)
{
    using namespace DirectX;
    frame.lights.clear();
    frame.identities.clear();
    frame.firstDirectional = frame.primaryRtDirectional = frame.legacyRectArea = kInvalidLightIndex;
    frame.rectAreaCount = frame.directionalShadowCount = frame.spotShadowCount = frame.pointShadowCount = 0;
    frame.lights.reserve(scene.Lights().Count());
    frame.identities.reserve(scene.Lights().Count());
    frame.sourceVersion = scene.Lights().Version();

    scene.Lights().ForEach(
        [&](const Light &source)
        {
            const LightDesc desc = source.GetDesc();
            if (!desc.enabled)
                return;
            if (frame.lights.size() >= (std::numeric_limits<uint32_t>::max)())
                throw std::overflow_error("GPU light index capacity exceeded");

            GpuLight light{};
            XMStoreFloat4x4(&light.shadowViewProj, XMMatrixIdentity());
            light.position = desc.position;
            light.range = desc.range;
            light.intensity = desc.intensity;
            light.color = desc.color;
            light.type = static_cast<uint32_t>(desc.type);
            light.flags = desc.castShadows ? kLightGpuCastShadows : 0u;
            light.shadowSlice = kInvalidShadowSlice;
            const uint32_t gpuIndex = static_cast<uint32_t>(frame.lights.size());

            if (desc.type != LightType::Point)
                light.direction = Store(Forward(desc));
            if (desc.type == LightType::Spot)
            {
                light.innerConeCos = std::cos(XMConvertToRadians(desc.innerConeAngle));
                light.outerConeCos = std::cos(XMConvertToRadians(desc.outerConeAngle));
                const float innerSin = std::sin(XMConvertToRadians(desc.innerConeAngle) * .5f);
                const float outerSin = std::sin(XMConvertToRadians(desc.outerConeAngle) * .5f);
                light.shadowParams1.y = innerSin * innerSin;
                light.shadowParams1.z = outerSin * outerSin;
            }
            if (desc.type == LightType::RectArea)
            {
                const XMVECTOR rotation = XMLoadFloat4(&desc.rotation);
                light.areaU = Store(XMVector3Rotate(XMVectorSet(desc.size.x * .5f, 0, 0, 0), rotation));
                light.areaV = Store(XMVector3Rotate(XMVectorSet(0, desc.size.y * .5f, 0, 0), rotation));
                if (desc.twoSided)
                    light.flags |= kLightGpuTwoSided;
                if (frame.legacyRectArea == kInvalidLightIndex)
                    frame.legacyRectArea = gpuIndex;
            }

            if (desc.type == LightType::Directional)
            {
                if (frame.firstDirectional == kInvalidLightIndex)
                    frame.firstDirectional = gpuIndex;
                FillDirectionalShadow(scene, settings, light);
                light.shadowParams1.w = std::tan(XMConvertToRadians(desc.angularDiameterDegrees) * .5f);
                if (desc.castShadows && desc.intensity > 0.f &&
                    (desc.color.x > 0.f || desc.color.y > 0.f || desc.color.z > 0.f))
                {
                    if (frame.primaryRtDirectional == kInvalidLightIndex)
                        frame.primaryRtDirectional = gpuIndex;
                    light.shadowSlice = frame.directionalShadowCount++;
                }
            }
            else if (desc.type == LightType::Spot || desc.type == LightType::Point)
            {
                if (desc.castShadows && desc.intensity > 0.f &&
                    (desc.color.x > 0.f || desc.color.y > 0.f || desc.color.z > 0.f))
                {
                    FillLocalShadow(desc, settings, light);
                    if (desc.type == LightType::Spot)
                        light.shadowSlice = frame.spotShadowCount++;
                    else
                    {
                        if (frame.pointShadowCount > ((std::numeric_limits<uint32_t>::max)() / 6u) - 1u)
                            throw std::overflow_error("Point light shadow slice capacity exceeded");
                        light.shadowSlice = frame.pointShadowCount * 6u;
                        ++frame.pointShadowCount;
                    }
                }
            }

            if (gpuIndex == frame.legacyRectArea && settings.areaLightEnabled)
            {
                const XMVECTOR u = Load(light.areaU);
                const XMVECTOR v = Load(light.areaV);
                XMStoreFloat3(&light.areaU, u * settings.areaLightSizeScale);
                XMStoreFloat3(&light.areaV, v * settings.areaLightSizeScale);
                const XMVECTOR target = XMLoadFloat4(&scene.areaTarget);
                const XMVECTOR position = target + (Load(desc.position) - target) * settings.areaLightHeightScale;
                const float halfWidth = XMVectorGetX(XMVector3Length(u));
                const XMVECTOR lateral = XMVector3Normalize(u) * (settings.areaLightLateral * halfWidth);
                light.position = Store(position + lateral);
                light.intensity *= settings.areaLightLeScale;
            }
            // Count actual emitters after the legacy per-light scale is applied.
            // Zero-energy lights stay in the enabled-only GPU order and can be edited.
            if (desc.type == LightType::RectArea && light.intensity > 0.f &&
                (light.color.x > 0.f || light.color.y > 0.f || light.color.z > 0.f))
                ++frame.rectAreaCount;
            frame.lights.push_back(light);
            frame.identities.push_back(source.Identity());
        });
}
