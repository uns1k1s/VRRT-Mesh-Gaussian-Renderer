#ifndef VRRT_LOD_CONTRACT_HLSLI
#define VRRT_LOD_CONTRACT_HLSLI

// VRRT propagates a two-scalar ray cone. Fast uses the original material LOD.
#define RTGI_SIMPLE_CONE VRRT_GBUFFER_PRIMARY
#define RTGI_LEGACY_FOOTPRINT (!VRRT_GBUFFER_PRIMARY)
#define RTGI_HAS_FOOTPRINT 1

#if VRRT_GBUFFER_PRIMARY
#undef RTGI_MATERIAL_CONES
#define RTGI_MATERIAL_CONES RTGI_SIMPLE_CONE
#endif

// Signature helpers are also used by the frozen test probes.
#define RTGI_FP_PARAM(type, name) , type name
#define RTGI_FP_ARG(value) , value
#define RTGI_FP_LOCAL(type, name) type name;

// VRRT computes half vectors locally where the BSDF needs them.

#if RTGI_LEGACY_FOOTPRINT
#define RTGI_DIFF_PARAM(type, name) , type name
#define RTGI_DIFF_ARG(value) , value
#define RTGI_DIFF_LOCAL(type, name) type name;
#else
#define RTGI_DIFF_PARAM(type, name)
#define RTGI_DIFF_ARG(value)
#define RTGI_DIFF_LOCAL(type, name)
#endif

#endif
