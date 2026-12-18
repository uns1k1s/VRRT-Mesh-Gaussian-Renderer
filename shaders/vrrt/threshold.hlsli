#include "common.hlsli"

StructuredBuffer<uint> Histogram : register(t16);
RWStructuredBuffer<uint> Decision : register(u16);
RWStructuredBuffer<uint> Counters : register(u17);
groupshared uint population[80], affected[512], direction;
groupshared int low, high;
groupshared float promotion;

float ThresholdRate(int bucket)
{
    return bucket < 0 ? 0 : Rate(bucket);
}

[numthreads(128, 1, 1)]
void CSSolveThreshold(uint lane : SV_GroupIndex)
{
    if (lane < 80)
    {
        uint total = 0;
        for (uint r = 0; r < RingCount; r++)
            total += Histogram[r * 80 + lane];
        population[lane] = total;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
    {
        uint eligible = 0;
        float wanted = 0;
        int cap = 63 + int(MaxSamples);
        for (int b = 0; b <= cap; b++)
        {
            eligible += population[b];
            wanted += population[b] * Rate(b);
        }
        uint target = FeasibleBudget(eligible);
        direction = (abs(wanted - target) < .0001) ? 0 : wanted > target ? 1 : 2;
        low = -1;
        high = 0;
        promotion = 0;
        if (direction)
        {
            uint prefix = 0;
            float prefixWeight = 0, base = direction == 1 ? 0 : wanted;
            for (int b = 0; b <= cap; b++)
            {
                prefix += population[b];
                float rate = Rate(b);
                prefixWeight += population[b] * rate;
                float adjusted = direction == 1 ? prefixWeight + (eligible - prefix) * rate
                                                : prefix * rate + (wanted - prefixWeight);
                if (adjusted > target)
                {
                    high = b;
                    promotion = max(float(target) - base, 0.) / max(rate - ThresholdRate(low), 1.e-10);
                    break;
                }
                low = high = b;
                base = adjusted;
            }
        }
        Decision[0] = direction;
        Counters[0] = eligible;
        Counters[1] = target;
        Counters[16] = low + 1;
        Counters[17] = direction == 1;
        Counters[18] = uint(round(wanted));
        Counters[29] = target;
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint r = lane; r < RingCount; r += 128)
    {
        uint n = 0;
        if (direction && low != high)
        {
            int first = direction == 1 ? high : 0, last = direction == 1 ? 63 + int(MaxSamples) : low;
            for (int b = first; b <= last; b++)
                n += Histogram[r * 80 + b];
        }
        affected[r] = n;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
    {
        float left = promotion;
        uint boundary = RingCount;
        for (int r = int(RingCount) - 1; r >= 0; r--)
        {
            float fraction = affected[r] ? saturate(left / affected[r]) : float(left > 0);
            if (fraction > 0 && fraction < 1)
                boundary = r;
            left = max(0., left - affected[r]);
            affected[r] = asuint(lerp(ThresholdRate(low), ThresholdRate(high), fraction));
            Decision[1 + r] = affected[r];
        }
        Counters[28] = boundary;
    }
}
