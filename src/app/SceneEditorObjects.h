#pragma once
#include "../renderer/scene/Scene.h"

struct RendererState;

// A node can span materials and draw batches. A runtime instance with no source
// model has its own generational handle instead.
struct EditorObjectId
{
    ModelHandle model = UINT32_MAX;
    int node = -1;
    ObjectHandle instance;
    uint64_t cloud = 0;
    bool root = false;
    bool operator==(const EditorObjectId &) const = default;
};

struct EditorObject
{
    struct Part
    {
        ObjectHandle object;
        int range;
    };
    EditorObjectId id;
    std::string name;
    std::vector<Part> parts;
    size_t childCount = 0;
};

class EditorObjects
{
  public:
    bool Refresh(const Scene &scene);
    const std::vector<EditorObject> &List() const { return objects_; }
    const EditorObject *Find(EditorObjectId id) const;
    const EditorObject *Pick(const Scene &scene, DirectX::FXMVECTOR origin, DirectX::FXMVECTOR direction,
                             float *hitDistance = nullptr) const;
    static void Remove(Scene &scene, const EditorObject &object);
    static DirectX::XMMATRIX Pose(const Scene &scene, const EditorObject &object);
    static void Transform(Scene &scene, RendererState &renderer, const EditorObject &object,
                          DirectX::FXMMATRIX worldDelta);

  private:
    uint64_t scene_ = 0, topology_ = 0, cloudLayout_ = 0;
    std::vector<EditorObject> objects_;
};
