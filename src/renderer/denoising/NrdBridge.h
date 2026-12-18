#pragma once
#include "../pipeline/RenderContext.h"
#include <memory>

struct NrdConfiguration
{
    NrdMode mode = NrdMode::Off;
    bool diffuse = false;
    bool specular = false;
    bool combined = false;
    bool minimal = false;
    bool validation = false;

    bool operator==(const NrdConfiguration &) const = default;
};

class NrdBridge
{
  public:
    NrdBridge();
    ~NrdBridge();
    static bool Compiled();
    void Destroy(); // Caller has completed the renderer queue.
    bool Create(RenderContext &, const NrdConfiguration &);
    void NewFrame(RenderContext &, bool reset);
    void DenoiseDiffuse(RenderContext &, const NrdOutput &);
    void DenoiseSpecular(RenderContext &, const NrdOutput &);
    void DenoiseCombined(RenderContext &, const NrdOutput &);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
