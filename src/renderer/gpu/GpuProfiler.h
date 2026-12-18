#pragma once
#include "../resources/GpuResources.h"
// Each frame slot owns its queries and readback range. Poll the previous submission
// on reuse so profiling never adds a CPU wait. Sections are nested inside passes.
#include <cstdint>
#include <cstdio>
#include <d3d12.h>
#include <wrl.h>

using Microsoft::WRL::ComPtr;

// Query indices and display order share this enum. Keep Count last.
enum class GpuSection
{
    GaussianPreprocess = 0,
    GaussianDLB,
    GaussianGenerateKeys, // PrepareSortFrame and indirect GenerateKeys.
    GaussianOneSweep,     // OneSweep radix sort.
    GaussianTileRanges,   // ClearTileRanges and FindTileRanges.
    GaussianSplatter,
    PointShadow,
    SpotShadow,
    DirectionalRayShadow,
    RectAreaShadow,
    RectProposalBuild,
    InitialReservoir,
    TemporalReprojection,
    TemporalResampling,
    TemporalCorrection,
    TemporalShading,
    SpatialResampling,
    SpatialCorrection,
    GiInitial,
    GiTemporal,
    GiSpatial,
    GiFused,
    GiFinal,
    GiSnapshot,
    NrdSignals,
    NrdPrepare,
    NrdDiffuse,
    NrdSpecular,
    NrdRemodulate,
    NrdDirectPrepare,
    NrdDirectDiffuse,
    NrdDirectSpecular,
    NrdDirectRemodulate,
    NrdIndirectCombined,
    NrdDirectCombined,
    SharcTrain,
    SharcResolve,
    CachedTrace,
    GlassTransport,
    CachedTraceProbe,
    VrrtGradient,
    VrrtBudget,
    VrrtIntegration,
    VrrtReconstruction,
    TemporalAA,
    MirrorFilter0,
    MirrorFilter1,
    MirrorFilter2,
    MirrorFilter3,
    MirrorFilter4,
    MappingTotal,
    MappingPublish,
    MappingArgs,
    MappingTrace,
    MappingResolve,
    MappingDirect,
    MappingOrder,
    MappingInner,
    SharcClear,
    VrrtSppDisplay,
    Count
};

class GpuProfiler
{
  public:
    static constexpr UINT kMaxPasses = 20;
    static constexpr UINT kMaxSections = UINT(GpuSection::Count);
    static_assert(UINT(GpuSection::Count) == kMaxSections);
    static_assert(kMaxSections <= 64 && kMaxPasses <= 32, "Profiler active mask capacity");
    // Frame start, two timestamps per pass and section, then frame end.
    static constexpr UINT kQueriesPerFrame = 2 + kMaxPasses * 2 + kMaxSections * 2;
    static constexpr UINT kFrames = 2;
    static constexpr UINT kPassQueryBase = 1;
    static constexpr UINT kSectionQueryBase = 1 + 2 * kMaxPasses;
    static constexpr UINT kFrameEndQuery = kSectionQueryBase + 2 * kMaxSections;

    GpuProfiler() = default;
    ~GpuProfiler() { Reset(); }
    GpuProfiler(const GpuProfiler &) = delete;
    GpuProfiler &operator=(const GpuProfiler &) = delete;

