#pragma once
#include "../renderer/scene/Scene.h"
#include "../renderer/loaders/HybridAsset.h"
#include <future>

class SceneImport
{
  public:
    void Controls(Scene &scene, bool chinese, float scale);
    void Poll(Scene &active);
    void Import(Scene &scene, const std::filesystem::path &asset);
    void ImportInView(Scene &scene, const std::filesystem::path &asset);
    void Cancel();
    bool Busy() const { return job_.valid(); }
    bool TakeSelection(const Scene &scene, ModelHandle &model, uint64_t &cloud);

  private:
    struct Result
    {
        LoadedModel model;
        std::string path;
    };
    static Result Load(const std::filesystem::path &asset);
    static Result LoadInView(const std::filesystem::path &asset, const Camera &camera);
    void RequireIdle() const;
    void Track(Scene &scene, std::future<Result> job);
    void BuildHybrid(Scene &scene, const std::filesystem::path &output);
    void BuildHybridInView(Scene &scene, const std::filesystem::path &output);
    std::future<Result> job_;
    uint64_t target_ = 0;
    uint64_t selectionScene_ = 0;
    ModelHandle added_ = UINT32_MAX;
    bool placeInView_ = true;
    hybrid::Inputs inputs_;
    hybrid::Schema schema_;
    std::string message_, error_;
    enum class Notice
    {
        None,
        Loading,
        Added,
        Failure,
        Incompatible,
        Cancelled
    };
    Notice notice_ = Notice::None;
    void Wizard(Scene &scene, bool chinese, float scale);
};
