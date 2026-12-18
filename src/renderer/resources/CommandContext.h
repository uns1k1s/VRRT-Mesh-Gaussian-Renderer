#pragma once
#include "GpuResources.h"
#include <map>
#include <algorithm>
#include <stdexcept>

// One resource-aware recorder per command list. Native-shaped methods let the
// existing algorithms share the same tracking implementation as the small API.
class CommandContext
{
  public:
    void Reset(ID3D12GraphicsCommandList *list, ResourceStates *tracking)
    {
        list_ = list;
        tracking_ = tracking;
        boundHeap_.Reset();
        BeginPass();
    }
    ID3D12GraphicsCommandList *Native() const { return list_; }
    void InvalidateNativeBindings()
    {
        forceHeapBind_ = true;
        pipelineState_ = nullptr;
        graphics_.root = compute_.root = nullptr;
    }
    void BeginPass()
    {
        pipelineState_ = nullptr;
        graphics_.Clear();
        compute_.Clear();
        vertices_.clear();
        index_ = {};
        targets_.clear();
        managedTargets_ = false;
        vertexResources_.clear();
        indexResource_ = nullptr;
    }
    void RecordTargets(std::vector<ResourceUse> uses)
    {
        managedTargets_ = true;
        targets_ = std::move(uses);
    }
    void RecordVertex(UINT slot, ID3D12Resource *resource) { vertexResources_[slot] = resource; }
    void RecordIndex(ID3D12Resource *resource) { indexResource_ = resource; }
    void Use(std::span<const ResourceUse> uses)
    {
        if (list_ && tracking_)
            tracking_->Use(list_, uses);
    }
    void ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER *b)
    {
        if (list_ && tracking_)
            tracking_->Barrier(list_, n, b);
        else
            list_->ResourceBarrier(n, b);
    }
    void SetPipelineState(ID3D12PipelineState *pso)
    {
        if (pipelineState_ == pso)
            return;
        if (tracking_)
            tracking_->KeepAlive(pso);
        list_->SetPipelineState(pso);
        pipelineState_ = pso;
    }
    void SetGraphicsRootSignature(ID3D12RootSignature *root)
    {
        if (graphics_.root == root)
            return;
        if (tracking_)
            tracking_->KeepAlive(root);
        graphics_.Clear();
        graphics_.root = root;
        list_->SetGraphicsRootSignature(root);
    }
    void SetComputeRootSignature(ID3D12RootSignature *root)
    {
        if (compute_.root == root)
            return;
        if (tracking_)
            tracking_->KeepAlive(root);
        compute_.Clear();
        compute_.root = root;
        list_->SetComputeRootSignature(root);
    }
    void SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap *const *heaps)
    {
        if (!forceHeapBind_ && n == 1 && boundHeap_ && boundHeap_.Get() == heaps[0])
            return;
        if (tracking_)
            for (UINT i = 0; i < n; ++i)
                tracking_->KeepAlive(heaps[i]);
        ID3D12DescriptorHeap *next = nullptr;
        for (UINT i = 0; i < n; ++i)
            if (heaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                next = heaps[i];
        auto previous = boundHeap_;
        list_->SetDescriptorHeaps(n, heaps);
        forceHeapBind_ = false;
        boundHeap_ = next;
        if (previous && next && previous.Get() != next)
        {
            const auto oldBase = previous->GetGPUDescriptorHandleForHeapStart().ptr;
            const auto newBase = next->GetGPUDescriptorHandleForHeapStart().ptr;
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            previous->GetDevice(IID_PPV_ARGS(&device));
            const auto extent = UINT64(previous->GetDesc().NumDescriptors) *
                                device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (UINT slot = 0; slot < graphics_.slots.size(); ++slot)
            {
                auto &handle = graphics_.slots[slot].table;
                if (handle.ptr >= oldBase && handle.ptr - oldBase < extent)
                {
                    handle.ptr = newBase + handle.ptr - oldBase;
                    list_->SetGraphicsRootDescriptorTable(slot, handle);
                }
            }
            for (UINT slot = 0; slot < compute_.slots.size(); ++slot)
            {
                auto &handle = compute_.slots[slot].table;
                if (handle.ptr >= oldBase && handle.ptr - oldBase < extent)
                {
                    handle.ptr = newBase + handle.ptr - oldBase;
                    list_->SetComputeRootDescriptorTable(slot, handle);
                }
            }
        }
    }
    std::vector<ResourceUse> &SetGraphicsRootDescriptorTable(UINT slot, D3D12_GPU_DESCRIPTOR_HANDLE h)
    {
        auto &binding = graphics_.At(slot);
        binding.resources.clear();
        binding.address = 0;
        binding.table = h;
        list_->SetGraphicsRootDescriptorTable(slot, h);
        return binding.resources;
    }
    std::vector<ResourceUse> &SetComputeRootDescriptorTable(UINT slot, D3D12_GPU_DESCRIPTOR_HANDLE h)
    {
        auto &binding = compute_.At(slot);
        binding.resources.clear();
        binding.address = 0;
        binding.table = h;
        list_->SetComputeRootDescriptorTable(slot, h);
        return binding.resources;
    }
    std::vector<ResourceUse> &SetGraphicsRootConstantBufferView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(graphics_, slot, a, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        list_->SetGraphicsRootConstantBufferView(slot, a);
        return graphics_.At(slot).resources;
    }
    std::vector<ResourceUse> &SetComputeRootConstantBufferView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(compute_, slot, a, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        list_->SetComputeRootConstantBufferView(slot, a);
        return compute_.At(slot).resources;
    }
    std::vector<ResourceUse> &SetGraphicsRootShaderResourceView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(graphics_, slot, a, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        list_->SetGraphicsRootShaderResourceView(slot, a);
        return graphics_.At(slot).resources;
    }
    std::vector<ResourceUse> &SetComputeRootShaderResourceView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(compute_, slot, a, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        list_->SetComputeRootShaderResourceView(slot, a);
        return compute_.At(slot).resources;
    }
    std::vector<ResourceUse> &SetGraphicsRootUnorderedAccessView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(graphics_, slot, a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list_->SetGraphicsRootUnorderedAccessView(slot, a);
        return graphics_.At(slot).resources;
    }
    std::vector<ResourceUse> &SetComputeRootUnorderedAccessView(UINT slot, D3D12_GPU_VIRTUAL_ADDRESS a)
    {
        RecordAddress(compute_, slot, a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list_->SetComputeRootUnorderedAccessView(slot, a);
        return compute_.At(slot).resources;
    }

    void ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                      ID3D12Resource *resource, const UINT values[4], UINT n,
                                      const D3D12_RECT *rects)
    {
        UseOne({resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true});
        list_->ClearUnorderedAccessViewUint(gpu, cpu, resource, values, n, rects);
    }
    void ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                       ID3D12Resource *resource, const FLOAT values[4], UINT n,
                                       const D3D12_RECT *rects)
    {
        UseOne({resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true});
        list_->ClearUnorderedAccessViewFloat(gpu, cpu, resource, values, n, rects);
    }
    void IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *views)
    {
        for (UINT i = 0; i < n; ++i)
        {
            vertexResources_.erase(start + i);
            vertices_[start + i] = views[i];
        }
        list_->IASetVertexBuffers(start, n, views);
    }
    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *view)
    {
        indexResource_ = nullptr;
        index_ = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
        list_->IASetIndexBuffer(view);
    }

    void DrawInstanced(UINT v, UINT instances, UINT first, UINT instance)
    {
        PrepareDraw();
        list_->DrawInstanced(v, instances, first, instance);
    }
    void DrawIndexedInstanced(UINT n, UINT instances, UINT first, INT base, UINT instance)
    {
        PrepareDraw();
        list_->DrawIndexedInstanced(n, instances, first, base, instance);
    }
    void Dispatch(UINT x, UINT y, UINT z)
    {
        PrepareDispatch();
        list_->Dispatch(x, y, z);
    }
    void DispatchRays(ID3D12StateObject *state, ID3D12Resource *record, UINT width, UINT height)
    {
        PrepareDispatch();
        ComPtr<ID3D12GraphicsCommandList4> list;
        if (FAILED(list_->QueryInterface(IID_PPV_ARGS(&list))))
            throw std::runtime_error("DXR command list unavailable");
        if (tracking_)
        {
            tracking_->KeepAlive(state);
            tracking_->KeepAlive(record);
        }
        list->SetPipelineState1(state);
        pipelineState_ = nullptr;
        D3D12_DISPATCH_RAYS_DESC desc{};
        desc.RayGenerationShaderRecord = {record->GetGPUVirtualAddress(), D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
        desc.Width = width;
        desc.Height = height;
        desc.Depth = 1;
        list->DispatchRays(&desc);
    }
    void DispatchMappedRays(ID3D12StateObject *state, ID3D12Resource *sbt, const D3D12_DISPATCH_RAYS_DESC &desc)
    {
        PrepareDispatch();
        ComPtr<ID3D12GraphicsCommandList4> list;
        if (FAILED(list_->QueryInterface(IID_PPV_ARGS(&list))))
            throw std::runtime_error("Mapped DXR command list unavailable");
        if (tracking_)
        {
            tracking_->KeepAlive(state);
            tracking_->KeepAlive(sbt);
        }
        list->SetPipelineState1(state);
        pipelineState_ = nullptr;
        list->DispatchRays(&desc);
    }
    void ExecuteIndirect(ID3D12CommandSignature *signature, UINT max, ID3D12Resource *args, UINT64 offset,
                         ID3D12Resource *counts, UINT64 countOffset)
    {
        PrepareDispatch();
        UseOne({args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, false});
        if (counts)
            UseOne({counts, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, false});
        list_->ExecuteIndirect(signature, max, args, offset, counts, countOffset);
    }
    void CopyResource(ID3D12Resource *dst, ID3D12Resource *src)
    {
        ResourceUse uses[] = {{src, D3D12_RESOURCE_STATE_COPY_SOURCE, false},
                              {dst, D3D12_RESOURCE_STATE_COPY_DEST, true}};
        Use(uses);
        list_->CopyResource(dst, src);
    }
    void CopyBufferRegion(ID3D12Resource *dst, UINT64 d, ID3D12Resource *src, UINT64 s, UINT64 bytes)
    {
        ResourceUse uses[] = {{src, D3D12_RESOURCE_STATE_COPY_SOURCE, false},
                              {dst, D3D12_RESOURCE_STATE_COPY_DEST, true}};
        Use(uses);
        list_->CopyBufferRegion(dst, d, src, s, bytes);
    }
    void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                           const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
    {
        ResourceUse uses[] = {{src->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, false},
                              {dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST, true}};
        Use(uses);
        list_->CopyTextureRegion(dst, x, y, z, src, box);
    }
    void ResolveQueryData(ID3D12QueryHeap *h, D3D12_QUERY_TYPE t, UINT start, UINT n, ID3D12Resource *dst,
                          UINT64 offset)
    {
        UseOne({dst, D3D12_RESOURCE_STATE_COPY_DEST, true});
        list_->ResolveQueryData(h, t, start, n, dst, offset);
    }

  private:
    struct Binding
    {
        D3D12_GPU_DESCRIPTOR_HANDLE table{};
        D3D12_GPU_VIRTUAL_ADDRESS address = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        std::vector<ResourceUse> resources;
    };
    struct Bindings
    {
        ID3D12RootSignature *root = nullptr;
        std::vector<Binding> slots;
        Binding &At(UINT slot)
        {
            if (slot >= slots.size())
                slots.resize(size_t(slot) + 1);
            return slots[slot];
        }
        void Clear()
        {
            root = nullptr;
            for (auto &binding : slots)
            {
                binding.table = {};
                binding.address = 0;
                binding.resources.clear();
            }
        }
    };
    ID3D12GraphicsCommandList *list_ = nullptr;
    ResourceStates *tracking_ = nullptr;
    ID3D12PipelineState *pipelineState_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> boundHeap_;
    bool forceHeapBind_ = true;
    Bindings graphics_, compute_;
    std::map<UINT, D3D12_VERTEX_BUFFER_VIEW> vertices_;
    D3D12_INDEX_BUFFER_VIEW index_ = {};
    std::vector<ResourceUse> targets_;
    std::vector<ResourceUse> uses_;
    bool managedTargets_ = false;
    std::map<UINT, ID3D12Resource *> vertexResources_;
    ID3D12Resource *indexResource_ = nullptr;
    void RecordAddress(Bindings &bindings, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address,
                       D3D12_RESOURCE_STATES state)
    {
        auto &binding = bindings.At(slot);
        binding.table = {};
        binding.address = address;
        binding.state = state;
        binding.resources.clear();
        if (tracking_)
            tracking_->AddressUse(address, state, binding.resources);
    }
    void UseOne(ResourceUse use) { Use({&use, 1}); }
    void CollectBindings(const Bindings &bindings)
    {
        uses_.clear();
        for (const auto &binding : bindings.slots)
            if (!binding.resources.empty())
                uses_.insert(uses_.end(), binding.resources.begin(), binding.resources.end());
            else if (binding.address)
                tracking_->AddressUse(binding.address, binding.state, uses_);
    }
    void PrepareDispatch()
    {
        if (!list_ || !tracking_)
            return;
        CollectBindings(compute_);
        Use(uses_);
    }
    void PrepareDraw()
    {
        if (!list_ || !tracking_)
            return;
        CollectBindings(graphics_);
        if (managedTargets_)
            uses_.insert(uses_.end(), targets_.begin(), targets_.end());
        for (auto [slot, view] : vertices_)
            if (auto found = vertexResources_.find(slot); found != vertexResources_.end())
                uses_.push_back({found->second, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, false});
            else
                tracking_->AddressUse(view.BufferLocation, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, uses_);
        if (indexResource_)
            uses_.push_back({indexResource_, D3D12_RESOURCE_STATE_INDEX_BUFFER, false});
        else
            tracking_->AddressUse(index_.BufferLocation, D3D12_RESOURCE_STATE_INDEX_BUFFER, uses_);
        Use(uses_);
    }
};

// Explicit native escape remains available through Native(). Passing a recorder
// to older helper signatures is supported while those helpers are migrated.
class CommandListRef
{
  public:
    CommandListRef() = default;
    CommandListRef(CommandContext *commands) : commands_(commands) {}
    CommandListRef(ID3D12GraphicsCommandList *native) : native_(native) {}
    CommandListRef &operator=(ID3D12GraphicsCommandList *native)
    {
        commands_ = nullptr;
        native_ = native;
        return *this;
    }
    CommandContext *operator->() const
    {
        if (commands_)
            return commands_;
        fallback_.Reset(native_, nullptr);
        return &fallback_;
    }
    operator ID3D12GraphicsCommandList *() const { return commands_ ? commands_->Native() : native_; }
    explicit operator bool() const { return commands_ ? commands_->Native() != nullptr : native_ != nullptr; }

  private:
    CommandContext *commands_ = nullptr;
    ID3D12GraphicsCommandList *native_ = nullptr;
    mutable CommandContext fallback_;
};
