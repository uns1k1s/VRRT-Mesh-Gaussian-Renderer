#include "common.hlsli"
#include "vrrt/gbuffer_normal.hlsli"
#ifndef MATERIAL_NO_NORMAL
#define MATERIAL_NO_NORMAL 0
#endif
static const float PI = 3.14159265f;

Texture2D baseColorTex : register(t0);
Texture2D mrTex : register(t1);
Texture2D normalTex : register(t2);
Texture2D emissiveTex : register(t4);
Texture2D shadowMap : register(t5);
Texture2D envMap : register(t6);
SamplerState samp0 : register(s0); //WRAP
SamplerState samp1 : register(s1); //BORDER

struct VSOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal : NORMAL;
    float3 color : COLOR;
    float2 uv : TEXCOORD1;
    float4 tangent : TANGENT;
    float3 localPos : TEXCOORD2;
};
struct PSOut
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 material : SV_Target2;
    uint objectIdentity : SV_Target4;
#if VRRT_GBUFFER_PRIMARY
    float4 emission : SV_Target5;
#else
    uint4 surface : SV_Target5;
    float4 emission : SV_Target6;
#endif
    float4 motion : SV_Target3; // Screen motion in UV units, current minus previous.
};

float2 EnvUV(float3 dir)
{
    return float2(atan2(dir.z, dir.x) / (2.0f * PI) + 0.5f, acos(clamp(dir.y, -1.0f, 1.0f)) / PI);
}
float3 SampleEnv(float3 dir)
{
    return envMap.Sample(samp0, EnvUV(dir)).rgb;
}
float3 SampleEnvLOD(float3 dir, float mip)
{
    return envMap.SampleLevel(samp0, EnvUV(dir), mip).rgb;
}

float ShadowPCF(float2 uv, float currentDepth)
{
    // Keep world-space PCF parameters aligned with deferred lighting.
    float texelSize = shadowParams.z; // 1 / ShadowMapSize
    float bias = shadowParams.x;
    float sum = 0.0f;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++)
        {
            float d_light = shadowMap.Sample(samp1, uv + float2(dx, dy) * texelSize).r;
            sum += (currentDepth > d_light + bias) ? 0.0f : 1.0f;
        }
    return sum / 9.0f;
}

// PBR
float D_GGX(float cosNH, float roughness)
{
    float a = max(roughness * roughness, 0.002025f);
    float aa = a * a;
    float denom = cosNH * cosNH * (aa - 1.0f) + 1.0f;
    return aa / (PI * denom * denom);
}

float G1_Schlick(float cosNX, float k)
{
    return cosNX / (cosNX * (1.0f - k) + k);
}
float G_Smith(float cosNL, float cosNV, float roughness)
{
    float r = max(roughness, 0.045f);
    float a = r * r;
    float k = (a + 1.0f) * (a + 1.0f) / 8.0f;
    return G1_Schlick(cosNL, k) * G1_Schlick(cosNV, k);
}

float3 F_Schlick(float cosVH, float3 F0)
{
    return F0 + (1.0f - F0) * pow(1.0f - cosVH, 5.0f);
}