    // The renderer owns the device, queue and fence.
    void Setup(ID3D12Device *dev, ID3D12CommandQueue *queue, ID3D12Fence *fence)
    {
        Reset();
        if (!dev || !queue || !fence)
            return;

        m_freq = 0;
        if (FAILED(queue->GetTimestampFrequency(&m_freq)) || m_freq == 0)
        {
            printf("[GPU] GetTimestampFrequency failed -> GPU profiling disabled\n");
            fflush(stdout);
            return;
        }
        m_fence = fence;

        D3D12_QUERY_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        heapDesc.Count = kQueriesPerFrame * kFrames;
        heapDesc.NodeMask = 0;
        if (FAILED(dev->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_heap))))
        {
            printf("[GPU] CreateQueryHeap(timestamp) failed -> GPU profiling disabled\n");
            fflush(stdout);
            Reset();
            return;
        }

        D3D12_HEAP_PROPERTIES heapProps = {};
        heapProps.Type = D3D12_HEAP_TYPE_READBACK;
        heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        heapProps.CreationNodeMask = 0;
        heapProps.VisibleNodeMask = 0;

        D3D12_RESOURCE_DESC resDesc = {};
        resDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        resDesc.Width = sizeof(uint64_t) * (UINT64)kQueriesPerFrame * (UINT64)kFrames;
        resDesc.Height = 1;
        resDesc.DepthOrArraySize = 1;
        resDesc.MipLevels = 1;
        resDesc.Format = DXGI_FORMAT_UNKNOWN;
        resDesc.SampleDesc = {1, 0};
        resDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        resDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        // ResolveQueryData writes to COPY_DEST throughout the buffer lifetime.
        if (FAILED(CreateGpuResource(NativeDevice(dev), &heapProps, D3D12_HEAP_FLAG_NONE, &resDesc,
                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_readback))))
        {
            printf("[GPU] CreateCommittedResource(readback) failed -> GPU profiling disabled\n");
            fflush(stdout);
            Reset();
            return;
        }

        // Persistent mapping is safe because the CPU reads only completed slots.
        if (FAILED(m_readback->Map(0, nullptr, &m_mapped)))
        {
            printf("[GPU] Map(readback) failed -> GPU profiling disabled\n");
            fflush(stdout);
            m_mapped = nullptr;
            Reset();
            return;
        }

        printf("[GPU] timestamp profiling enabled (freq=%.0f Hz, %u queries/frame x %u frames)\n", (double)m_freq,
               (unsigned)kQueriesPerFrame, (unsigned)kFrames);
        fflush(stdout);
        m_valid = true;
    }

    // Poll the previous result after resetting the list and before recording this frame.
    void BeginFrame(ID3D12GraphicsCommandList *cl, UINT frameIndex)
    {
        if (!m_valid || !cl)
            return;
        frameIndex %= kFrames;
        m_frameIndex = frameIndex;
        m_activeMask = 0;
        m_activeSectionMask = 0;

        const Slot &slot = m_slots[frameIndex];
        if (slot.submitted && m_fence && m_fence->GetCompletedValue() >= slot.fenceValue)
            ReadSlot(frameIndex, slot);

        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, FrameBase(frameIndex));
    }

    void BeginPass(ID3D12GraphicsCommandList *cl, UINT passIndex)
    {
        if (!m_valid || !cl || passIndex >= kMaxPasses)
            return;
        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                     FrameBase(m_frameIndex) + kPassQueryBase + 2 * passIndex);
    }

    void EndPass(ID3D12GraphicsCommandList *cl, UINT passIndex)
    {
        if (!m_valid || !cl || passIndex >= kMaxPasses)
            return;
        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                     FrameBase(m_frameIndex) + kPassQueryBase + 2 * passIndex + 1);
        m_activeMask |= (1u << passIndex);
    }

    // Unpaired sections must stay inactive so old timestamps cannot leak into results.
    void BeginSection(ID3D12GraphicsCommandList *cl, GpuSection s)
    {
        if (!m_valid || !cl || !IsSectionValid(s))
            return;
        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                     FrameBase(m_frameIndex) + kSectionQueryBase + 2 * (UINT)s);
    }

    void EndSection(ID3D12GraphicsCommandList *cl, GpuSection s)
    {
        if (!m_valid || !cl || !IsSectionValid(s))
            return;
        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                     FrameBase(m_frameIndex) + kSectionQueryBase + 2 * (UINT)s + 1);
        m_activeSectionMask |= (uint64_t(1) << (UINT)s);
    }

    // Resolve before closing this command list and use the fence value it will signal.
    void EndFrameAndResolve(ID3D12GraphicsCommandList *cl, UINT frameIndex, uint64_t fenceValue)
    {
        if (!m_valid || !cl)
            return;
        frameIndex %= kFrames;
        const UINT base = FrameBase(frameIndex);

        cl->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + kFrameEndQuery);

        // Resolving an unwritten query is invalid. Skip any reserved slots unused this frame.
        auto resolve = [&](UINT offset, UINT count)
        {
            const UINT index = base + offset;
            cl->ResolveQueryData(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, count, m_readback.Get(),
                                 (UINT64)index * sizeof(uint64_t));
        };
        resolve(0, 1);
        for (UINT i = 0; i < kMaxPasses; ++i)
            if (m_activeMask & (1u << i))
                resolve(kPassQueryBase + i * 2, 2);
        for (UINT i = 0; i < kMaxSections; ++i)
            if (m_activeSectionMask & (uint64_t(1) << i))
                resolve(kSectionQueryBase + i * 2, 2);
        resolve(kFrameEndQuery, 1);

        Slot &slot = m_slots[frameIndex];
        slot.fenceValue = fenceValue;
        slot.activeMask = m_activeMask;
        slot.activeSectionMask = m_activeSectionMask;
        slot.submitted = true;
    }

    bool HasResults() const { return m_hasResults; }
    UINT64 ResultFence() const { return m_resultFence; }
    // Interval between measured GPU scopes; includes query resolves and any queue bubble.
    float BetweenFramesMs() const { return m_betweenFramesMs; }
    bool IsValid() const { return m_valid; }

    float FrameMs() const { return m_frameMs; }
    float PassMs(UINT passIndex) const { return passIndex < kMaxPasses ? m_passMs[passIndex] : 0.f; }

    float PassTotalMs() const
    {
        float sum = 0.f;
        for (UINT i = 0; i < kMaxPasses; ++i)
            sum += m_passMs[i];
        return sum;
    }

    float SectionMs(GpuSection s) const { return IsSectionValid(s) ? m_sectionMs[(UINT)s] : 0.f; }

    float SectionSumMs() const
    {
        float sum = 0.f;
        for (UINT i = 0; i < (UINT)GpuSection::Count; ++i)
            sum += m_sectionMs[i];
        return sum;
    }

  private:
    struct Slot
    {
        uint64_t fenceValue = 0; // Last submission using this slot.
        uint32_t activeMask = 0;
        uint64_t activeSectionMask = 0;
        bool submitted = false;
    };

    static bool IsSectionValid(GpuSection s)
    {
        const UINT idx = (UINT)s;
        return idx < (UINT)GpuSection::Count && idx < kMaxSections;
    }

    static constexpr UINT FrameBase(UINT frameIndex) { return frameIndex * kQueriesPerFrame; }

    void Reset()
    {
        if (m_readback && m_mapped)
        {
            m_readback->Unmap(0, nullptr);
            m_mapped = nullptr;
        }
        m_readback.Reset();
        m_heap.Reset();
        m_fence = nullptr;
        m_freq = 0;
        m_frameIndex = 0;
        m_activeMask = 0;
        m_activeSectionMask = 0;
        m_frameMs = 0.f;
        m_hasResults = false;
        m_resultFence = 0;
        m_lastEndTick = 0;
        m_betweenFramesMs = 0;
        m_valid = false;
        for (UINT i = 0; i < kMaxPasses; ++i)
            m_passMs[i] = 0.f;
        for (UINT i = 0; i < kMaxSections; ++i)
            m_sectionMs[i] = 0.f;
        for (UINT i = 0; i < kFrames; ++i)
            m_slots[i] = Slot{};
    }

    // The caller has already checked this slot's fence.
    void ReadSlot(UINT frameIndex, const Slot &slot)
    {
        const uint64_t *data = (const uint64_t *)m_mapped + (size_t)frameIndex * (size_t)kQueriesPerFrame;
        const uint64_t tStart = data[0];
        const uint64_t tEnd = data[kFrameEndQuery];
        if (tEnd <= tStart)
            return; // Retain the last valid measurement.

        const double toMs = 1000.0 / (double)m_freq;

        const auto intervalMs = [&](UINT beginIdx, UINT endIdx) -> float
        {
            const uint64_t t0 = data[beginIdx];
            const uint64_t t1 = data[endIdx];
            return (t1 >= t0) ? (float)((double)(t1 - t0) * toMs) : 0.f;
        };

        m_frameMs = (float)((double)(tEnd - tStart) * toMs);
        m_betweenFramesMs =
            m_lastEndTick && tStart >= m_lastEndTick ? float(double(tStart - m_lastEndTick) * toMs) : 0.f;
        m_lastEndTick = tEnd;
        for (UINT i = 0; i < kMaxPasses; ++i)
        {
            if ((slot.activeMask & (1u << i)) == 0)
            {
                m_passMs[i] = 0.f; // Disabled passes leave stale timestamps in the slot.
                continue;
            }
            m_passMs[i] = intervalMs(kPassQueryBase + 2 * i, kPassQueryBase + 2 * i + 1);
        }
        for (UINT i = 0; i < kMaxSections; ++i)
        {
            if ((slot.activeSectionMask & (uint64_t(1) << i)) == 0)
            {
                m_sectionMs[i] = 0.f;
                continue;
            }
            m_sectionMs[i] = intervalMs(kSectionQueryBase + 2 * i, kSectionQueryBase + 2 * i + 1);
        }
        m_hasResults = true;
        m_resultFence = slot.fenceValue;
    }

    ComPtr<ID3D12QueryHeap> m_heap;
    ComPtr<ID3D12Resource> m_readback;
    ID3D12Fence *m_fence = nullptr; // Borrowed from the renderer.
    void *m_mapped = nullptr;
    UINT64 m_freq = 0; // Ticks per second.
    UINT m_frameIndex = 0;
    uint32_t m_activeMask = 0;
    uint64_t m_activeSectionMask = 0;
    Slot m_slots[kFrames] = {};
    float m_frameMs = 0.f;
    float m_passMs[kMaxPasses] = {};
    float m_sectionMs[kMaxSections] = {};
    bool m_hasResults = false;
    UINT64 m_resultFence = 0;
    UINT64 m_lastEndTick = 0;
    float m_betweenFramesMs = 0;
    bool m_valid = false;
};
