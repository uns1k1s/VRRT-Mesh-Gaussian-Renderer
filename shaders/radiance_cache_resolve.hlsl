#include "radiance_cache.hlsli"

[numthreads(256, 1, 1)]
void CSClear(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= RcControls.x)
        return;
    RcHash[id.x] = HASH_GRID_INVALID_HASH_KEY;
    RcAccumulation[id.x] = SharcZeroAccumulationData();
    RcResolved[id.x] = SharcZeroPackedData();
}

[numthreads(256, 1, 1)]
void CSResolve(uint3 id : SV_DispatchThreadID)
{
    SharcResolveParameters resolve;
    resolve.cameraPositionPrev = RcPreviousCamera.xyz;
    resolve.accumulationFrameNum = RcResolve.x;
    resolve.staleFrameNumMax = RcResolve.y;
    resolve.responsiveFrameNum = RcResolve.z;
    resolve.frameIndex = RcInfo.z;
    SharcResolveEntry(id.x, RadianceCacheParameters(), resolve);
}
