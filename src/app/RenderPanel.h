#pragma once
#include "Window.h"
#include "../renderer/core/PresentationOverlay.h"
#include <memory>

class Pipeline;
class DefaultKeyboardMouseHandler;
struct RendererState;

class RenderPanel final : public PresentationOverlay, public WindowEventSink
{
  public:
    RenderPanel();
    ~RenderPanel();
    void Initialize(Window &, RendererState &);
    void OpenEditor();
    bool Prepare(RendererState &, Pipeline &, DefaultKeyboardMouseHandler &);
    void Draw(ID3D12GraphicsCommandList *) override;
    bool HandleMessage(HWND, UINT, WPARAM, LPARAM) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> ui_;
};
