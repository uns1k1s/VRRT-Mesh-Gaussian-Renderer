#pragma once

#include <DirectXMath.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>

// CPU light objects contain no GPU resources. Their addresses stay stable until
// the owning Scene/LightManager is destroyed.
enum class LightType : uint32_t
{
    Directional,
    Point,
    Spot,
    RectArea
};

struct LightDesc
{
    LightType type = LightType::Point;

    DirectX::XMFLOAT3 position = {0, 0, 0};
    DirectX::XMFLOAT4 rotation = {0, 0, 0, 1};

    DirectX::XMFLOAT3 color = {1, 1, 1};
    float intensity = 1.0f;

    float range = 10.0f;

    // Spot half-angles in degrees.
    float innerConeAngle = 20.0f;
    float outerConeAngle = 30.0f;

    // Full rectangular width and height in the light's local XY plane.
    DirectX::XMFLOAT2 size = {1, 1};
    bool twoSided = false;

    bool enabled = true;
    bool castShadows = true;
    float angularDiameterDegrees = 0.f; // Directional emitter disk used by ray-traced shadows.
};

class LightManager;
struct LightIdentity
{
    uint64_t id = 0;
    uint32_t generation = 0;
};

class Light final
{
  public:
    Light(const Light &) = delete;
    Light &operator=(const Light &) = delete;
    Light(Light &&) = delete;
    Light &operator=(Light &&) = delete;

    LightDesc GetDesc() const;
    void SetDesc(const LightDesc &desc);
    // Motion samples may vary pose and emission while retaining per-surface history.
    void Animate(const LightDesc &sample);

    void SetPosition(const DirectX::XMFLOAT3 &value);
    void SetRotation(const DirectX::XMFLOAT4 &value);
    void SetColor(const DirectX::XMFLOAT3 &value);
    void SetIntensity(float value);
    void SetRange(float value);
    void SetEnabled(bool value);
    void SetCastShadows(bool value);

    // Removed objects remain as tombstones so accidental reuse produces a
    // std::logic_error instead of aliasing a newly created Light.
    bool IsAlive() const noexcept;
    LightIdentity Identity() const;

  private:
    friend class LightManager;
    Light(LightManager *owner, const LightDesc &desc);

    LightManager *owner_;
    LightDesc desc_;
    bool alive_ = true;
    LightIdentity identity_;
    bool Store(const LightDesc &desc);
    void NextGeneration();
};

class LightManager final
{
  public:
    LightManager() = default;
    LightManager(const LightManager &) = delete;
    LightManager &operator=(const LightManager &) = delete;
    LightManager(LightManager &&) = delete;
    LightManager &operator=(LightManager &&) = delete;

    Light &Create(const LightDesc &desc = {});
    void Remove(Light &light);
    void Clear();

    size_t Count() const noexcept;
    uint64_t Version() const noexcept;
    uint64_t HistoryVersion() const noexcept { return historyVersion_; }

    template <class Fn> void ForEach(Fn &&fn)
    {
        for (auto &light : lights_)
            if (light->alive_)
                fn(*light);
    }
    template <class Fn> void ForEach(Fn &&fn) const
    {
        for (const auto &light : lights_)
            if (light->alive_)
                fn(*light);
    }

  private:
    friend class Light;
    void ValidateAccess(const Light &light) const;

    std::deque<std::unique_ptr<Light>> lights_;
    size_t aliveCount_ = 0;
    void RecordEdit()
    {
        ++version_;
        ++historyVersion_;
    }
    uint64_t version_ = 1;
    uint64_t historyVersion_ = 1;
};
