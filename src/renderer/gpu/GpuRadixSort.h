#pragma once
#include "../resources/GpuResources.h"
// OneSweep LSD radix sort adapted from GPUSorting/GPUSortingD3D12.
// The caller owns key/value buffers. This pass owns histogram and index scratch.
// Prepare separate block counts for GlobalHistogram and DigitBinningPass.
// They cover 32,768 and 3,840 keys per block respectively.

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>
#include <vector>
#include <d3d12.h>
#include <wrl.h>
#include "../resources/Device.h"

class GpuRadixSort
{
  public:
    static constexpr uint32_t kThreads = 256;
    static constexpr uint32_t kKeysPerThread = 15;
    static constexpr uint32_t kPartitionSize = 3840; // = 256 * 15
    static constexpr uint32_t kRadix = 256;
    static constexpr uint32_t kPassCount = 4;

    void Setup(Device &device, uint32_t keyCapacity, ID3DBlob *csInit, ID3DBlob *csGlobalHist, ID3DBlob *csScan,
               ID3DBlob *csDigitBinning, ID3DBlob *csPrepareArgs)
    {
        if (!csInit || !csGlobalHist || !csScan || !csDigitBinning || !csPrepareArgs)
        {
            printf("GpuRadixSort::Setup: 缺 CS blob，跳过（⑤ 不启用）\n");
            return;
        }

        m_dev = &device;
        m_capacity = keyCapacity;
        m_partitions = PartitionsFor(keyCapacity);
        if (!AllocateScratch(m_partitions))
        {
            printf("GpuRadixSort::Setup: scratch 分配失败\n");
            m_dev = nullptr;
            return;
        }

        D3D12_ROOT_PARAMETER params[8] = {};

        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        for (UINT i = 1; i < 8; ++i)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[i].Descriptor.ShaderRegister = i - 1; // u0..u6
            params[i].Descriptor.RegisterSpace = 0;
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 8;
        rootDesc.pParameters = params;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errBlob);
        if (FAILED(hr))
        {
            printf("GpuRadixSort::Setup: 根签名序列化失败 (0x%08lX)\n%s\n", (unsigned long)hr,
                   errBlob ? (const char *)errBlob->GetBufferPointer() : "");
            return;
        }
        hr = ::CreateRootSignature(NativeDevice(device.device), 0, rootBlob->GetBufferPointer(),
                                   rootBlob->GetBufferSize(), IID_PPV_ARGS(&m_root));
        if (FAILED(hr))
        {
            printf("GpuRadixSort::Setup: CreateRootSignature 失败 (0x%08lX)\n", (unsigned long)hr);
            m_root.Reset();
            return;
        }

