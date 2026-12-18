#include "../display_transfer.hlsli"

static const float3 SppColors[17] = {
#define SPP_COLOR(r, g, b) float3(r, g, b) / 255.f,
#include "spp_palette.inc"
#undef SPP_COLOR
};
static const float3 FractionalRequestColors[4] = {
#define SPP_COLOR(r, g, b) float3(r, g, b) / 255.f,
#include "request_palette.inc"
#undef SPP_COLOR
};

float3 RequestedSppColor(uint bucket)
{
    if (bucket == 255u)
        return 0;
    if (bucket < 63u)
        return DecodeDisplayGamma(FractionalRequestColors[clamp(int(log2(Rate(bucket))) + 4, 0, 3)]);
    return DecodeDisplayGamma(SppColors[clamp(bucket - 63u, 1u, 16u)]);
}

float3 AllocatedSppColor(uint count)
{
    return DecodeDisplayGamma(SppColors[min(count, 16u)]);
}