PSOut PSMain(VSOut input, bool isFrontFace : SV_IsFrontFace
#if !VRRT_GBUFFER_PRIMARY
             ,
             uint primitive : SV_PrimitiveID, float3 bary : SV_Barycentrics
#endif
)
{
    PSOut o;
#if VRRT_DUAL_NORMAL
    // Screen Y grows downward. cross(dP/dx,dP/dy) points toward the viewer.
    // FrontCounterClockwise already follows transformSign in the mirrored PSO;
    // IsFrontFace restores the original inverse-transpose winding convention.
    float3 rasterNg = cross(ddx_fine(input.worldPos), ddy_fine(input.worldPos));
    float ngLengthSq = dot(rasterNg, rasterNg);
    rasterNg = ngLengthSq > 0 && isfinite(ngLengthSq) ? rasterNg * rsqrt(ngLengthSq) : 0;
    if (!isFrontFace)
        rasterNg = -rasterNg;
#endif

    // Only MASK materials clip. Include the glTF alpha factor in the texture test.
    float4 baseColorSample = baseColorTex.Sample(samp0, input.uv);
    if (alphaParams.x > 0.5f && alphaParams.x < 1.5f)
    { // == MASK
        const float texAlpha = (useTexture > 0.5f) ? baseColorSample.a : 1.0f;
        const float alpha = texAlpha * baseColorFactor.a;
        clip(alpha - alphaParams.y);
    }

    // Re-orthogonalize the interpolated tangent while retaining the asset's handedness.
    // Degenerate tangent frames and normal samples fall back to the geometric normal.
    float3 N = input.normal;
    {
        float n2 = dot(N, N);
        N = (n2 > 1e-12f) ? N * rsqrt(n2) : float3(0.0f, 1.0f, 0.0f);
    }
    if (hasNormalMap > 0.5f && MATERIAL_NO_NORMAL == 0)
    {
        float3 T = input.tangent.xyz;
        T = T - N * dot(N, T);
        float t2 = dot(T, T);
        if (t2 > 1e-12f)
        {
            T *= rsqrt(t2);
            const float w = (input.tangent.w < 0.0f) ? -1.0f : 1.0f;
            const float3 B = cross(N, T) * w;
            float3 n_ts = normalTex.Sample(samp0, input.uv).rgb * 2.0 - 1.0;
            // Row-vector convention gives x*T + y*B + z*N.
            float3 n_world = n_ts.x * T + n_ts.y * B + n_ts.z * N;
            float wn2 = dot(n_world, n_world);
            if (wn2 > 1e-12f)
                N = n_world * rsqrt(wn2);
        }
    }
    // glTF doubleSided: reverse the complete shading frame on backfaces. Negating the mapped
    // result is equivalent to (-T,-B,-N); flipping N before cross(N,T) incorrectly leaves T unchanged.
    // Apply after the safe fallback as well, so flat/degenerate normal maps obey the same rule.
    if (alphaParams.z > 0.5f && !isFrontFace)
        N = -N;
    float3 L = normalize(lightDir.xyz);
    float3 V = normalize(cameraPos.xyz - input.worldPos);
    float3 H = normalize(L + V);
    float3 R = reflect(-V, N);

    //angle
    float cosNL = max(dot(N, L), 0.0f);
    float cosNV = max(dot(N, V), 0.0f);
    float cosNH = max(dot(N, H), 0.0f);
    float cosVH = max(dot(V, H), 0.0f);

    // The sRGB SRV already returns linear RGB. Apply the linear glTF factor once.
    float3 texColor = baseColorSample.rgb;
    float3 albedo = lerp(input.color, texColor, useTexture) * baseColorFactor.rgb;
    float roughV = roughness;
    float metalV = metallic;
    if (hasMRMap > 0.5f)
    {
        float4 mr = mrTex.Sample(samp0, input.uv);
        roughV *= mr.g;
        metalV *= mr.b;
    }
#ifdef MATERIAL_ROUGHNESS
    roughV = MATERIAL_ROUGHNESS; // Explicit diagnostic variant only.
#endif
    float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, metalV);

    //viewParam
    static const float exposure = 1.0f;

    //shadow
    float4 shadowPos = mul(lightVP, float4(input.worldPos, 1.0f));
    shadowPos.xyz /= shadowPos.w;
    float2 shadowUV = float2(shadowPos.x * 0.5f + 0.5f, -shadowPos.y * 0.5f + 0.5f);
    float currentDepth = shadowPos.z;
    float shadow = 1.0f;
    if (currentDepth <= 1.0f)
    {
        float d_light = shadowMap.Sample(samp1, shadowUV).r;
        if (currentDepth > d_light)
            shadow = ShadowPCF(shadowUV, currentDepth);
    }

    // PBR
    float3 F_direct = F_Schlick(cosVH, F0);
    float D = D_GGX(cosNH, roughV);
    float G = G_Smith(cosNL, cosNV, roughV);
    float3 specDir = D * G * F_direct / max(4.0f * cosNL * cosNV, 1e-4f);
    float3 kD = (1.0f - F_direct) * (1.0f - metalV);
    float3 lightCol = float3(1.0f, 0.98f, 0.95f) * 3.0f;
    float3 direct = (kD * albedo / PI + specDir) * lightCol * cosNL * shadow;

    o.albedo = float4(albedo, 1.0);
