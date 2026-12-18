#pragma once
#include "../pipeline/RenderContext.h"

// D3D12 Unicode event for captures, with an optional async GPU timestamp pair.
class VrrtMappingScope
{
  public:
    VrrtMappingScope(RenderContext &ctx, const wchar_t *label, GpuSection section = GpuSection::Count)
        : ctx_(ctx), section_(section)
    {
        ctx_.commandList->BeginEvent(0, label, UINT((std::wcslen(label) + 1) * sizeof(wchar_t)));
        if (ctx_.profiler && section_ != GpuSection::Count)
            ctx_.profiler->BeginSection(ctx_.commandList, section_);
    }
    ~VrrtMappingScope()
    {
        if (ctx_.profiler && section_ != GpuSection::Count)
            ctx_.profiler->EndSection(ctx_.commandList, section_);
        ctx_.commandList->EndEvent();
    }

  private:
    RenderContext &ctx_;
    GpuSection section_;
};
