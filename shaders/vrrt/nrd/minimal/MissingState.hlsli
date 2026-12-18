// Private radiance-only integration with the pinned R10G10B10A2 normal format.
// No extra full-resolution temporal history. Count is a whole-pixel trial count.
#if NRD_NORMAL_ENCODING != NRD_NORMAL_ENCODING_R10G10B10A2_UNORM || REBLUR_ACCUMSPEED_BITS != 6
#error Re-audit REBLUR material and age bits before changing formats.
#endif

static const uint MissingDiffuseBit = 1u << 14;
static const uint MissingSpecularBit = 1u << 15;
static const uint MissingSignalBits = (NRD_HAS_DIFF ? MissingDiffuseBit : 0u) | (NRD_HAS_SPEC ? MissingSpecularBit : 0u);
static const uint MissingUnknown = 2;
static const uint MissingSpatial = 3;

uint MissingAgeByte(float age) { return (uint)round(clamp(round(age), 0.0, 63.0) * (255.0 / 63.0)); }
uint MissingByte(float value) { return (uint)round(saturate(value) * 255.0); }
uint2 MissingDataBytes(float2 inputData)
{
#if !NRD_HAS_DIFF
    inputData.y = inputData.x;
#endif
    return (uint2)round(saturate(inputData) * 255.0);
}
uint MissingHeldByte(float age)
{
    uint b = MissingAgeByte(age);
    return b == 255 ? 254 : b + 1;
}
float MissingAge(uint b)
{
    return b == MissingUnknown || b == MissingSpatial ? 0.0 : round(float(b) * (63.0 / 255.0));
}

#if M_STAGE <= 2
Texture2D<uint> gMissingCount : register(M_T0, space0);
#endif
#if M_STAGE == 6 || (M_STAGE == 5 && TEMPORAL_STABILIZATION == 0)
    #if NRD_HAS_DIFF
        RWTexture2D<float> gMissingOutDiffuse : register(M_U0, space0);
    #endif
    #if NRD_HAS_SPEC && NRD_HAS_DIFF
        RWTexture2D<float> gMissingOutSpecular : register(M_U1, space0);
    #elif NRD_HAS_SPEC
        RWTexture2D<float> gMissingOutSpecular : register(M_U0, space0);
    #endif

void MissingClearPublic(int2 pos)
{
    if (any(pos > gRectSizeMinusOne)) return;
    #if NRD_HAS_DIFF
        gMissingOutDiffuse[pos] = 0;
    #endif
    #if NRD_HAS_SPEC
        gMissingOutSpecular[pos] = 0;
    #endif
}
// Preserve the exact stock packed frame age for observed lanes. A carry can
// lose age during stabilization but cannot earn a new frame for missing input.
uint MissingStoreLane(uint code, float finalAge, uint packedAge, out uint publicValue, out bool rejectNext)
{
    bool observed = code == MissingAgeByte(MissingAge(code));
    if (observed) {
        publicValue = 2 + packedAge;
        rejectNext = false;
        return packedAge;
    }
    if (code == MissingUnknown || code == MissingSpatial) {
        publicValue = code == MissingSpatial ? 1 : 0;
        rejectNext = true;
        return 0;
    }
    uint heldAge = (uint)round(clamp(finalAge,0.0,63.0));
    publicValue = 2 + heldAge;
    rejectNext = heldAge == 0;
    return heldAge;
}
uint MissingWriteFinal(int2 pos, uint upstream, float2 packed, float2 age)
{
    uint2 b = MissingDataBytes(packed);
    uint result = upstream;
    uint value; bool reject;
    #if NRD_HAS_DIFF
        uint d = MissingStoreLane(b.x,age.x,upstream & 63,value,reject);
        result = (result & ~63u) | d | (reject ? MissingDiffuseBit : 0);
        gMissingOutDiffuse[pos] = float(value) / 255.0;
    #endif
    #if NRD_HAS_SPEC
        uint s = MissingStoreLane(b.y,age.y,(upstream >> 6) & 63,value,reject);
        result = (result & ~(63u << 6)) | (s << 6) | (reject ? MissingSpecularBit : 0);
        gMissingOutSpecular[pos] = float(value) / 255.0;
    #endif
    return result;
}
#endif
