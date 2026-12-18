#pragma once

#include "../pipeline/RenderContext.h"
#include "../RenderOptions.h"
#include <filesystem>
#include <fstream>

// A bounded research capture. GPU copies are recorded in the frame that produced
// the data, then written after the existing end-of-run wait.
class VrrtSppFrame
{
  public:
    bool audit = false;
    void ConfidenceInputs(std::span<const std::byte> constants)
    {
        confidenceConstants_.assign(constants.begin(), constants.end());
    }

    void Texture(RenderContext &ctx, const char *name, const GpuTexture &texture)
    {
        if (!texture.Valid())
            return;
        auto desc = texture->res->GetDesc();
        if (crop.right > desc.Width || crop.bottom > desc.Height || crop.left >= crop.right ||
            crop.top >= crop.bottom)
            return;
        auto &entry = copies_[name];
        desc.Width = crop.right - crop.left;
        desc.Height = crop.bottom - crop.top;
        UINT64 bytes;
        ctx.Gpu().device->GetCopyableFootprints(&desc, 0, 1, 0, &entry.layout, nullptr, &entry.rowBytes, &bytes);
        entry.buffer =
            ctx.Gpu().CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = texture->res.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = entry.buffer.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = entry.layout;
        // Copy can widen a read state. Restore the exact state expected by native consumers.
        auto &tracking = ctx.Gpu().tracking;
        const auto before = tracking.State(from.pResource);
        ctx.Commands().CopyTextureRegion(&to, 0, 0, 0, &from, &crop);
        const auto copied = tracking.State(from.pResource);
        if (copied != before)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {from.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copied, before};
            ctx.Commands().ResourceBarrier(1, &barrier);
        }
    }

    void Counters(RenderContext &ctx, const GpuBuffer &source)
    {
        const UINT64 bytes = source.Native()->GetDesc().Width;
        auto &entry = copies_["counters"];
        entry.buffer =
            ctx.Gpu().CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        entry.rowBytes = bytes;
        ctx.Commands().CopyBufferRegion(entry.buffer.Get(), 0, source.Native(), 0, bytes);
    }

    void Write(const std::filesystem::path &directory) const
    {
        if (copies_.empty())
            throw std::runtime_error("Missing VRRT SPP frame");
        std::filesystem::create_directories(directory);
        for (const auto &[name, entry] : copies_)
        {
            std::ofstream file(directory / (name + ".bin"), std::ios::binary);
            file.exceptions(std::ios::failbit | std::ios::badbit);
            void *data = nullptr;
            const auto &f = entry.layout.Footprint;
            const size_t extent = size_t(entry.buffer->GetDesc().Width);
            const D3D12_RANGE read{0, extent};
            CHECK_HR(entry.buffer->Map(0, &read, &data));
            struct Unmap
            {
                ID3D12Resource *buffer;
                ~Unmap()
                {
                    const D3D12_RANGE empty{};
                    buffer->Unmap(0, &empty);
                }
            } unmap{entry.buffer.Get()};
            const auto *base = static_cast<const char *>(data) + entry.layout.Offset;
            if (f.Width)
            {
                const uint32_t header[]{f.Width, f.Height, uint32_t(f.Format), uint32_t(entry.rowBytes / f.Width)};
                file.write(reinterpret_cast<const char *>(header), sizeof(header));
                for (UINT y = 0; y < f.Height; ++y)
                    file.write(base + size_t(y) * f.RowPitch, entry.rowBytes);
            }
            else
                file.write(base, entry.rowBytes);
        }
        std::ofstream status(directory / "configuration.csv");
        status.exceptions(std::ios::failbit | std::ios::badbit);
        status << "frame,budget,target,max,mode,capacity,rings,reset,comparable,receiverMode,panel_z,previous_"
                  "panel_z,gradient_requested,gradient_active,confidence_history_mode,blur_steps,raw_channel,"
                  "sampling_channel,depth_channel\n";
        status << frame << ',' << budget << ',' << target << ',' << maximum << ',' << mode << ',' << capacity << ','
               << rings << ',' << reset << ',' << comparable << ',' << receiverMode << ',' << panelZ << ','
               << previousPanelZ << ',' << gradientRequested << ',' << gradientActive << ','
               << confidenceHistoryMode << ',' << blurSteps << ',' << rawChannel << ',' << samplingChannel << ','
               << depthChannel << '\n';
        if (!confidenceConstants_.empty())
        {
            std::ofstream constants(directory / "confidence-cb.bin", std::ios::binary);
            constants.exceptions(std::ios::failbit | std::ios::badbit);
            constants.write(reinterpret_cast<const char *>(confidenceConstants_.data()),
                            confidenceConstants_.size());
        }
        const XMFLOAT4X4 camera[]{viewProjection, previousViewProjection, inverseViewProjection};
        std::ofstream matrix(directory / "camera.bin", std::ios::binary);
        matrix.exceptions(std::ios::failbit | std::ios::badbit);
        matrix.write(reinterpret_cast<const char *>(camera), sizeof(camera));
    }

    unsigned frame{}, budget{}, maximum{}, mode{}, capacity{}, rings{}, reset{}, comparable{}, receiverMode{};
    unsigned gradientRequested{}, confidenceHistoryMode{}, blurSteps{};
    int gradientActive = -1, rawChannel = -1, samplingChannel = -1, depthChannel = -1;
    float target{};
    float panelZ{}, previousPanelZ{};
    XMFLOAT4X4 viewProjection{}, previousViewProjection{}, inverseViewProjection{};
    D3D12_BOX crop{};

  private:
    struct Readback
    {
        ComPtr<ID3D12Resource> buffer;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT64 rowBytes{};
    };
    std::map<std::string, Readback> copies_;
    std::vector<std::byte> confidenceConstants_;
};
