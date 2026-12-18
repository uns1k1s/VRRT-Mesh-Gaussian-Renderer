#include "Light.h"
#include <atomic>
#include <cstring>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace
{
using DirectX::XMFLOAT2;
using DirectX::XMFLOAT3;
using DirectX::XMFLOAT4;

constexpr float kMinimumRange = 1e-4f;
constexpr float kMinimumQuaternionLengthSquared = 1e-12f;
constexpr float kMaximumOuterConeAngle = 90.0f;

[[noreturn]] void Reject(const char *message)
{
    throw std::invalid_argument(message);
}

bool IsFinite(float value)
{
    return std::isfinite(value);
}

bool IsFinite(const XMFLOAT2 &value)
{
    return IsFinite(value.x) && IsFinite(value.y);
}

bool IsFinite(const XMFLOAT3 &value)
{
    return IsFinite(value.x) && IsFinite(value.y) && IsFinite(value.z);
}

bool IsFinite(const XMFLOAT4 &value)
{
    return IsFinite(value.x) && IsFinite(value.y) && IsFinite(value.z) && IsFinite(value.w);
}

bool IsKnownType(LightType type)
{
    switch (type)
    {
    case LightType::Directional:
    case LightType::Point:
    case LightType::Spot:
    case LightType::RectArea:
        return true;
    }
    return false;
}

double QuaternionLengthSquared(const XMFLOAT4 &quaternion)
{
    return double(quaternion.x) * quaternion.x + double(quaternion.y) * quaternion.y +
           double(quaternion.z) * quaternion.z + double(quaternion.w) * quaternion.w;
}

void ValidateRotation(const XMFLOAT4 &rotation)
{
    if (!IsFinite(rotation))
        Reject("Light rotation must be finite");
    if (!(QuaternionLengthSquared(rotation) > kMinimumQuaternionLengthSquared))
        Reject("Light rotation must not be a degenerate quaternion");
}

XMFLOAT4 NormalizedRotation(const XMFLOAT4 &rotation)
{
    // Keep the inverse in double too: a float inverse can underflow/flush to zero
    // for a perfectly finite, large input quaternion.
    const double inverseLength = 1.0 / std::sqrt(QuaternionLengthSquared(rotation));
    return {float(rotation.x * inverseLength), float(rotation.y * inverseLength), float(rotation.z * inverseLength),
            float(rotation.w * inverseLength)};
}

void ValidateColor(const XMFLOAT3 &color)
{
    if (!IsFinite(color))
        Reject("Light color must be finite");
    if (color.x < 0.0f || color.y < 0.0f || color.z < 0.0f)
        Reject("Light color must be non-negative");
}

void ValidateIntensity(float intensity)
{
    if (!IsFinite(intensity))
        Reject("Light intensity must be finite");
    if (intensity < 0.0f)
        Reject("Light intensity must be non-negative");
}

void ValidateRange(float range, LightType type)
{
    if (!IsFinite(range))
        Reject("Light range must be finite");
    // Directional lights do not attenuate by range; the field is carried along untouched.
    if (type != LightType::Directional && !(range >= kMinimumRange))
        Reject("Light range must be at least 1e-4");
}

void ValidateConeAngles(const LightDesc &desc)
{
    if (!IsFinite(desc.innerConeAngle) || !IsFinite(desc.outerConeAngle))
        Reject("Light cone angles must be finite");
    if (desc.type != LightType::Spot)
        return;
    if (!(desc.outerConeAngle > 0.0f) || !(desc.outerConeAngle < kMaximumOuterConeAngle) ||
        !(desc.innerConeAngle >= 0.0f) || !(desc.innerConeAngle <= desc.outerConeAngle))
        Reject("Light spot cone angles are invalid");
    const double radians = double(desc.outerConeAngle) * 0.017453292519943295;
    const double halfSin = std::sin(radians * .5);
    if (halfSin * halfSin < (std::numeric_limits<float>::min)())
        Reject("Light spot cone is too small for GPU float precision");
}

void ValidateSize(const LightDesc &desc)
{
    if (!IsFinite(desc.size))
        Reject("Light rect size must be finite");
    if (desc.type == LightType::RectArea && !(desc.size.x > 0.0f && desc.size.y > 0.0f))
        Reject("Light rect size must be positive");
}

// Every numeric field is checked for finiteness regardless of the light type,
// and unused fields are never reset. Validation runs to completion before the
// caller commits, so a rejected description leaves the light untouched.
void ValidateDesc(const LightDesc &desc)
{
    if (!IsKnownType(desc.type))
        Reject("Light type is invalid");
    if (!IsFinite(desc.position))
        Reject("Light position must be finite");
    ValidateRotation(desc.rotation);
    ValidateColor(desc.color);
    ValidateIntensity(desc.intensity);
    ValidateRange(desc.range, desc.type);
    ValidateConeAngles(desc);
    ValidateSize(desc);
    if (!IsFinite(desc.angularDiameterDegrees) || desc.angularDiameterDegrees < 0 ||
        desc.angularDiameterDegrees >= 180)
        Reject("Directional light angular diameter must lie in [0, 180) degrees");
}

LightDesc NormalizedCopy(const LightDesc &desc)
{
    ValidateDesc(desc);
    LightDesc normalized = desc;
    normalized.rotation = NormalizedRotation(desc.rotation);
    return normalized;
}
} // namespace

