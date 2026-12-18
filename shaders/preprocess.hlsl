// Camera data fits in the constant buffer, saving two separate SRVs.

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
StructuredBuffer<float4> sh_dc : register(t2);
StructuredBuffer<float> sh_rest : register(t3); // Forty-five floats per Gaussian.
StructuredBuffer<float> opacities : register(t4);

RWStructuredBuffer<float4> colors : register(u0);
RWStructuredBuffer<float4> pos_2d : register(u1);
RWStructuredBuffer<float4> conics : register(u2);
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

    if (render_mode == 1 && opacities[gid] < 0.1)
    {
        depths[gid] = -999999.0;
        conics[gid] = float4(-1.0, 0, 0, 0);
        tiles_covered[gid] = 0;
        return;
    }

    float4 pos4 = pos_3d[gid];
    float3 p_world = pos4.xyz;

    // Despite their names, view_rowN store columns of the LH view matrix with columns 1 and 2 negated.
    float3 p_cam =
        float3(view_row0.x * p_world.x + view_row0.y * p_world.y + view_row0.z * p_world.z + view_row0.w,
               view_row1.x * p_world.x + view_row1.y * p_world.y + view_row1.z * p_world.z + view_row1.w,
               view_row2.x * p_world.x + view_row2.y * p_world.y + view_row2.z * p_world.z + view_row2.w);

    if (p_cam.z >= (render_mode == 2 ? -0.001 : -0.2))
    {
        depths[gid] = -999999.0;
        conics[gid] = float4(-1.0, 0, 0, 0);
        tiles_covered[gid] = 0;
        return;
    }

    depths[gid] = p_cam.z;

    float z_inv = 1.0 / -p_cam.z;
    float u = focal_x * (p_cam.x * z_inv) + cx;
    float v = focal_y * (p_cam.y * z_inv) + cy;
    pos_2d[gid] = float4(u, v, 0, 0);

    float z_inv2 = z_inv * z_inv;
    float J00 = focal_x * z_inv;
    float J02 = (focal_x * p_cam.x) * z_inv2;
    float J11 = focal_y * z_inv;
    float J12 = (focal_y * p_cam.y) * z_inv2;

    if (render_mode == 0)
    {
        // Bound the perspective derivative for off-screen SH splats. Keep
        // their true projected centers so clipping cannot pull them into view.
        J02 = clamp(J02, -1.3 * cx * z_inv, 1.3 * cx * z_inv);
        J12 = clamp(J12, -1.3 * cy * z_inv, 1.3 * cy * z_inv);
    }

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
    float cov2d_01 = M00 * T10 + M01 * T11 + M02 * T12;
    float cov2d_11 = M10 * T10 + M11 * T11 + M12 * T12 + 0.3;

    if (render_mode == 1)
    {
        cov2d_00 = 0.1;
        cov2d_11 = 0.1;
        cov2d_01 = 0.0;
    }

    float radius = ceil(3.0 * sqrt(max(max(cov2d_00, cov2d_11), 0.0001)));
    if (render_mode == 2)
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
            pos_2d[gid] = float4(u, v, 0, 0);
            radius = 3 * ceil(max(extent.x, extent.y));
        }
    }
    float2 halfExtent = radius;
    if (render_mode == 0)
    {
        // Axis bounds of the ellipse at TileSplatter's alpha cutoff. A
        // one-pixel shift must never remove a whole foreground Gaussian.
        float opacity = opacities[gid];
        float2 variance = float2(cov2d_00, cov2d_11);
        if (opacity < 1.0 / 255.0 || !all(isfinite(float4(variance, u, v))))
        {
            tiles_covered[gid] = 0;
            return;
        }
        float support2 = 2.0 * log(255.0 * opacity);
        halfExtent = sqrt(max(0.0, variance * support2)) + 0.01;
    }

    float2 center2d = float2(u, v);
    int4 tiles = ScreenTiles(center2d - halfExtent, center2d + halfExtent);
    if (render_mode == 2 && radius > 16.0 && all(tiles.xy <= tiles.zw))
    {
        float3x3 covariance = float3x3(V00, V01, V02, V10, V11, V12, V20, V21, V22);
        float3 x = view_row0.xyz, y = view_row1.xyz, z = view_row2.xyz;
        float3 variance =
            float3(dot(x, mul(covariance, x)), dot(y, mul(covariance, y)), dot(z, mul(covariance, z)));
        // Allow roundoff when rotating thin discs or subtracting a distant camera.
        variance = max(variance, 0.0) + 1e-6 * (V00 + V11 + V22);
        float3 magnitude = abs(p_world) + abs(cam_pos);
        float padding = 1e-5 * max(1.0, max(magnitude.x, max(magnitude.y, magnitude.z)));
        int4 support =
            MaterialSupportTiles(float3(p_cam.xy, -p_cam.z), variance, opacities[gid], center2d, padding);
        tiles = int4(max(tiles.xy, support.xy), min(tiles.zw, support.zw));
    }

    uint covered = 0;
    if (all(tiles.xy <= tiles.zw))
        covered = (uint)(tiles.z - tiles.x + 1) * (uint)(tiles.w - tiles.y + 1);

    tiles_covered[gid] = covered;
    rects[gid * 4 + 0] = (uint)tiles.x;
    rects[gid * 4 + 1] = (uint)tiles.y;
    rects[gid * 4 + 2] = (uint)tiles.z;
    rects[gid * 4 + 3] = (uint)tiles.w;
    if (render_mode == 2)
        return; // Surface material is evaluated after sorting.

    float det = cov2d_00 * cov2d_11 - cov2d_01 * cov2d_01;
    if (det <= 0.0)
    {
        conics[gid] = float4(-1.0, 0, 0, 0);
        tiles_covered[gid] = 0;
        return;
    }
    float invDet = 1.0 / det;
    conics[gid] = float4(cov2d_11 * invDet, -cov2d_01 * invDet, cov2d_00 * invDet, 0);

    float3 c_pos = float3(cam_pos.x, cam_pos.y, cam_pos.z);
    float3 dir = normalize(p_world - c_pos);

    float4 sh_dc4 = sh_dc[gid];
    float3 result = 0.28209479177387814 * sh_dc4.xyz;

    if (render_mode == 0)
    {
        float x = dir.x, y = dir.y, z = dir.z;
        uint sh_base = gid * 45;
        result +=
            -0.4886025119029199 * y * float3(sh_rest[sh_base + 0], sh_rest[sh_base + 1], sh_rest[sh_base + 2]);
        result += 0.4886025119029199 * z * float3(sh_rest[sh_base + 3], sh_rest[sh_base + 4], sh_rest[sh_base + 5]);
        result +=
            -0.4886025119029199 * x * float3(sh_rest[sh_base + 6], sh_rest[sh_base + 7], sh_rest[sh_base + 8]);

        float xx = x * x, yy = y * y, zz = z * z, xy = x * y, yz = y * z, xz = x * z;

        result +=
            1.0925484305920792 * xy * float3(sh_rest[sh_base + 9], sh_rest[sh_base + 10], sh_rest[sh_base + 11]);
        result +=
            -1.0925484305920792 * yz * float3(sh_rest[sh_base + 12], sh_rest[sh_base + 13], sh_rest[sh_base + 14]);
        result += 0.31539156525252005 * (2.0 * zz - xx - yy) *
                  float3(sh_rest[sh_base + 15], sh_rest[sh_base + 16], sh_rest[sh_base + 17]);
        result +=
            -1.0925484305920792 * xz * float3(sh_rest[sh_base + 18], sh_rest[sh_base + 19], sh_rest[sh_base + 20]);
        result += 0.5462742152960396 * (xx - yy) *
                  float3(sh_rest[sh_base + 21], sh_rest[sh_base + 22], sh_rest[sh_base + 23]);

        result += -0.5900435899266435 * y * (3.0 * xx - yy) *
                  float3(sh_rest[sh_base + 24], sh_rest[sh_base + 25], sh_rest[sh_base + 26]);
        result += 2.8906114426405540 * xy * z *
                  float3(sh_rest[sh_base + 27], sh_rest[sh_base + 28], sh_rest[sh_base + 29]);
        result += -0.4570457994644658 * y * (4.0 * zz - xx - yy) *
                  float3(sh_rest[sh_base + 30], sh_rest[sh_base + 31], sh_rest[sh_base + 32]);
        result += 0.3731763325901154 * z * (2.0 * zz - 3.0 * xx - 3.0 * yy) *
                  float3(sh_rest[sh_base + 33], sh_rest[sh_base + 34], sh_rest[sh_base + 35]);
        result += -0.4570457994644658 * x * (4.0 * zz - xx - yy) *
                  float3(sh_rest[sh_base + 36], sh_rest[sh_base + 37], sh_rest[sh_base + 38]);
        result += 1.4453057213202770 * z * (xx - yy) *
                  float3(sh_rest[sh_base + 39], sh_rest[sh_base + 40], sh_rest[sh_base + 41]);
        result += -0.5900435899266435 * x * (xx - 3.0 * yy) *
                  float3(sh_rest[sh_base + 42], sh_rest[sh_base + 43], sh_rest[sh_base + 44]);
    }

    result = max(result + 0.5, 0.0);
    // Pack base opacity with RGB to avoid a separate read in the splatter.
    colors[gid] = float4(result, opacities[gid]);
}
