#pragma once
// Before the last scene reference goes away, retire the geometry at its last GPU fence,
// then clear both the mesh's shared pointer and its owning VB/IB mirrors. Only a completed
// fence allows the queue to release resources still referenced by submitted work.

#include <d3d12.h>
#include <wrl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <utility>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include "../scene/Visibility.h"

using Microsoft::WRL::ComPtr;

// Proof for rewriting a persistent upload buffer or shader-visible descriptors.
// Issued only after all submissions that may reference them have completed.
class GpuIdleToken
{
  public:
    GpuIdleToken(ID3D12Fence *fence, UINT64 lastSubmitted) : fence_(fence), value_(lastSubmitted) { Validate(); }
    void Validate() const
    {
        if (!fence_ || fence_->GetCompletedValue() < value_)
            throw std::runtime_error("GPU-idle mutation attempted while submissions are in flight");
    }

  private:
    ID3D12Fence *fence_;
    UINT64 value_;
};

// Retire every cache variant of an allocation; erase invalidates dense mappings.
template <class Active, class Retired, class Predicate>
size_t RetireMatchingEntries(std::vector<Active> &active, std::vector<Retired> &retired, Predicate matches,
                             uint64_t fence)
{
    size_t count = 0;
    for (size_t i = 0; i < active.size();)
    {
        if (!matches(active[i]))
        {
            ++i;
            continue;
        }
        retired.push_back({std::move(active[i]), fence});
        active.erase(active.begin() + static_cast<ptrdiff_t>(i));
        ++count;
    }
    return count;
}

// GPU addresses alone cannot keep the immutable buffers alive.
struct GPUGeometry
{
    inline static std::atomic<uint64_t> nextIdentity{1};
    const uint64_t identity = nextIdentity.fetch_add(1, std::memory_order_relaxed);
    ComPtr<ID3D12Resource> vb;
    ComPtr<ID3D12Resource> ib;
    ComPtr<ID3D12Resource> alphaTriangles;
    ComPtr<ID3D12Resource> glassBoundaries;
    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    UINT vertexCount = 0;
    UINT indexCount = 0;
    MeshBounds bounds; // Immutable local-space bounds of the uploaded vertices.
    bool pairedGlassShell = false;
};

inline uint64_t GPUGeometryIndexStride(DXGI_FORMAT fmt)
{
    return (fmt == DXGI_FORMAT_R16_UINT) ? 2ull : 4ull;
}

// The caller must establish content identity. Matching counts only validate the layout.
inline bool ValidateGPUGeometry(const GPUGeometry &g, UINT vertexStride)
{
    if (!g.vb || !g.ib)
        return false;
    if (g.vertexCount == 0 || g.indexCount < 3)
        return false;
    if (g.vbv.BufferLocation == 0 || g.vbv.SizeInBytes == 0 || g.vbv.StrideInBytes == 0)
        return false;
    if (g.ibv.BufferLocation == 0 || g.ibv.SizeInBytes == 0)
        return false;
    if (g.ibv.Format != DXGI_FORMAT_R32_UINT && g.ibv.Format != DXGI_FORMAT_R16_UINT)
        return false;
    if (g.vbv.StrideInBytes != vertexStride)
        return false;
    if ((uint64_t)g.vbv.SizeInBytes < (uint64_t)g.vertexCount * vertexStride)
        return false;
    if ((uint64_t)g.ibv.SizeInBytes < (uint64_t)g.indexCount * GPUGeometryIndexStride(g.ibv.Format))
        return false;
    return true;
}
inline bool ValidateGPUGeometryForReuse(const GPUGeometry &g, UINT vertexStride, UINT vertexCount, UINT indexCount)
{
    if (!ValidateGPUGeometry(g, vertexStride))
        return false;
    if (g.vertexCount != vertexCount)
        return false;
    if (g.indexCount != indexCount)
        return false;
    return true;
}

struct GpuDeferredReleaseQueue
{
    struct Entry
    {
        std::shared_ptr<const GPUGeometry> geometry;
        uint64_t lastUsedFence = 0;
        std::string tag;
    };

    std::vector<Entry> entries;
    uint64_t totalRetired = 0;
    uint64_t totalReleased = 0;

    // Enqueue before dropping the last scene reference.
    bool Retire(std::shared_ptr<const GPUGeometry> geometry, uint64_t lastUsedFence, const char *tag = nullptr)
    {
        if (!geometry)
            return false;
        entries.push_back(Entry{std::move(geometry), lastUsedFence, tag ? tag : ""});
        ++totalRetired;
        return true;
    }

    // Collect completed entries without waiting for the GPU.
    size_t Collect(uint64_t completedFence)
    {
        const size_t before = entries.size();
        std::erase_if(entries, [&](const Entry &e) { return e.lastUsedFence <= completedFence; });
        const size_t released = before - entries.size();
        totalReleased += (uint64_t)released;
        return released;
    }

    // Wait for the renderer's exit fence before clearing.
    size_t FlushAll()
    {
        const size_t n = entries.size();
        entries.clear();
        totalReleased += (uint64_t)n;
        return n;
    }

    size_t PendingCount() const { return entries.size(); }
    bool Empty() const { return entries.empty(); }

    void PrintStats(const char *tag) const
    {
        printf("[GeometryRetire] %s deferred-geometry: retired=%llu released=%llu pending=%zu\n", tag ? tag : "",
               (unsigned long long)totalRetired, (unsigned long long)totalReleased, entries.size());
        fflush(stdout);
    }
};
