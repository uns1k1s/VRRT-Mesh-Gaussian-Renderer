#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>

struct VrrtPathCapacity
{
    uint32_t slots, width, height;
    bool batched;

    static VrrtPathCapacity For(uint32_t w, uint32_t h, uint32_t maxSamples, uint32_t budget, uint32_t pathWords,
                                uint64_t guideSlots = 0)
    {
        const uint64_t pixels = uint64_t(w) * h;
        if (!pixels || pixels > (uint64_t{1} << 28) || !maxSamples || maxSamples > 16)
            throw std::length_error("VRRT pixel or ordinal cannot be encoded");
        const uint64_t worst = pixels * maxSamples;
        if (worst > UINT32_MAX - 63u)
            throw std::length_error("VRRT frame path count exceeds 32 bits");
        // Allow for worst-case STBN rounding.
        const uint64_t margin = 64 + (worst + 8191) / 8192;
        // Each candidate with no lighting trial can add at most one execution slot.
        const uint64_t bound = (std::min)(worst, budget + pixels + margin + guideSlots);
        // Cap the share of PathGuideAndResults reserved for 16-byte results.
        constexpr uint64_t maxSlots = uint64_t{1} << 27;
        constexpr uint64_t maxAuxWords = UINT32_MAX / 4u;
        if (bound <= maxSlots && pixels + bound < (uint64_t{1} << 28) && bound * pathWords <= maxAuxWords)
            return {uint32_t(bound), w, h, false};

        // Keep both element and byte addresses representable for a 16-byte structured load.
        uint64_t maxPixels = (std::min)(maxSlots / maxSamples, ((uint64_t{1} << 28) - 1) / (maxSamples + 1));
        const uint64_t auxWordsPerPixel = uint64_t(maxSamples) * pathWords;
        if (auxWordsPerPixel)
            maxPixels = (std::min)(maxPixels, maxAuxWords / auxWordsPerPixel);
        if (!maxPixels)
            throw std::length_error("VRRT auxiliary record cannot be addressed");
        const uint32_t width = uint32_t((std::min)(uint64_t(w), maxPixels));
        const uint32_t height = uint32_t((std::min)(uint64_t(h), maxPixels / width));
        return {uint32_t(uint64_t(width) * height * maxSamples), width, height, true};
    }
};
