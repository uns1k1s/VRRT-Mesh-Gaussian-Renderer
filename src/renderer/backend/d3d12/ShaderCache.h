#pragma once
#include "../../RenderOptions.h"
#include <bcrypt.h>
#include <dxcapi.h>
#include <wrl.h>
#include <filesystem>
#include <fstream>
#include <span>
#include "DxilDebugInfo.h"

// The benchmark driver identifies an immutable shader tree and compiler by SHA-256.
// Normal rendering never supplies a cache directory. Each entry contains DXC's exact output.
namespace shader_cache
{
inline void PipelineReceipt(const wchar_t *entry, const std::wstring &defines, ID3D12PipelineState *pso)
{
    if (!fastvrrt::writeReceipt)
        return;
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    unsigned char digest[32];
    if (FAILED(pso->GetCachedBlob(&blob)) || blob->GetBufferSize() > UINT32_MAX ||
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(blob->GetBufferPointer()),
                   ULONG(blob->GetBufferSize()), digest, sizeof(digest)) < 0)
    {
        std::printf("[Native PSO] %ls %ls cachedBlobSHA256=unavailable\n", entry, defines.c_str());
        return;
    }
    char hash[65];
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i)
    {
        hash[2 * i] = digits[digest[i] >> 4];
        hash[2 * i + 1] = digits[digest[i] & 15];
    }
    hash[64] = '\0';
    std::printf("[Native PSO] %ls %ls cachedBlobSHA256=%s\n", entry, defines.c_str(), hash);
}

// Creation-time identity only. Check() has already validated DXBC chunk bounds.
// The source hash covers the named translation unit. The container hash also
// identifies embedded includes, so a stale private cache is visible in receipts.
inline void Receipt(const wchar_t *file, const wchar_t *entry, const wchar_t *define, const void *source,
                    size_t length, IDxcBlob *blob, bool hit)
{
    auto hex = [](const unsigned char *p, size_t n)
    {
        const char digits[] = "0123456789abcdef";
        std::string s;
        for (size_t i = 0; i < n; ++i)
        {
            s += digits[p[i] >> 4];
            s += digits[p[i] & 15];
        }
        return s;
    };
    auto sha = [&](const void *p, size_t n)
    {
        unsigned char digest[32];
        if (n > UINT32_MAX ||
            BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void *>(p)), ULONG(n),
                       digest, sizeof(digest)) < 0)
            return std::string("unavailable");
        return hex(digest, sizeof(digest));
    };
    auto bytes = static_cast<const unsigned char *>(blob->GetBufferPointer());
    auto word = [&](size_t i)
    {
        uint32_t x;
        std::memcpy(&x, bytes + i, 4);
        return x;
    };
    std::string hash = "missing";
    for (size_t i = 0; i < word(28); ++i)
    {
        const size_t off = word(32 + 4 * i);
        if (!std::memcmp(bytes + off, "HASH", 4) && word(off + 4) >= 20)
            hash = hex(bytes + off + 12, 16);
    }
    std::printf("[VRRT PSO] %ls %ls %ls cache=%s sourceSHA256=%s blobSHA256=%s D3D_HASH=%s\n", file, entry,
                define ? define : L"", hit ? "hit" : "miss", sha(source, length).c_str(),
                sha(bytes, blob->GetBufferSize()).c_str(), hash.c_str());
}

inline std::filesystem::path Path(std::span<const LPCWSTR> arguments)
{
    const wchar_t *root = _wgetenv(L"LOCALAPPDATA");
    if (!root || !*root)
        return {};
    std::wstring key;
    for (auto argument : arguments)
    {
        key.append(argument);
        key.push_back(L'\0');
    }
    unsigned char hash[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(key.data()),
                   ULONG(key.size() * sizeof(wchar_t)), hash, sizeof(hash)) < 0)
        return {};
    const wchar_t hex[] = L"0123456789abcdef";
    std::wstring name;
    for (unsigned char b : hash)
    {
        name.push_back(hex[b >> 4]);
        name.push_back(hex[b & 15]);
    }
    return std::filesystem::path(root) / L"FastVRRT" / L"Shaders" / FASTVRRT_SHADER_ID / (name + L".dxil");
}
inline Microsoft::WRL::ComPtr<IDxcBlob> Read(IDxcUtils *utils, const std::filesystem::path &file)
{
    Microsoft::WRL::ComPtr<IDxcBlobEncoding> bytes;
    if (file.empty() || FAILED(utils->LoadFile(file.c_str(), nullptr, &bytes)) ||
        !dxil_debug::HasSourceInfo(bytes->GetBufferPointer(), bytes->GetBufferSize()))
        return {};
    Microsoft::WRL::ComPtr<IDxcBlob> blob;
    bytes.As(&blob);
    return blob;
}
inline void Write(const std::filesystem::path &file, IDxcBlob *blob)
{
    if (file.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec)
        return;
    auto temporary = file;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary);
        stream.write(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
        if (!stream)
            return;
    }
    if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
        std::filesystem::remove(temporary, ec);
}
}
