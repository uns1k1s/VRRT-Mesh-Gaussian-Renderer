// A single thread emits indirect arguments without CPU readback on the critical path.
// Overflow triggers growth after asynchronous readback. Insert a UAV barrier after
// the scan and read its output through root UAVs.

cbuffer PrepareCB : register(b0)
{
    uint gaussianCount;
    uint keyCapacity;
    uint numTiles; // Root constant for FindTileRanges.
    uint pad0;
};

RWStructuredBuffer<uint> cumCovered : register(u0);
RWStructuredBuffer<uint> tilesCovered : register(u1);

RWStructuredBuffer<uint> sortMeta : register(u2);
RWByteAddressBuffer generateArgs : register(u3);
RWByteAddressBuffer tileFindCmd : register(u4); // Indirect FindTileRanges command, 28 bytes.

[numthreads(1, 1, 1)]
void PrepareSortFrame(uint3 tid : SV_DispatchThreadID)
{
    uint total = 0;

    if (gaussianCount > 0)
    {
        uint last = gaussianCount - 1;

        total = cumCovered[last] + tilesCovered[last];
    }

    uint overflow = (total > keyCapacity) ? 1u : 0u;
    uint valid = (total > 0 && overflow == 0) ? 1u : 0u;

    sortMeta[0] = total;
    sortMeta[1] = overflow;
    sortMeta[2] = valid;
    sortMeta[3] = keyCapacity;

    // Match GenerateKeys group size.
    uint groupsX = valid ? (gaussianCount + 255u) / 256u : 0u;

    // D3D12_DISPATCH_ARGUMENTS, 12 bytes.
    generateArgs.Store3(0, uint3(groupsX, 1, 1));

    // D3D12 allows 65,535 groups per dimension. Balance long key streams across rows.
    // FindTileRanges uses 32 threads per group and checks 32 keys per thread.
    const uint findGroups = valid ? 1u + (total - 1u) / (32u * 32u) : 0u;
    const uint rows = max(1u, (findGroups + 65534u) / 65535u);
    const uint columns = rows == 1u ? findGroups : (findGroups + rows - 1u) / rows;
    tileFindCmd.Store4(0, uint4(numTiles, total, 0u, columns * 32u));
    tileFindCmd.Store3(16, uint3(columns, rows, 1u));
}
