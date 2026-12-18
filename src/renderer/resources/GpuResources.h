#pragma once
#include <array>

#include <d3d12.h>
#include <wrl.h>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include <utility>

struct Texture;
class ResourceStates;
struct ResourceUse
{
    ID3D12Resource *resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    bool write = false;
};
struct RootParameterLayout
{
    D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    UINT slot = 0, space = 0;
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
};
struct RootLayout
{
    std::vector<RootParameterLayout> parameters;
};

class ResourceStates
{
  public:
    ResourceStates();
    ~ResourceStates();
    void Attach(ID3D12Device *);
    void Register(ID3D12Resource *, D3D12_RESOURCE_STATES);
    void ReportState(const ResourceUse &);
    void AttachTexture(Texture &);
    void DetachTexture(Texture &);
    void Forget(ID3D12Resource *); // Only after the resource's last-use Fence completes.
    D3D12_RESOURCE_STATES State(ID3D12Resource *) const;
    void ReplaceTexture(Texture &, ID3D12Resource *previous);
    void Use(ID3D12GraphicsCommandList *, std::span<const ResourceUse>);
    void Barrier(ID3D12GraphicsCommandList *, UINT, const D3D12_RESOURCE_BARRIER *);
    void AddressUse(D3D12_GPU_VIRTUAL_ADDRESS, D3D12_RESOURCE_STATES, std::vector<ResourceUse> &);
    RootLayout Layout(ID3D12RootSignature *) const;
    void KeepAlive(IUnknown *);
    void Submitted(UINT64 fence);
    void Collect(UINT64 completed);
    size_t TrackedCount() const;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

void RegisterTextureStorage(Texture &);
void ReplaceTextureStorage(Texture &, ID3D12Resource *previous);
ResourceStates *FindResourceStates(ID3D12Device *);

void CreateSrv(ID3D12Device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *,
               D3D12_CPU_DESCRIPTOR_HANDLE);
void CreateUav(ID3D12Device *, ID3D12Resource *, ID3D12Resource *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *,
               D3D12_CPU_DESCRIPTOR_HANDLE);
void CreateRtv(ID3D12Device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *,
               D3D12_CPU_DESCRIPTOR_HANDLE);
void CreateDsv(ID3D12Device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *,
               D3D12_CPU_DESCRIPTOR_HANDLE);
void CreateCbv(ID3D12Device *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT CreateRootSignature(ID3D12Device *, UINT, const void *, SIZE_T, REFIID, void **);
HRESULT CreateGpuResource(ID3D12Device *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
                          const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID,
                          void **);
template <class T> auto *NativeDevice(T &&value)
{
    if constexpr (requires { value.Get(); })
        return value.Get();
    else
        return value;
}
#include "Texture.h"
#include "Descriptors.h"
#include "GpuDeferredRelease.h"
#include <string>

struct Device;
class CommandContext;
class D3D12DescriptorHeapAdapter;
enum class ResourceContents
{
    Temporary,
    Preserve
};
struct TextureDesc
{
    DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    UINT width = 0, height = 0; // Zero follows the viewport.
    // The DSV spans the array. Cube SRVs group every six slices into one cube.
    UINT arraySize = 1;
    bool arrayView = false;
    bool cube = false;
    UINT divisor = 1, alignWidth = 1, alignHeight = 1;
    ResourceContents contents = ResourceContents::Temporary;
    float depthClear = 1.f;
    bool poolAfterRelease = true;
};
struct BufferDesc
{
    UINT stride = 4;
    UINT64 capacity = 1;
    bool unorderedAccess = false;
    ResourceContents contents = ResourceContents::Temporary;
    bool exactCapacity = false; // Size-sensitive backend buffers may reject larger pooled allocations.
};
struct TextureStorage;
struct BufferStorage;
class GpuTexture
{
  public:
    GpuTexture() = default;
    using WeakHandle = std::weak_ptr<TextureStorage>;
    WeakHandle Observe() const { return storage_; }
    static GpuTexture Lock(const WeakHandle &handle) { return GpuTexture(handle.lock()); }
    bool Valid() const;
    Texture &Get() const;
    Texture *operator->() const { return &Get(); }
    Texture &operator*() const { return Get(); }
    operator Texture *() const { return &Get(); }
    UINT64 Version() const;
    bool ContentsValid() const;

  private:
    friend class GpuResources;
    explicit GpuTexture(std::shared_ptr<TextureStorage> storage) : storage_(std::move(storage)) {}
    std::shared_ptr<TextureStorage> storage_;
};
class GpuBuffer
{
  public:
    GpuBuffer() = default;
    bool Valid() const;
    ID3D12Resource *Native() const;
    UINT64 Capacity() const;
    UINT Stride() const;
    UINT64 Version() const;
    bool ContentsValid() const;

  private:
    friend class GpuResources;
    explicit GpuBuffer(std::shared_ptr<BufferStorage> storage) : storage_(std::move(storage)) {}
    std::shared_ptr<BufferStorage> storage_;
};
struct TexHandle
{
    uint32_t index = 0xFFFFFFFF;
    uint32_t generation = 0;
    bool Valid() const { return index != 0xFFFFFFFF; }
    bool operator==(const TexHandle &o) const = default;
};
constexpr TexHandle kInvalidTex{};

// Use stable asset IDs so cache entries can outlive the CPU pixels without retaining them.
// Format and mip count distinguish uploads. For MASK textures the effective cutoff also
// changes mip alpha, so it belongs in the key.
struct TextureCacheKey
{
    uint64_t assetId = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t mipLevels = 1;
    uint32_t contentVariant = 0;
    std::array<uint8_t, 32> digest = {};
    uint32_t width = 0, height = 0;
    float alphaCutoff = -1.f;
    bool operator==(const TextureCacheKey &o) const = default;
};
struct TextureCacheKeyHash
{
    size_t operator()(const TextureCacheKey &k) const noexcept
    {
        const size_t h = std::hash<uint64_t>{}(k.assetId);
        const size_t f = std::hash<uint32_t>{}((uint32_t)k.format);
        const size_t m = std::hash<uint32_t>{}(k.mipLevels);
        size_t x = h ^ (f + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2));
        for (auto byte : k.digest)
            x = (x ^ byte) * 1099511628211ull;
        return x ^ (m + 0x9e3779b97f4a7c15ull + (x << 6) + (x >> 2)) ^ std::hash<uint32_t>{}(k.contentVariant) ^
               (static_cast<size_t>(k.width) << 32) ^ k.height ^ std::hash<float>{}(k.alphaCutoff);
    }
};
struct TextureCacheStats
{
    uint64_t created = 0;
    uint64_t uploads = 0; // Once per cache miss.
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t invalidated = 0; // Misses caused by stale handles.
    uint64_t unique = 0;
    uint64_t gpuBytes = 0; // Unique cache-managed resources only.
};

class GpuResources
{
  public:
    Texture &Get(TexHandle);
    Texture *TryGet(TexHandle);
    const TextureCacheStats &TextureCache() const;
    Device *dev = nullptr;
    struct TextureLifetimeStats
    {
        uint64_t acquires = 0;
        uint64_t releases = 0;
        uint64_t retires = 0;
        uint64_t sweeps = 0;
        uint64_t rejectedReleases = 0;
    };
    TextureLifetimeStats textureLifetimeStats;

