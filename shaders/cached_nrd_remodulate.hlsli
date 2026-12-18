// Restore physical lighting from the REBLUR signals using the raster material
// at the first hit. The alpha channels retain the sampled lobe and path length.
void RemodulateCachedLighting(uint path, float3 normal, float3 view, float3 albedo, float4 material,
                              float4 filteredDiffuse, float4 filteredSpecular, out float4 diffuse,
                              out float4 specular)
{
    float roughness = saturate(material.g), metallic = saturate(material.b);
    float3 f0 = lerp(.04.xxx, albedo, metallic), base = albedo * (1 - metallic);
    float3 df, sf;
    NRD_MaterialFactors(normalize(normal), normalize(view), base, f0, roughness, df, sf);
    float3 d = REBLUR_BackEnd_UnpackRadianceAndNormHitDist(filteredDiffuse).rgb;
    float3 s = REBLUR_BackEnd_UnpackRadianceAndNormHitDist(filteredSpecular).rgb;
#if CACHED_REMODULATE == 2
    diffuse = float4(d * df * float3(base > 0) * float3(f0 < 1), f16tof32(path & 0xffffu));
    specular = float4(s * sf, (path >> 16) != 0);
#else
    bool specularPath = (path & 0x80000000u) != 0;
    diffuse = float4(d * df * float3(base > 0) * float3(f0 < 1), specularPath ? 0 : asfloat(path));
    specular = float4(s * sf, specularPath ? 1 : 0);
#endif
}
