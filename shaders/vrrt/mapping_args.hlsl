#include "common.hlsli"

RWStructuredBuffer<uint> Arguments : register(u16);
RWStructuredBuffer<uint> Counters : register(u17);
RWStructuredBuffer<uint> Mapping : register(u18);

[numthreads(1, 1, 1)]
void CSClearBatch()
{
    Mapping[0] = 0;
}

void WriteDispatchArgs(uint total)
{
    const uint groups = (total + 63u) / 64u;
    const uint rows = max(1u, (groups + 65534u) / 65535u);
    const uint width = (groups + rows - 1u) / rows;
    Mapping[0] = total;
    Mapping[1] = width;
    Arguments[0] = width;
    Arguments[1] = rows;
    Arguments[2] = 1;
    const uint2 screen = (WorkExtent + 7) / 8;
    Arguments[3] = screen.x;
    Arguments[4] = screen.y;
    Arguments[5] = 1;
}

[numthreads(1, 1, 1)]
void CSFrameArgs()
{
    WriteDispatchArgs(Counters[2]);
}

[numthreads(1, 1, 1)]
void CSBatchArgs()
{
    WriteDispatchArgs(Mapping[0]);
}
