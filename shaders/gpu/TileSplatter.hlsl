// One group composites a tile front to back. Inputs stay in UAV state and are read
// via root UAVs. Store accumulated color and remaining transmittance separately
// so background composition can happen later.

cbuffer SplatCB : register(b0)
{
    uint width;
    uint height;
    uint numTilesX;
    uint numTilesY;
    float conicScale;   // Scaling inverse covariance by k scales the footprint by 1/sqrt(k).
    uint checkInterval; // Batches per tile termination check. Zero disables checks.
    uint storeDepth, padding;
};

RWTexture2D<float4> outputImage : register(u0);
RWStructuredBuffer<uint> tileRanges : register(u1);
RWStructuredBuffer<uint> sortedValues : register(u2);
RWStructuredBuffer<float4> positions2D : register(u3);
RWStructuredBuffer<float4> conics : register(u4);
RWStructuredBuffer<float4> colors : register(u5);

[numthreads(16, 16, 1)]
void TileSplatter(uint3 groupID : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const uint2 pixel = groupID.xy * 16u + tid.xy;
    const uint tileID = groupID.y * numTilesX + groupID.x;

    // Empty tiles transmit the full background.
    if (pixel.x >= width || pixel.y >= height)
        return;

    const uint start = tileRanges[tileID * 2 + 0];
    const uint end = tileRanges[tileID * 2 + 1];

    float3 C = float3(0.0, 0.0, 0.0);
    float T = 1.0;

    if (end > start)
    {
        const float fx = float(pixel.x) + 0.5f;
        const float fy = float(pixel.y) + 0.5f;

        for (uint idx = start; idx < end; ++idx)
        {
            const uint gid = sortedValues[idx];

            const float4 p4 = positions2D[gid];
            const float dx = fx - p4.x;
            const float dy = fy - p4.y;

            const float4 conic = conics[gid];
            const float power =
                -0.5f * (conic.x * dx * dx + 2.0f * conic.y * dx * dy + conic.z * dy * dy) * conicScale;
            // Below -6, even unit opacity falls below 1/255. Skip the exponential.
            if (power > 0.0f || power < -6.0f)
                continue;

            const float4 col = colors[gid];
            const float alpha = min(0.99f, col.w * exp(power));
            if (alpha < (1.0f / 255.0f))
                continue;

            C += T * alpha * col.xyz;
            T *= (1.0f - alpha);
            if (T < 0.0001f)
                break;
        }
    }

    outputImage[pixel] = float4(C, T);
}

// The first 32 lanes load a batch for all pixel threads to reuse.
#define SPLAT_BATCH 128

groupshared uint gsAliveCount; // Active pixels across all waves.
groupshared uint gsTileDone;   // Uniform exit flag.
groupshared uint gsBatchIndex;

groupshared float4 gsPos[SPLAT_BATCH];
groupshared float4 gsConic[SPLAT_BATCH];
groupshared float4 gsColor[SPLAT_BATCH];

[numthreads(16, 16, 1)]
void TileSplatterShared(uint3 groupID : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    uint2 pixel = groupID.xy * 16u + tid.xy;
    uint tileID = groupID.y * numTilesX + groupID.x;
    uint lane = tid.y * 16u + tid.x;

    bool validPixel = pixel.x < width && pixel.y < height;

    uint start = tileRanges[tileID * 2u];
    uint end = tileRanges[tileID * 2u + 1u];

    float3 C = float3(0.0f, 0.0f, 0.0f);
    float T = 1.0f;
    bool finished = false;

    float fx = float(pixel.x) + 0.5f;
    float fy = float(pixel.y) + 0.5f;

    // All threads must reach the same batch barriers.
    for (uint base = start; base < end; base += SPLAT_BATCH)
    {
        uint count = min(SPLAT_BATCH, end - base);

        if (lane < count)
        {
            uint gid = sortedValues[base + lane];

            gsPos[lane] = positions2D[gid];
            gsConic[lane] = conics[gid];
            gsColor[lane] = colors[gid];
        }

        GroupMemoryBarrierWithGroupSync();

        if (validPixel && !finished)
        {
            for (uint j = 0; j < count; ++j)
            {
                float dx = fx - gsPos[j].x;
                float dy = fy - gsPos[j].y;

                float4 conic = gsConic[j];

                float power =
                    -0.5f * (conic.x * dx * dx + 2.0f * conic.y * dx * dy + conic.z * dy * dy) * conicScale;

                if (power > 0.0f)
                    continue;

                float4 color = gsColor[j];

                float alpha = min(0.99f, color.w * exp(power));

                if (alpha < (1.0f / 255.0f))
                    continue;

                C += T * alpha * color.xyz;
                T *= (1.0f - alpha);

                if (T < 0.0001f)
                {
                    finished = true;
                    break;
                }
            }
        }

        // Wait for all readers before overwriting shared memory.
        GroupMemoryBarrierWithGroupSync();
    }

    if (validPixel)
        outputImage[pixel] = float4(C, T);
}

// Compare both depths as positive linear view distances. Negate Gaussian camera Z
// and invert the mesh's LH projection. Finished lanes still participate in both
// group barriers even after they stop blending.
Texture2D<float> meshDepthTex : register(t0); // Mesh NDC depth.

