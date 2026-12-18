#pragma once
#include "SecondaryLighting.h"
#include "../raytracing/OpacityMicromaps.h"

namespace vrrt
{
// SHARC's SharcPackedData requires native float16_t storage even with SHARC_USE_FP16=0.
inline constexpr const wchar_t *SharcFlags[]{L"-enable-16bit-types"};
inline constexpr auto FreshSpecular = L";VRRT_FRESH_SPECULAR=1";
inline constexpr auto ReuseSpecular = L";VRRT_FRESH_SPECULAR=0";

inline std::wstring_view EmitterDefines(RenderContext &ctx, const SecondaryLighting &lighting, opacity::Mode mode)
{
    if (mode != opacity::Mode::Off && mode != opacity::Mode::Mip2 && mode != opacity::Mode::Mixed)
        return {};
    const auto &settings = ctx.Settings();
    if (!settings.cachedCompactEmitters || !settings.cachedEmitterBvh)
        return {};
    if (lighting.AllEmittersBaked())
        return ctx.scene->MeshDataMayDiffer() ? L"" : L";EMITTER_COMPACT=1;EMITTER_BAKED=1";
    return ctx.scene->NativeGeometryMayDiffer() ? L"" : L";EMITTER_COMPACT=1;EMITTER_BAKED=0";
}
}
