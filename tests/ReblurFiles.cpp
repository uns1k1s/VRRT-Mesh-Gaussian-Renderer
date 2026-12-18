#include <cstdint>
#include "NRD.h"
#include "../src/renderer/denoising/NativeReblurBindings.h"
#include "../src/renderer/backend/d3d12/DxilDebugInfo.h"

int main()
{
    static_assert(std::size(NativeReblur::table) == 27);
    for (const auto &record : NativeReblur::table)
    {
        const std::string id = std::string(record.file) + "|" + std::string(record.signal) + "|" +
                               std::string(record.permutation) + "|NRD_MODE=NRD_MODE_RADIANCE";
        const auto code = NativeReblur::Load(id);
        if (NativeReblur::Find(id) != &record.shader || !dxil_debug::HasSourceInfo(code.data(), code.size()))
            throw std::runtime_error("Invalid REBLUR shader for " + id);
    }
}
