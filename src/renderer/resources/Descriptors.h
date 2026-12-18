#pragma once
#include "GpuDeferredRelease.h"
#include <functional>
void RelocateDescriptorHeap(ID3D12Device *, ID3D12DescriptorHeap *, ID3D12DescriptorHeap *);
void ForgetDescriptors(ID3D12Device *, ID3D12DescriptorHeap *, UINT, UINT);

#include <d3d12.h>
#include <cassert>
#include <cstdio>
#include <stdexcept>

struct DescriptorAlloc
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = {};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = {};
    UINT stride = 0;
    UINT capacity = 0;
    UINT used = 0;
    // On the shared SRV heap, static allocations must stop at the first dynamic slot.
    UINT staticLimit = 0xFFFFFFFFu;
    // Report exhaustion once and leave the cursor unchanged on failure.
    static constexpr UINT kInvalidSlot = 0xFFFFFFFFu;
    bool overflowLogged = false;

    void Init(ID3D12DescriptorHeap *heap, UINT cap, UINT stride_)
    {
        staticLimit = 0xffffffffu;
        overflowLogged = false;
        gpuBase = {};
        cpuBase = heap->GetCPUDescriptorHandleForHeapStart();
        if (heap->GetDesc().Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            gpuBase = heap->GetGPUDescriptorHandleForHeapStart();
        capacity = cap;
        stride = stride_;
        used = 0;
    }

    UINT Alloc()
    {
        // Enforce the partition in release builds as well.
        if (used >= capacity || used >= staticLimit)
            return OverflowOnce("Alloc");
        return used++;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(UINT slot) const
    {
        if (slot >= capacity)
            throw std::out_of_range("Descriptor slot exceeds heap capacity");
        return {cpuBase.ptr + (SIZE_T)slot * stride};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(UINT slot) const
    {
        if (slot >= capacity)
            throw std::out_of_range("Descriptor slot exceeds heap capacity");
        return {gpuBase.ptr + (UINT64)slot * stride};
    }
    // DescriptorAlloc.h
    UINT AllocRange(UINT count)
    {
        if (count > capacity || used > capacity - count)
            return OverflowOnce("AllocRange");
        if (count > staticLimit || used > staticLimit - count)
            return OverflowOnce("AllocRange");
        UINT base = used;
        used += count;
        return base;
    }

  private:
    UINT OverflowOnce(const char *what)
    {
        if (!overflowLogged)
        {
            overflowLogged = true;
            printf("[DescriptorAlloc][error] %s failed: used=%u capacity=%u staticLimit=%u -> return invalid "
                   "slot (no OOB write)\n",
                   what, used, capacity, staticLimit);
            fflush(stdout);
        }
        throw std::runtime_error("Descriptor heap capacity exhausted");
    }
};

// Single-threaded bookkeeping for a fixed range. The caller owns the D3D12 heap
// and maintains its lifetime across submissions. Retired slots count as used
// until Collect returns them to the coalesced free list.

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <algorithm>
#include <new>
#include <unordered_map>
#include <vector>

// Zero denotes invalid or moved-from state.
inline std::atomic<uint64_t> g_nextDescriptorAllocatorOwnerId{1};

inline uint64_t AllocDescriptorAllocatorOwnerId()
{
    uint64_t id = g_nextDescriptorAllocatorOwnerId.fetch_add(1, std::memory_order_relaxed);
    if (id == 0)
        id = g_nextDescriptorAllocatorOwnerId.fetch_add(1, std::memory_order_relaxed);
    return id;
}

// Owner IDs reject foreign handles. Serials distinguish later allocations in reused slots.
struct DescriptorAllocationHandle
{
    uint64_t ownerId = 0;
    uint32_t start = 0xFFFFFFFFu;
    uint32_t count = 0;
    uint64_t serial = 0;
    bool IsValid() const { return ownerId != 0 && start != 0xFFFFFFFFu && count > 0 && serial != 0; }
    bool operator==(const DescriptorAllocationHandle &o) const = default;
};
inline constexpr DescriptorAllocationHandle kInvalidDescriptorAllocation{};

// DescriptorSlotAllocator

class DescriptorSlotAllocator
{
  public:
    explicit DescriptorSlotAllocator(uint32_t capacity = 0)
        : ownerId_(AllocDescriptorAllocatorOwnerId()), capacity_(capacity)
    {
        if (capacity_ > 0)
            freeRanges_.push_back(Range{0u, capacity_});
    }

    DescriptorSlotAllocator(const DescriptorSlotAllocator &) = delete;
    DescriptorSlotAllocator &operator=(const DescriptorSlotAllocator &) = delete;

    // Handles follow their owner across moves.
    DescriptorSlotAllocator(DescriptorSlotAllocator &&o) noexcept
        : ownerId_(o.ownerId_), capacity_(o.capacity_), used_(o.used_), peakUsed_(o.peakUsed_),
          nextSerial_(o.nextSerial_), freeRanges_(std::move(o.freeRanges_)), live_(std::move(o.live_)),
          retired_(std::move(o.retired_))
    {
        o.ResetMovedFrom();
    }
    // Taking the source identity invalidates the destination's old handles.
    DescriptorSlotAllocator &operator=(DescriptorSlotAllocator &&o) noexcept
    {
        if (this != &o)
        {
            ownerId_ = o.ownerId_;
            capacity_ = o.capacity_;
            used_ = o.used_;
            peakUsed_ = o.peakUsed_;
            nextSerial_ = o.nextSerial_;
            freeRanges_ = std::move(o.freeRanges_);
            live_ = std::move(o.live_);
            retired_ = std::move(o.retired_);
            o.ResetMovedFrom();
        }
        return *this;
    }

    uint64_t OwnerId() const { return ownerId_; }

    // First-fit allocation requires one contiguous range. Invalid requests leave state unchanged.
    DescriptorAllocationHandle Allocate(uint32_t count)
    {
        if (ownerId_ == 0)
            ownerId_ = AllocDescriptorAllocatorOwnerId();
        if (count == 0 || count > capacity_)
            return kInvalidDescriptorAllocation;

        size_t found = freeRanges_.size();
        for (size_t i = 0; i < freeRanges_.size(); ++i)
        {
            if (freeRanges_[i].count >= count)
            {
                found = i;
                break;
            }
        }
        if (found == freeRanges_.size())
            return kInvalidDescriptorAllocation;
        const uint32_t start = freeRanges_[found].offset;

        // Register the allocation before committing its range and serial.
        const uint64_t candidateSerial = nextSerial_;
#ifdef DSA_TEST_HOOKS
        if (testFailNextLiveInsert_)
        {
            testFailNextLiveInsert_ = false;
            throw std::bad_alloc();
        }
#endif
        live_.emplace(candidateSerial, LiveAlloc{start, count});

        // On reserve failure the original free range still exists, so undo the live entry.
#ifdef DSA_TEST_HOOKS
        if (testFailNextReserve_)
        {
            testFailNextReserve_ = false;
            live_.erase(candidateSerial);
            throw std::bad_alloc();
        }
#endif
        try
        {
            freeRanges_.reserve(freeRanges_.size() + 1);
        }
        catch (...)
        {
            live_.erase(candidateSerial);
            throw;
        }

        // No further allocations can fail after this point.
        Range &r = freeRanges_[found];
        r.offset += count;
        r.count -= count;
        if (r.count == 0)
            freeRanges_.erase(freeRanges_.begin() + (std::ptrdiff_t)found);

        nextSerial_ = candidateSerial + 1;
        if (nextSerial_ == 0)
            nextSerial_ = 1; // Zero is reserved.
        used_ += count;
        if (used_ > peakUsed_)
            peakUsed_ = used_;
        return DescriptorAllocationHandle{ownerId_, start, count, candidateSerial};
    }

    // Invalidate the handle immediately. Reuse its slots only after the fence completes.
    bool Retire(const DescriptorAllocationHandle &h, uint64_t lastUsedFence)
    {
        if (!IsAlive(h))
            return false;
        // Append first so a failed allocation leaves the live entry intact.
#ifdef DSA_TEST_HOOKS
        if (testFailNextRetire_)
        {
            testFailNextRetire_ = false;
            throw std::bad_alloc();
        }
#endif
        retired_.push_back(RetiredAlloc{h.start, h.count, h.serial, lastUsedFence});
        live_.erase(h.serial); // noexcept
        return true;
    }

    // Fence values may arrive out of order. Count all eligible allocations.
    uint32_t Collect(uint64_t completedFence)
    {
        uint32_t reclaimCount = 0;
        for (const RetiredAlloc &r : retired_)
        {
            if (r.fenceValue <= completedFence)
                ++reclaimCount;
        }
        if (reclaimCount == 0)
            return 0;

        // Reserve before mutation so collection can be retried safely.
#ifdef DSA_TEST_HOOKS
        if (testFailNextCollect_)
        {
            testFailNextCollect_ = false;
            return 0;
        }
#endif
        try
        {
            freeRanges_.reserve(freeRanges_.size() + reclaimCount);
        }
        catch (...)
        {
            return 0;
        }

        uint32_t collected = 0;
        for (size_t i = 0; i < retired_.size();)
        {
            const RetiredAlloc &r = retired_[i];
            if (r.fenceValue > completedFence)
            {
                ++i;
                continue;
            }
            InsertFreeRange(Range{r.offset, r.count});
            used_ -= r.count;
            retired_[i] = retired_.back();
            retired_.pop_back();
            ++collected;
        }
        return collected;
    }

    void Grow(uint32_t capacity)
    {
        if (capacity <= capacity_)
            return;
        freeRanges_.reserve(freeRanges_.size() + 1);
        InsertFreeRange({capacity_, capacity - capacity_});
        capacity_ = capacity;
    }

    bool IsAlive(const DescriptorAllocationHandle &h) const
    {
        if (!h.IsValid())
            return false;
        if (h.ownerId != ownerId_)
            return false;
        auto it = live_.find(h.serial);
        return it != live_.end() && it->second.offset == h.start && it->second.count == h.count;
    }

    uint32_t Capacity() const { return capacity_; }
    uint32_t Used() const { return used_; } // Includes live and in-flight retired slots.
    uint32_t Free() const { return capacity_ - used_; }
    uint32_t PeakUsed() const { return peakUsed_; }
    uint32_t AliveCount() const { return (uint32_t)live_.size(); }
    uint32_t PendingRetireCount() const { return (uint32_t)retired_.size(); }
    bool Empty() const { return used_ == 0; }

#ifdef DSA_TEST_HOOKS
    void TestFailNextLiveInsert() { testFailNextLiveInsert_ = true; }
    void TestFailNextReserve() { testFailNextReserve_ = true; }
    void TestFailNextRetire() { testFailNextRetire_ = true; }
    void TestFailNextCollect() { testFailNextCollect_ = true; }
#endif

  private:
    struct Range
    {
        uint32_t offset = 0;
        uint32_t count = 0;
    };
    struct LiveAlloc
    {
        uint32_t offset = 0;
        uint32_t count = 0;
    };
    struct RetiredAlloc
    {
        uint32_t offset = 0;
        uint32_t count = 0;
        uint64_t serial = 0;
        uint64_t fenceValue = 0;
    };

    void ResetMovedFrom() noexcept
    {
        ownerId_ = 0;
        capacity_ = 0;
        used_ = 0;
        peakUsed_ = 0;
        nextSerial_ = 1;
        freeRanges_.clear();
        live_.clear();
        retired_.clear();
    }

    // Merge adjacent ranges on both sides. Collect has reserved capacity for all insertions.
    void InsertFreeRange(Range range)
    {
        if (range.count == 0)
            return;
        auto pos = freeRanges_.begin();
        while (pos != freeRanges_.end() && pos->offset < range.offset)
            ++pos;
        pos = freeRanges_.insert(pos, range);
        if (pos != freeRanges_.begin())
        {
            auto prev = pos - 1;
            if (prev->offset + prev->count == pos->offset)
            {
                prev->count += pos->count;
                pos = freeRanges_.erase(pos);
                pos = prev;
            }
        }
        auto next = pos + 1;
        if (next != freeRanges_.end() && pos->offset + pos->count == next->offset)
        {
            pos->count += next->count;
            freeRanges_.erase(next);
        }
    }

    uint64_t ownerId_ = 0;
    uint32_t capacity_ = 0;
    uint32_t used_ = 0; // Includes live and in-flight retired slots.
    uint32_t peakUsed_ = 0;
    uint64_t nextSerial_ = 1;
    std::vector<Range> freeRanges_; // Sorted, disjoint and coalesced.
    std::unordered_map<uint64_t, LiveAlloc> live_;
    std::vector<RetiredAlloc> retired_;

#ifdef DSA_TEST_HOOKS
    bool testFailNextLiveInsert_ = false;
    bool testFailNextReserve_ = false;
    bool testFailNextRetire_ = false;
    bool testFailNextCollect_ = false;
#endif
};

// Map logical ranges to the device's descriptor stride. Sharing the main heap
// keeps static and dynamic tables simultaneously available to shaders.

#include <wrl.h>

class D3D12DescriptorHeapAdapter
{
  public:
    // The caller owns the heap and must keep it alive. Physical slots start at dynamicBase.
    D3D12DescriptorHeapAdapter(ID3D12Device *device, ID3D12DescriptorHeap *existingHeap, uint32_t dynamicBase,
                               uint32_t dynamicCapacity)
        : ownerId_(0), capacity_(dynamicCapacity), shaderVisible_(false), dynamicBase_(dynamicBase),
          heapCapacity_(0), allocator_(dynamicCapacity)
    {
        if (device == nullptr)
            throw std::invalid_argument("D3D12DescriptorHeapAdapter: null device");
        if (existingHeap == nullptr)
            throw std::invalid_argument("D3D12DescriptorHeapAdapter: null heap");
        if (dynamicCapacity == 0)
            throw std::invalid_argument("D3D12DescriptorHeapAdapter: zero dynamic capacity");

        const D3D12_DESCRIPTOR_HEAP_DESC hd = existingHeap->GetDesc();
        if (hd.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
            throw std::invalid_argument("D3D12DescriptorHeapAdapter: existing heap must be CBV_SRV_UAV");
        heapCapacity_ = (uint32_t)hd.NumDescriptors;
        shaderVisible_ = (hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
        if ((uint64_t)dynamicBase + (uint64_t)dynamicCapacity > (uint64_t)heapCapacity_)
            throw std::out_of_range("D3D12DescriptorHeapAdapter: dynamic region exceeds heap capacity");

        externalHeap_ = existingHeap;
        incrementSize_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        cpuBase_ = existingHeap->GetCPUDescriptorHandleForHeapStart();
        if (shaderVisible_)
            gpuBase_ = existingHeap->GetGPUDescriptorHandleForHeapStart();

        assert((uint64_t)dynamicBase_ + allocator_.Capacity() <= (uint64_t)heapCapacity_ &&
               "dynamic region exceeds physical heap capacity");
        ownerId_ = allocator_.OwnerId();
    }

    ~D3D12DescriptorHeapAdapter() = default;

    void SetGrowthHandler(std::function<void(ID3D12DescriptorHeap *)> handler) { onGrowth_ = std::move(handler); }
    void EnsureCapacity(uint32_t required, const GpuIdleToken &idle)
    {
        idle.Validate();
        EnsureCapacity(required);
    }
    void SetCapacityHandler(std::function<void(UINT)> handler) { onCapacity_ = std::move(handler); }
    void EnsureCapacity(uint32_t required)
    {
        if (required <= capacity_)
            return;
        auto description = Heap()->GetDesc();
        const uint32_t limit = shaderVisible_ ? D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1 : UINT_MAX;
        if (required > limit - dynamicBase_)
            throw std::runtime_error("Descriptor requirement exceeds the device heap limit");
        uint64_t next = (std::max<uint64_t>)(1, heapCapacity_);
        while (next < uint64_t(required) + dynamicBase_)
            next = (std::min<uint64_t>)(limit, next * 2);
        description.NumDescriptors = static_cast<UINT>(next);
        ComPtr<ID3D12Device> device;
        if (FAILED(Heap()->GetDevice(IID_PPV_ARGS(&device))))
            throw std::runtime_error("Cannot query descriptor heap device");
        ComPtr<ID3D12DescriptorHeap> expanded;
        if (FAILED(device->CreateDescriptorHeap(&description, IID_PPV_ARGS(&expanded))))
            throw std::runtime_error("Cannot grow descriptor heap");
        RelocateDescriptorHeap(device.Get(), Heap(), expanded.Get());
        allocator_.Grow(description.NumDescriptors - dynamicBase_);
        ownedHeap_ = std::move(expanded);
        externalHeap_ = nullptr;
        heapCapacity_ = description.NumDescriptors;
        capacity_ = heapCapacity_ - dynamicBase_;
        cpuBase_ = ownedHeap_->GetCPUDescriptorHandleForHeapStart();
        gpuBase_ =
            shaderVisible_ ? ownedHeap_->GetGPUDescriptorHandleForHeapStart() : D3D12_GPU_DESCRIPTOR_HANDLE{};
        if (onGrowth_)
            onGrowth_(ownedHeap_.Get());
    }

    // Keep the heap and its allocator identity bound together.
    D3D12DescriptorHeapAdapter(const D3D12DescriptorHeapAdapter &) = delete;
    D3D12DescriptorHeapAdapter &operator=(const D3D12DescriptorHeapAdapter &) = delete;
    D3D12DescriptorHeapAdapter(D3D12DescriptorHeapAdapter &&) = delete;
    D3D12DescriptorHeapAdapter &operator=(D3D12DescriptorHeapAdapter &&) = delete;

    // Heap relocation needs a completed fence. In-flight edits can only use free slots.
    DescriptorAllocationHandle TryAllocateWithoutGrowth(uint32_t count) { return allocator_.Allocate(count); }
    DescriptorAllocationHandle Allocate(uint32_t count)
    {
        auto result = allocator_.Allocate(count);
        if (!result.IsValid() && onCapacity_)
        {
            onCapacity_(count);
            result = allocator_.Allocate(count);
        }
        return result;
    }
    bool Retire(const DescriptorAllocationHandle &h, uint64_t lastUsedFence)
    {
        if (!allocator_.Retire(h, lastUsedFence))
            return false;
        pendingViews_.push_back({h, lastUsedFence});
        return true;
    }
    uint32_t Collect(uint64_t completedFence)
    {
        ComPtr<ID3D12Device> device;
        Heap()->GetDevice(IID_PPV_ARGS(&device));
        std::erase_if(pendingViews_,
                      [&](const auto &entry)
                      {
                          if (entry.second > completedFence)
                              return false;
                          ForgetDescriptors(device.Get(), Heap(), dynamicBase_ + entry.first.start,
                                            entry.first.count);
                          return true;
                      });
        return allocator_.Collect(completedFence);
    }
    bool IsAlive(const DescriptorAllocationHandle &h) const { return allocator_.IsAlive(h); }

    uint32_t Capacity() const { return capacity_; }
    uint32_t Used() const { return allocator_.Used(); }
    uint32_t Free() const { return allocator_.Free(); }
    uint32_t PeakUsed() const { return allocator_.PeakUsed(); }
    uint32_t AliveCount() const { return allocator_.AliveCount(); }
    uint32_t PendingRetireCount() const { return allocator_.PendingRetireCount(); }
    uint64_t OwnerId() const { return ownerId_; }
    UINT IncrementSize() const { return incrementSize_; }
    uint32_t DynamicBase() const { return dynamicBase_; }
    uint32_t HeapCapacity() const { return heapCapacity_; }
    bool ShaderVisible() const { return shaderVisible_; }
    ID3D12DescriptorHeap *Heap() const { return ownedHeap_.Get() ? ownedHeap_.Get() : externalHeap_; }

    // Reject stale or foreign handles before computing an address.
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(const DescriptorAllocationHandle &h) const
    {
        if (!allocator_.IsAlive(h))
            return {};
        return CpuSlot(dynamicBase_ + h.start);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(const DescriptorAllocationHandle &h) const
    {
        if (!shaderVisible_ || !allocator_.IsAlive(h))
            return {};
        return GpuSlot(dynamicBase_ + h.start);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE CpuAt(const DescriptorAllocationHandle &h, uint32_t offsetInTable) const
    {
        if (!allocator_.IsAlive(h) || offsetInTable >= h.count)
            return {};
        return CpuSlot(dynamicBase_ + h.start + offsetInTable);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuAt(const DescriptorAllocationHandle &h, uint32_t offsetInTable) const
    {
        if (!shaderVisible_ || !allocator_.IsAlive(h) || offsetInTable >= h.count)
            return {};
        return GpuSlot(dynamicBase_ + h.start + offsetInTable);
    }

    // Use absolute heap indices for static and fallback descriptors.
    D3D12_CPU_DESCRIPTOR_HANDLE CpuSlot(uint32_t slot) const
    {
        if (slot >= heapCapacity_)
            return {};
        return D3D12_CPU_DESCRIPTOR_HANDLE{cpuBase_.ptr + (SIZE_T)slot * incrementSize_};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuSlot(uint32_t slot) const
    {
        if (!shaderVisible_ || slot >= heapCapacity_)
            return {};
        return D3D12_GPU_DESCRIPTOR_HANDLE{gpuBase_.ptr + (UINT64)slot * incrementSize_};
    }

  private:
    uint64_t ownerId_ = 0;
    uint32_t capacity_ = 0;
    bool shaderVisible_ = true;
    uint32_t dynamicBase_ = 0; // Physical slot of the first dynamic descriptor.
    uint32_t heapCapacity_ = 0;
    UINT incrementSize_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase_ = {};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase_ = {};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> ownedHeap_; // Owned heap.
    ID3D12DescriptorHeap *externalHeap_ = nullptr;           // Borrowed heap.
    DescriptorSlotAllocator allocator_;
    std::function<void(ID3D12DescriptorHeap *)> onGrowth_;
    std::function<void(UINT)> onCapacity_;
    std::vector<std::pair<DescriptorAllocationHandle, uint64_t>> pendingViews_;
};
