// Material surfels use the RGB projection binding layout. xy is the filter center, zw the conservative half extent.
#include "material_surfel_filter.hlsli"

cbuffer PreprocessCB : register(b0)
{
    uint num_gaussians;
    float focal_x, focal_y, cx, cy;
    uint num_tiles_x, num_tiles_y;
    uint render_mode;
    float3 cam_pos;
    uint firstGaussian;
    float4 view_row0;
    float4 view_row1;
    float4 view_row2;
};

StructuredBuffer<float4> pos_3d : register(t0);
StructuredBuffer<float> cov3d : register(t1); // Nine floats per Gaussian.
StructuredBuffer<float> opacities : register(t4);

RWStructuredBuffer<float4> pos_2d : register(u1);
RWStructuredBuffer<float> depths : register(u3);
RWStructuredBuffer<uint> tiles_covered : register(u4);
RWStructuredBuffer<uint> rects : register(u5);

// Inclusive bounds. Keep one empty sentinel on either side of the viewport;
// near-eye projections can exceed the integer range before clipping.
int4 ScreenTiles(float2 lower, float2 upper)
{
    float2 grid = float2(num_tiles_x, num_tiles_y);
    return int4(clamp(floor(lower / 16.0), 0.0, grid), clamp(floor(upper / 16.0), -1.0, grid - 1.0));
}

int4 MaterialSupportTiles(float3 center, float3 variance, float opacity, float2 filterCenter, float worldPadding)
{
    // Accumulate accepts either a hit on the surfel plane or its small screen
    // filter, until opacity * exp(-rho/2) falls below 1/255.
    float support2 = 2.0 * (log(max(opacity, kSurfelMinAlpha)) - log(kSurfelMinAlpha)) + 0.01;
    float filterRadius = sqrt(support2 / kSurfelScreenInvVariance) + 0.25;
    int4 filter = ScreenTiles(filterCenter - filterRadius, filterCenter + filterRadius);

    // Each camera-axis interval encloses the entire contributing disc.
    float3 extent = sqrt(support2 * variance) + worldPadding;
    float2 lo = center.xy - extent.xy, hi = center.xy + extent.xy;
    float nearZ = center.z - extent.z, farZ = center.z + extent.z;
    float2 focal = float2(focal_x, focal_y), mid = float2(cx, cy);
    float2 lower = mid + focal * lo / farZ, upper = mid + focal * hi / farZ;
    if (nearZ > 0.0)
    {
        lower = min(lower, mid + focal * lo / nearZ);
        upper = max(upper, mid + focal * hi / nearZ);
    }
    else
    {
        // Where the box crosses the eye plane, its projection can extend to
        // infinity in that direction. Keep the corresponding viewport edge.
        lower = float2(lo.x <= 0 ? 0 : lower.x, lo.y <= 0 ? 0 : lower.y);
        upper = float2(hi.x >= 0 ? 2.0 * cx : upper.x, hi.y >= 0 ? 2.0 * cy : upper.y);
    }
    // Ray evaluation uses the jittered camera. Binning uses the unjittered
    // focal center, so leave room for subpixel jitter and projection rounding.
    int4 plane = ScreenTiles(lower - 2.0, upper + 2.0);
    if (any(plane.xy > plane.zw))
        return filter;
    if (any(filter.xy > filter.zw))
        return plane;
    return int4(min(plane.xy, filter.xy), max(plane.zw, filter.zw));
}

