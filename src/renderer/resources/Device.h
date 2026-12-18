#pragma once
#include <DirectXMath.h>
#include <stdexcept>
#include <cstdio>
#include <d3d12.h>
#include <d3dx12.h>
#include <cstdint>
#include <algorithm>
#include <vector>
#include "Texture.h"
#include "Descriptors.h"
#include "GpuResources.h"

#define CHECK_HR(expr)                                                                                             \
    do                                                                                                             \
    {                                                                                                              \
        HRESULT value_ = (expr);                                                                                   \
        if (FAILED(value_))                                                                                        \
        {                                                                                                          \
            char message_[160];                                                                                    \
            sprintf_s(message_, "HRESULT 0x%08lX at %s:%d", (unsigned long)value_, __FILE__, __LINE__);            \
            throw std::runtime_error(message_);                                                                    \
        }                                                                                                          \
    } while (0)

struct Device
{
    ResourceStates tracking;
    void EnableResourceStates() { tracking.Attach(device.Get()); }
    ComPtr<ID3D12Device10> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    DescriptorAlloc srvSlots, rtvSlots, dsvSlots;
    GpuResources *renderResources = nullptr;
    std::vector<ComPtr<ID3D12Resource>> deferredDelete;
    struct SubmittedUploads
    {
        UINT64 fence;
        std::vector<ComPtr<ID3D12Resource>> resources;
    };
    std::vector<SubmittedUploads> submittedUploads;
    void MarkUploadsSubmitted(UINT64 fence)
    {
        tracking.Submitted(fence);
        if (!deferredDelete.empty())
        {
            submittedUploads.push_back({fence, std::move(deferredDelete)});
            deferredDelete.clear();
        }
    }
    void CollectUploads(UINT64 completed)
    {
        tracking.Collect(completed);
        std::erase_if(submittedUploads, [&](const auto &batch) { return batch.fence <= completed; });
    }
    GpuTexture CreateViewportTexture(const std::string &name, UINT, UINT, DXGI_FORMAT format,
                                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES)
    {
        if (!renderResources)
            throw std::runtime_error("GPU resource manager is not initialized");
        TextureDesc desc;
        desc.format = format;
        desc.flags = flags;
        if (name.find("Temporal") != std::string::npos)
            desc.contents = ResourceContents::Preserve;
        return renderResources->CreateTexture(name, desc);
    }

    void CreateSRV(Texture &tex, DXGI_FORMAT fmt, UINT mips)
    {
        tex.srv = srvSlots.Alloc();
        const auto d = TextureSrvDesc(tex, fmt, mips);
        CreateSrv(NativeDevice(device), tex.res.Get(), &d, srvSlots.Cpu(tex.srv));
    }

    // Structured views use an unknown format and a byte stride.
    UINT CreateBufferSRV(ID3D12Resource *res, UINT numElements, UINT stride)
    {
        UINT slot = srvSlots.Alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = numElements;
        d.Buffer.StructureByteStride = stride;
        d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        CreateSrv(NativeDevice(device), res, &d, srvSlots.Cpu(slot));
        return slot;
    }

    // UAV textures require ALLOW_UNORDERED_ACCESS.
    UINT CreateTextureUAV(Texture &tex, DXGI_FORMAT fmt)
    {
        if (tex.arraySize > 1)
            throw std::runtime_error("Texture array UAV is not supported");
        tex.uav = (int)srvSlots.Alloc();
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = fmt;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
        d.Texture2D.PlaneSlice = 0;
        CreateUav(NativeDevice(device), tex.res.Get(), nullptr, &d, srvSlots.Cpu(tex.uav));
        return (UINT)tex.uav;
    }

    // UAVs and SRVs share descriptor slots in the same heap.
    UINT CreateBufferUAV(ID3D12Resource *res, UINT numElements, UINT stride)
    {
        UINT slot = srvSlots.Alloc();
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = numElements;
        d.Buffer.StructureByteStride = stride;
        d.Buffer.CounterOffsetInBytes = 0;
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        CreateUav(NativeDevice(device), res, nullptr, &d, srvSlots.Cpu(slot));
        return slot;
    }

    void CreateRTV(Texture &tex)
    {
        tex.rtv = rtvSlots.Alloc();
        CreateRtv(NativeDevice(device), tex.res.Get(), nullptr, rtvSlots.Cpu(tex.rtv));
    }

    void CreateDSV(Texture &tex, DXGI_FORMAT fmt)
    {
        tex.dsv = dsvSlots.Alloc();
        const auto d = TextureDsvDesc(fmt, tex.arraySize);
        CreateDsv(NativeDevice(device), tex.res.Get(), &d, dsvSlots.Cpu(tex.dsv));
    }

    // Raster and DXR share the default buffer. Keep staging alive until the copy fence
    // completes via MarkUploadsSubmitted and CollectUploads. Include all readers in finalState.
    ComPtr<ID3D12Resource> UploadStaticBuffer(ID3D12GraphicsCommandList *cl, const void *srcData, UINT64 bytes,
                                              D3D12_RESOURCE_STATES finalState)
    {
        if (!cl || !srcData || bytes == 0)
            throw std::runtime_error("Invalid static buffer upload");

        // Start from COMMON so the copy barriers match the resource state.
        auto gpuBuffer = CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        auto staging = CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!gpuBuffer || !staging)
            throw std::runtime_error("Buffer allocation failed");

