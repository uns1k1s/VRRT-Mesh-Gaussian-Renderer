#pragma once
#include "../renderer/pipeline/Pipeline.h"

class Registration
{
  public:
    void RegisterScene(Scene &scene)
    {
        if (scene.config.name.empty())
            throw std::invalid_argument("A scene requires a stable identifier");
        for (const Scene *other : scenes_)
            if (other == &scene || scene.config.name == other->config.name)
                throw std::invalid_argument("Duplicate scene: " + scene.config.name);
        scenes_.push_back(&scene);
    }

    void RegisterPipeline(Pipeline &pipeline)
    {
        if (pipeline_)
            throw std::invalid_argument("Only one pipeline can be registered");
        pipeline.Prepare();
        pipeline_ = &pipeline;
    }

    Pipeline &SelectScene(std::string_view name = {}) const
    {
        if (!pipeline_)
            throw std::logic_error("No registered pipeline");
        for (auto *scene : scenes_)
            if (name.empty() || scene->config.name == name)
            {
                pipeline_->SetScene(*scene);
                return *pipeline_;
            }
        throw std::invalid_argument("Unregistered scene: " + std::string(name));
    }
    const std::vector<Scene *> &Scenes() const { return scenes_; }

  private:
    std::vector<Scene *> scenes_;
    Pipeline *pipeline_ = nullptr;
};