[numthreads(256, 1, 1)]
void preprocess_gaussians(uint3 tid : SV_DispatchThreadID)
{
    uint gid = firstGaussian + tid.x;
    if (gid >= num_gaussians)
        return;

    float4 pos4 = pos_3d[gid];
    float3 p_world = pos4.xyz;

    // Despite their names, view_rowN store columns of the LH view matrix with columns 1 and 2 negated.
    precise float3 p_cam =
        float3(view_row0.x * p_world.x + view_row0.y * p_world.y + view_row0.z * p_world.z + view_row0.w,
               view_row1.x * p_world.x + view_row1.y * p_world.y + view_row1.z * p_world.z + view_row1.w,
               view_row2.x * p_world.x + view_row2.y * p_world.y + view_row2.z * p_world.z + view_row2.w);

    if (p_cam.z >= -0.001)
    {
        depths[gid] = -999999.0;
        tiles_covered[gid] = 0;
        return;
    }

    depths[gid] = p_cam.z;

    float z_inv = 1.0 / -p_cam.z;
    // Keep the focal scale before the multiply-add in both axes.
    precise float u = mad(p_cam.x, focal_x * z_inv, cx);
    precise float v = mad(p_cam.y, focal_y * z_inv, cy);

    float z_inv2 = z_inv * z_inv;
    float J00 = focal_x * z_inv;
    float J02 = (focal_x * p_cam.x) * z_inv2;
    float J11 = focal_y * z_inv;
    float J12 = (focal_y * p_cam.y) * z_inv2;

    float W00 = view_row0.x;
    float W01 = view_row0.y;
    float W02 = view_row0.z;
    float W10 = view_row1.x;
    float W11 = view_row1.y;
    float W12 = view_row1.z;
    float W20 = view_row2.x;
    float W21 = view_row2.y;
    float W22 = view_row2.z;

    float T00 = J00 * W00 + J02 * W20;
    float T01 = J00 * W01 + J02 * W21;
    float T02 = J00 * W02 + J02 * W22;
    float T10 = J11 * W10 + J12 * W20;
    float T11 = J11 * W11 + J12 * W21;
    float T12 = J11 * W12 + J12 * W22;

    uint cov_off = gid * 9;
    float V00 = cov3d[cov_off + 0];
    float V01 = cov3d[cov_off + 1];
    float V02 = cov3d[cov_off + 2];
    float V10 = cov3d[cov_off + 3];
    float V11 = cov3d[cov_off + 4];
    float V12 = cov3d[cov_off + 5];
    float V20 = cov3d[cov_off + 6];
    float V21 = cov3d[cov_off + 7];
    float V22 = cov3d[cov_off + 8];

    float M00 = T00 * V00 + T01 * V10 + T02 * V20;
    float M01 = T00 * V01 + T01 * V11 + T02 * V21;
    float M02 = T00 * V02 + T01 * V12 + T02 * V22;
    float M10 = T10 * V00 + T11 * V10 + T12 * V20;
    float M11 = T10 * V01 + T11 * V11 + T12 * V21;
    float M12 = T10 * V02 + T11 * V12 + T12 * V22;

    float cov2d_00 = M00 * T00 + M01 * T01 + M02 * T02 + 0.3;
    float cov2d_11 = M10 * T10 + M11 * T11 + M12 * T12 + 0.3;

    precise float radius = ceil(3.0 * sqrt(max(max(cov2d_00, cov2d_11), 0.0001)));
    {
        // Perspective projection of the trained unit disc. Work relative to
        // the projected center to avoid subtracting two large pixel squares.
        float3 dz = -view_row2.xyz;
        float3 vz =
            float3(dot(float3(V00, V01, V02), dz), dot(float3(V10, V11, V12), dz), dot(float3(V20, V21, V22), dz));
        float denom = p_cam.z * p_cam.z - dot(vz, dz);
        if (denom > 1e-10)
        {
            float2 delta = p_cam.z * float2(dot(float3(M00, M01, M02), dz), dot(float3(M10, M11, M12), dz)) / denom;
            float2 variance = float2(cov2d_00, cov2d_11) - .3;
            float2 extent = sqrt(max(1e-4, delta * delta + variance * (p_cam.z * p_cam.z / denom)));
            u += delta.x;
            v += delta.y;
            radius = 3 * ceil(max(extent.x, extent.y));
        }
    }
    precise float2 center2d = float2(u, v);
    int4 tiles = ScreenTiles(center2d - radius, center2d + radius);
    if (radius > 16.0 && all(tiles.xy <= tiles.zw))
    {
        float3x3 covariance = float3x3(V00, V01, V02, V10, V11, V12, V20, V21, V22);
        float3 x = view_row0.xyz, y = view_row1.xyz, z = view_row2.xyz;
        precise float3 variance =
            float3(dot(x, mul(covariance, x)), dot(y, mul(covariance, y)), dot(z, mul(covariance, z)));
        // Allow roundoff when rotating thin discs or subtracting a distant camera.
        variance = max(variance, 0.0) + 1e-6 * (V00 + V11 + V22);
        float3 magnitude = abs(p_world) + abs(cam_pos);
        float padding = 1e-5 * max(1.0, max(magnitude.x, max(magnitude.y, magnitude.z)));
        int4 support =
            MaterialSupportTiles(float3(p_cam.xy, -p_cam.z), variance, opacities[gid], center2d, padding);
        tiles = int4(max(tiles.xy, support.xy), min(tiles.zw, support.zw));
    }

    {
        float support = 2.0 * (log(max(opacities[gid], kSurfelMinAlpha)) - log(kSurfelMinAlpha)) + 0.016;
        // Project the scaled covariance disc, including its perspective center shift.
        // Fall back to the existing full tile list when the support crosses the eye.
        float3 dz = -view_row2.xyz;
        float3 vz =
            float3(dot(float3(V00, V01, V02), dz), dot(float3(V10, V11, V12), dz), dot(float3(V20, V21, V22), dz));
        float z = -p_cam.z, zz = z * z;
        float q = zz - support * max(0, dot(vz, dz));
        precise float2 halfSize = 1e12;
        if (q > 1e-5 * zz)
        {
            float2 shift =
                (-z * support / q) * float2(dot(float3(M00, M01, M02), dz), dot(float3(M10, M11, M12), dz));
            float2 var = max(0, float2(cov2d_00, cov2d_11) - .3);
            float2 radius3 = sqrt(shift * shift + var * (support * zz / q));
            // Difference of perspective center shifts at support and unit radius.
            float unitQ = zz - dot(vz, dz);
            float2 unitShift = unitQ > 1e-10 ? shift * (q / (support * unitQ)) : 0;
            float2 plane = abs(shift - unitShift) + radius3;
            float screen = sqrt(support / kSurfelScreenInvVariance);
            float scale = max(1.0, max(length(p_world), length(cam_pos)));
            float2 rounding = 1e-5 * scale * float2(focal_x, focal_y) / (z - sqrt(max(0, zz - q)));
            float slack = sqrt(1e-6 * max(0, V00 + V11 + V22) * support);
            float nearZ = z - sqrt(max(0, zz - q)) - slack;
            float2 extra =
                (float2(focal_x, focal_y) + abs(center2d - float2(cx, cy)) + plane) * slack / max(nearZ, 1e-7);
            if (nearZ > 1e-5 * z && all(plane + extra + rounding < 1e9))
                halfSize = max(screen + .02, plane + .65 + rounding + extra);
        }
        pos_2d[gid] = float4(center2d, halfSize);
        // Intersect the old rectangle. Count and Generate use the same inclusive rectangle.
        // Pixel centers start at .5. Allow extra rounding on tile boundaries.
        int4 tighter = ScreenTiles(center2d - halfSize + .49, center2d + halfSize - .49);
        tiles = int4(max(tiles.xy, tighter.xy), min(tiles.zw, tighter.zw));
    }
    uint covered = 0;
    if (all(tiles.xy <= tiles.zw))
        covered = (uint)(tiles.z - tiles.x + 1) * (uint)(tiles.w - tiles.y + 1);

    tiles_covered[gid] = covered;
    rects[gid * 4 + 0] = (uint)tiles.x;
    rects[gid * 4 + 1] = (uint)tiles.y;
    rects[gid * 4 + 2] = (uint)tiles.z;
    rects[gid * 4 + 3] = (uint)tiles.w;
}
