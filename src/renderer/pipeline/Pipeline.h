#pragma once
#include "Passes.h"
#include <string>
class Pipeline
{
  public:
    Pipeline() = default;
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;
    virtual ~Pipeline() = default;

    void AddPass(RenderPass &pass) { GetPasses().Add(pass); }
    void Prepare()
    {
        auto &passes = GetPasses();
        if (preparedRevision_ != passes.Revision())
        {
            PrepareQueue(passes);
            preparedRevision_ = passes.Revision();
        }
    }
    void SetScene(::Scene &scene)
    {
        if (executing_)
            pendingScene_ = &scene;
        else
            scene_ = &scene;
    }
    ::Scene &Scene() const
    {
        if (!scene_)
            throw std::runtime_error("Pipeline.SetScene is required");
        return *scene_;
    }
    ::Passes &GetPasses() { return passes_; }
    const ::Passes &GetPasses() const { return passes_; }
    template <class T> T *TryFind() const { return passes_.Find<T>(); }
    template <class T> T &Find() const
    {
        auto *result = TryFind<T>();
        if (!result)
            throw std::runtime_error("Required Pass is absent from Pipeline");
        return *result;
    }
    RenderSettings &Settings() { return settings_; }
    const RenderSettings &Settings() const { return settings_; }
    PipelineOutputSettings &Output() { return settings_.output; }
    const PipelineOutputSettings &Output() const { return settings_.output; }
    void ApplyPending()
    {
        if (pendingScene_)
        {
            scene_ = pendingScene_;
            pendingScene_ = nullptr;
        }
        passes_.ApplyPending();
    }
    void Initialize(RenderContext &);
    bool ReversedCameraDepth() const
    {
        return std::ranges::any_of(passes_.Items(),
                                   [](const RenderPass *pass) { return pass->ReversedCameraDepth(); });
    }
    bool VrrtGBufferPrimary() const
    {
        return std::ranges::any_of(passes_.Items(),
                                   [](const RenderPass *pass) { return pass->VrrtGBufferPrimary(); });
    }
    void Execute(RenderContext &);
    void Execute()
    {
        RenderContext ctx{};
        Execute(ctx);
    }
    using OutputResolver = void (*)(RenderContext &, const GpuTexture &, const PipelineOutputSettings &);
    void SetOutputResolver(OutputResolver resolve) { resolve_ = resolve; }
    void ResolveOutput(RenderContext &);
    std::string Dump() const;

  private:
    virtual void PrepareQueue(Passes &) {}
    Passes passes_;
    uint64_t preparedRevision_ = UINT64_MAX;
    ::Scene *scene_ = nullptr, *pendingScene_ = nullptr;
    bool executing_ = false;
    RenderSettings settings_;
    OutputResolver resolve_ = nullptr;
    uint64_t initializedRevision_ = UINT64_MAX;
};
