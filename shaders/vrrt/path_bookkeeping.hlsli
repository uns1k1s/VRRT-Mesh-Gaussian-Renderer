Texture2D<uint> Counts : register(t40);
RWTexture2D<uint> NextSequence : register(u40);
RWTexture2D<float4> FirstSample : register(u41);
RWTexture2D<uint> LobeCounts : register(u42);

struct MomentSum
{
    float3 diffuse, specular;
    float diffuseT, specT;
    uint nd, ns, ndHit, nsHit;
    float4 first;
};
void AppendSample(inout MomentSum a, VrrtPath path)
{
    if (a.nd + a.ns == 0)
        a.first = float4(path.radiance, path.specular ? -1 : 1);
    if (path.specular)
    {
        a.ns++;
        a.specular += path.radiance;
        if (path.hitT > 0)
        {
            a.specT = a.nsHit ? min(a.specT, path.hitT) : path.hitT;
            a.nsHit++;
        }
    }
    else
    {
        a.nd++;
        a.diffuse += path.radiance;
        if (path.hitT > 0)
        {
            a.diffuseT += path.hitT;
            a.ndHit++;
        }
    }
}
uint SequenceAt(uint2 p)
{
    if (ResetHistory)
        return VrrtResetSequence();
    return NextSequence[p];
}

#if CACHED_PREPARED_ONLY
#include "quality_execution.hlsli"
#endif