cbuffer DepthCB : register(b1)
{
    uint hasOpaqueMesh;
    float depthEpsilon; // Positive linear view units.
    float projA;        // Projection element m[2][2].
    float projB;        // = proj.m[3][2] = -f*n/(f-n)

    float meshDepthOverride; // Positive values override mesh depth for tests.
    float pad0, pad1, pad2;
};

// Negative camera Z per Gaussian.
RWStructuredBuffer<float> depths : register(u6);

groupshared float gsDepth[SPLAT_BATCH];

[numthreads(16, 16, 1)]
void TileSplatterSharedDepth(uint3 groupID : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    uint2 pixel = groupID.xy * 16u + tid.xy;
    uint tileID = groupID.y * numTilesX + groupID.x;
    uint lane = tid.y * 16u + tid.x;

    bool validPixel = pixel.x < width && pixel.y < height;

    uint start = tileRanges[tileID * 2u];
    uint end = tileRanges[tileID * 2u + 1u];

    float3 C = float3(0.0f, 0.0f, 0.0f);
    float T = 1.0f;
    bool finished = false;

    float fx = float(pixel.x) + 0.5f;
    float fy = float(pixel.y) + 0.5f;

    float medianZ = 0;
    // Standard LESS depth clears to 1. Background pixels must never occlude splats.
    float meshZ = 1e30f;
    if (hasOpaqueMesh != 0u && validPixel)
    {
        const float ndc = meshDepthTex.Load(int3((int2)pixel, 0));
#if VRRT_REVERSED_Z
        if (ndc > 0.0f && ndc <= 1.0f)
        {
#else
        if (ndc < 1.0f)
        {
#endif
            const float denom = ndc - projA;
            if (abs(denom) > 1e-8f)
            {
                // Left-handed view Z is positive in front of the camera.
                const float z = projB / denom;
                meshZ = (isfinite(z) && z > 0.0f) ? z : 1e30f;
            }
        }
    }
    if (hasOpaqueMesh != 0u && meshDepthOverride > 0.0f)
        meshZ = meshDepthOverride;

    if (lane == 0u)
    {
        gsAliveCount = 0u;
        gsTileDone = 0u;
        gsBatchIndex = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    for (uint base = start; base < end; base += SPLAT_BATCH)
    {
        uint count = min(SPLAT_BATCH, end - base);

        if (lane < count)
        {
            uint gid = sortedValues[base + lane];

            gsPos[lane] = positions2D[gid];
            gsConic[lane] = conics[gid];
            gsColor[lane] = colors[gid];
            gsDepth[lane] = -depths[gid];
        }

        GroupMemoryBarrierWithGroupSync();

        if (validPixel && !finished)
        {
            for (uint j = 0; j < count; ++j)
            {
                if (gsDepth[j] > meshZ + depthEpsilon)
                    continue;

                float dx = fx - gsPos[j].x;
                float dy = fy - gsPos[j].y;

                float4 conic = gsConic[j];
                float power =
                    -0.5f * (conic.x * dx * dx + 2.0f * conic.y * dx * dy + conic.z * dy * dy) * conicScale;

                // Below -6, even unit opacity falls below 1/255. Skip the exponential.
                if (power > 0.0f || power < -6.0f)
                    continue;

                float4 color = gsColor[j];
                float alpha = min(0.99f, color.w * exp(power));
                if (alpha < (1.0f / 255.0f))
                    continue;

                C += T * alpha * color.xyz;
                const float nextT = T * (1.0f - alpha);
                if (storeDepth && T >= .5 && nextT < .5)
                    medianZ = gsDepth[j];
                T = nextT;

                if (T < 0.0001f)
                {
                    finished = true;
                    break;
                }
            }
        }

        // Finished threads must also reach this barrier.
        GroupMemoryBarrierWithGroupSync();

        // Make one group-wide exit decision after both barriers.
        ++gsBatchIndex;
        if (checkInterval > 0u && (gsBatchIndex % checkInterval) == 0u)
        {
            // Reduce active lanes within each wave before adding to the group count.
            const bool alive = validPixel && !finished;
            const uint4 ballot = WaveActiveBallot(alive);
            const uint waveAlive = countbits(ballot.x) + countbits(ballot.y);
            if (WaveIsFirstLane())
                InterlockedAdd(gsAliveCount, waveAlive);
            GroupMemoryBarrierWithGroupSync();
            if (lane == 0u)
            {
                gsTileDone = (gsAliveCount == 0u) ? 1u : 0u;
                gsAliveCount = 0u; // Reset for the next checkpoint.
            }
            GroupMemoryBarrierWithGroupSync();
            if (gsTileDone != 0u)
                break;
        }
    }

    if (validPixel)
    {
        // The composite reads this RGBA32F image by texel. Keep the half-opacity
        // depth and transmittance together without a second full-size texture.
        float payload = storeDepth ? asfloat((f32tof16(min(medianZ, 65504.0)) << 16) | f32tof16(T)) : T;
        outputImage[pixel] = float4(C, payload);
    }
}
