#pragma once
#include <d3d12.h>
#include <wrl.h>
#include <string>
#include <ostream>
#include "../resources/Device.h"
#include "../../tinygltf/stb_image_write.h"
class FrameCapture
{
  public:
    void Record(Device &, ID3D12GraphicsCommandList *, ID3D12Resource *);
    void WriteRgba(std::ostream &stream);
    void Save(const std::string &path);
    bool Pending() const { return readback_ != nullptr; }

  private:
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_ = {};
};

inline void FrameCapture::Record(Device &dev, ID3D12GraphicsCommandList *cl, ID3D12Resource *image)
{
    const auto desc = image->GetDesc();
    UINT64 bytes = 0;
    dev.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint_, nullptr, nullptr, &bytes);
    if (!readback_ || bytes != readback_->GetDesc().Width)
        readback_ = dev.CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION source = {}, destination = {};
    source.pResource = image;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.pResource = readback_.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint_;
    cl->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
}
inline void FrameCapture::WriteRgba(std::ostream &stream)
{
    const auto &image = footprint_.Footprint;
    if (!readback_ ||
        (image.Format != DXGI_FORMAT_R8G8B8A8_UNORM && image.Format != DXGI_FORMAT_R16G16B16A16_FLOAT))
        throw std::runtime_error("Expected an RGBA8 frame or an RGBA16F debug view");
    const UINT rowBytes = image.Width * (image.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? 4u : 8u);
    void *mapped = nullptr;
    CHECK_HR(readback_->Map(0, nullptr, &mapped));
    const auto *row = static_cast<const char *>(mapped) + footprint_.Offset;
    for (UINT y = 0; y < image.Height; ++y)
        stream.write(row + size_t(y) * image.RowPitch, rowBytes);
    D3D12_RANGE noWrite{};
    readback_->Unmap(0, &noWrite);
    if (!stream)
        throw std::runtime_error("Failed to write RGBA frames");
}

inline void FrameCapture::Save(const std::string &path)
{
    if (!readback_)
        return;
    void *mapped = nullptr;
    CHECK_HR(readback_->Map(0, nullptr, &mapped));
    auto *pixels = static_cast<unsigned char *>(mapped) + footprint_.Offset;
    const auto &image = footprint_.Footprint;
    const int ok =
        stbi_write_png(path.c_str(), int(image.Width), int(image.Height), 4, pixels, int(image.RowPitch));
    D3D12_RANGE noWrite = {0, 0};
    readback_->Unmap(0, &noWrite);
    readback_.Reset();
    if (!ok)
        throw std::runtime_error("Frame capture could not be saved");
    printf("[Capture] %s\n", path.c_str());
}
