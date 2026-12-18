#if PSR_MIXED
// P0 follows the raster surface, even though REBLUR reprojects the virtual P1.
// A negative physical diffuse alpha identifies a valid P0 sample count. Ordinary
// GGX and rejected mirror paths keep their non-negative hit distance.
float4 PsrDiffuseHistory(uint2 p, float viewZ, float4 mr)
{
    if (ResetHistory || !RcInfo.w || NrdParams.w == 0)
        return 0;
    const float4 mv = CachedMotion[p];
    if (mv.w <= 0 || !all(isfinite(mv)))
        return 0;
    const float2 q = p + (NrdMotion ? mv.xy - UnjitterMotion : -mv.xy) * Size;
    const float z = NrdMotion ? viewZ + mv.z : LinearZ(mv.z, PreviousDepthAB);
    if (!(z > 0) || any(q < -1) || any(q >= Size))
        return 0;
    const uint owner = RasterOwner(RtgiRasterSurface[p]);
    const uint material = MaterialClass(mr, 0);
    const int2 base = int2(floor(q));
    const float2 fraction = frac(q);
    float4 sum = 0;
    [unroll] for (uint i = 0; i < 4; i++)
    {
        const int2 offset = int2(i & 1, i >> 1);
        const int2 tap = base + offset;
        if (any(tap < 0) || any(tap >= int2(Size)))
            continue;
        const uint2 id = PsrPreviousIdentity[tap];
        if (id.x != owner || !(id.y & PsrPreviousPlane) || (id.y & 0xffffu) != material)
            continue;
        const float depth = f16tof32((id.y >> 18) << 1);
        if (abs(z - depth) >= max(.012, .012 * z))
            continue;
        const float4 old = RcHistoryDiffuse[tap];
        if (old.a >= 0 || !all(isfinite(old)))
            continue;
        const float2 w = lerp(1 - fraction, fraction, float2(offset));
        sum += float4(old.rgb, 1) * (-old.a * w.x * w.y);
    }
    return sum;
}

// A newly exposed zero-count surface may lack history. Borrow only completed
// samples on the same face for display, leaving the temporal count at zero.
float3 PsrNeighborDiffuse(uint2 p, float4 mr)
{
    const uint surface = RtgiRasterSurface[p];
    const float2 normal = RtgiNormal[p].zw;
    float4 sum = 0;
    [loop] for (int i = 0; i < 9; ++i)
    {
        const int2 q = int2(p) + int2(i % 3, i / 3) - 1;
        if (i == 4 || any(q < 0) || any(q >= int2(Size)))
            continue;
        if (!Counts[q] || RtgiRasterSurface[q] != surface)
            continue;
        if (any(RtgiMaterial[q] != mr) || any(RtgiNormal[q].zw != normal))
            continue;
        const uint4 task = RayPlanes[Tasks[2 + q.y * Size.x + q.x]];
        if (task.y & PsrCompleted)
            sum += float4(asfloat(task.xzw), 1);
    }
    return sum.rgb / max(sum.a, 1);
}

void ResolvePsrDiffuse(uint2 p, uint index, uint count, float viewZ)
{
    const float4 mr = RtgiMaterial[p];
    if (!PsrRasterPlane(mr) || mr.b >= 1)
        return;
    if (NrdMaterialOut[p].a < 0)
        return;
    float4 sum = PsrDiffuseHistory(p, viewZ, mr);
    // PSR only runs with the full-frame mapping. A guide-only task is outside
    // the sampled count and must never be read as radiance or advance the age.
    if (count)
    {
        const uint first = Tasks[2 + index];
        [loop] for (uint i = 0; i < count; i++)
        {
            const uint4 task = RayPlanes[first + i];
            if (task.y & PsrCompleted)
                sum += float4(asfloat(task.xzw), 1);
        }
    }
    float3 color = sum.rgb / max(sum.a, 1e-6);
    if (!count && sum.a <= 1e-6)
        color = PsrNeighborDiffuse(p, mr);
    const float age = min(sum.a, max(1, RcResolve.x * .5));
    NrdDiffuseOut[p] = float4(clamp(color, 0, 65504), -age);
}
#endif

ResolvedSignal ResolveMappedPixel(uint2 p, uint index)
{
    uint count = Counts[p];
    const uint sequence = SequenceAt(p);
    QualityGuide guide = (QualityGuide)0;
    MomentSum sum = (MomentSum)0;
    if (!count)
        guide = QualityEmptyGuide(p);
    else
    {
#if VRRT_PACKED_PATH
        guide = QualityEmptyGuide(p);
#else
        uint4 fields = IntegrationData.Load4(index * 16);
        guide.valid = fields.w != 0x7fc00001u;
#endif
        if (guide.valid)
        {
#if !VRRT_PACKED_PATH
            guide.normal = asfloat(fields.xyz);
            guide.viewZ = asfloat(fields.w);
#endif
            const uint first = Tasks[2 + index];
            [loop] for (uint ordinal = 0; ordinal < count; ++ordinal)
            {
                VrrtPath path;
                const uint b = first + ordinal + PathCapacity;
                const uint4 sample = RayPlanes[b];
#if VRRT_PACKED_PATH
                if (sample.w == PathInvalidTrial)
                {
                    guide.valid = false;
                    break;
                }
#endif
                path.radiance = asfloat(sample.xyz);
                path.hitT = asfloat(sample.w & 0x7fffffffu);
                path.specular = (sample.w >> 31) != 0;
                AppendSample(sum, path);
            }
        }
    }
#if PSR_MIXED
    if (guide.valid)
        ResolvePsrDiffuse(p, index, count, guide.viewZ);
#endif
    return FinishQualityPixel(p, sequence, sum, guide);
}

[numthreads(8, 8, 1)]
void CSResolvePath(uint3 local : SV_DispatchThreadID)
{
    if (all(local.xy < WorkExtent))
        ResolveMappedPixel(local.xy + WorkOrigin, local.y * WorkExtent.x + local.x);
}

[numthreads(8, 8, 1)]
void CSResolvePathInspect(uint3 local : SV_DispatchThreadID)
{
    if (any(local.xy >= WorkExtent))
        return;
    const uint2 p = local.xy + WorkOrigin;
    const ResolvedSignal signal = ResolveMappedPixel(p, local.y * WorkExtent.x + local.x);
    FirstSample[p] = signal.first;
    CachedDiffuse[p] = signal.diffuse;
    CachedSpecular[p] = signal.specular;
    LobeCounts[p] = signal.lobes;
}
