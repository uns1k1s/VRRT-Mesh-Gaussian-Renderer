Texture2D<float4> CachedSky : register(t0);
Texture2D<float> CachedDepth : register(t1);
Texture2D<float4> CachedDiffuseLighting : register(t2);
Texture2D<float4> CachedSpecularLighting : register(t3);
Texture2D<float4> CachedPrimaryEmission : register(t4);
Texture2D<float4> CachedNormal : register(t5);
RWTexture2D<float4> CachedScene : register(u0);

#include "display_transfer.hlsli"
#include "vrrt/gbuffer_normal.hlsli"
#if VRRT_DUAL_NORMAL && !CACHED_REMODULATE
Texture2D<float4> RasterMaterial : register(t9);
#endif
#include "camera_depth.hlsli"

#if CACHED_STORE_HISTORY
RWTexture2D<float> HistorySignedDepth : register(u1);
cbuffer StoreConstants : register(b0)
{
    float4x4 InverseViewProj;
    float4 OrientationAxis;
    float4 Eye;
};

void StoreHistory(uint2 p, float clipWInverse, float3 normal, float3 diffuse, float3 specular)
{
    float3 axis = dot(OrientationAxis.xyz, OrientationAxis.xyz) > .1 ? OrientationAxis.xyz : float3(.31, .83, .46);
    float signNoL = dot(normal, axis) >= 0 ? 1 : -1;
    bool valid = clipWInverse > 0 && all(isfinite(diffuse)) && all(isfinite(specular));
    HistorySignedDepth[p] = valid ? min(.125 / clipWInverse, 65504) * signNoL : 0;
}
#endif

#if CACHED_REMODULATE
#include "NRD.hlsli"
#include "cached_nrd_remodulate.hlsli"
Texture2D<float4> Albedo : register(t6);
Texture2D<float4> Material : register(t7);
Texture2D<uint> Path : register(t8);
#if VRRT_PSR
#include "vrrt/psr_layout.hlsli"
Texture2D<float4> PsrMaterial : register(t10);
Texture2D<float4> PsrNormal : register(t11);
#if PSR_MIXED
Texture2D<float4> PsrDiffuse : register(t12);
#endif
#if MIRROR_DIRECT
Texture2D<float4> PsrDirect : register(t13);
#endif
#if MIRROR_FILTER
Texture2D<float> PsrDepth : register(t14);
cbuffer Kernel : register(b1)
{
    float KernelScale;
};

float4 BlurSource(float3 radiance, float roughness)
{
    float radius = KernelScale * (roughness * roughness);
    return float4(clamp(radiance, 0, 65504), -2 - clamp(radius, 0, 112));
}
#endif
#if VRRT_PSR_VIEW
Texture2D<uint> PsrCount : register(t12);
Texture2D<float4> PsrMotion : register(t13);
Texture2D<float> PsrDepth : register(t14);
cbuffer PsrViewConstants : register(b1)
{
    uint PsrDebugView;
};
#endif
#endif
#endif
#if CACHED_REMODULATE
RWTexture2D<float4> PhysicalDiffuse : register(u2);
RWTexture2D<float4> PhysicalSpecular : register(u3);
#endif

[numthreads(8, 8, 1)]
#if CACHED_REMODULATE
    void
    CSStorePrepared(uint3 tid : SV_DispatchThreadID)
#elif CACHED_STORE_HISTORY
    void
    CSStore(uint3 tid : SV_DispatchThreadID)
#else
    void
    CSCompose(uint3 tid : SV_DispatchThreadID)
