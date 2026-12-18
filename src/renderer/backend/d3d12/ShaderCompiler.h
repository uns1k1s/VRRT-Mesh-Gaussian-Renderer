#pragma once
#include "../../RenderOptions.h"
#include <d3d12.h>
#include <dxcapi.h>
#include <wrl.h>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <fstream>
#include <stdexcept>
#include <cstdio>
#include "ShaderCache.h"

using Microsoft::WRL::ComPtr;
class D3D12ShaderCompiler
{
  public:
    ID3DBlob *Compile(const wchar_t *file, const wchar_t *entry, const wchar_t *target,
                      std::wstring definitions = {}, std::span<const wchar_t *const> flags = {})
    {
        const auto receiptDefines = fastvrrt::writeReceipt ? definitions : std::wstring{};
        auto args = Arguments(file, entry, target, definitions, flags);
        const auto key = CacheKey(args);
        if (auto hit = cache_.find(key); hit != cache_.end())
            return reinterpret_cast<ID3DBlob *>(hit->second.Get());
        InitializeCompiler();
        const auto source = ReadSource(file);
        const auto cacheFile = shader_cache::Path(args);
        auto blob = shader_cache::Read(utils_.Get(), cacheFile);
        const bool hitDisk = blob.Get() != nullptr;
        if (hitDisk)
            dxil_debug::Check(blob->GetBufferPointer(), blob->GetBufferSize(), file);
        else
        {
            blob = CompileBlob(file, entry, target, args, source);
            shader_cache::Write(cacheFile, blob.Get());
        }
        if (fastvrrt::writeReceipt)
            shader_cache::Receipt(file, entry ? entry : L"library", receiptDefines.c_str(), source.data(),
                                  source.size(), blob.Get(), hitDisk);
        return reinterpret_cast<ID3DBlob *>(cache_.emplace(key, std::move(blob)).first->second.Get());
    }

    // Runtime material projection is cached only for this device's lifetime.
    ID3DBlob *CompileTransient(const wchar_t *file, const wchar_t *entry, const wchar_t *target,
                               std::wstring definitions)
    {
        const auto receiptDefines = fastvrrt::writeReceipt ? definitions : std::wstring{};
        auto args = Arguments(file, entry, target, definitions, {});
        const auto key = CacheKey(args);
        if (auto hit = cache_.find(key); hit != cache_.end())
            return reinterpret_cast<ID3DBlob *>(hit->second.Get());
        InitializeCompiler();
        const auto source = ReadSource(file);
        auto blob = CompileBlob(file, entry, target, args, source);
        if (fastvrrt::writeReceipt)
            shader_cache::Receipt(file, entry ? entry : L"library", receiptDefines.c_str(), source.data(),
                                  source.size(), blob.Get(), false);
        return reinterpret_cast<ID3DBlob *>(cache_.emplace(key, std::move(blob)).first->second.Get());
    }

  private:
    std::map<std::wstring, ComPtr<IDxcBlob>> cache_;

    static std::wstring CacheKey(std::span<const wchar_t *const> args)
    {
        std::wstring key;
        for (const auto *arg : args)
        {
            key += arg;
            key.push_back(L'\0');
        }
        return key;
    }

    // The argument pointers borrow the caller's definitions through the DXC invocation.
    static std::vector<LPCWSTR> Arguments(const wchar_t *file, const wchar_t *entry, const wchar_t *target,
                                          std::wstring &definitions, std::span<const wchar_t *const> flags)
    {
        std::vector<LPCWSTR> args{
            file, L"-T", target, L"-Zi", L"-Qembed_debug", L"-I", L"shaders", L"-I", L"shaders/gpu/sort"};
        args.insert(args.end(), flags.begin(), flags.end());
#if ENABLE_NRD
        args.push_back(L"-I");
        args.push_back(L"" NRD_SHADER_INCLUDE_DIR);
#endif
        if (entry && *entry)
        {
            args.push_back(L"-E");
            args.push_back(entry);
        }
        for (size_t start = 0; start < definitions.size();)
        {
            const auto end = definitions.find(L';', start);
            if (end != start)
            {
                args.push_back(L"-D");
                args.push_back(definitions.c_str() + start);
            }
            if (end == std::wstring::npos)
                break;
            definitions[end] = 0;
            start = end + 1;
        }
        return args;
    }

    ComPtr<IDxcCompiler3> compiler_;
    ComPtr<IDxcUtils> utils_;
    ComPtr<IDxcIncludeHandler> includes_;

    void InitializeCompiler()
    {
        if (includes_)
            return;
        // DXC is a process module; all returned COM blobs depend on its code.
        static HMODULE module = LoadLibraryW(L"dxcompiler.dll");
        if (!module)
            throw std::runtime_error("dxcompiler.dll unavailable");
        auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
        if (!create)
            throw std::runtime_error("DXC factory unavailable");
        if (FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler_))) ||
            FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils_))) ||
            FAILED(utils_->CreateDefaultIncludeHandler(&includes_)))
            throw std::runtime_error("DXC initialization failed");
    }

    static std::vector<char> ReadSource(const wchar_t *file)
    {
        std::ifstream stream(file, std::ios::binary);
        if (!stream)
            throw std::runtime_error("Shader file unavailable");
        return std::vector<char>(std::istreambuf_iterator<char>(stream), {});
    }

    ComPtr<IDxcBlob> CompileBlob(const wchar_t *file, const wchar_t *entry, const wchar_t *target,
                                 std::vector<LPCWSTR> &args, std::span<const char> source)
    {
        DxcBuffer buffer{source.data(), source.size(), DXC_CP_UTF8};
        ComPtr<IDxcResult> result;
        if (FAILED(compiler_->Compile(&buffer, args.data(), static_cast<UINT>(args.size()), includes_.Get(),
                                      IID_PPV_ARGS(&result))))
            throw std::runtime_error("DXC invocation failed");
        ComPtr<IDxcBlobUtf8> messages;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr);
        if (messages && messages->GetStringLength())
            fprintf(stderr, "%ls: %s\n", file, messages->GetStringPointer());
        HRESULT status = E_FAIL;
        result->GetStatus(&status);
        if (FAILED(status))
            throw std::runtime_error("Shader compilation failed");
        ComPtr<IDxcBlob> blob;
        if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&blob), nullptr)))
            throw std::runtime_error("Missing shader bytecode");
        dxil_debug::Check(blob->GetBufferPointer(), blob->GetBufferSize(), file);
        printf("[Shader] PASS %ls %ls %ls\n", file, entry ? entry : L"library", target);
        return blob;
    }
};
