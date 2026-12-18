#define TINYGLTF_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#pragma warning(push)
#pragma warning(disable : 4244 4100)
#include "MeshLoader.h"
#pragma warning(pop)
#define STB_IMAGE_IMPLEMENTATION
#include "../../stb_image.h"

#include <windows.h>
#include <bcrypt.h>
#include <stdexcept>
const TextureDigest &GltfImageData::ContentDigest() const
{
    if (digestReady_)
        return digest_;
    if (rgba.size() > ULONG_MAX)
        throw std::runtime_error("Texture source exceeds SHA-256 input limit");
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(rgba.data()),
                   static_cast<ULONG>(rgba.size()), digest_.data(), static_cast<ULONG>(digest_.size())) < 0)
        throw std::runtime_error("Texture SHA-256 failed");
    digestReady_ = true;
    return digest_;
}