        auto makePso = [&](ID3DBlob *blob, ComPtr<ID3D12PipelineState> &pso, const char *what)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = m_root.Get();
            d.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
            d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
            HRESULT r = NativeDevice(device.device)->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
            if (FAILED(r))
            {
                printf("GpuRadixSort::Setup: %s PSO 失败 (0x%08lX)——shader 与根签名不匹配\n", what,
                       (unsigned long)r);
                pso.Reset();
            }
        };
        makePso(csInit, m_psoInit, "InitSweep");
        makePso(csGlobalHist, m_psoGlobalHist, "GlobalHistogram");
        makePso(csScan, m_psoScan, "Scan");
        makePso(csDigitBinning, m_psoDigitBinning, "DigitBinningPass");
        makePso(csPrepareArgs, m_psoPrepareArgs, "PrepareOneSweepArgs");

        // Six indirect commands of 28 bytes each.
        m_indirectCommands = MakeUavBuffer(device, 6ull * 28ull, 1);
        if (!m_indirectCommands)
        {
            printf("GpuRadixSort::Setup: 间接参数缓冲分配失败\n");
            return;
        }

        // Four root constants followed by D3D12_DISPATCH_ARGUMENTS.
        D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};

        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[0].Constant.RootParameterIndex = 0;
        args[0].Constant.DestOffsetIn32BitValues = 0;
        args[0].Constant.Num32BitValuesToSet = 4;

        args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

        D3D12_COMMAND_SIGNATURE_DESC sigDesc = {};
        sigDesc.ByteStride = 28;
        sigDesc.NumArgumentDescs = 2;
        sigDesc.pArgumentDescs = args;

        // Commands that write root constants must name the matching root signature.
        HRESULT hsig =
            device.device->CreateCommandSignature(&sigDesc, m_root.Get(), IID_PPV_ARGS(&m_sortSignature));
        if (FAILED(hsig))
        {
            printf("GpuRadixSort::Setup: CreateCommandSignature 失败 (0x%08lX)\n", (unsigned long)hsig);
            m_sortSignature.Reset();
            return;
        }

        printf("GpuRadixSort::Setup: OK（capacity=%u, partitions=%u, passHist=%llu uint, "
               "PSO init/globalHist/scan/digitBinning=%d%d%d%d）\n",
               m_capacity, m_partitions, (unsigned long long)(m_partitions * 1024ull), m_psoInit ? 1 : 0,
               m_psoGlobalHist ? 1 : 0, m_psoScan ? 1 : 0, m_psoDigitBinning ? 1 : 0);
    }

    // Clear the histogram and counters for every sort. InitSweep assumes 256 groups.
    void RecordInit(ID3D12GraphicsCommandList *cmd)
    {
        if (!m_root || !m_psoInit || !m_globalHist || !m_passHist || !m_index)
            return;

        cmd->SetComputeRootSignature(m_root.Get());
        cmd->SetPipelineState(m_psoInit.Get());

        const uint32_t cb[4] = {
            0,
            0,            // e_radixShift
            m_partitions, // e_threadBlocks
            0             // e_isPartial
        };
        cmd->SetComputeRoot32BitConstants(0, 4, cb, 0);

        // u4 / u5 / u6
        cmd->SetComputeRootUnorderedAccessView(5, m_globalHist->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(6, m_passHist->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(7, m_index->GetGPUVirtualAddress());

        cmd->Dispatch(256, 1, 1);

        UavBarrierAll(cmd);

        if (!m_initLogged)
        {
            m_initLogged = true;
            printf("GpuRadixSort::RecordInit: Dispatch(256,1,1)，partitions=%u（GlobalHist=%u uint, "
                   "PassHist=%llu uint, Index=4 uint）\n",
                   m_partitions, 1024u, (unsigned long long)(m_partitions * 1024ull));
        }
    }

    // GenerateKeys must complete its UAV barrier before recording the sort.
    void RecordSort(ID3D12GraphicsCommandList *cmd, ID3D12Resource *keys, ID3D12Resource *values,
                    ID3D12Resource *nextKeys, ID3D12Resource *nextValues, ID3D12Resource *sortMeta)
    {
        if (!Ready() || !m_sortSignature || !m_indirectCommands || !m_psoPrepareArgs)
        {
            if (!m_guardLogged)
            {
                m_guardLogged = true;
                printf("GpuRadixSort::RecordSort: **跳过**（root=%d psoInit=%d psoGlobal=%d psoScan=%d "
                       "psoBin=%d psoPrep=%d sig=%d indirect=%d）\n",
                       m_root ? 1 : 0, m_psoInit ? 1 : 0, m_psoGlobalHist ? 1 : 0, m_psoScan ? 1 : 0,
                       m_psoDigitBinning ? 1 : 0, m_psoPrepareArgs ? 1 : 0, m_sortSignature ? 1 : 0,
                       m_indirectCommands ? 1 : 0);
            }
            return;
        }

        cmd->SetComputeRootSignature(m_root.Get());
        cmd->SetPipelineState(m_psoPrepareArgs.Get());
        const uint32_t prepCb[4] = {m_capacity, 0, 0, 0}; // b0 = keyCapacity
        cmd->SetComputeRoot32BitConstants(0, 4, prepCb, 0);
        cmd->SetComputeRootUnorderedAccessView(1, sortMeta->GetGPUVirtualAddress());           // u0
        cmd->SetComputeRootUnorderedAccessView(2, m_indirectCommands->GetGPUVirtualAddress()); // u1
        cmd->Dispatch(1, 1, 1);
        UavBarrierAll(cmd);

        Transition(cmd, m_indirectCommands.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

        RecordInit(cmd);

        // Command 0 reads the original keys.
        cmd->SetPipelineState(m_psoGlobalHist.Get());
        cmd->SetComputeRootUnorderedAccessView(1, keys->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(2, keys->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(3, keys->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(4, keys->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(5, m_globalHist->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(6, m_passHist->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(7, m_index->GetGPUVirtualAddress());
        cmd->ExecuteIndirect(m_sortSignature.Get(), 1, m_indirectCommands.Get(), 0ull, nullptr, 0);
        UavBarrierAll(cmd);

        // Command 1 scans the pass histogram.
        cmd->SetPipelineState(m_psoScan.Get());
        cmd->ExecuteIndirect(m_sortSignature.Get(), 1, m_indirectCommands.Get(), 1ull * 28ull, nullptr, 0);
        UavBarrierAll(cmd);

        // Four digit passes return sorted pairs to the original buffers.
        for (UINT pass = 0; pass < kPassCount; ++pass)
        {
            const bool forward = (pass % 2 == 0);

            ID3D12Resource *inKeys = forward ? keys : nextKeys;
            ID3D12Resource *outKeys = forward ? nextKeys : keys;
            ID3D12Resource *inVals = forward ? values : nextValues;
            ID3D12Resource *outVals = forward ? nextValues : values;

            cmd->SetPipelineState(m_psoDigitBinning.Get());
            cmd->SetComputeRootUnorderedAccessView(1, inKeys->GetGPUVirtualAddress());
            cmd->SetComputeRootUnorderedAccessView(2, outKeys->GetGPUVirtualAddress());
            cmd->SetComputeRootUnorderedAccessView(3, inVals->GetGPUVirtualAddress());
            cmd->SetComputeRootUnorderedAccessView(4, outVals->GetGPUVirtualAddress());
            // Reuse the histogram and index bindings from GlobalHistogram.

            cmd->ExecuteIndirect(m_sortSignature.Get(), 1, m_indirectCommands.Get(), UINT64(2 + pass) * 28ull,
                                 nullptr, 0);
            UavBarrierAll(cmd);
        }

        Transition(cmd, m_indirectCommands.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (!m_sortLogged)
        {
            m_sortLogged = true;
            printf("GpuRadixSort::RecordSort: 已录制 PrepareArgs + Init + GlobalHist + Scan + 4×Binning"
                   "（partitions=%u）\n",
                   m_partitions);
        }
    }

    // Allocate all replacements before retiring any scratch buffers.
    // A failed allocation leaves the previous capacity usable.
    void EnsureCapacity(Device &device, uint32_t requiredCapacity, uint64_t retireFenceValue)
    {
        if (requiredCapacity <= m_capacity)
            return;

        const uint32_t newPartitions = PartitionsFor(requiredCapacity);

        auto newGlobal = MakeUavBuffer(device, 1024ull, 4);
        auto newPass = MakeUavBuffer(device, (uint64_t)newPartitions * 1024ull, 4);
        auto newIndex = MakeUavBuffer(device, 4ull, 4);
        if (!newGlobal || !newPass || !newIndex)
            throw std::runtime_error("OneSweep scratch allocation failed");

        // Retire scratch against the last fence that can reference it.
        if (m_globalHist)
            m_retired.push_back({m_globalHist, retireFenceValue});
        if (m_passHist)
            m_retired.push_back({m_passHist, retireFenceValue});
        if (m_index)
            m_retired.push_back({m_index, retireFenceValue});

        m_globalHist = std::move(newGlobal);
        m_passHist = std::move(newPass);
        m_index = std::move(newIndex);
        m_capacity = requiredCapacity;
        m_partitions = newPartitions;

        printf("GpuRadixSort: 容量 → %u（partitions=%u, passHist=%llu uint）\n", m_capacity, m_partitions,
               (unsigned long long)(m_partitions * 1024ull));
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

    uint32_t Partitions() const { return m_partitions; }
    uint32_t Capacity() const { return m_capacity; }

    bool Ready() const
    {
        return m_root && m_psoInit && m_psoGlobalHist && m_psoScan && m_psoDigitBinning && m_globalHist &&
               m_passHist && m_index;
    }

  private:
    struct RetiredResource
    {
        ComPtr<ID3D12Resource> resource;
        uint64_t fenceValue = 0;
    };

    static uint32_t PartitionsFor(uint32_t capacity)
    {
        const uint64_t p = ((uint64_t)capacity + kPartitionSize - 1) / kPartitionSize;
        return (uint32_t)(p ? p : 1);
    }

    static ComPtr<ID3D12Resource> MakeUavBuffer(Device &device, uint64_t elements, UINT stride)
    {
        return device.CreateCommonBuffer(elements * stride, D3D12_HEAP_TYPE_DEFAULT,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }

    bool AllocateScratch(uint32_t partitions)
    {
        Device &device = *m_dev;
        m_globalHist = MakeUavBuffer(device, 1024ull, 4);                      // 4 × 256
        m_passHist = MakeUavBuffer(device, (uint64_t)partitions * 1024ull, 4); // 4 × 256 × partitions
        m_index = MakeUavBuffer(device, 4ull, 4);
        return m_globalHist && m_passHist && m_index;
    }

    static void UavBarrierAll(ID3D12GraphicsCommandList *cmd)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        cmd->ResourceBarrier(1, &b);
    }

    // Buffer transitions always use subresource zero.
    static void Transition(ID3D12GraphicsCommandList *cmd, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
                           D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        cmd->ResourceBarrier(1, &b);
    }

    Device *m_dev = nullptr;
    uint32_t m_capacity = 0;
    uint32_t m_partitions = 0;
    bool m_initLogged = false;
    bool m_sortLogged = false;

    ComPtr<ID3D12Resource> m_globalHist, m_passHist, m_index;
    bool m_guardLogged = false;
    ComPtr<ID3D12Resource> m_indirectCommands;
    ComPtr<ID3D12RootSignature> m_root;
    ComPtr<ID3D12CommandSignature> m_sortSignature;
    ComPtr<ID3D12PipelineState> m_psoInit, m_psoGlobalHist, m_psoScan, m_psoDigitBinning, m_psoPrepareArgs;
    std::vector<RetiredResource> m_retired;
};
