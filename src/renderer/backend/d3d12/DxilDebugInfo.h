#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace dxil_debug
{
inline bool HasSourceInfo(const void *data, size_t size)
{
    // A PDB filename (ILDN) can exist on its own. Require the embedded debug
    // program (ILDB) alongside the optimized executable program (DXIL).
    if (!data || size < 32 || std::memcmp(data, "DXBC", 4) != 0)
        return false;
    const auto *bytes = static_cast<const unsigned char *>(data);
    auto word = [bytes](size_t offset)
    {
        uint32_t value;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    const uint32_t count = word(28);
    if (word(24) != size || count > (size - 32) / 4)
        return false;
    bool executable = false, debug = false;
    for (size_t i = 0; i < count; ++i)
    {
        const size_t part = word(32 + i * 4);
        if (part < 32 + count * size_t{4} || part > size - 8)
            return false;
        const size_t length = word(part + 4);
        if (length > size - part - 8)
            return false;
        if (length < 24 || std::memcmp(bytes + part + 16, "DXIL", 4) != 0)
            continue;
        executable |= std::memcmp(bytes + part, "DXIL", 4) == 0;
        debug |= std::memcmp(bytes + part, "ILDB", 4) == 0;
    }
    return executable && debug;
}

// Called at shader creation only. Opt-in export captures exactly the container
// handed to D3D12, including shaders provided by libraries and private variants.
template <class Char> inline void Check(const void *data, size_t size, const Char *name)
{
    if (!HasSourceInfo(data, size))
        throw std::runtime_error("Missing embedded DXIL source information: " +
                                 std::filesystem::path(name).string());
    static const std::filesystem::path dump = []
    {
        const auto *value = _wgetenv(L"D3D12_SHADER_DUMP_DIR");
        return std::filesystem::path(value ? value : L"");
    }();
    if (dump.empty())
        return;
    unsigned char digest[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void *>(data)),
                   static_cast<ULONG>(size), digest, sizeof(digest)) < 0)
        throw std::runtime_error("Could not hash shader for export");
    std::string hash;
    for (unsigned char b : digest)
    {
        constexpr char hex[] = "0123456789abcdef";
        hash.push_back(hex[b >> 4]);
        hash.push_back(hex[b & 15]);
    }
    std::filesystem::create_directories(dump);
    std::ofstream output(dump / (hash + ".dxil"), std::ios::binary);
    if (!output.write(static_cast<const char *>(data), size) || !output.flush())
        throw std::runtime_error("Could not export shader to " + dump.string());
    std::printf("[ShaderDebug] %s %s\n", hash.c_str(), std::filesystem::path(name).string().c_str());
}
}
