#pragma once

struct ID3D12GraphicsCommandList;

// Draw into the current SDR back buffer, after all scene and debug output.
struct PresentationOverlay
{
    virtual void Draw(ID3D12GraphicsCommandList *commands) = 0;

  protected:
    ~PresentationOverlay() = default;
};
