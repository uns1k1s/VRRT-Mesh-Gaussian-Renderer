#pragma once
#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <string>
#include <vector>
struct Scene;
struct Texture;
class GpuResources;
class ResourceStates;
namespace opacity
{
enum class Mode
{
    Off,
    Aware,
    On,
    Mip4,
    Mip2,
    Mixed
};
Mode mode();
bool configureViewerMip2();
bool viewerMip2();
inline bool singleMip(Mode active = mode())
{
    return active == Mode::Mip4 || active == Mode::Mip2;
}
inline bool usesMicromaps(Mode active)
{
    return singleMip(active) || active == Mode::Mixed;
}
inline std::wstring shaderSuffix(Mode active = mode())
{
    if (active == Mode::Mip4)
        return L";OMM_MIP0=1";
    if (active == Mode::Mip2)
        return L";OMM_MIP0=1;OMM_BINARY=1";
    return {};
}
void enableGlass(D3D12_GRAPHICS_PIPELINE_STATE_DESC &, Mode active = mode());
ID3D12Resource *lights(const std::shared_ptr<struct Resources> &);
void enable(D3D12_COMPUTE_PIPELINE_STATE_DESC &, Mode active = mode());
struct AlphaSource;
void capture(Texture &, unsigned width, unsigned height, const std::vector<std::vector<uint8_t>> &rgba);
struct Resources;
std::shared_ptr<Resources> build(ID3D12Device5 *, ID3D12GraphicsCommandList4 *, const Scene &,
                                 const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &, GpuResources &,
                                 ResourceStates *, UINT frameIndex);
ID3D12Resource *tlas(const std::shared_ptr<Resources> &);
Mode linkedMode(const std::shared_ptr<Resources> &);
bool updateInstances(const std::shared_ptr<Resources> &, ID3D12GraphicsCommandList4 *, UINT frameIndex,
                     const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &);
void retireUploads(const std::shared_ptr<Resources> &);
void forgetStates(const std::shared_ptr<Resources> &);
void validateScene(const std::shared_ptr<Resources> &, const Scene &);
} // namespace opacity