    TexHandle CreateTarget(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES initState, const D3D12_CLEAR_VALUE *clearVal = nullptr);
    std::pair<TexHandle, Texture &> CreateTargetRef(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                                                    D3D12_RESOURCE_STATES initState,
                                                    const D3D12_CLEAR_VALUE *clearVal = nullptr);
    TexHandle LoadTexture(ID3D12GraphicsCommandList *cl, UINT w, UINT h, DXGI_FORMAT fmt, UINT mips,
                          const D3D12_SUBRESOURCE_DATA *subresData);
    TexHandle LoadTextureShared(ID3D12GraphicsCommandList *cl, uint64_t assetId, UINT w, UINT h, DXGI_FORMAT fmt,
                                UINT mips, const D3D12_SUBRESOURCE_DATA *subresData, uint32_t contentVariant = 0);
    TexHandle FindTextureContent(const std::array<uint8_t, 32> &digest, UINT w, UINT h, DXGI_FORMAT format,
                                 UINT mips, uint32_t variant, float alphaCutoff = -1.f);
    TexHandle LoadTextureContent(const std::array<uint8_t, 32> &digest, ID3D12GraphicsCommandList *cl, UINT w,
                                 UINT h, DXGI_FORMAT format, UINT mips, const D3D12_SUBRESOURCE_DATA *data,
                                 uint32_t variant, float alphaCutoff = -1.f);
    TexHandle FindTextureShared(uint64_t assetId, DXGI_FORMAT fmt, UINT mips, uint32_t contentVariant = 0);
    TexHandle AcquireTextureShared(ID3D12GraphicsCommandList *cl, uint64_t assetId, UINT w, UINT h, DXGI_FORMAT fmt,
                                   UINT mips, const D3D12_SUBRESOURCE_DATA *subresData);
    bool AddTextureUser(TexHandle h);
    bool ReleaseTextureUser(TexHandle h, uint64_t lastUsedFence);
    uint32_t TextureUseCount(TexHandle h) const;
    size_t PendingTextureRetireCount() const;
    size_t SweepTextureReleases(uint64_t completedFence);
    void PrintTextureLifetimeStats(const char *tag) const;
    void PrintTextureCacheStats(const char *tag) const;
    bool Alive(TexHandle h) const;
    void Destroy(TexHandle h, uint64_t currentFence);
    void Sweep(uint64_t fenceCompleted);
    GpuResources();
    ~GpuResources();
    void Initialize(Device &, D3D12DescriptorHeapAdapter &, UINT width, UINT height);
    void BeginFrame(UINT index, UINT64 completed, UINT64 submissionFence);
    void Resize(UINT width, UINT height, const GpuIdleToken &);
    GpuTexture CreateTexture(const std::string &name, TextureDesc = {});
    GpuBuffer CreateBuffer(const std::string &name, BufferDesc = {});
    GpuTexture ImportTexture(Texture &);
    GpuBuffer ImportBuffer(ID3D12Resource *, UINT stride = 4);
    void EnsureCapacity(const GpuBuffer &, UINT64 count, CommandContext &);
    void Upload(const GpuBuffer &, std::span<const std::byte>, CommandContext &);
    D3D12_GPU_VIRTUAL_ADDRESS Constants(std::span<const std::byte>);
    D3D12_GPU_DESCRIPTOR_HANDLE ConstantTable(std::span<const std::byte>);
    D3D12_GPU_DESCRIPTOR_HANDLE Srv(const GpuTexture &);
    D3D12_GPU_DESCRIPTOR_HANDLE Uav(const GpuTexture &);
    D3D12_GPU_DESCRIPTOR_HANDLE Srv(const GpuBuffer &);
    UINT SrvIndex(const GpuBuffer &);
    D3D12_GPU_DESCRIPTOR_HANDLE Uav(const GpuBuffer &);
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(const GpuTexture &);
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv(const GpuTexture &);
    D3D12_GPU_DESCRIPTOR_HANDLE SrvTable(std::span<const GpuTexture>, std::span<const DXGI_FORMAT> formats = {});
    D3D12_GPU_DESCRIPTOR_HANDLE UavTable(std::span<const GpuTexture>);
    void MarkWritten(const GpuTexture &);
    void MarkWritten(const GpuBuffer &);
    void Destroy(const GpuTexture &);
    void Destroy(const GpuBuffer &);
    UINT Width() const;
    UINT Height() const;
    size_t TextureCount() const;
    size_t BufferCount() const;
    size_t PooledCount() const;
    UINT64 PooledBytes() const;
    UINT64 RetiredBytes() const;
    UINT64 PoolBudget() const;
    void SetPoolBudget(UINT64 bytes); // Default 256 MiB; completed resources only.
    void TrimPool(UINT64 keepBytes = 0);

  private:
    TexHandle LoadCachedTexture(const TextureCacheKey &key, ID3D12GraphicsCommandList *cl, UINT w, UINT h,
                                DXGI_FORMAT fmt, UINT mips, const D3D12_SUBRESOURCE_DATA *subresData);
    void EraseTextureCacheHandle(TexHandle h);
    static uint64_t BytesPerPixel(DXGI_FORMAT fmt);
    static uint64_t GpuTextureBytes(UINT w, UINT h, DXGI_FORMAT fmt, UINT mips);
    TexHandle Alloc(Texture &&t);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
