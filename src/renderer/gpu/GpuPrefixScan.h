#pragma once
#include "../resources/GpuResources.h"
// Native D3D12 host integration for Thomas Smith's GPUPrefixSums DLB shader.
// Reference: https://github.com/b0nes164/GPUPrefixSums (MIT).
// Retain MIT copyright/license notices when distributing the referenced shaders.

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>
#include <d3d12.h>
#include <wrl.h>
#include "../resources/Device.h"

class GpuPrefixScan
{
  public:
    // Compile both entries from ChainedScanDecoupledLookback.hlsl as cs_6_0 or higher
    // and pass the resulting blobs to Setup. Allocate for the maximum in-flight count.
    void Setup(Device &dev, ID3DBlob *csInit, ID3DBlob *csExclusive, uint32_t maxCount)
    {
        if (!csInit || !csExclusive || !maxCount)
            throw std::runtime_error("GpuPrefixScan: invalid Setup arguments");

        m_maxCount = maxCount;
        // 256 threads * 3 uint4/thread = 3072 uint/partition.
        m_maxPartitions = DivideUp(Align4(maxCount), kPartitionSize);
        // This simple 1D implementation supports up to 65535 partitions.
        if (m_maxPartitions > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
            throw std::runtime_error("GpuPrefixScan: requires 2D dispatch for this size");

        m_bump =
            dev.CreateCommonBuffer(sizeof(uint32_t), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        m_reductions = dev.CreateCommonBuffer(uint64_t(m_maxPartitions) * sizeof(uint32_t), D3D12_HEAP_TYPE_DEFAULT,
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!m_bump || !m_reductions)
            throw std::runtime_error("GpuPrefixScan: scratch allocation failed");

        // One root signature for both entries. Init uses only u2/u3.
        D3D12_ROOT_PARAMETER params[5] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        // root indices 1..4 map directly to UAV registers u0..u3
        for (UINT root = 1; root <= 4; ++root)
        {
            params[root].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[root].Descriptor.ShaderRegister = root - 1;
            params[root].Descriptor.RegisterSpace = 0;
            params[root].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 5;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        Microsoft::WRL::ComPtr<ID3DBlob> rootBlob, errors;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errors);
        if (FAILED(hr))
            throw std::runtime_error("GpuPrefixScan: root signature serialization failed");
        hr = ::CreateRootSignature(NativeDevice(dev.device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&m_root));
        if (FAILED(hr))
            throw std::runtime_error("GpuPrefixScan: CreateRootSignature failed");

        auto createPso = [&](ID3DBlob *cs, Microsoft::WRL::ComPtr<ID3D12PipelineState> &pso)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
            desc.pRootSignature = m_root.Get();
            desc.CS.pShaderBytecode = cs->GetBufferPointer();
            desc.CS.BytecodeLength = cs->GetBufferSize();
            HRESULT result = NativeDevice(dev.device)->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
            if (FAILED(result))
                throw std::runtime_error("GpuPrefixScan: CreateComputePipelineState failed");
        };
        createPso(csInit, m_psoInit);
        createPso(csExclusive, m_psoExclusive);
    }

    // Both buffers must be DEFAULT-heap UAV-capable buffers in UAV state.
    // The shader loads/stores uint4, so both resources need room for Align4(count) scalars.
    // Only the first count outputs are consumed. Trailing input lanes cannot affect
    // an earlier exclusive prefix, even when scratch is shared between clouds.
    // The caller must ensure the input was produced earlier and synchronized.
    void RecordExclusive(ID3D12GraphicsCommandList *cmd, ID3D12Resource *input, ID3D12Resource *output,
                         uint32_t count) const
    {
        if (!count)
            return;
        if (!cmd || !input || !output || !m_root)
            throw std::runtime_error("GpuPrefixScan: missing resources");
        if (count > m_maxCount)
            throw std::runtime_error("GpuPrefixScan: count exceeds capacity");
        if (input == output)
            throw std::runtime_error("GpuPrefixScan: in-place scan is not supported");

        const uint32_t partitions = DivideUp(count, kPartitionSize);
        const uint32_t constants[4] = {Align4(count) / 4u, partitions, 0u, 0u};
        cmd->SetComputeRootSignature(m_root.Get());
        cmd->SetComputeRoot32BitConstants(0, 4, constants, 0);

        // Step 1: reset state and bump counter; 14 partitions -> 1 group.
        cmd->SetPipelineState(m_psoInit.Get());
        cmd->SetComputeRootUnorderedAccessView(3, m_bump->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(4, m_reductions->GetGPUVirtualAddress());
        cmd->Dispatch(DivideUp(partitions, 256u), 1, 1);
        UavBarrier(cmd); // initialization must finish before the DLB consumes states

        // Step 2: the single-pass scan itself.
        cmd->SetPipelineState(m_psoExclusive.Get());
        cmd->SetComputeRootUnorderedAccessView(1, input->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(2, output->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(3, m_bump->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(4, m_reductions->GetGPUVirtualAddress());
        cmd->Dispatch(partitions, 1, 1);
        UavBarrier(cmd); // before next UAV consumer or scratch reuse
    }

    // Retain the old scratch storage until previously recorded scans complete.
    // Capacity changes leave the root signature and pipelines intact.
    void EnsureCapacity(Device &dev, uint32_t requiredCount, uint64_t retireFenceValue)
    {
        if (requiredCount <= m_maxCount)
            return;

        const uint32_t aligned = Align4(requiredCount);
        const uint32_t partitions = DivideUp(aligned, kPartitionSize);
        if (partitions > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
            throw std::runtime_error("GpuPrefixScan: requires 2D dispatch for this size");

        ComPtr<ID3D12Resource> next = dev.CreateCommonBuffer(
            uint64_t(partitions) * sizeof(uint32_t), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!next)
            throw std::runtime_error("GpuPrefixScan: scratch reallocation failed");

        if (m_reductions)
            m_retired.push_back({m_reductions, retireFenceValue});

        m_reductions = next;
        m_maxCount = aligned;
        m_maxPartitions = partitions;
    }

    void ReleaseRetired(uint64_t completedFence)
    {
        for (auto it = m_retired.begin(); it != m_retired.end();)
        {
            if (completedFence >= it->fenceValue)
                it = m_retired.erase(it);
            else
                ++it;
        }
    }

    uint32_t MaxCount() const { return m_maxCount; }

  private:
    struct RetiredResource
    {
        ComPtr<ID3D12Resource> resource;
        uint64_t fenceValue = 0;
    };
    std::vector<RetiredResource> m_retired;

    static constexpr uint32_t kPartitionSize = 256u * 3u * 4u;
    static uint32_t Align4(uint32_t x)
    {
        if (x > UINT32_MAX - 3u)
            throw std::runtime_error("Prefix scan capacity exceeds uint32 alignment range");
        return (x + 3u) & ~3u;
    }
    static uint32_t DivideUp(uint32_t n, uint32_t d) { return (n + d - 1u) / d; }
    static void UavBarrier(ID3D12GraphicsCommandList *cmd)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        cmd->ResourceBarrier(1, &b);
    }

    uint32_t m_maxCount = 0;
    uint32_t m_maxPartitions = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_bump, m_reductions;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoInit, m_psoExclusive;
};
