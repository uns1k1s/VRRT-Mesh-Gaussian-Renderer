#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>

// Explicit supported allocation envelope, not a promise of free device VRAM.
// Reject before native allocation; never lower resolution/drop shadows silently.
class ShadowCapacityError : public std::length_error
{
  public:
    using std::length_error::length_error;
};
struct ShadowArrayPlan
{
    uint32_t resolution, layers, lightCapacity;
    uint64_t bytes;
};
inline ShadowArrayPlan PlanShadowArray(const char *name, uint32_t resolution, uint32_t lights,
                                       uint32_t layersPerLight = 1, uint32_t retainedCapacity = 1)
{
    constexpr uint64_t maximumBytes = uint64_t{1} << 30;
    if (!lights)
        return {1, layersPerLight, 1, uint64_t(layersPerLight) * 4};
    resolution = (std::max)(1u, resolution);
    uint32_t capacity = 1;
    if (resolution > 16384 || (layersPerLight != 1 && layersPerLight != 6))
        throw ShadowCapacityError(std::string("Shadow capacity rejected before allocation: ") + name +
                                  ", unsupported resolution or layer shape");
    const uint32_t demand = (std::max)(lights, retainedCapacity);
    while (capacity < demand && capacity < 2048)
        capacity *= 2;
    const uint64_t layers = uint64_t(capacity) * layersPerLight;
    const uint64_t bytes = uint64_t(resolution) * resolution * layers * 4;
    if (resolution > 16384 || capacity < demand || layers > 2048 || bytes > maximumBytes)
        throw ShadowCapacityError(std::string("Shadow capacity rejected before allocation: ") + name + ", lights=" +
                                  std::to_string(lights) + ", resolution=" + std::to_string(resolution) +
                                  ", layers=" + std::to_string(layers) + ", bytes=" + std::to_string(bytes) +
                                  "; supported: resolution<=16384, layers<=2048, each array<=1073741824 bytes. "
                                  "Reduce shadow demand/resolution or explicitly select an all-reservoir mode.");
    return {resolution, uint32_t(layers), capacity, bytes};
}
