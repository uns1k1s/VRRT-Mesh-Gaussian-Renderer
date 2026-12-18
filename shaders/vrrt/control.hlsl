#include "common.hlsli"

#include "NRD.hlsli"
Texture2D<float> Depth : register(t0);
#include "gbuffer_normal.hlsli"
#include "raster_identity.hlsli"
Texture2D<float4> Normal : register(t1);
Texture2D<float4> Mr : register(t2);
Texture2D<uint> Owner : register(t3);
Texture2D<float4> Motion : register(t4);
Texture2D<uint2> LastIdentity : register(t5);
Texture2D<float4> SharedGradient : register(t6);
Texture2D<float> DiffuseState : register(t7);
Texture2D<float4> PreviousNormal : register(t8);
Texture2D<float> PreviousZ : register(t9);
Texture2D<float> SpecularState : register(t10);
#if !VRRT_GBUFFER_PRIMARY
Texture2D<uint4> Surface : register(t11);
#endif
RWTexture2D<uint2> NextIdentity : register(u0);
RWTexture2D<uint> Request : register(u1);
RWStructuredBuffer<uint> Histogram : register(u17);
groupshared uint localH[80];
#include "shared_gradient.hlsli"
#include "gradient_request.hlsli"
#if VRRT_PSR
#include "psr_layout.hlsli"
#endif
[numthreads(32, 16, 1)]
void CSRequest(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex,
                                    uint3 gid : SV_GroupID)
{
    if (lane < 80)
        localH[lane] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 p = id.xy;
    if (all(p < Size))
    {
        float d = Depth[p];
        float z = LinearZ(d, DepthAB);
#if VRRT_GBUFFER_PRIMARY
        uint packedIdentity = Owner[p];
        uint4 surface = uint4(
            RasterSurfaceType(Mr[p]) == RASTER_SURFACE_GAUSSIAN ? 0xffffffffu : (packedIdentity >> 16), 0, 0, 0);
#else
        uint4 surface = Surface[p];
#endif
        bool eligible = CameraSurfaceValid(d, surface.x);
        float3 normal = DecodeRasterNs(Normal.Load(int3(p, 0)));
#if VRRT_GBUFFER_PRIMARY
        uint2 identity = eligible ? uint2(RasterOwner(packedIdentity), MaterialClass(Mr[p], surface)) : 0;
#else
        uint2 identity = eligible ? uint2(Owner[p], MaterialClass(Mr[p], surface)) : 0;
#endif
#if VRRT_PSR
        const bool psrPlane = eligible && PsrRasterPlane(Mr[p]);
        // Preserve physical depth at old mirror taps even if REBLUR consumes virtual depth.
        const uint physical = psrPlane ? PsrPreviousPlane | ((f32tof16(min(z, 65504)) >> 1) << 18) : 0;
        NextIdentity[p] = uint2(identity.x, identity.y | physical);
#else
        NextIdentity[p] = identity;
#endif
        float4 history = 0, mv = Motion[p];
        float sumW = 0, geometryWeight = 0;
        uint tapMask = 0;
        bool revealed = false;
        if (eligible && !ResetHistory && mv.w > 0)
        {
            float2 q = p + (NrdMotion ? mv.xy - UnjitterMotion : -mv.xy) * Size;
            float predicted = NrdMotion ? z + mv.z : LinearZ(mv.z, PreviousDepthAB);
            int2 base = (int2)floor(q);
            float2 f = frac(q);
            [unroll] for (int j = 0; j < 4; j++)
            {
                int2 off = int2(j & 1, j >> 1), tap = base + off;
                if (any(tap < 0) || any(tap >= int2(Size)))
                    continue;
                uint2 prior = LastIdentity[tap];
                uint4 oldGuide = uint4(prior.x, asuint(PreviousZ[tap]), 0, prior.y);
#if VRRT_PSR
                const bool oldPlane = (prior.y & PsrPreviousPlane) != 0;
                if (oldPlane)
                    oldGuide.y = asuint(f16tof32((prior.y >> 18) << 1));
#endif
                // At a half-pixel tie either nearest texel can win after projection.
                // Allow 1/256 pixel for rounding in forward and inverse projection.
                bool nearestDepth = all(abs(float2(off) - f) <= .5 + 1.0 / 256.0);
                if (nearestDepth && oldGuide.x && oldGuide.x != identity.x)
                    revealed |= asfloat(oldGuide.y) + max(.012, .012 * predicted) < predicted;
                if (identity.x == 0 || identity.x != oldGuide.x ||
                    abs(predicted - asfloat(oldGuide.y)) >= max(.012, .012 * predicted) ||
                    ((oldGuide.w ^ identity.y) & 0x10000u) ||
                    abs(int(identity.y & 255u) - int(oldGuide.w & 255u)) > 12 ||
                    abs(int((identity.y >> 8) & 255u) - int((oldGuide.w >> 8) & 255u)) > 12)
                    continue;
#if VRRT_PSR
                if (oldPlane != psrPlane)
                    continue;
                // A certified planar face with the same owner has a stable physical normal.
                if (!oldPlane)
#endif
                    if (dot(normal, NRD_FrontEnd_UnpackNormalAndRoughness(PreviousNormal[tap]).xyz) <= .90)
                        continue;
                float2 weight = lerp(1 - f, f, (float2)off);
                float w = weight.x * weight.y;
                geometryWeight += w;
                if (w > .0001)
                    tapMask |= 1u << j;
                float2 age = 0;
                if (HistorySource == 2
#if VRRT_PSR
                    && !oldPlane // P1 lobe ages have no physical P0 meaning.
#endif
                )
                {
                    // A spatial fallback is tagged separately from trusted temporal history.
                    age = max(0, round(255 * float2(DiffuseState[tap], SpecularState[tap])) - 2);
                }
                history.xy += w * age;
                sumW += w;
            }
        }
        // A valid bilinear neighbor can lie beside a foreground edge. The surface
        // at the actual reprojected sample center was covered on the previous frame.
        if (revealed)
        {
            sumW = 0;
            geometryWeight = 0;
        }
        if (sumW > .001)
            history /= sumW;
        else
            history = 0;
        float2 grad = eligible ? ReceiverGradient(p, mv, z) : 0;
        // An unknown replay cannot disprove the history of a matched surface.
        // Keep the count and request a fresh sample; do not exponentially erase it.
        float confidence = grad.y > 0 ? 1 - smoothstep(.10, .65, grad.x) : 1;
        uint b = 255;
        if (eligible)
        {
            bool exposed = revealed || geometryWeight <= .001;
            float roughness = Mr[p].g, metallic = Mr[p].b;
            bool glossy = roughness < .20 || metallic > .50;
            float age = metallic >= .99 ? history.y : glossy ? min(history.x, history.y) : history.x;
            float predictedAge = age * (confidence + (1 - confidence) / (1 + age));
            if (ResetHistory)
                b = 64;
            else if (exposed)
                b = 63u + MaxSamples;
            else if (VrrtHasGradientRequest(grad))
                b = 63u + VrrtGradientRequest(grad.x, MaxSamples);
            else if (!ReplayComparable || grad.y <= 0 || predictedAge < 4 || glossy)
                b = 64;
            else
                b = predictedAge < 8 ? 62 : predictedAge < 16 ? 60 : predictedAge < 24 ? 56 : 48;
            InterlockedAdd(localH[b], 1);
        }
        Request[p] = b | (tapMask << 8) | (uint(geometryWeight > .001) << 12) | (uint(grad.y > 0) << 13) |
                     (uint(revealed) << 15);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < TileBuckets)
    {
        uint bucket = RequestedBucket(lane);
        uint n = localH[bucket];
        if (n)
            InterlockedAdd(Histogram[Ring(gid.xy) * 80 + bucket], n);
    }
}
