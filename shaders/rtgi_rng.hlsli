#ifndef RTGI_RNG_HLSLI
#define RTGI_RNG_HLSLI

uint RtgiPcg(uint value)
{
    const uint state = value * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28) + 4)) ^ state) * 277803737u;
    return (word >> 22) ^ word;
}
uint RtgiRandomWord(uint2 pixel, uint frame, uint sample, uint channel)
{
    return RtgiPcg(pixel.x + RtgiPcg(pixel.y + RtgiPcg(frame + RtgiPcg(sample + channel * 0x9e3779b9u))));
}
float RtgiUnit(uint2 pixel, uint frame, uint sample, uint channel)
{
    return float(RtgiRandomWord(pixel, frame, sample, channel) >> 8) * (1.0f / 16777216.0f);
}
uint2 R7GroupRandom(uint2 pixel, uint seed, uint sample, uint channel)
{
    return uint2(0, 0);
}

#endif
