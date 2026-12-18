// A prepass can mix an old shadow boundary with the lit side of the same
// plane. Supersampled receivers provide independent evidence about that edge.
// Use the current observations to bound an inconsistent history, while keeping
// NRD's frame-based weights and the same stored state.
#if NRD_HAS_DIFF
Texture2D<float4> gRawDiffuse : register(M_T1, space0);
groupshared float4 s_Observations[BUFFER_Y][BUFFER_X];

void CheckDiffuseHistory(int2 threadPos, float z, float3 normal, uint material,
                         inout float4 diff, inout float4 history, inout float fastHistory, inout float age)
{
    float3 raw = 0; // sum, squared sum, total weight
    float2 filtered = 0;
    uint donors = 0, maxCount = 0;
    [unroll] for (int y=0; y<3; ++y)
    [unroll] for (int x=0; x<3; ++x)
    {
        int2 at = threadPos + int2(x,y);
        float4 sample = s_Observations[at.y][at.x];
        uint tag = uint(sample.w), count = tag & 31;
        if (!count || (tag >> 5) != material || abs(sample.z-z) >= max(.012,abs(z)*.012) ||
            dot(s_Normal_HitDistForTracking[at.y][at.x].xyz,normal) <= .96) continue;
        float w = min(float(count),4.0);
        raw += float3(sample.x,sample.x*sample.x,1)*w;
        filtered += float2(sample.y,sample.y*sample.y)*w;
        ++donors;
        maxCount = max(maxCount,count);
    }
    if (maxCount <= 1 || donors < 3) return;
    float2 rawMoments=raw.xy/raw.z, m=filtered/raw.z;
    float rawSem=sqrt(max(0.,rawMoments.y-rawMoments.x*rawMoments.x)/donors);
    float tolerance=.005+.09*rawMoments.x+2.*rawSem+m.x/(1.+raw.z);
    float2 interval=float2(max(0.,rawMoments.x-tolerance),rawMoments.x+tolerance);
    float filteredSem=sqrt(max(0.,m.y-m.x*m.x)/donors);
    float center=clamp(m.x,interval.x,interval.y);
    float radius=min(tolerance,.005+.09*center+2.*filteredSem);
    float old=GetLuma(history);
    float agreement=1.-smoothstep(radius,2.5*radius,abs(old-center));
    diff=ChangeLuma(diff,clamp(GetLuma(diff),interval.x,interval.y));
    if (agreement<1.) {
        float bound=clamp(old,max(0.,center-radius),center+radius);
        history=ChangeLuma(history,lerp(bound,old,agreement));
        fastHistory=lerp(bound,fastHistory,agreement);
        age*=agreement;
    }
}
#endif
