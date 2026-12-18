#pragma once
#include "RenderContext.h"
#include "../resources/Descriptors.h"
#include <string>
#include <typeinfo>
#include <wrl.h>
using Microsoft::WRL::ComPtr;

// The only pass base. Parameters are ordinary members of the concrete algorithm.
class RenderPass
{
  public:
    explicit RenderPass(std::string name = {}) : name_(std::move(name)) {}
    virtual ~RenderPass() = default;
    RenderPass(const RenderPass &) = delete;
    RenderPass &operator=(const RenderPass &) = delete;
    virtual void Initialize(RenderContext &) {}
    // A graph's camera-depth contract is declared by its raster producer.
    virtual bool ReversedCameraDepth() const { return false; }
    virtual bool VrrtGBufferPrimary() const { return false; }
    virtual void Execute(RenderContext &) = 0;
    virtual int ProfileSlot() const { return -1; }
    bool enabled = true;
    const std::string &Name() const { return name_; }
    bool IsEnabled() const { return enabled; }
    void SetEnabled(bool value) { enabled = value; }
    ID3D12PipelineState *PipelineState() const { return pso.Get(); }

  protected:
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12RootSignature> rootSig;

  private:
    friend class Pipeline;
    std::string name_;
    Device *initializedDevice_ = nullptr;
    bool initialized_ = false;
};
