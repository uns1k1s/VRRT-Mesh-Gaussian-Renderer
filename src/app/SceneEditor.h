#pragma once
#include "SceneEditorObjects.h"
#include "SceneImport.h"

class Pipeline;
struct RenderSettings;
class SceneEditor
{
  public:
    bool open = false;
    void PollImport(Scene &active) { importer_.Poll(active); }
    void Frame(Pipeline &pipeline, RendererState &renderer, bool chinese, float scale);
    void CancelDrag();

  private:
    struct DeleteRequest
    {
        EditorObjectId id;
        ObjectHandle anchor;
        uint64_t scene = 0, topology = 0, clouds = 0;
    } pendingDelete_;
    void DeleteControls(Scene &, RendererState &, bool chinese, float scale);

    EditorObjects objects_;
    SceneImport importer_;
    EditorObjectId object_;
    Light *light_ = nullptr;
    uint64_t scene_ = 0;
    enum class Tool
    {
        Move,
        Rotate,
        Scale
    };
    Tool tool_ = Tool::Move;
    bool local_ = false, showLights_ = true, browseLights_ = false, uniformScale_ = true;
    char filter_[128]{};
    bool filterDirty_ = true;
    std::vector<size_t> filteredObjects_;
    enum class Feedback
    {
        None,
        NoShadow,
        Invalid,
        Full
    };
    Feedback feedback_ = Feedback::None;

    void Inspector(Scene &, RendererState &, const RenderSettings &, bool chinese, float scale);
    void Viewport(Scene &, RendererState &, float scale);
    void ApplyPose(Scene &, RendererState &, DirectX::FXMMATRIX before, DirectX::CXMMATRIX after);
    bool SelectedPose(const Scene &, DirectX::XMMATRIX &pose) const;
};
