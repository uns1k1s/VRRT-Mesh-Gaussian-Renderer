// Each Gaussian owns a prefix-sum range. Pack tile ID into the upper 16 bits
// and front-to-back depth into the lower bits. Invalid frames dispatch zero groups.

cbuffer GenerateKeysCB : register(b0)
{
    uint gaussianCount;
    uint numTilesX;
    uint keyCapacity;
    float depthScale;
    uint depthBegin;
};

RWStructuredBuffer<uint> cumCovered : register(u0);
RWStructuredBuffer<uint> tilesCovered : register(u1);
RWStructuredBuffer<uint> rects : register(u2);
RWStructuredBuffer<float> depths : register(u3);
RWStructuredBuffer<uint> sortMeta : register(u4); // Index 2 holds the valid flag.
RWStructuredBuffer<uint> sortKeys : register(u5);
RWStructuredBuffer<uint> sortValues : register(u6);

[numthreads(256, 1, 1)]
void GenerateKeys(uint3 tid : SV_DispatchThreadID)
{
    uint gid = tid.x;

    if (gid >= gaussianCount || sortMeta[2] == 0)
        return;

    uint count = tilesCovered[gid];
    uint offset = cumCovered[gid];

    if (offset > keyCapacity || count > keyCapacity - offset)
        return;

    if (count == 0)
        return;

    const uint minTx = rects[gid * 4 + 0];
    const uint minTy = rects[gid * 4 + 1];
    const uint maxTx = rects[gid * 4 + 2];

    const uint w = maxTx - minTx + 1;
    if (w == 0)
        return;

    // Positive float bit patterns are ordered by depth. Scaling their difference
    // preserves near-surface precision even when several clouds span many octaves.
    const uint depth = asuint(-depths[gid]);
    const uint depthBits = (uint)min(float(max(depth, depthBegin) - depthBegin) * depthScale, 65535.0);

    for (uint i = 0; i < count; i++)
    {
        uint tile_id = (minTy + (i / w)) * numTilesX + (minTx + (i % w));
        sortKeys[offset + i] = (tile_id << 16) | depthBits;
        sortValues[offset + i] = gid;
    }
}
