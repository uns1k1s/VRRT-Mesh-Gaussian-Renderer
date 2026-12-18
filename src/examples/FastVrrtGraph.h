#pragma once
#include "DebugOverlayPass.h"
#include "../renderer/passes/SkyPass.h"
#include "../renderer/passes/GeometryPass.h"
#include "../renderer/passes/GaussianPass.h"
#include "../renderer/passes/GaussianCompositePass.h"
#include "../renderer/passes/GlassTransportPass.h"
#include "../renderer/passes/FastTaaPass.h"

class DiagnosticViewPass final : public RenderPass
{
  public:
    explicit DiagnosticViewPass(CachedPathTracingPass &trace) : RenderPass("VRRT.Inspect"), trace_(trace) {}
    const CachedPathTracingPass &Trace() const { return trace_; }
    void Execute(RenderContext &ctx) override { trace_.DrawVariableDebug(ctx); }

  private:
    CachedPathTracingPass &trace_;
};

class FastVrrtPipeline final : public Pipeline
{
  private:
    void PrepareQueue(Passes &passes) override
    {
        auto &sky = Find<SkyPass>();
        auto &geometry = Find<GeometryPass>();
        auto &trace = Find<CachedPathTracingPass>();
        auto &signals = Find<NrdSignalPass>();
        auto &nrd = Find<NrdDenoiserPass>();
        auto &compose = Find<CachedLightingComposePass>();
        auto &glass = Find<GlassTransportPass>();
        auto &inspect = Find<DiagnosticViewPass>();

        if (&signals.Lighting() != &trace.Lighting())
            throw std::logic_error("Signals must use the lighting data prepared by Trace");
        if (&trace != &compose.Trace() || &trace != &glass.Trace() || &trace != &inspect.Trace())
            throw std::logic_error("Compose, Glass and Inspect must share the registered Trace pass");
        if (!geometry.ReversedCameraDepth())
            throw std::logic_error("FastVRRT requires reversed camera depth");

        // Fused signals and output reuse require consecutive producers and consumers.
        const auto items = passes.Items();
        const auto first = std::ranges::find(items, &trace);
        if (items.end() - first < 4 || first[1] != &signals || first[2] != &nrd || first[3] != &compose)
            throw std::logic_error("Trace, Signals, NRD and Compose must be consecutive");
        if (std::ranges::find(items, &geometry) >= first || std::ranges::find(items, &glass) < first + 4 ||
            std::ranges::find(items, &inspect) < first + 4)
            throw std::logic_error("Geometry must precede Trace and Compose must precede Glass and Inspect");

        sky.TrustAdjacentGeometry(passes, geometry);
        geometry.TrustStockQueue(passes, nrd);
        trace.UsePreparedOutputs(passes, passes.Revision(), nrd, compose);
    }
};