        void *mapped = nullptr;
        D3D12_RANGE noRead = {0, 0};
        HRESULT hr = staging->Map(0, &noRead, &mapped);
        if (FAILED(hr) || !mapped)
            throw std::runtime_error("Staging Map failed");
        memcpy(mapped, srcData, static_cast<size_t>(bytes));
        D3D12_RANGE written = {0, static_cast<SIZE_T>(bytes)};
        staging->Unmap(0, &written);

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = gpuBuffer.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        tracking.Barrier(cl, 1, &barrier);

        cl->CopyBufferRegion(gpuBuffer.Get(), 0, staging.Get(), 0, bytes);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = finalState;
        tracking.Barrier(cl, 1, &barrier);

        deferredDelete.push_back(staging);
        deferredDelete.push_back(gpuBuffer); // Also protect recorded copies if object creation later fails.
        return gpuBuffer;
    }
    ComPtr<ID3D12Resource> CreateCommonBuffer(UINT64 size, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state,
                                              D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_HEAP_PROPERTIES prop = {};
        prop.Type = heapType;
        prop.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        prop.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        prop.CreationNodeMask = 0;
        prop.VisibleNodeMask = 0;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.SampleDesc = {1, 0};
        desc.Flags = flags;

        ComPtr<ID3D12Resource> buf;
        if (heapType == D3D12_HEAP_TYPE_DEFAULT && state != D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
            state = D3D12_RESOURCE_STATE_COMMON;
        HRESULT allocationResult = CreateGpuResource(NativeDevice(device), &prop, D3D12_HEAP_FLAG_NONE, &desc,
                                                     state, nullptr, IID_PPV_ARGS(&buf));
        if (FAILED(allocationResult))
            throw std::runtime_error("D3D12 resource allocation failed");
        return buf;
    }

    // The resource stores array slices. Cube interpretation belongs to the view.
    Texture CreateTexture2DBuffer(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                                  D3D12_RESOURCE_STATES initState, const D3D12_CLEAR_VALUE *clearVal = nullptr,
                                  UINT arraySize = 1)
    {
        ValidateTextureArraySize(arraySize);
        D3D12_HEAP_PROPERTIES prop = {};
        prop.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = static_cast<UINT16>(arraySize);
        desc.MipLevels = 1;
        desc.Format = fmt;
        desc.Flags = flags;
        desc.SampleDesc = {1, 0};

        D3D12_CLEAR_VALUE optimized = {};
        if (!clearVal && (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        {
            optimized.Format = fmt;
            if (fmt == DXGI_FORMAT_R8_UNORM)
                for (float &v : optimized.Color)
                    v = 1;
            clearVal = &optimized;
        }
        Texture tex;
        HRESULT allocationResult = CreateGpuResource(NativeDevice(device), &prop, D3D12_HEAP_FLAG_NONE, &desc,
                                                     initState, clearVal, IID_PPV_ARGS(&tex.res));
        if (FAILED(allocationResult))
            throw std::runtime_error("D3D12 resource allocation failed");
        tex.width = w;
        tex.height = h;
        tex.arraySize = arraySize;
        tex.state = initState;
        return tex;
    }

    Texture CreateTextureBufferFromData(ID3D12GraphicsCommandList *cl, UINT w, UINT h, DXGI_FORMAT fmt,
                                        UINT mipLevels, const D3D12_SUBRESOURCE_DATA *data)
    { // One entry per mip.

        D3D12_HEAP_PROPERTIES prop = {};
        prop.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = 1;
        if (mipLevels > UINT16_MAX)
            throw std::runtime_error("Texture mip count exceeds D3D12 limit");
        desc.MipLevels = static_cast<UINT16>(mipLevels);
        desc.Format = fmt;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        desc.SampleDesc = {1, 0};
        Texture tex;
        HRESULT allocationResult = CreateGpuResource(NativeDevice(device), &prop, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex.res));
        if (FAILED(allocationResult))
            throw std::runtime_error("D3D12 resource allocation failed");
        tex.width = w;
        tex.height = h;
        tex.state = D3D12_RESOURCE_STATE_COMMON;
        tex.mipLevels = mipLevels;

        uint64_t uploadSize = GetRequiredIntermediateSize(tex.res.Get(), 0, mipLevels);
        auto uploadBuf = CreateCommonBuffer(uploadSize, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

        tex.TransitionTo(cl, D3D12_RESOURCE_STATE_COPY_DEST);
        UpdateSubresources(cl, tex.res.Get(), uploadBuf.Get(), 0, 0, mipLevels, data);
        tex.TransitionTo(cl, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        deferredDelete.push_back(uploadBuf);

        return tex;
    }
};

inline auto &MeshVertexLayout()
{
    static D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

    return layout;
}
