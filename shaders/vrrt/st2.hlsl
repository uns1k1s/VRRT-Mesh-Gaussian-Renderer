// Each wave owns a contiguous slice. Histogram rows are private to a wave.
// Cross-wave prefix order is deterministic on the target's 32-lane groups.
#define SIDE 2
#define INVALID_BIN 16
#if VRRT_PSR_GROUP == 2
#define BINS 33
#elif VRRT_PSR_GROUP
#define BINS 17
#else
#define BINS 65
#endif
cbuffer Config : register(b0)
{
    uint nx, ny;
}
RWStructuredBuffer<uint2> tiles : register(u0);
RWStructuredBuffer<uint4> planes : register(u1);
RWStructuredBuffer<uint> order : register(u2);
RWStructuredBuffer<uint> offsets : register(u3);

uint2 child(uint2 block, uint j)
{
    uint2 t = block * SIDE + uint2(j % SIDE, j / SIDE);
    if (t.x >= nx || t.y >= ny)
        return 0;
    return tiles[t.y * nx + t.x];
}
// One CTA scans the small array of SuperTile totals in row-major order.
// Every iteration consumes up to 256 SuperTiles, including empty ones.
groupshared uint waveSum[8], carry;
[WaveSize(32)][numthreads(256, 1, 1)]
void Scan(uint i : SV_GroupIndex)
{
    uint cols = (nx + SIDE - 1) / SIDE, n = cols * ((ny + SIDE - 1) / SIDE);
    if (!i)
        carry = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint base = 0; base < n; base += 256)
    {
        uint id = base + i, total = 0;
        if (id < n)
            for (uint j = 0; j < SIDE * SIDE; ++j)
                total += child(uint2(id % cols, id / cols), j).y;
        uint rank = WavePrefixSum(total), sum = WaveActiveSum(total);
        if (WaveIsFirstLane())
            waveSum[i / 32] = sum;
        GroupMemoryBarrierWithGroupSync();
        uint pos = carry + rank;
        for (uint w = 0; w < i / 32; ++w)
            pos += waveSum[w];
        if (id < n)
            offsets[id] = pos;
        GroupMemoryBarrierWithGroupSync();
        if (i == 255)
            carry = pos + total;
        GroupMemoryBarrierWithGroupSync();
    }
} groupshared uint start[5],
    original[4], hist[4 * BINS], sums[4];
uint slotAt(uint j)
{

    uint k = 0;
    [unroll] for (uint step = SIDE * SIDE / 2; step > 0; step >>= 1) if (start[k + step] <= j) k += step;
    return original[k] + (j - start[k]);
}
uint keyOf(uint k)
{
#if VRRT_PSR_GROUP
    uint2 task = planes[k].xy;
    if (task.y & 16u)
        return ((task.y >> 8) & 15) + (VRRT_PSR_GROUP == 2 ? 17 : 0);
    uint x = task.x;
    return x <= 1 ? INVALID_BIN : ((x >> 30) << 2) | ((x >> 14) & 3);
#else
    uint x = planes[k].x;
    // Sort the two packed direction coordinates by their top three bits.
    return x <= 1 ? 64 : ((x >> 29) << 3) | ((x >> 13) & 7);
#endif
}
// One atomic per distinct key per wave. Lane rank and the prefix across
// waves make the result stable even when different waves progress unevenly.
uint append(uint w, uint bin)
{
    uint mask = WaveMatch(bin).x, lane = WaveGetLaneIndex(), leader = firstbitlow(mask), base = 0;
    if (lane == leader)
        InterlockedAdd(hist[w * BINS + bin], countbits(mask), base);
    return WaveReadLaneAt(base, leader) + countbits(mask & ((1u << lane) - 1));
}

[WaveSize(32)][numthreads(128, 1, 1)]
void Bucket(uint3 g : SV_GroupID, uint i : SV_GroupIndex)
{
    uint w = i / 32, lane = i % 32;
    if (i < SIDE * SIDE)
    {
        uint2 a = child(g.xy, i);
        original[i] = a.x;
        start[i + 1] = a.y;
    }
    for (uint j = i; j < 4 * BINS; j += 128)
        hist[j] = 0;
    if (i == 0)
    {
        start[0] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (i == 0)
        for (uint j = 1; j <= SIDE * SIDE; ++j)
            start[j] += start[j - 1];
    GroupMemoryBarrierWithGroupSync();
    uint n = start[SIDE * SIDE];
    if (!n)
        return;
    uint outBase = offsets[g.y * ((nx + SIDE - 1) / SIDE) + g.x];
    uint span = (n + 3) / 4, first = min(n, w * span), end = min(n, first + span);
    for (uint j = first + lane; j < end; j += 32)
        append(w, keyOf(slotAt(j)));
    GroupMemoryBarrierWithGroupSync();
    uint total = 0;
    if (i < BINS)
        for (uint u = 0; u < 4; ++u)
            total += hist[u * BINS + i];
    uint base = WavePrefixSum(total), sum = WaveActiveSum(total);
    if (!lane)
        sums[w] = sum;
    GroupMemoryBarrierWithGroupSync();
    if (i < BINS)
    {
        for (uint u = 0; u < w; ++u)
            base += sums[u];
        for (uint u = 0; u < 4; ++u)
        {
            uint h = u * BINS + i, c = hist[h];
            hist[h] = base;
            base += c;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = first + lane; j < end; j += 32)
    {
        uint k = slotAt(j), bin = keyOf(k), rank = append(w, bin);
        order[outBase + rank] = k;
    }
}
