#ifndef VRRT_PREPARE_VARIANT_HLSLI
#define VRRT_PREPARE_VARIANT_HLSLI

// Publish and the CPU dispatch must agree on this tile.
#define VRRT_PUBLISH_HEIGHT 8
#define VRRT_PUBLISH_THREADS (32 * VRRT_PUBLISH_HEIGHT)
#define VRRT_PACKED_PATH (CACHED_PATH_OPTIONS & 0x10000000)

// The replay journal shares this counter layout with the budget kernels.
#define VRRT_COUNTER_WORDS 57

// Two uint4 planes per execution slot.
#define VRRT_PATH_WORDS 8
#endif
