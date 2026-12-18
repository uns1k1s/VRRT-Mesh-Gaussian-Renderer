// Clear every tile before scanning sorted keys. A tile boundary ends one range
// and starts the next. Empty tiles keep [0,0). Only the key scan dispatches indirectly.

cbuffer TileRangeCB : register(b0)
{
    uint numTiles;
    uint numKeys;
    uint dispatchOffset; // Offset for chunked dispatches.
    uint blocksPerRow;   // Threads across a row of the indirect dispatch.
};

RWStructuredBuffer<uint> tileRanges : register(u0); // Half-open range per tile.
RWStructuredBuffer<uint> sortedKeys : register(u1); // Read through a root UAV.

[numthreads(32, 1, 1)]
void ClearTileRanges(uint3 tid : SV_DispatchThreadID)
{
    const uint idx = tid.x;
    if (idx >= numTiles)
        return;
    tileRanges[idx * 2 + 0] = 0;
    tileRanges[idx * 2 + 1] = 0;
}

    [numthreads(32, 1, 1)]
void FindTileRanges(uint3 tid : SV_DispatchThreadID)
{
    const uint block = tid.y * blocksPerRow + tid.x;
    // Reject the padded tail before scaling the block index to a key offset.
    if (dispatchOffset >= numKeys || block > (numKeys - 1u - dispatchOffset) / 32u)
        return;
    const uint first = dispatchOffset + 32u * block;

    // Each block owns transitions at its first key through its last key.
    // Equal endpoints exclude every transition because tile IDs are sorted.
    const uint stop = first + min(32u, numKeys - first);
    uint tile = sortedKeys[first ? first - 1 : 0] >> 16;
    const uint last = sortedKeys[stop - 1] >> 16;
    uint cursor = first;
    [loop] while (tile < last)
    {
        // Find the first key after this tile. The upper bound always carries
        // its tile ID, including when several IDs are skipped by empty tiles.
        uint lo = cursor, hi = stop - 1, next = last;
        [loop] while (lo < hi)
        {
            uint mid = lo + (hi - lo) / 2;
            uint probe = sortedKeys[mid] >> 16;
            if (probe == tile)
                lo = mid + 1;
            else
            {
                hi = mid;
                next = probe;
            }
        }
        if (next >= numTiles)
            return;
        tileRanges[tile * 2 + 1] = lo;
        tileRanges[next * 2] = lo;
        cursor = lo + 1;
        tile = next;
    }

    // ClearTileRanges already initialized the first occupied tile's start.
    if (stop == numKeys && last < numTiles)
        tileRanges[last * 2 + 1] = numKeys;
}
