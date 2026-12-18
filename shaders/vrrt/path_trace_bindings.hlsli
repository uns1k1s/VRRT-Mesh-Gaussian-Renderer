#include "common.hlsli"
#include "prepared_direction.hlsli"
#include "path_layout.hlsli"

#if !VRRT_GBUFFER_PRIMARY || !VRRT_DUAL_NORMAL
#error Dedicated VRRT tracing requires the compact S1 raster inputs.
#endif

#define CACHED_PREPARED_ONLY (CACHED_PATH_OPTIONS & 0x80000)
#define CACHED_SINGLE_MESH_FAST (CACHED_PATH_OPTIONS & 2)
#define CACHED_COMPACT_LIGHTS (CACHED_PATH_OPTIONS & 4)
#define CACHED_PRIMARY_EMITTER_MIS (CACHED_PATH_OPTIONS & 32)
#define CACHED_BSDF_EMITTERS (CACHED_PATH_OPTIONS & 256)
#define RTGI_IDENTITY_INSTANCES (CACHED_PATH_OPTIONS & 0x10000)
#define RTGI_NO_ANALYTIC_LIGHTS (CACHED_PATH_OPTIONS & 0x20000)
#define RTGI_NO_ENVIRONMENT (CACHED_PATH_OPTIONS & 0x40000)
#define RTGI_NO_SURFEL_PROXY (CACHED_PATH_OPTIONS & 0x2000000)
#define CACHED_REFINE_GLOSSY (CACHED_PATH_OPTIONS & 0x1000000)
#define CACHED_ROUGH_PASS (CACHED_PATH_OPTIONS & 0x4000000)
#define VRRT_OPAQUE_MASK ((RtgiTransportFlags & 0x10000u) ? 1u : 0xffu)

Texture2D<float> RtgiDepth : register(t0);
Texture2D<float4> RtgiNormal : register(t1);
Texture2D<float4> RtgiMaterial : register(t2);
Texture2D<float4> RtgiAlbedo : register(t3);
Texture2D<uint> RtgiRasterSurface : register(t10);
Texture2D<float4> CachedMotion : register(t22);
SamplerState RtgiSampler : register(s0);
RWTexture2D<float4> CachedDiffuse : register(u0);
RWTexture2D<float4> CachedSpecular : register(u1);
StructuredBuffer<uint> Tasks : register(t0, space3);
#if !VRRT_PACKED_PATH
RWByteAddressBuffer IntegrationData : register(u0, space3);
uint VrrtSelector(uint slot)
{
    return IntegrationData.Load(slot * 16 + 12);
}
#endif
RWStructuredBuffer<uint4> RayPlanes : register(u1, space3);

uint VrrtTraceAuxiliaryIndex(uint result)
{
    const uint pixels = WorkExtent.x * WorkExtent.y;
    // Only the directory includes the local pixel prefix.
    return result - pixels;
}

RWStructuredBuffer<uint> Counters : register(u45);

cbuffer CachedPathConstants : register(b1)
{
    uint4 CachedPathInfo;
    float2 CachedEmitterHeight;
};

#define RTGI_CB_REGISTER b0
#include "../rtgi_constants.hlsli"
static uint VrrtSampleSeed, VrrtSequence, VrrtRoute;
static uint4 VrrtQueries;
#if !VRRT_PACKED_PATH || !defined(VRRT_ORDINARY_GI_ENTRY) || VRRT_PSR
static uint4 VrrtP0;
#endif
#include "path_statistics.hlsli"
#define RtgiFrameSeed VrrtSampleSeed

#include "../light_data.hlsli"
#include "../ray_footprint.hlsli"
#include "../rtgi_rng.hlsli"
#if !VRRT_DIRECT_STAGE
#include "../radiance_cache.hlsli"
#endif
#include "NRD.hlsli"
#define NRD_RUNTIME 1
#include "../nrd_signal_outputs.hlsli"
#include "path_types.hlsli"
#include "path_hit.hlsli"
#if VRRT_PACKED_PATH && defined(VRRT_ORDINARY_GI_ENTRY)
#include "gbuffer_normal.hlsli"
#include "raster_identity.hlsli"
#else
#include "path_primary.hlsli"
#endif
#include "path_sampling_math.hlsli"
#if VRRT_PSR
#include "psr_layout.hlsli"
#endif
uint VrrtEmitterWord(uint2 pixel, uint scramble, uint channel)
{
    return RtgiRandomWord(pixel, scramble ^ CachedPathInfo.w, 0, channel) ^ reversebits(VrrtSequence);
}

#include "path_lighting.hlsli"
#if CACHED_PRIMARY_EMITTER_MIS
#include "path_emitter_mis.hlsli"
#endif

#if !CACHED_BSDF_EMITTERS
#include "../secondary_lobe.hlsli"
#endif

struct VrrtPath
{
    float3 radiance;
    float hitT;
    bool specular;
};

#include "path_bookkeeping.hlsli"

#ifdef VRRT_ST2
RWStructuredBuffer<uint> GIOrder : register(u0, space3);
#endif
bool VrrtTaskAt(uint e, out uint2 pixel, out uint ordinal, out uint result, out uint guide)
{
    pixel = 0;
    ordinal = result = guide = 0;
    const uint total = Tasks[0];
    const uint pixels = WorkExtent.x * WorkExtent.y;
    if (e >= total)
        return false;
#ifdef VRRT_ST2
    const uint k = GIOrder[e];
#else
    const uint k = e;
#endif
    const uint task = Tasks[2 + pixels + k];
    const uint index = task & 0x0fffffffu;
    pixel = uint2(index % Size.x, index / Size.x);
    ordinal = task >> 28;
    result = pixels + k;
    guide = (pixel.y - WorkOrigin.y) * WorkExtent.x + (pixel.x - WorkOrigin.x);
    return true;
}
bool VrrtMappedTask(uint3 group, uint lane, out uint2 pixel, out uint ordinal, out uint result,
                    out uint guide)
{
    const uint groupIndex = group.y * Tasks[1] + group.x;
    // Padding in the final rectangular row can overflow a 32-bit lane index.
    if (groupIndex >= (Tasks[0] + 63) / 64)
    {
        pixel = 0;
        ordinal = result = guide = 0;
        return false;
    }
    return VrrtTaskAt(groupIndex * 64 + lane, pixel, ordinal, result, guide);
}
