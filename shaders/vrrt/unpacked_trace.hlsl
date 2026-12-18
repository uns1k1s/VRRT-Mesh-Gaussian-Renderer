// Separate proposal estimator. The host selects this only without a complete-ray GI publication.
#include "path_trace_bindings.hlsli"
#if VRRT_PACKED_PATH
#error Ordinary C6 cannot select the proposal estimator.
#endif
#include "path_indirect_transport.hlsli"
#include "proposal_trace.hlsli"
#include "path_mapping_entries.hlsli"
