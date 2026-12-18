#ifndef TRIANGLE_SPAWN_HLSLI
#define TRIANGLE_SPAWN_HLSLI
// At a crease, inset the spawn point by its tangential error bound. The
// sampled position itself stays put for geometry terms and probability PDFs.
float3 RtgiInsetTriangleSpawn(float3 world, float3 edge1, float3 edge2, float2 bary, float margin)
{
    const float3 weights = float3(1 - bary.x - bary.y, bary);
    if (min(weights.x, min(weights.y, weights.z)) >= margin)
        return world;
    const float3 excess = max(weights - margin, 0);
    const float total = excess.x + excess.y + excess.z;
    const float2 inside = total > 0 ? margin + (1 - 3 * margin) * excess.yz / total : margin;
    const float2 change = inside - bary;
    precise float3 spawn = world + mad(change.x, edge1, change.y * edge2);
    return spawn;
}

// Bound hit reconstruction and both affine transforms using the triangle's data.
// The DXR traversal constants follow NVIDIA's floating-point error analysis.
bool RtgiTrianglePoint(float3 a, float3 b, float3 c, float2 bary, float3x4 model, float3x4 inverseModel,
                       out float3 local, out float3 world, out float3 spawnPoint, out float3 normal,
                       out float error)
{
    precise float3 e1 = b - a;
    precise float3 e2 = c - a;
    precise float3 p = a + mad(bary.x, e1, bary.y * e2);
    precise float3 w = float3(model[0].w, model[1].w, model[2].w) + mul((float3x3)model, p);
    local = p;
    world = w;
    spawnPoint = w;
    const float3x3 inv = (float3x3)inverseModel;
    const float extent = max(max(abs(e1.x), abs(e1.y)), max(abs(e1.z), max(max(abs(e2.x), abs(e2.y)), abs(e2.z))));
    error = 0;
    normal = 0;
    if (!(extent > 0) || !all(isfinite(w)))
        return false;
    const float3 n = cross(e1 / extent, e2 / extent);
    const float3 unnormalized = mul(n, inv);
    const float normalLengthSq = dot(unnormalized, unnormalized);
    if (!(normalLengthSq > 0) || !isfinite(normalLengthSq))
        return false;
    const float inverseLength = rsqrt(normalLengthSq);
    normal = unnormalized * inverseLength;

    const float3 extent3 = abs(e1) + abs(e2) + abs(abs(e1) - abs(e2));
    const float triangleExtent = max(extent3.x, max(extent3.y, extent3.z));
    const float c0 = 5.9604644775390625e-8f, c1 = 1.7881397695873602e-7f, c2 = 1.1920931797249068e-7f;
    const float3 objError = mad(c0, abs(a), c1 * triangleExtent) + c2 * mul(abs(inverseModel), float4(abs(w), 1));
    const float3 worldError =
        mad(c1, mul(abs((float3x3)model), abs(p)), c2 * abs(float3(model[0].w, model[1].w, model[2].w)));
    error = dot(worldError, abs(normal)) + dot(objError, abs(n)) * inverseLength;

    // At a crease, rounding can place the point on the neighboring triangle's
    // plane. Inset only the ray spawn point by its tangential error bound.
    const float3x3 basis = (float3x3)model;
    const float3 edge1 = mul(basis, e1), edge2 = mul(basis, e2), edge3 = edge2 - edge1;
    const float twiceArea = length(cross(edge1, edge2));
    const float longest = sqrt(max(dot(edge1, edge1), max(dot(edge2, edge2), dot(edge3, edge3))));
    const float3 positionError = worldError + mul(abs(basis), objError);
    const float margin = min(1.0f / 3.0f, length(positionError) * longest / twiceArea);
    spawnPoint = RtgiInsetTriangleSpawn(w, edge1, edge2, bary, margin);
    return isfinite(error);
}

#endif