#if VRRT_DUAL_NORMAL
    bool psrPlane = false;
#if VRRT_PSR_RASTER
    const float3 axis = normalize(mul((float3x3)model, float3(1, 0, 0)));
    if (alphaParams.w == 2)
    {
        // Only the convex front faces -X. Use its smooth tangent plane consistently
        // for direction binning, PSR tracing, virtual guides and reconstruction.
        psrPlane = dot(N, axis) < 0;
        if (psrPlane)
            rasterNg = N;
    }
    else if (alphaParams.w == 3)
    {
        // A zero-thickness mesh has no box side faces. Reject smoothed shading edges.
        psrPlane = dot(N, V) > 0 && abs(dot(N, rasterNg)) > .9999;
    }
    else
    {
        psrPlane = alphaParams.w == 1 && abs(input.localPos.x) > .49999 && abs(dot(rasterNg, axis)) > .9999;
    }
#endif
    o.normal = EncodeRasterNormals(normalize(N), rasterNg);
    // Classify before R8 rounding. Neighbors on opposite sides of 0.05 can share an R8 code.
    o.material =
        float4(RasterTypeUnorm(RASTER_SURFACE_MESH), roughV, metalV, psrPlane ? (roughV < .05 ? .5 : .625) : 1);
#else
    o.normal = float4(normalize(N), 0);
    o.material = float4(0, roughV, metalV, 1);
#endif
#if VRRT_GBUFFER_PRIMARY
    o.objectIdentity = ((instanceIndex + 1u) << 16) | objectID;
#else
    o.objectIdentity = objectID;
    o.surface = uint4(instanceIndex + 1u, primitive, asuint(bary.yz));
#endif
    o.emission = float4(emissiveParams.rgb, 0);
    if (emissiveParams.a != 0 && any(o.emission.rgb > 0))
        o.emission.rgb *= emissiveTex.Sample(samp0, input.uv).rgb;
    // Previous UV uses the previous object and camera transforms. Reproject with
    // previousUV = currentUV - motion.xy.
    float4 clipCur = mul(viewProj, float4(input.worldPos, 1.0f));
    float2 uvCur = float2(0.0f, 0.0f);
    if (abs(clipCur.w) > 1e-6f)
        uvCur = clipCur.xy / clipCur.w * float2(0.5f, -0.5f) + 0.5f;

    float3 prevWorld = mul(prevModel, float4(input.localPos, 1.0f)).xyz;
    float4 clipPrev = mul(prevViewProj, float4(prevWorld, 1.0f));
    float2 motion = float2(0.0f, 0.0f);
    float expPrevNDC = 0.0f; // Expected previous NDC depth.
    float projValid = 0.0f;  // Previous projection validity.
    if (clipPrev.w > 1e-6f && all(isfinite(clipPrev.xyz)))
    {
        float2 uvPrev = clipPrev.xy / clipPrev.w * float2(0.5f, -0.5f) + 0.5f;
        motion = uvCur - uvPrev;
        expPrevNDC = clipPrev.z / clipPrev.w;
        projValid = 1.0f;
    }
    o.motion = float4(motion, expPrevNDC, projValid);
    if (rasterNrdMotion)
    {
        const float3 previousMinusCurrent = float3(-motion + motionJitterUv, clipPrev.w - clipCur.w);
        o.motion = projValid && all(isfinite(previousMinusCurrent)) ? float4(previousMinusCurrent, 1) : 0;
    }
    return o;
}