namespace
{
std::atomic<uint64_t> nextLightIdentity{1};
bool SameDescription(const LightDesc &a, const LightDesc &b)
{
    return a.type == b.type && std::memcmp(&a.position, &b.position, sizeof(a.position)) == 0 &&
           std::memcmp(&a.rotation, &b.rotation, sizeof(a.rotation)) == 0 &&
           std::memcmp(&a.color, &b.color, sizeof(a.color)) == 0 && a.intensity == b.intensity &&
           a.range == b.range && a.innerConeAngle == b.innerConeAngle && a.outerConeAngle == b.outerConeAngle &&
           a.size.x == b.size.x && a.size.y == b.size.y && a.twoSided == b.twoSided && a.enabled == b.enabled &&
           a.castShadows == b.castShadows && a.angularDiameterDegrees == b.angularDiameterDegrees;
}
}
Light::Light(LightManager *owner, const LightDesc &desc) : owner_(owner), desc_(desc)
{
    uint64_t id = nextLightIdentity.load(std::memory_order_relaxed);
    do
    {
        if (!id || id == UINT64_MAX)
            throw std::overflow_error("Light identity exhausted");
    } while (!nextLightIdentity.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    identity_ = {id, 1};
}
LightIdentity Light::Identity() const
{
    owner_->ValidateAccess(*this);
    return identity_;
}
void Light::NextGeneration()
{
    if (identity_.generation == UINT32_MAX)
        throw std::overflow_error("Light generation exhausted");
    ++identity_.generation;
}

LightDesc Light::GetDesc() const
{
    owner_->ValidateAccess(*this);
    return desc_;
}

bool Light::Store(const LightDesc &desc)
{
    owner_->ValidateAccess(*this);
    if (SameDescription(desc_, desc))
        return false;
    ValidateDesc(desc);
    auto normalized = desc;
    if (std::memcmp(&desc_.rotation, &desc.rotation, sizeof(desc.rotation)) != 0)
        normalized.rotation = NormalizedRotation(desc.rotation);
    if (SameDescription(desc_, normalized))
        return false;
    NextGeneration();
    desc_ = normalized;
    return true;
}

void Light::SetDesc(const LightDesc &desc)
{
    if (Store(desc))
        owner_->RecordEdit();
}

void Light::Animate(const LightDesc &sample)
{
    // Discrete changes to shape, visibility or shadowing require a history cut.
    auto motion = desc_;
    motion.position = sample.position;
    motion.rotation = sample.rotation;
    motion.color = sample.color;
    motion.intensity = sample.intensity;
    if (!SameDescription(motion, sample))
        Reject("Animate accepts only light position, rotation, color and intensity");
    if (Store(motion))
        ++owner_->version_;
}

void Light::SetPosition(const DirectX::XMFLOAT3 &value)
{
    auto edited = desc_;
    edited.position = value;
    SetDesc(edited);
}

void Light::SetRotation(const DirectX::XMFLOAT4 &value)
{
    auto edited = desc_;
    edited.rotation = value;
    SetDesc(edited);
}

void Light::SetColor(const DirectX::XMFLOAT3 &value)
{
    auto edited = desc_;
    edited.color = value;
    SetDesc(edited);
}

void Light::SetIntensity(float value)
{
    auto edited = desc_;
    edited.intensity = value;
    SetDesc(edited);
}

void Light::SetRange(float value)
{
    auto edited = desc_;
    edited.range = value;
    SetDesc(edited);
}

void Light::SetEnabled(bool value)
{
    auto edited = desc_;
    edited.enabled = value;
    SetDesc(edited);
}

void Light::SetCastShadows(bool value)
{
    auto edited = desc_;
    edited.castShadows = value;
    SetDesc(edited);
}

bool Light::IsAlive() const noexcept
{
    return alive_;
}

Light &LightManager::Create(const LightDesc &desc)
{
    const LightDesc normalized = NormalizedCopy(desc);
    lights_.emplace_back(new Light(this, normalized));
    ++aliveCount_;
    RecordEdit();
    return *lights_.back();
}

void LightManager::Remove(Light &light)
{
    ValidateAccess(light);
    light.alive_ = false;
    --aliveCount_;
    RecordEdit();
}

void LightManager::Clear()
{
    if (aliveCount_ == 0)
        return;
    for (auto &light : lights_)
        light->alive_ = false;
    aliveCount_ = 0;
    RecordEdit();
}

size_t LightManager::Count() const noexcept
{
    return aliveCount_;
}

uint64_t LightManager::Version() const noexcept
{
    return version_;
}

void LightManager::ValidateAccess(const Light &light) const
{
    if (light.owner_ != this)
        throw std::invalid_argument("Light belongs to a different LightManager");
    if (!light.alive_)
        throw std::logic_error("Light has been removed from its LightManager");
}
