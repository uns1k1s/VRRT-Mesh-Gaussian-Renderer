#pragma once
#include "../RenderOptions.h"
#include "VrrtPathCapacity.h"
#include "../../../shaders/vrrt/prepare_variant.hlsli"

namespace mirror
{
inline constexpr unsigned radius = 75, stride = 4;
inline constexpr bool analytic = true;
inline bool UsesLighting(const RenderContext &ctx)
{
    return ctx.vrrtPsrActive && ctx.Settings().vrrtPsrView == VrrtPsrView::Off;
}
inline bool UsesDiffuse(const RenderContext &ctx)
{
    return UsesLighting(ctx) && ctx.mirrorMixed;
}
inline bool UsesDirect(const RenderContext &ctx)
{
    return UsesLighting(ctx) && analytic;
}
inline bool SupportsReflection(const RenderContext &ctx)
{
    const auto &s = ctx.Settings();
    // Mesh reflectors can hit the same triangle proxies used by indirect rays.
    if (s.vrrtInterobjectBounce != VrrtInterobjectBounce::On || s.nrdMode != NrdMode::Reblur || !s.nrdDiffuse ||
        !s.nrdSpecular || s.nrdValidation || s.nrdSignalsEnabled || !s.nrdFuseIndirectPrepare ||
        !s.cachedFuseSignals || !s.cachedFuseCompose || !s.cachedL1 || !s.cachedEmitterBvh ||
        s.cachedPublishRawLighting || s.rtgiDiagnostics || s.rtgiDebugMode || s.reflectionDebugMode ||
        s.nrdDebugView != NrdDebugView::Off)
        return false;

    const auto maximum = std::clamp(s.vrrtMaxSpp, 1, 16);
    const float target = std::clamp(s.vrrtTargetSpp, 1.f / 16.f, float(maximum));
    const auto budget = UINT(std::llround(double(ctx.Width()) * ctx.Height() * target));
    return !VrrtPathCapacity::For(ctx.Width(), ctx.Height(), maximum, budget, VRRT_PATH_WORDS,
                                  UINT64(ctx.Width()) * ctx.Height())
                .batched;
}

// An explicit box face or a mesh contained in one local coordinate plane.
inline bool FlatSheet(const MeshBounds &bounds)
{
    const auto &e = bounds.extents;
    return bounds.Valid() && (e.x == 0 || e.y == 0 || e.z == 0);
}

// Conservative projected box. Crossing the near plane requires the full viewport.
inline D3D12_RECT Bounds(const MeshBounds &bounds, const XMFLOAT4X4 &mvp, UINT w, UINT h)
{
    if (!bounds.Valid())
        return {0, 0, LONG(w), LONG(h)};
    D3D12_RECT r{LONG(w), LONG(h), 0, 0};
    const auto m = XMLoadFloat4x4(&mvp);
    const auto center = XMVectorSetW(XMLoadFloat3(&bounds.center), 1);
    const auto extent = XMLoadFloat3(&bounds.extents);
    for (int i = 0; i < 8; ++i)
    {
        const auto sign = XMVectorSet(i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, i & 4 ? 1.f : -1.f, 0.f);
        const auto p = XMVectorMultiplyAdd(sign, extent, center);
        XMFLOAT4 q;
        XMStoreFloat4(&q, XMVector4Transform(p, m));
        if (q.w <= .001f)
            return {0, 0, LONG(w), LONG(h)};
        const float x = std::clamp(.5f + .5f * q.x / q.w, 0.f, 1.f) * w;
        const float y = std::clamp(.5f - .5f * q.y / q.w, 0.f, 1.f) * h;
        r.left = (std::min)(r.left, LONG(x));
        r.top = (std::min)(r.top, LONG(y));
        r.right = (std::max)(r.right, LONG(ceilf(x)));
        r.bottom = (std::max)(r.bottom, LONG(ceilf(y)));
    }
    return r;
}
}