#endif
{
    uint width, height;
    CachedScene.GetDimensions(width, height);
    uint2 pixel = tid.xy;
    if (any(pixel >= uint2(width, height)))
        return;
    float depth = CachedDepth[pixel];
    if (CameraDepthIsBackground(depth))
    {
#if CACHED_STORE_HISTORY
        HistorySignedDepth[pixel] = 0;
#endif
#if CACHED_REMODULATE
        PhysicalDiffuse[pixel] = PhysicalSpecular[pixel] = 0;
#endif
#if VRRT_PSR_VIEW
        CachedScene[pixel] = 0;
#else
        CachedScene[pixel] = CachedSky[pixel];
#endif
        return;
    }
#if VRRT_DUAL_NORMAL
    float4 encodedNormal = CachedNormal.Load(int3(pixel, 0));
    float4 normal = float4(DecodeRasterNs(encodedNormal), encodedNormal.w);
#if CACHED_REMODULATE
    bool rect = RasterIsRect(encodedNormal, Material.Load(int3(pixel, 0)));
#else
    bool rect = RasterIsRect(encodedNormal, RasterMaterial.Load(int3(pixel, 0)));
#endif
#else
    float4 normal = CachedNormal[pixel];
#endif
    float3 emission = CachedPrimaryEmission[pixel].rgb;
#if CACHED_STORE_HISTORY
    float2 uv = (pixel + .5) / uint2(width, height);
    float4 h = mul(InverseViewProj, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
#endif
#if CACHED_REMODULATE
    float4 d = 0, s = 0;
    uint guide = Path[pixel];
#if VRRT_PSR
    const bool psr = PsrRasterPlane(Material[pixel]) && PsrMaterial[pixel].a >= 0 && guide != 0xffffffffu;
    if (psr)
    {
        const float4 mr = PsrMaterial[pixel];
        const float4 nr = NRD_FrontEnd_UnpackNormalAndRoughness(PsrNormal[pixel]);
        const float3 view = normalize(Eye.xyz - h.xyz / h.w);
        RemodulateCachedLighting(guide, nr.xyz, view, mr.rgb, float4(0, nr.w, mr.a, 0),
                                 CachedDiffuseLighting[pixel], CachedSpecularLighting[pixel], d, s);
        const float NoV = saturate(abs(dot(DecodeRasterNg(encodedNormal), view)));
        const float edge = 1 - NoV;
        const float3 f0 = lerp(.04.xxx, Albedo[pixel].rgb, Material[pixel].b);
        const float3 throughput = f0 + (1 - f0) * edge * edge * edge * edge * edge;
        float4 p0 = float4(0, 0, 0, d.a);
#if PSR_MIXED
        if (Material[pixel].b < 1)
            p0 = PsrDiffuse[pixel];
#endif
#if MIRROR_FILTER
        if (PsrBlurPlane(Material[pixel]))
        {
            HistorySignedDepth[pixel] = 0;
            PhysicalDiffuse[pixel] = p0;
            PhysicalSpecular[pixel] = float4(throughput, s.a);
            // [-1,0) already denotes visible emitters. Only the selected face has A <= -2.
            CachedScene[pixel] = BlurSource(d.rgb + s.rgb, Material[pixel].g);
            return;
        }
#endif
        s.rgb = throughput * (d.rgb + s.rgb);
#if MIRROR_DIRECT
        s.rgb = min(s.rgb + PsrDirect[pixel].rgb, 65504);
#endif
        d = p0;
    }
    else
#endif
        if (guide != (CACHED_REMODULATE == 2 ? 0xffffffffu : 0x7fc00000u))
        RemodulateCachedLighting(guide, normal.xyz, Eye.xyz - h.xyz / h.w, Albedo[pixel].rgb, Material[pixel],
                                 CachedDiffuseLighting[pixel], CachedSpecularLighting[pixel], d, s);
    float3 diffuse = f16tof32(f32tof16(d.rgb)), specular = f16tof32(f32tof16(s.rgb));
#if MIRROR_FILTER
    // Repair can replace only the specular lobe. Keep P0 diffuse intact.
    if (!psr && PsrBlurPlane(Material[pixel]) && guide != 0xffffffffu)
    {
        float3 wo = normalize(Eye.xyz - h.xyz / h.w);
        float e = 1 - saturate(abs(dot(DecodeRasterNg(encodedNormal), wo)));
        float3 f0 = lerp(.04.xxx, Albedo[pixel].rgb, Material[pixel].b);
        HistorySignedDepth[pixel] = 0;
        PhysicalDiffuse[pixel] = d;
        PhysicalSpecular[pixel] = float4(f0 + (1 - f0) * e * e * e * e * e, s.a);
        // Sky participates on both sides of a silhouette. Rejected surfaces stay repair-only.
        float4 reflected = PsrMaterial[pixel];
        CachedScene[pixel] =
            reflected.a == PsrSky ? BlurSource(reflected.rgb, Material[pixel].g) : float4(specular, -1.5);
        return;
    }
#endif
    PhysicalDiffuse[pixel] = d;
    // The packed L1 used this explicitly rounded FP16 value. Preserve the same
    // bits in the shared physical texture; its alpha remains the specular lobe.
    PhysicalSpecular[pixel] = float4(specular, s.a);
#else
    float3 diffuse = CachedDiffuseLighting[pixel].rgb;
    float3 specular = CachedSpecularLighting[pixel].rgb;
#endif
#if CACHED_STORE_HISTORY
#if VRRT_PSR
    if (psr)
        HistorySignedDepth[pixel] = 0; // P1 lighting does not seed the physical P0 L1.
    else
#endif
        StoreHistory(pixel, h.w, normal.xyz, diffuse, specular);
#endif
#if VRRT_DUAL_NORMAL
#if VRRT_PSR_VIEW
    float3 color = 0;
    if (PsrDebugView == 1 && PsrRasterPlane(Material[pixel]))
        color = psr ? float3(0, .8, .8) : float3(.8, .1, .02);
    if (psr)
    {
        if (PsrDebugView == 2)
        {
            const float2 motion = PsrMotion[pixel].xy;
            color = any(abs(motion) >= 1) ? float3(.8, .1, .02) : float3(.5 + .5 * clamp(motion * 64, -1, 1), .5);
        }
        if (PsrDebugView == 3)
            color = saturate(log2(1 + PsrDepth[pixel]) / 8);
        if (PsrDebugView == 4)
        {
            const float4 nr = NRD_FrontEnd_UnpackNormalAndRoughness(PsrNormal[pixel]);
            color = lerp(.5 + nr.xyz * .5, nr.www, .25);
        }
        if (PsrDebugView == 5 && PsrCount[pixel] == 0)
            color = float3(.9, .55, .04);
    }
    CachedScene[pixel] = float4(color, 1);
#else
    CachedScene[pixel] = rect ? RectPanelSceneColor(emission) : float4(diffuse + specular + emission, 1);
#endif
#else
    CachedScene[pixel] = normal.w > .5 ? RectPanelSceneColor(emission) : float4(diffuse + specular + emission, 1);
#endif
}
