// Ordinary GI has no fallback in this translation unit.
#define VRRT_ORDINARY_GI_ENTRY 1
#include "path_trace_bindings.hlsli"
#if !VRRT_PACKED_PATH
#error This entry requires a complete C6 publication.
#endif
#include "path_sampling.hlsli"
#include "path_transport.hlsli"
#if VRRT_PSR
#include "path_direct_lighting.hlsli"
#endif
#include "secondary_gi.hlsli"
// Only the separate Resolve PSO consumes the current raster guide.
#include "path_mapping_entries.hlsli"
