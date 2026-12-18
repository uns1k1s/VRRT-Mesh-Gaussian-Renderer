// Generate six indirect commands from sortMeta. Each command stores 16 bytes of
// root constants followed by 12 dispatch bytes. Unsupported sizes skip all passes.

cbuffer ArgsCB : register(b0)
{
    uint keyCapacity;
};

RWStructuredBuffer<uint> sortMeta : register(u0);
RWByteAddressBuffer indirectCommands : register(u1);

void WriteCommand(uint index, uint4 constants, uint3 dispatch)
{
    uint base = index * 28;

    indirectCommands.Store4(base, constants);
    indirectCommands.Store3(base + 16, dispatch);
}

[numthreads(1, 1, 1)]
void PrepareOneSweepArgs(uint3 tid : SV_DispatchThreadID)
{
    uint K = sortMeta[0];

    // Read capacity from sortMeta[3] so producer and consumer use the same limit.
    const uint cap = sortMeta[3];

    bool valid = sortMeta[2] != 0 && K > 0 && K <= cap;

    uint histBlocks = valid ? 1 + (K - 1) / 32768 : 0;
    uint partitions = valid ? 1 + (K - 1) / 3840 : 0;

    // One-dimensional dispatch and 30-bit histogram and look-back counters.
    valid = valid && histBlocks <= 65535 && partitions <= 65535 && K < (1u << 30);

    if (!valid)
    {
        histBlocks = 0;
        partitions = 0;
    }

    // The fourth constant encodes a partial dispatch and offset. Keep it zero for 1D.
    WriteCommand(0, uint4(K, 0, histBlocks, 0), uint3(histBlocks, 1, 1));

    WriteCommand(1, uint4(K, 0, partitions, 0), uint3(valid ? 4 : 0, 1, 1));

    for (uint p = 0; p < 4; ++p)
    {
        WriteCommand(2 + p, uint4(K, p * 8, partitions, 0), uint3(partitions, 1, 1));
    }
}
