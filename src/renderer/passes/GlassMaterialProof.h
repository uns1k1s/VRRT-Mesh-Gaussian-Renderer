#pragma once
#include "../scene/Scene.h"
#include "../resources/Texture.h"

// Describes every transmissive instance, including objects outside the camera
// frustum that a later glass ray may reach. Values select shader permutations.
struct GlassMaterialProof
{
    UINT firstVolume = UINT_MAX;
    bool singleVolume = true;
    bool fullTransmission = true;

    void Include(UINT materialIndex, const Material &m, const Texture *mr)
    {
        if (m.dielectric.thickness != 0)
        {
            if (firstVolume == UINT_MAX)
                firstVolume = materialIndex;
            singleVolume &= firstVolume == materialIndex;
        }
        const bool zeroMetalMap = (m.flags & 2u) && std::isfinite(m.metallic) && mr &&
                                  mr->uniformTexelVersion == mr->contentVersion &&
                                  ((mr->uniformTexel >> 16) & 255u) == 0;
        fullTransmission &=
            m.dielectric.transmission == 1 && !m.transmissionMap.Valid() && (m.metallic == 0 || zeroMetalMap);
    }

    UINT Permutation() const
    {
        return (singleVolume ? 1u : 0u) | (fullTransmission ? 2u : 0u) | (firstVolume == UINT_MAX ? 8u : 0u);
    }
};
