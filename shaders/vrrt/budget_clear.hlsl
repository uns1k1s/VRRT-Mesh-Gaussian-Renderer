#include "common.hlsli"

RWStructuredBuffer<uint> Counters : register(u16);
RWStructuredBuffer<uint> Histogram : register(u17);
[numthreads(128, 1, 1)]
void CSClearBudget(uint i : SV_DispatchThreadID)
{
    if (i < VRRT_COUNTER_WORDS)
        Counters[i] = 0;
    if (i < RingCount * 80)
        Histogram[i] = 0;
}
