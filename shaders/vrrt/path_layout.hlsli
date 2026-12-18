#ifndef VRRT_PATH_LAYOUT_HLSLI
#define VRRT_PATH_LAYOUT_HLSLI

static const uint PathSpecular = 1, PathValidPrimary = 2, PathMeshDirect = 4, PathRefine = 8;
static const uint PathMaterialFreshP1 = 1u << 7; // PSR flags use bits 4..6 and 8..11.
static const uint PathInvalidTrial = 0x7fc00001u;
uint PathPolicy(bool specular, float roughness, float pd)
{
    return PathValidPrimary | (specular ? PathSpecular : 0) | ((!specular || roughness > .3) ? PathMeshDirect : 0) |
           ((specular && roughness < .12 && pd < .5) ? PathRefine : 0);
}
static const uint VrrtUnknownPreparedLobe = 0xffffffffu;
uint VrrtSignedWeight(float pd, bool specular)
{
    return asuint(rcp(specular ? 1 - pd : pd)) | (uint(specular) << 31);
}

#endif
