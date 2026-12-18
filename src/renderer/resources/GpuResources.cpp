#include "GpuResources.h"
#include "Device.h"
#include "Descriptors.h"
#include "CommandContext.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <deque>
#include <unordered_map>

namespace
{
[[noreturn]] void Fail(const char *text)
{
    throw std::runtime_error(text);
}
UINT Align(UINT value, UINT alignment)
{
    if (!alignment)
        Fail("Zero resource alignment");
    const auto result = (UINT64(value) + alignment - 1) / alignment * alignment;
    if (result > UINT_MAX)
        Fail("Texture extent overflow");
    return static_cast<UINT>(result);
}
struct Views
{
    DescriptorAllocationHandle srv{}, uav{};
    int rtv = -1, dsv = -1;
};
struct UploadPage
{
    ComPtr<ID3D12Resource> resource;
    std::byte *mapped = nullptr;
    UINT64 size = 0, cursor = 0;
};
struct FrameUploads
{
    std::vector<UploadPage> pages;
    std::vector<DescriptorAllocationHandle> tables;
};
struct TextureViewKey
{
    ID3D12Resource *resource;
    DXGI_FORMAT format;
    // A resource can have distinct array and cube views.
    UINT arraySize;
    bool arrayView;
    bool cube;
    bool operator==(const TextureViewKey &) const = default;
};
struct TextureTableEntry
{
    std::vector<TextureViewKey> views;
    DescriptorAllocationHandle table;
};
using TextureTableCache = std::unordered_multimap<size_t, TextureTableEntry>;
class TextureTableKey
{
    std::array<TextureViewKey, 16> local;
    std::vector<TextureViewKey> large;
    size_t count;
    size_t hash;
    const TextureViewKey *Data() const { return large.empty() ? local.data() : large.data(); }

  public:
    TextureTableKey(std::span<const GpuTexture> textures, std::span<const DXGI_FORMAT> formats = {})
        : count(textures.size()), hash(count)
    {
        if (!count)
            Fail("Empty texture table");
        if (!formats.empty() && formats.size() != count)
            Fail("Texture view format count differs from texture count");
        if (count > local.size())
            large.resize(count);
        auto *views = large.empty() ? local.data() : large.data();
        for (size_t i = 0; i < textures.size(); ++i)
        {
            const auto &texture = textures[i].Get();
            views[i] = {texture.res.Get(), formats.empty() ? DXGI_FORMAT_UNKNOWN : formats[i], texture.arraySize,
                        texture.arrayView, texture.cube};
            const auto part = std::hash<ID3D12Resource *>{}(views[i].resource) ^ size_t(views[i].format) ^
                              (size_t(views[i].arraySize) << 1) ^ size_t(views[i].arrayView ? 2 : 0) ^
                              size_t(views[i].cube ? 4 : 0);
            hash ^= part + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
        }
    }
    DescriptorAllocationHandle Find(const TextureTableCache &cache) const
    {
        const auto [first, last] = cache.equal_range(hash);
        for (auto it = first; it != last; ++it)
        {
            const auto &entry = it->second;
            if (entry.views.size() == count && std::equal(entry.views.begin(), entry.views.end(), Data()))
                return entry.table;
        }
        return {};
    }
    void Publish(TextureTableCache &cache, DescriptorAllocationHandle table) const
    {
        cache.emplace(hash, TextureTableEntry{{Data(), Data() + count}, table});
    }
};
} // namespace
struct TextureStorage
{
    Texture texture;
    Texture *external = nullptr;
    TextureDesc desc;
    Views views;
    bool alive = true, initialized = false;
    UINT64 version = 1;
    Texture &Native() { return external ? *external : texture; }
};
struct BufferStorage
{
    ComPtr<ID3D12Resource> resource;
    BufferDesc desc;
    Views views;
    bool alive = true, initialized = false, external = false;
    UINT64 version = 1;
};
bool GpuTexture::Valid() const
{
    return storage_ && storage_->alive;
}
Texture &GpuTexture::Get() const
{
    if (!Valid())
        Fail("Invalid/destroyed texture handle");
    return storage_->Native();
}
UINT64 GpuTexture::Version() const
{
    if (!Valid())
        Fail("Invalid texture handle");
    return storage_->version;
}
bool GpuTexture::ContentsValid() const
{
    return Valid() && storage_->initialized;
}
bool GpuBuffer::Valid() const
{
    return storage_ && storage_->alive;
}
ID3D12Resource *GpuBuffer::Native() const
{
    if (!Valid())
        Fail("Invalid/destroyed buffer handle");
    return storage_->resource.Get();
}
UINT64 GpuBuffer::Capacity() const
{
    if (!Valid())
        Fail("Invalid buffer handle");
    return storage_->desc.capacity;
}
UINT GpuBuffer::Stride() const
{
    if (!Valid())
        Fail("Invalid buffer handle");
    return storage_->desc.stride;
}
UINT64 GpuBuffer::Version() const
{
    if (!Valid())
        Fail("Invalid buffer handle");
    return storage_->version;
}
bool GpuBuffer::ContentsValid() const
{
    return Valid() && storage_->initialized;
}
struct GpuResources::Impl
{
    struct Slot
    {
        Texture tex;
        uint32_t generation = 0;
        bool alive = false;
        // Track users explicitly because vector growth can copy materials.
        uint32_t useCount = 0;
        uint64_t pendingFence = 0; // Fence to wait for after the last user leaves.
    };

    std::deque<Slot> slots;
    std::vector<uint32_t> freeList;

    std::unordered_map<TextureCacheKey, TexHandle, TextureCacheKeyHash> texCache;
    TextureCacheStats textureCacheStats;

    Device *device = nullptr;
    D3D12DescriptorHeapAdapter *descriptors = nullptr;
    UINT width = 0, height = 0, frame = 0;
    UINT64 fence = 0;
    std::map<std::string, std::weak_ptr<TextureStorage>> textures;
    std::map<std::string, std::weak_ptr<BufferStorage>> buffers;
    std::map<Texture *, std::weak_ptr<TextureStorage>> imports;
    // CPU-frame caches only. GPU descriptor lifetime remains fence-managed.
    std::vector<GpuTexture> frameImports;
    TextureTableCache srvTables, uavTables;
    std::array<FrameUploads, 2> uploads;
    struct Retired
    {
        UINT64 fence;
        ComPtr<ID3D12Resource> resource;
        bool asset = false;
        float depthClear = 1.f;
        bool poolAfterRelease = true;
    };
    std::vector<Retired> retired;
    struct Pooled
    {
        ComPtr<ID3D12Resource> resource;
        UINT64 bytes;
        float depthClear;
    };
    std::vector<Pooled> pool;
    UINT64 pooledBytes = 0, poolBudget = 256ull * 1024 * 1024;
    UINT64 AllocationBytes(ID3D12Resource *resource) const
    {
        const auto desc = resource->GetDesc();
        return device->device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    }
    void Trim(UINT64 keepBytes)
    {
        while (pooledBytes > keepBytes && !pool.empty())
        {
            auto &entry = pool.front();
            device->tracking.Forget(entry.resource.Get());
            pooledBytes -= entry.bytes;
            pool.erase(pool.begin());
        }
    }
    void Cache(ComPtr<ID3D12Resource> resource, float depthClear)
    {
        const UINT64 bytes = AllocationBytes(resource.Get());
        if (bytes > poolBudget)
        {
            device->tracking.Forget(resource.Get());
            return;
        }
        // Only completed retirees enter this cache; trimming never releases
        // active or in-flight storage. Evict oldest allocations first.
        Trim(poolBudget - bytes);
        pooledBytes += bytes;
        pool.push_back({std::move(resource), bytes, depthClear});
    }
    std::vector<int> freeRtvs, freeDsvs;
    struct RetiredView
    {
        UINT64 fence;
        int rtv, dsv;
    };
    std::vector<RetiredView> retiredViews;
    ComPtr<ID3D12Resource> Consume(std::vector<Pooled>::iterator it)
    {
        auto resource = std::move(it->resource);
        pooledBytes -= it->bytes;
        pool.erase(it);
        return resource;
    }
    ComPtr<ID3D12Resource> ReuseTexture(const TextureDesc &desc, UINT requestedWidth, UINT requestedHeight)
    {
        for (auto it = pool.begin(); it != pool.end(); ++it)
        {
            const auto d = it->resource->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == requestedWidth &&
                d.Height == requestedHeight && d.Flags == desc.flags && d.Format == desc.format &&
                d.DepthOrArraySize == desc.arraySize && d.MipLevels == 1 &&
                (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || it->depthClear == desc.depthClear))
                return Consume(it);
        }
        return {};
    }
    ComPtr<ID3D12Resource> ReuseBuffer(const BufferDesc &desc, UINT64 bytes, D3D12_RESOURCE_FLAGS flags)
    {
        for (auto it = pool.begin(); it != pool.end(); ++it)
        {
            const auto d = it->resource->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && d.Flags == flags &&
                (desc.exactCapacity ? d.Width == bytes : d.Width >= bytes))
                return Consume(it);
        }
        return {};
    }
    void Release(TextureStorage &storage)
    {
        Retire(storage.views);
        if (storage.views.rtv >= 0 || storage.views.dsv >= 0)
            retiredViews.push_back({fence, storage.views.rtv, storage.views.dsv});
        if (!storage.external && storage.texture.res)
        {
            device->tracking.DetachTexture(storage.texture);
            retired.push_back({fence, std::move(storage.texture.res), false, storage.desc.depthClear,
                               storage.desc.poolAfterRelease});
        }
        storage.alive = false;
    }
    void Release(BufferStorage &storage)
    {
        Retire(storage.views);
        if (storage.resource && !storage.external)
            retired.push_back({fence, std::move(storage.resource)});
        storage.alive = false;
    }

    void Ready() const
    {
        if (!device || !descriptors)
            Fail("GPU resource manager is not initialized");
    }
    DescriptorAllocationHandle Allocate(UINT n)
    {
        auto h = descriptors->Allocate(n);
        if (!h.IsValid())
            Fail("Managed descriptor capacity exceeded");
        return h;
    }
    void Retire(Views &views)
    {
        for (auto *h : {&views.srv, &views.uav})
            if (h->IsValid())
            {
                if (!descriptors->Retire(*h, fence))
                    Fail("Descriptor retirement failed");
                *h = {};
            }
    }
    void AllocateTexture(TextureStorage &storage)
    {
        const auto &d = storage.desc;
        if (!d.divisor)
            Fail("Zero viewport divisor");
        ValidateTextureArraySize(d.arraySize);
        if (d.cube)
            ValidateCubeFaces(d.arraySize);
        const UINT w = d.width ? d.width : Align((width + d.divisor - 1) / d.divisor, d.alignWidth),
                   h = d.height ? d.height : Align((height + d.divisor - 1) / d.divisor, d.alignHeight);
        if (!w || !h)
            Fail("Texture requires nonzero dimensions");
        auto previous = storage.texture.res;
        const int srv = storage.texture.srv, uav = storage.texture.uav, rtv = storage.texture.rtv,
                  dsv = storage.texture.dsv;
        D3D12_CLEAR_VALUE depthClear = {};
        const D3D12_CLEAR_VALUE *clearValue = nullptr;
        if ((d.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && d.format == DXGI_FORMAT_R32_TYPELESS)
        {
            depthClear.Format = DXGI_FORMAT_D32_FLOAT;
            depthClear.DepthStencil.Depth = d.depthClear;
            clearValue = &depthClear;
        }
        // The optimized clear value is part of the depth resource contract.
        auto reused = ReuseTexture(d, w, h);
        if (reused)
        {
            storage.texture = {};
            storage.texture.res = std::move(reused);
            storage.texture.width = w;
            storage.texture.height = h;
            storage.texture.state = device->tracking.State(storage.texture.res.Get());
        }
        else
            storage.texture = device->CreateTexture2DBuffer(w, h, d.format, d.flags, D3D12_RESOURCE_STATE_COMMON,
                                                            clearValue, d.arraySize);
        storage.texture.arraySize = d.arraySize;
        storage.texture.arrayView = d.arrayView;
        storage.texture.cube = d.cube;
        storage.texture.srv = srv;
        storage.texture.uav = uav;
        storage.texture.rtv = rtv;
        storage.texture.dsv = dsv;
        ReplaceTextureStorage(storage.texture, previous.Get());
        if (previous)
            retired.push_back({fence, std::move(previous), false, d.depthClear, d.poolAfterRelease});
        storage.initialized = false;
    }
    void AllocateBuffer(BufferStorage &storage, UINT64 capacity)
    {
        if (!storage.desc.stride || capacity > UINT64_MAX / storage.desc.stride)
            Fail("Buffer size overflow");
        const auto flags =
            storage.desc.unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        const auto bytes = std::max<UINT64>(1, capacity) * storage.desc.stride;
        storage.resource = ReuseBuffer(storage.desc, bytes, flags);
        if (!storage.resource)
            storage.resource =
                device->CreateCommonBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, flags);
        storage.desc.capacity = storage.resource->GetDesc().Width / storage.desc.stride;
    }
    std::pair<UploadPage *, UINT64> UploadAllocation(UINT64 bytes, UINT alignment)
    {
        auto &pages = uploads[frame].pages;
        for (auto &page : pages)
        {
            const auto offset = (page.cursor + alignment - 1) / alignment * alignment;
            if (offset <= page.size && bytes <= page.size - offset)
            {
                page.cursor = offset + bytes;
                return {&page, offset};
            }
        }
        UploadPage page;
        page.size = std::max<UINT64>(65536, (bytes + 65535) / 65536 * 65536);
        page.resource =
            device->CreateCommonBuffer(page.size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (FAILED(page.resource->Map(0, nullptr, reinterpret_cast<void **>(&page.mapped))))
            Fail("Cannot map upload page");
        page.cursor = bytes;
        pages.push_back(std::move(page));
        return {&pages.back(), 0};
    }
};
GpuResources::GpuResources() : impl_(std::make_shared<Impl>()) {}
GpuResources::~GpuResources() = default;
void GpuResources::Initialize(Device &device, D3D12DescriptorHeapAdapter &descriptors, UINT w, UINT h)
{
    if (impl_->device)
        Fail("GPU resources already initialized");
    impl_->device = &device;
    dev = &device;
    impl_->descriptors = &descriptors;
    impl_->width = w;
    impl_->height = h;
}
void GpuResources::BeginFrame(UINT index, UINT64 completed, UINT64 submissionFence)
{
    impl_->Ready();
    if (index >= 2)
        Fail("Invalid frame slot");
    impl_->frameImports.clear();
    impl_->srvTables.clear();
    impl_->uavTables.clear();
    impl_->frame = index;
    impl_->fence = submissionFence;
    impl_->descriptors->Collect(completed);
    std::erase_if(impl_->retired,
                  [&](auto &r)
                  {
                      if (r.fence > completed)
                          return false;
                      if (r.asset)
                          ++textureLifetimeStats.sweeps;
                      if (r.poolAfterRelease)
                          impl_->Cache(std::move(r.resource), r.depthClear);
                      else
                          impl_->device->tracking.Forget(r.resource.Get());
                      return true;
                  });
    std::erase_if(impl_->retiredViews,
                  [&](auto &v)
                  {
                      if (v.fence > completed)
                          return false;
                      if (v.rtv >= 0)
                          impl_->freeRtvs.push_back(v.rtv);
                      if (v.dsv >= 0)
                          impl_->freeDsvs.push_back(v.dsv);
                      return true;
                  });
    std::erase_if(impl_->textures, [](auto &entry) { return entry.second.expired(); });
    std::erase_if(impl_->buffers, [](auto &entry) { return entry.second.expired(); });
    auto &upload = impl_->uploads[index];
    for (auto &page : upload.pages)
        page.cursor = 0;
    for (auto h : upload.tables)
        impl_->descriptors->Retire(h, completed);
    upload.tables.clear();
    impl_->descriptors->Collect(completed);
}
void GpuResources::Resize(UINT width, UINT height, const GpuIdleToken &idle)
{
    idle.Validate();
    if (!width || !height)
        Fail("Zero viewport extent");
    impl_->width = width;
    impl_->height = height;
    for (auto &[_, weak] : impl_->textures)
        if (auto record = weak.lock();
            record && record->alive && !record->external && (!record->desc.width || !record->desc.height))
        {
            impl_->AllocateTexture(*record);
            ++record->version;
            const auto views = record->views;
            record->views = {};
            record->views.rtv = views.rtv;
            record->views.dsv = views.dsv;
            // GPU-idle replacement can keep view slots; recreate their contents.
            record->views.srv = views.srv;
            record->views.uav = views.uav;
            GpuTexture texture(record);
            if (views.srv.IsValid())
            {
                auto saved = record->views.srv;
                record->views.srv = {};
                const auto d = TextureSrvDesc(texture.Get(), record->desc.format, 1);
                CreateSrv(NativeDevice(impl_->device->device), texture.Get().res.Get(), &d,
                          impl_->descriptors->Cpu(saved));
                record->views.srv = saved;
            }
            if (views.uav.IsValid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
                d.Format = record->desc.format;
                d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                CreateUav(NativeDevice(impl_->device->device), texture.Get().res.Get(), nullptr, &d,
                          impl_->descriptors->Cpu(views.uav));
            }
            if (views.rtv >= 0)
                CreateRtv(NativeDevice(impl_->device->device), texture.Get().res.Get(), nullptr,
                          impl_->device->rtvSlots.Cpu(views.rtv));
            if (views.dsv >= 0)
            {
                const auto d = TextureDsvDesc(DXGI_FORMAT_D32_FLOAT, texture.Get().arraySize);
                CreateDsv(NativeDevice(impl_->device->device), texture.Get().res.Get(), &d,
                          impl_->device->dsvSlots.Cpu(views.dsv));
            }
        }
}
GpuTexture GpuResources::CreateTexture(const std::string &name, TextureDesc desc)
{
    impl_->Ready();
    if (const auto it = impl_->textures.find(name); it != impl_->textures.end())
        if (auto previous = it->second.lock(); previous && previous->alive)
            throw std::runtime_error("Duplicate live managed texture name: " + name);
    auto record = std::shared_ptr<TextureStorage>(new TextureStorage,
                                                  [owner = std::weak_ptr(impl_)](TextureStorage *value)
                                                  {
                                                      if (auto manager = owner.lock(); manager && value->alive)
                                                          manager->Release(*value);
                                                      delete value;
                                                  });
    record->desc = desc;
    impl_->AllocateTexture(*record);
    impl_->textures[name] = record;
    return GpuTexture(record);
}
GpuBuffer GpuResources::CreateBuffer(const std::string &name, BufferDesc desc)
{
    impl_->Ready();
    if ((impl_->buffers.contains(name) && !impl_->buffers.at(name).expired()))
        Fail("Duplicate managed buffer name");
    auto record = std::shared_ptr<BufferStorage>(new BufferStorage,
                                                 [owner = std::weak_ptr(impl_)](BufferStorage *value)
                                                 {
                                                     if (auto manager = owner.lock(); manager && value->alive)
                                                         manager->Release(*value);
                                                     delete value;
                                                 });
    record->desc = desc;
    impl_->AllocateBuffer(*record, desc.capacity);
    impl_->buffers[name] = record;
    return GpuBuffer(record);
}
GpuTexture GpuResources::ImportTexture(Texture &texture)
{
    if (auto existing = impl_->imports[&texture].lock(); existing && existing->alive)
        return GpuTexture(existing);
    auto record = std::shared_ptr<TextureStorage>(new TextureStorage,
                                                  [owner = std::weak_ptr(impl_)](TextureStorage *value)
                                                  {
                                                      if (auto manager = owner.lock(); manager && value->alive)
                                                          manager->Release(*value);
                                                      delete value;
                                                  });
    record->external = &texture;
    record->initialized = true;
    impl_->imports[&texture] = record;
    impl_->frameImports.push_back(GpuTexture(record));
    RegisterTextureStorage(texture);
    return GpuTexture(record);
}
GpuBuffer GpuResources::ImportBuffer(ID3D12Resource *resource, UINT stride)
{
    if (!resource || !stride)
        Fail("Invalid imported buffer");
    auto record = std::shared_ptr<BufferStorage>(new BufferStorage,
                                                 [owner = std::weak_ptr(impl_)](BufferStorage *value)
                                                 {
                                                     if (auto manager = owner.lock(); manager && value->alive)
                                                         manager->Release(*value);
                                                     delete value;
                                                 });
    record->resource = resource;
    record->desc.stride = stride;
    record->desc.capacity = resource->GetDesc().Width / stride;
    record->external = true;
    record->initialized = true;
    return GpuBuffer(record);
}
void GpuResources::EnsureCapacity(const GpuBuffer &buffer, UINT64 count, CommandContext &commands)
{
    if (!buffer.Valid())
        Fail("Invalid buffer handle");
    auto &b = *buffer.storage_;
    if (count <= b.desc.capacity)
        return;
    if (b.external)
        Fail("Imported buffer capacity cannot be changed");
    UINT64 capacity = std::max<UINT64>(16, b.desc.capacity);
    while (capacity < count)
    {
        if (capacity > UINT64_MAX / 2)
        {
            capacity = count;
            break;
        }
        capacity *= 2;
    }
    auto previous = b.resource;
    const auto bytes = b.desc.capacity * b.desc.stride;
    const bool preserve = b.desc.contents == ResourceContents::Preserve && b.initialized;
    impl_->AllocateBuffer(b, capacity);
    impl_->Retire(b.views);
    ++b.version;
    if (preserve)
        commands.CopyBufferRegion(b.resource.Get(), 0, previous.Get(), 0, bytes);
    else
        b.initialized = false;
    impl_->retired.push_back({impl_->fence, std::move(previous)});
}
void GpuResources::Upload(const GpuBuffer &buffer, std::span<const std::byte> bytes, CommandContext &commands)
{
    if (bytes.empty())
        return;
    EnsureCapacity(buffer, (bytes.size() + buffer.Stride() - 1) / buffer.Stride(), commands);
    auto [page, offset] = impl_->UploadAllocation(bytes.size(), 16);
    std::memcpy(page->mapped + offset, bytes.data(), bytes.size());
    commands.CopyBufferRegion(buffer.Native(), 0, page->resource.Get(), offset, bytes.size());
    buffer.storage_->initialized = true;
}
D3D12_GPU_VIRTUAL_ADDRESS GpuResources::Constants(std::span<const std::byte> bytes)
{
    impl_->Ready();
    if (bytes.empty() || bytes.size() > 65536)
        Fail("Invalid constant block size");
    auto [page, offset] = impl_->UploadAllocation((bytes.size() + 255) & ~UINT64(255), 256);
    std::memcpy(page->mapped + offset, bytes.data(), bytes.size());
    return page->resource->GetGPUVirtualAddress() + offset;
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::ConstantTable(std::span<const std::byte> bytes)
{
    auto address = Constants(bytes);
    auto descriptor = impl_->Allocate(1);
    impl_->uploads[impl_->frame].tables.push_back(descriptor);
    D3D12_CONSTANT_BUFFER_VIEW_DESC view{address, static_cast<UINT>((bytes.size() + 255) & ~SIZE_T(255))};
    CreateCbv(NativeDevice(impl_->device->device), &view, impl_->descriptors->Cpu(descriptor));
    return impl_->descriptors->Gpu(descriptor);
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::Srv(const GpuTexture &handle)
{
    auto &t = handle.Get();
    auto &record = *handle.storage_;
    if (record.external && t.srv >= 0)
        return impl_->device->srvSlots.Gpu(t.srv);
    if (!record.views.srv.IsValid())
    {
        record.views.srv = impl_->Allocate(1);
        const auto d = TextureSrvDesc(t, t.res->GetDesc().Format, t.mipLevels);
        CreateSrv(NativeDevice(impl_->device->device), t.res.Get(), &d, impl_->descriptors->Cpu(record.views.srv));
    }
    return impl_->descriptors->Gpu(record.views.srv);
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::Uav(const GpuTexture &handle)
{
    auto &t = handle.Get();
    auto &record = *handle.storage_;
    if (!(t.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        Fail("Texture does not allow UAV");
    if (t.arraySize > 1)
        Fail("Texture array UAV is not supported");
    if (record.external && t.uav >= 0)
        return impl_->device->srvSlots.Gpu(t.uav);
    if (!record.views.uav.IsValid())
    {
        record.views.uav = impl_->Allocate(1);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = t.res->GetDesc().Format;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        CreateUav(NativeDevice(impl_->device->device), t.res.Get(), nullptr, &d,
                  impl_->descriptors->Cpu(record.views.uav));
    }
    return impl_->descriptors->Gpu(record.views.uav);
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::Srv(const GpuBuffer &handle)
{
    if (!handle.Valid())
        Fail("Invalid buffer");
    auto &b = *handle.storage_;
    if (b.desc.capacity > UINT_MAX)
        Fail("Buffer SRV element count overflow");
    if (!b.views.srv.IsValid())
    {
        b.views.srv = impl_->Allocate(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.NumElements = static_cast<UINT>(b.desc.capacity);
        d.Buffer.StructureByteStride = b.desc.stride;
        CreateSrv(NativeDevice(impl_->device->device), b.resource.Get(), &d, impl_->descriptors->Cpu(b.views.srv));
    }
    return impl_->descriptors->Gpu(b.views.srv);
}
UINT GpuResources::SrvIndex(const GpuBuffer &handle)
{
    const auto descriptor = Srv(handle);
    const auto base = impl_->descriptors->Heap()->GetGPUDescriptorHandleForHeapStart();
    return UINT((descriptor.ptr - base.ptr) / impl_->descriptors->IncrementSize());
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::Uav(const GpuBuffer &handle)
{
    if (!handle.Valid())
        Fail("Invalid buffer");
    auto &b = *handle.storage_;
    if (!b.desc.unorderedAccess)
        Fail("Buffer does not allow UAV");
    if (b.desc.capacity > UINT_MAX)
        Fail("Buffer UAV element count overflow");
    if (!b.views.uav.IsValid())
    {
        b.views.uav = impl_->Allocate(1);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.NumElements = static_cast<UINT>(b.desc.capacity);
        d.Buffer.StructureByteStride = b.desc.stride;
        CreateUav(NativeDevice(impl_->device->device), b.resource.Get(), nullptr, &d,
                  impl_->descriptors->Cpu(b.views.uav));
    }
    return impl_->descriptors->Gpu(b.views.uav);
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuResources::Rtv(const GpuTexture &handle)
{
    auto &t = handle.Get();
    auto &record = *handle.storage_;
    if (!(t.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        Fail("Texture does not allow RTV");
    if (record.external && t.rtv >= 0)
        return impl_->device->rtvSlots.Cpu(t.rtv);
    if (record.views.rtv < 0)
    {
        record.views.rtv = impl_->freeRtvs.empty() ? int(impl_->device->rtvSlots.Alloc()) : impl_->freeRtvs.back();
        if (!impl_->freeRtvs.empty())
            impl_->freeRtvs.pop_back();
        CreateRtv(NativeDevice(impl_->device->device), t.res.Get(), nullptr,
                  impl_->device->rtvSlots.Cpu(record.views.rtv));
    }
    return impl_->device->rtvSlots.Cpu(record.views.rtv);
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuResources::Dsv(const GpuTexture &handle)
{
    auto &t = handle.Get();
    auto &record = *handle.storage_;
    if (!(t.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        Fail("Texture does not allow DSV");
    if (record.external && t.dsv >= 0)
        return impl_->device->dsvSlots.Cpu(t.dsv);
    if (record.views.dsv < 0)
    {
        record.views.dsv = impl_->freeDsvs.empty() ? int(impl_->device->dsvSlots.Alloc()) : impl_->freeDsvs.back();
        if (!impl_->freeDsvs.empty())
            impl_->freeDsvs.pop_back();
        // A single DSV covers all slices.
        const auto d = TextureDsvDesc(DXGI_FORMAT_D32_FLOAT, t.arraySize);
        CreateDsv(NativeDevice(impl_->device->device), t.res.Get(), &d,
                  impl_->device->dsvSlots.Cpu(record.views.dsv));
    }
    return impl_->device->dsvSlots.Cpu(record.views.dsv);
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::SrvTable(std::span<const GpuTexture> textures,
                                                   std::span<const DXGI_FORMAT> formats)
{
    const TextureTableKey key(textures, formats);
    if (auto found = key.Find(impl_->srvTables); found.IsValid())
        return impl_->descriptors->Gpu(found);
    auto table = impl_->Allocate(static_cast<UINT>(textures.size()));
    impl_->uploads[impl_->frame].tables.push_back(table);
    for (UINT i = 0; i < textures.size(); ++i)
    {
        const auto &texture = textures[i].Get();
        const auto desc = texture.res->GetDesc();
        const auto dst = impl_->descriptors->CpuAt(table, i);
        const auto format = formats.empty() || formats[i] == DXGI_FORMAT_UNKNOWN ? desc.Format : formats[i];
        const auto view = TextureSrvDesc(texture, format, desc.MipLevels);
        CreateSrv(NativeDevice(impl_->device->device), texture.res.Get(), &view, dst);
    }
    key.Publish(impl_->srvTables, table);
    return impl_->descriptors->Gpu(table);
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuResources::UavTable(std::span<const GpuTexture> textures)
{
    const TextureTableKey key(textures);
    if (auto found = key.Find(impl_->uavTables); found.IsValid())
        return impl_->descriptors->Gpu(found);
    auto table = impl_->Allocate(static_cast<UINT>(textures.size()));
    impl_->uploads[impl_->frame].tables.push_back(table);
    for (UINT i = 0; i < textures.size(); ++i)
    {
        const auto &texture = textures[i].Get();
        const auto desc = texture.res->GetDesc();
        if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            Fail("Texture does not allow UAV");
        if (texture.arraySize > 1)
            Fail("Texture array UAV is not supported");
        const auto dst = impl_->descriptors->CpuAt(table, i);
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = desc.Format;
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        CreateUav(NativeDevice(impl_->device->device), texture.res.Get(), nullptr, &view, dst);
    }
    key.Publish(impl_->uavTables, table);
    return impl_->descriptors->Gpu(table);
}
void GpuResources::MarkWritten(const GpuTexture &h)
{
    ++h.Get().contentVersion;
    h.storage_->initialized = true;
}
void GpuResources::MarkWritten(const GpuBuffer &h)
{
    h.Native();
    h.storage_->initialized = true;
}
void GpuResources::Destroy(const GpuTexture &h)
{
    if (h.Valid())
        impl_->Release(*h.storage_);
}
void GpuResources::Destroy(const GpuBuffer &h)
{
    if (h.Valid())
        impl_->Release(*h.storage_);
}
UINT GpuResources::Width() const
{
    return impl_->width;
}
UINT GpuResources::Height() const
{
    return impl_->height;
}
size_t GpuResources::TextureCount() const
{
    return impl_->textures.size();
}
size_t GpuResources::BufferCount() const
{
    return impl_->buffers.size();
}

size_t GpuResources::PooledCount() const
{
    return impl_->pool.size();
}
UINT64 GpuResources::PooledBytes() const
{
    return impl_->pooledBytes;
}
UINT64 GpuResources::RetiredBytes() const
{
    UINT64 bytes = 0;
    for (const auto &entry : impl_->retired)
        bytes += impl_->AllocationBytes(entry.resource.Get());
    return bytes;
}
UINT64 GpuResources::PoolBudget() const
{
    return impl_->poolBudget;
}
void GpuResources::SetPoolBudget(UINT64 bytes)
{
    impl_->poolBudget = bytes;
    impl_->Trim(bytes);
}
void GpuResources::TrimPool(UINT64 keepBytes)
{
    impl_->Trim(keepBytes);
}

// Asset sharing and lifetime use the same resource manager as pass allocations.
TexHandle GpuResources::CreateTarget(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                                     D3D12_RESOURCE_STATES initState, const D3D12_CLEAR_VALUE *clearVal)
{
    return Alloc(dev->CreateTexture2DBuffer(w, h, fmt, flags, initState, clearVal));
}

std::pair<TexHandle, Texture &> GpuResources::CreateTargetRef(UINT w, UINT h, DXGI_FORMAT fmt,
                                                              D3D12_RESOURCE_FLAGS flags,
                                                              D3D12_RESOURCE_STATES initState,
                                                              const D3D12_CLEAR_VALUE *clearVal)
{
    TexHandle hnd = CreateTarget(w, h, fmt, flags, initState, clearVal);
    return {hnd, Get(hnd)};
}

TexHandle GpuResources::LoadTexture(ID3D12GraphicsCommandList *cl, UINT w, UINT h, DXGI_FORMAT fmt, UINT mips,
                                    const D3D12_SUBRESOURCE_DATA *subresData)
{
    return Alloc(dev->CreateTextureBufferFromData(cl, w, h, fmt, mips, subresData));
}

TexHandle GpuResources::LoadTextureShared(ID3D12GraphicsCommandList *cl, uint64_t assetId, UINT w, UINT h,
                                          DXGI_FORMAT fmt, UINT mips, const D3D12_SUBRESOURCE_DATA *subresData,
                                          uint32_t contentVariant)
{
    if (assetId == 0)
        return LoadTexture(cl, w, h, fmt, mips, subresData);
    const TextureCacheKey key{assetId, fmt, (uint32_t)mips, contentVariant};
    return LoadCachedTexture(key, cl, w, h, fmt, mips, subresData);
}

TexHandle GpuResources::FindTextureContent(const std::array<uint8_t, 32> &digest, UINT w, UINT h,
                                           DXGI_FORMAT format, UINT mips, uint32_t variant, float alphaCutoff)
{
    TextureCacheKey key{0, format, mips, variant, digest, w, h, alphaCutoff};
    auto it = impl_->texCache.find(key);
    if (it == impl_->texCache.end())
        return kInvalidTex;
    if (Alive(it->second))
    {
        ++impl_->textureCacheStats.hits;
        return it->second;
    }
    impl_->texCache.erase(it);
    return kInvalidTex;
}

TexHandle GpuResources::LoadTextureContent(const std::array<uint8_t, 32> &digest, ID3D12GraphicsCommandList *cl,
                                           UINT w, UINT h, DXGI_FORMAT format, UINT mips,
                                           const D3D12_SUBRESOURCE_DATA *data, uint32_t variant, float alphaCutoff)
{
    return LoadCachedTexture({0, format, mips, variant, digest, w, h, alphaCutoff}, cl, w, h, format, mips, data);
}

TexHandle GpuResources::FindTextureShared(uint64_t assetId, DXGI_FORMAT fmt, UINT mips, uint32_t contentVariant)
{
    if (assetId == 0)
        return kInvalidTex;
    const TextureCacheKey key{assetId, fmt, (uint32_t)mips, contentVariant};
    auto it = impl_->texCache.find(key);
    if (it == impl_->texCache.end())
        return kInvalidTex;
    if (Alive(it->second))
    {
        ++impl_->textureCacheStats.hits;
        return it->second;
    }
    impl_->texCache.erase(it);
    ++impl_->textureCacheStats.invalidated;
    return kInvalidTex;
}

TexHandle GpuResources::AcquireTextureShared(ID3D12GraphicsCommandList *cl, uint64_t assetId, UINT w, UINT h,
                                             DXGI_FORMAT fmt, UINT mips, const D3D12_SUBRESOURCE_DATA *subresData)
{
    const TexHandle hnd = LoadTextureShared(cl, assetId, w, h, fmt, mips, subresData);
    if (!hnd.Valid() || !AddTextureUser(hnd))
        return kInvalidTex;
    ++textureLifetimeStats.acquires;
    return hnd;
}

bool GpuResources::AddTextureUser(TexHandle h)
{
    if (!Alive(h))
    {
        ++textureLifetimeStats.rejectedReleases;
        return false;
    }
    ++impl_->slots[h.index].useCount;
    return true;
}

bool GpuResources::ReleaseTextureUser(TexHandle h, uint64_t lastUsedFence)
{
    if (h.index >= impl_->slots.size())
    {
        ++textureLifetimeStats.rejectedReleases;
        return false;
    }
    auto &s = impl_->slots[h.index];
    if (!s.alive || s.generation != h.generation || s.useCount == 0)
    {
        ++textureLifetimeStats.rejectedReleases;
        return false;
    }
    --s.useCount;
    ++textureLifetimeStats.releases;
    if (s.useCount > 0)
        return true;

    s.pendingFence = lastUsedFence;
    ++textureLifetimeStats.retires;
    Destroy(h, lastUsedFence);
    return true;
}

uint32_t GpuResources::TextureUseCount(TexHandle h) const
{
    return Alive(h) ? impl_->slots[h.index].useCount : 0;
}

size_t GpuResources::PendingTextureRetireCount() const
{
    return std::count_if(impl_->retired.begin(), impl_->retired.end(),
                         [](const auto &entry) { return entry.asset; });
}

size_t GpuResources::SweepTextureReleases(uint64_t completedFence)
{
    size_t released = 0;
    std::erase_if(impl_->retired,
                  [&](auto &entry)
                  {
                      if (!entry.asset || entry.fence > completedFence)
                          return false;
                      impl_->Cache(std::move(entry.resource), entry.depthClear);
                      ++released;
                      return true;
                  });
    textureLifetimeStats.sweeps += (uint64_t)released;
    if (released > 0)
    {
        printf("[TextureRetire] texture sweep: completedFence=%llu released=%zu pending=%zu\n",
               (unsigned long long)completedFence, released, PendingTextureRetireCount());
        fflush(stdout);
    }
    return released;
}

void GpuResources::PrintTextureLifetimeStats(const char *tag) const
{
    printf("[TextureRetire] %s texture-lifetime: acquires=%llu releases=%llu retires=%llu sweeps=%llu "
           "pendingRetire=%zu rejectedRelease=%llu\n",
           tag ? tag : "", (unsigned long long)textureLifetimeStats.acquires,
           (unsigned long long)textureLifetimeStats.releases, (unsigned long long)textureLifetimeStats.retires,
           (unsigned long long)textureLifetimeStats.sweeps, PendingTextureRetireCount(),
           (unsigned long long)textureLifetimeStats.rejectedReleases);
    fflush(stdout);
}

void GpuResources::PrintTextureCacheStats(const char *tag) const
{
    printf("[TextureCache] %s texture-cache: created=%llu uploads=%llu hits=%llu misses=%llu "
           "invalidated=%llu unique=%llu gpuBytes=%llu (%.2f MiB)\n",
           tag ? tag : "", (unsigned long long)impl_->textureCacheStats.created,
           (unsigned long long)impl_->textureCacheStats.uploads, (unsigned long long)impl_->textureCacheStats.hits,
           (unsigned long long)impl_->textureCacheStats.misses,
           (unsigned long long)impl_->textureCacheStats.invalidated,
           (unsigned long long)impl_->textureCacheStats.unique,
           (unsigned long long)impl_->textureCacheStats.gpuBytes,
           (double)impl_->textureCacheStats.gpuBytes / (1024.0 * 1024.0));
    fflush(stdout);
}

bool GpuResources::Alive(TexHandle h) const
{
    return h.index < impl_->slots.size() && impl_->slots[h.index].alive &&
           impl_->slots[h.index].generation == h.generation;
}

Texture &GpuResources::Get(TexHandle handle)
{
    if (!Alive(handle))
        throw std::runtime_error("Stale texture handle");
    return impl_->slots[handle.index].tex;
}

Texture *GpuResources::TryGet(TexHandle handle)
{
    return Alive(handle) ? &impl_->slots[handle.index].tex : nullptr;
}

const TextureCacheStats &GpuResources::TextureCache() const
{
    return impl_->textureCacheStats;
}

void GpuResources::Destroy(TexHandle h, uint64_t currentFence)
{
    if (!Alive(h))
        throw std::runtime_error("Destroy rejected stale texture handle");
    EraseTextureCacheHandle(h);
    impl_->textureCacheStats.unique = impl_->texCache.size();
    auto &s = impl_->slots[h.index];
    // Retain the resource before recycling the slot and advancing its generation.
    impl_->retired.push_back({currentFence, s.tex.res, true});
    dev->tracking.DetachTexture(s.tex);
    if (auto imported = impl_->imports.find(&s.tex); imported != impl_->imports.end())
    {
        if (auto storage = imported->second.lock())
        {
            impl_->Retire(storage->views);
            storage->alive = false;
        }
        impl_->imports.erase(imported);
    }
    s.tex = {};
    s.alive = false;
    s.useCount = 0;
    if (s.generation != UINT32_MAX)
    {
        ++s.generation;
        impl_->freeList.push_back(h.index);
    }
}

void GpuResources::Sweep(uint64_t fenceCompleted)
{
    SweepTextureReleases(fenceCompleted);
}

TexHandle GpuResources::LoadCachedTexture(const TextureCacheKey &key, ID3D12GraphicsCommandList *cl, UINT w, UINT h,
                                          DXGI_FORMAT fmt, UINT mips, const D3D12_SUBRESOURCE_DATA *subresData)
{
    auto it = impl_->texCache.find(key);
    if (it != impl_->texCache.end())
    {
        if (Alive(it->second))
        {
            ++impl_->textureCacheStats.hits;
            return it->second;
        }
        impl_->texCache.erase(it);
        ++impl_->textureCacheStats.invalidated;
    }
    ++impl_->textureCacheStats.misses;
    const TexHandle hnd = LoadTexture(cl, w, h, fmt, mips, subresData);
    impl_->texCache.emplace(key, hnd);
    ++impl_->textureCacheStats.created;
    ++impl_->textureCacheStats.uploads;
    impl_->textureCacheStats.unique = (uint64_t)impl_->texCache.size();
    impl_->textureCacheStats.gpuBytes += GpuTextureBytes(w, h, fmt, mips);
    return hnd;
}

void GpuResources::EraseTextureCacheHandle(TexHandle h)
{
    for (auto it = impl_->texCache.begin(); it != impl_->texCache.end();)
    {
        if (it->second == h)
        {
            if (Alive(h))
            {
                const auto &t = impl_->slots[h.index].tex;
                const auto bytes = GpuTextureBytes(t.width, t.height, it->first.format, it->first.mipLevels);
                impl_->textureCacheStats.gpuBytes -= (std::min)(impl_->textureCacheStats.gpuBytes, bytes);
            }
            it = impl_->texCache.erase(it);
        }
        else
            ++it;
    }
}

uint64_t GpuResources::BytesPerPixel(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return 16;
    case DXGI_FORMAT_R32_FLOAT:
        return 4;
    case DXGI_FORMAT_R8_UNORM:
        return 1;
    default:
        return 4;
    }
}

uint64_t GpuResources::GpuTextureBytes(UINT w, UINT h, DXGI_FORMAT fmt, UINT mips)
{
    uint64_t total = 0;
    for (UINT m = 0; m < mips; ++m)
    {
        const UINT mw = (w >> m) ? (w >> m) : 1u;
        const UINT mh = (h >> m) ? (h >> m) : 1u;
        total += (uint64_t)mw * mh * BytesPerPixel(fmt);
    }
    return total;
}

TexHandle GpuResources::Alloc(Texture &&t)
{
    uint32_t idx;
    if (!impl_->freeList.empty())
    {
        idx = impl_->freeList.back();
        impl_->freeList.pop_back();
    }
    else
    {
        idx = (uint32_t)impl_->slots.size();
        impl_->slots.push_back({});
    }
    impl_->slots[idx].tex = std::move(t);
    RegisterTextureStorage(impl_->slots[idx].tex);
    impl_->slots[idx].alive = true;
    impl_->slots[idx].useCount = 0;
    impl_->slots[idx].pendingFence = 0;
    return {idx, impl_->slots[idx].generation};
}

#include "Texture.h"

using Microsoft::WRL::ComPtr;
namespace
{
std::unordered_map<ID3D12Device *, ResourceStates *> owners;
bool ReadOnly(D3D12_RESOURCE_STATES s)
{
    constexpr UINT allowed = D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ;
    return s != 0 && (static_cast<UINT>(s) & ~allowed) == 0;
}
struct ResourceState
{
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    Texture *texture = nullptr;
    D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
    UINT64 size = 0;
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
    bool uavWrite = false;
    UINT64 usedSerial = 0;
};
enum class ViewKind
{
    Srv,
    Uav,
    Rtv,
    Dsv,
    Cbv
};
struct View
{
    ViewKind kind;
    ID3D12Resource *resource = nullptr;
    ID3D12Resource *counter = nullptr;
    bool hasDesc = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {};
};
struct SubmittedBatch
{
    UINT64 fence;
    std::vector<ComPtr<IUnknown>> resources;
};
} // namespace
struct ResourceStates::Impl
{
    ID3D12Device *device = nullptr;
    std::unordered_map<ID3D12Resource *, ResourceState> resources;
    std::map<D3D12_GPU_VIRTUAL_ADDRESS, ID3D12Resource *> addresses;
    std::unordered_map<SIZE_T, View> views;
    std::unordered_map<ID3D12RootSignature *, RootLayout> roots;
    std::vector<ComPtr<IUnknown>> used;
    UINT64 recordingSerial = 1;
    std::unordered_map<IUnknown *, ComPtr<IUnknown>> usedObjects;
    std::deque<SubmittedBatch> submitted;
    void Rewrite(SIZE_T cpu, const View &v)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle{cpu};
        switch (v.kind)
        {
        case ViewKind::Srv:
            device->CreateShaderResourceView(v.resource, v.hasDesc ? &v.srv : nullptr, handle);
            break;
        case ViewKind::Uav:
            device->CreateUnorderedAccessView(v.resource, v.counter, v.hasDesc ? &v.uav : nullptr, handle);
            break;
        case ViewKind::Rtv:
            device->CreateRenderTargetView(v.resource, v.hasDesc ? &v.rtv : nullptr, handle);
            break;
        case ViewKind::Dsv:
            device->CreateDepthStencilView(v.resource, v.hasDesc ? &v.dsv : nullptr, handle);
            break;
        case ViewKind::Cbv:
            device->CreateConstantBufferView(&v.cbv, handle);
            break;
        }
    }
};
ResourceStates::ResourceStates() : impl(std::make_unique<Impl>()) {}
void RelocateDescriptorHeap(ID3D12Device *device, ID3D12DescriptorHeap *previous, ID3D12DescriptorHeap *replacement)
{
    auto *owner = FindResourceStates(device);
    if (!owner)
        return;
    const auto description = previous->GetDesc();
    const auto stride = device->GetDescriptorHandleIncrementSize(description.Type);
    const auto begin = previous->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto end = begin + SIZE_T(description.NumDescriptors) * stride;
    const auto destination = replacement->GetCPUDescriptorHandleForHeapStart().ptr;
    std::vector<std::pair<SIZE_T, View>> views;
    for (const auto &[address, view] : owner->impl->views)
        if (address >= begin && address < end)
            views.emplace_back(destination + address - begin, view);
    for (const auto &[address, view] : views)
    {
        owner->impl->Rewrite(address, view);
        owner->impl->views[address] = view;
    }
    std::erase_if(owner->impl->views, [&](const auto &entry) { return entry.first >= begin && entry.first < end; });
}
void ForgetDescriptors(ID3D12Device *device, ID3D12DescriptorHeap *heap, UINT start, UINT count)
{
    auto *owner = FindResourceStates(device);
    if (!owner)
        return;
    const auto stride = device->GetDescriptorHandleIncrementSize(heap->GetDesc().Type);
    const auto begin = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(start) * stride;
    // Every registered view is at a descriptor-slot address. Reclaim only this
    // allocation's slots; scanning all views per table makes frame retirement
    // quadratic in the number of material bindings (especially costly in Debug).
    for (UINT i = 0; i < count; ++i)
        owner->impl->views.erase(begin + SIZE_T(i) * stride);
}
ResourceStates::~ResourceStates()
{
    if (impl->device && owners[impl->device] == this)
        owners.erase(impl->device);
}
void ResourceStates::Attach(ID3D12Device *device)
{
    impl->device = device;
    owners[device] = this;
}
ResourceStates *FindResourceStates(ID3D12Device *device)
{
    auto it = owners.find(device);
    return it == owners.end() ? nullptr : it->second;
}
void ResourceStates::Register(ID3D12Resource *resource, D3D12_RESOURCE_STATES state)
{
    if (!resource)
        return;
    ResourceState record;
    record.state = state;
    D3D12_HEAP_PROPERTIES props = {};
    D3D12_HEAP_FLAGS flags;
    if (SUCCEEDED(resource->GetHeapProperties(&props, &flags)))
        record.heap = props.Type;
    auto desc = resource->GetDesc();
    record.size = desc.Width;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        record.address = resource->GetGPUVirtualAddress();
        // Committed allocations cannot overlap while alive. Remove stale address
        // entries when the driver reuses all or part of a released allocation.
        auto next = impl->addresses.lower_bound(record.address);
        if (next != impl->addresses.begin())
        {
            auto previous = std::prev(next);
            auto old = impl->resources.find(previous->second);
            if (old != impl->resources.end() && previous->first + old->second.size > record.address)
                impl->addresses.erase(previous);
        }
        while (next != impl->addresses.end() && next->first - record.address < record.size)
            next = impl->addresses.erase(next);
        impl->addresses[record.address] = resource;
    }
    impl->resources[resource] = record;
}
void ResourceStates::ReportState(const ResourceUse &use)
{
    if (!use.resource)
        return;
    if (!impl->resources.contains(use.resource))
        Register(use.resource, use.state);
    auto &record = impl->resources.at(use.resource);
    record.state = use.state;
    record.uavWrite = use.write && use.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (record.texture)
        record.texture->state = use.state;
}
void ResourceStates::AttachTexture(Texture &texture)
{
    if (!texture.res)
        return;
    auto &resource = impl->resources[texture.res.Get()];
    resource.texture = &texture;
    resource.state = texture.state;
}
void ResourceStates::DetachTexture(Texture &texture)
{
    auto it = impl->resources.find(texture.res.Get());
    if (it != impl->resources.end() && it->second.texture == &texture)
        it->second.texture = nullptr;
}
void ResourceStates::Forget(ID3D12Resource *resource)
{
    if (auto it = impl->resources.find(resource); it != impl->resources.end())
    {
        if (it->second.address)
        {
            auto address = impl->addresses.find(it->second.address);
            if (address != impl->addresses.end() && address->second == resource)
                impl->addresses.erase(address);
        }
        impl->resources.erase(it);
    }
    // Descriptor metadata contains raw pointers for heap relocation/replay.
    // A completed allocation that leaves the cache must not leave stale views.
    std::erase_if(impl->views, [&](const auto &entry)
                  { return entry.second.resource == resource || entry.second.counter == resource; });
}
D3D12_RESOURCE_STATES ResourceStates::State(ID3D12Resource *resource) const
{
    auto it = impl->resources.find(resource);
    return it == impl->resources.end() ? D3D12_RESOURCE_STATE_COMMON : it->second.state;
}
void ResourceStates::ReplaceTexture(Texture &texture, ID3D12Resource *previous)
{
    Register(texture.res.Get(), texture.state);
    AttachTexture(texture);
    if (previous && previous != texture.res.Get())
    {
        const auto previousFormat = previous->GetDesc().Format;
        const auto replacementFormat = texture.res->GetDesc().Format;
        for (auto &[cpu, view] : impl->views)
            if (view.resource == previous)
            {
                // A typed target can change format when switching graphs (Normal
                // FLOAT <-> UNORM). Update its native-format views before replay:
                // recreating the old typed SRV on the new resource removes the device.
                if (view.hasDesc && previousFormat != replacementFormat)
                {
                    auto reformat = [&](DXGI_FORMAT &format)
                    {
                        if (format == previousFormat)
                            format = replacementFormat;
                    };
                    switch (view.kind)
                    {
                    case ViewKind::Srv:
                        reformat(view.srv.Format);
                        break;
                    case ViewKind::Uav:
                        reformat(view.uav.Format);
                        break;
                    case ViewKind::Rtv:
                        reformat(view.rtv.Format);
                        break;
                    case ViewKind::Dsv:
                        reformat(view.dsv.Format);
                        break;
                    case ViewKind::Cbv:
                        break;
                    }
                }
                view.resource = texture.res.Get();
                impl->Rewrite(cpu, view);
            }
        if (auto it = impl->resources.find(previous); it != impl->resources.end())
            it->second.texture = nullptr;
    }
}
void RegisterTextureStorage(Texture &texture)
{
    if (!texture.res)
        return;
    ComPtr<ID3D12Device> device;
    if (SUCCEEDED(texture.res->GetDevice(IID_PPV_ARGS(&device))))
        if (auto *owner = FindResourceStates(device.Get()))
            owner->AttachTexture(texture);
}
void ReplaceTextureStorage(Texture &texture, ID3D12Resource *previous)
{
    if (!texture.res)
        return;
    ComPtr<ID3D12Device> device;
    if (SUCCEEDED(texture.res->GetDevice(IID_PPV_ARGS(&device))))
        if (auto *owner = FindResourceStates(device.Get()))
            owner->ReplaceTexture(texture, previous);
}
void ResourceStates::Use(ID3D12GraphicsCommandList *cl, std::span<const ResourceUse> uses)
{
    // The GBuffer draw lists 17 uses before duplicate merging. Cover normal
    // raster/compute bindings without allocations; retain hashing for large batches.
    std::array<ResourceUse, 32> local;
    std::vector<ResourceUse> large;
    std::optional<std::unordered_map<ID3D12Resource *, size_t>> largeIndices;
    ResourceUse *combined = local.data();
    if (uses.size() > local.size())
    {
        large.resize(uses.size());
        combined = large.data();
        largeIndices.emplace();
        largeIndices->reserve(uses.size());
    }
    size_t count = 0;
    for (const auto &use : uses)
    {
        if (!use.resource)
            continue;
        size_t index = 0;
        if (largeIndices)
            index = largeIndices->try_emplace(use.resource, count).first->second;
        else
            while (index < count && combined[index].resource != use.resource)
                ++index;
        if (index == count)
            combined[count++] = use;
        else
        {
            auto &old = combined[index];
            if (old.state != use.state)
            {
                if (!old.write && !use.write && ReadOnly(old.state) && ReadOnly(use.state))
                    old.state = static_cast<D3D12_RESOURCE_STATES>(old.state | use.state);
                else
                    throw std::runtime_error("Conflicting read/write uses in one GPU operation");
            }
            old.write |= use.write;
        }
    }
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    for (const auto &use : std::span(combined, count))
    {
        auto *resource = use.resource;
        auto found = impl->resources.find(resource);
        if (found == impl->resources.end())
        {
            Register(resource, D3D12_RESOURCE_STATE_COMMON);
            found = impl->resources.find(resource);
        }
        auto &record = found->second;
        auto before = record.texture ? record.texture->state : record.state;
        auto after = use.state;
        if (record.usedSerial != impl->recordingSerial)
        {
            impl->used.emplace_back(resource);
            record.usedSerial = impl->recordingSerial;
        }
        if (record.heap == D3D12_HEAP_TYPE_UPLOAD || record.heap == D3D12_HEAP_TYPE_READBACK)
            continue;
        if (ReadOnly(before) && ReadOnly(after))
        {
            if ((before & after) == after)
                after = before;
            else
                after = static_cast<D3D12_RESOURCE_STATES>(before | after);
        }
        D3D12_RESOURCE_BARRIER barrier = {};
        if (before != after)
        {
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
            barriers.push_back(barrier);
            record.uavWrite = false;
        }
        else if (record.uavWrite && (after == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
                                     after == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE))
        {
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = resource;
            barriers.push_back(barrier);
        }
        record.state = after;
        if (record.texture)
            record.texture->state = after;
        record.uavWrite = use.write && (after == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
                                        after == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    }
    if (!barriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
}
void ResourceStates::Barrier(ID3D12GraphicsCommandList *cl, UINT count, const D3D12_RESOURCE_BARRIER *barriers)
{
    cl->ResourceBarrier(count, barriers);
    for (UINT i = 0; i < count; ++i)
    {
        const auto &b = barriers[i];
        auto *resource = b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b.Transition.pResource
                         : b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV      ? b.UAV.pResource
                                                                          : nullptr;
        if (!resource)
            continue;
        if (!impl->resources.contains(resource))
            Register(resource, b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b.Transition.StateBefore
                                                                                : D3D12_RESOURCE_STATE_COMMON);
        auto &record = impl->resources.at(resource);
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            record.state = b.Transition.StateAfter;
            if (record.texture)
                record.texture->state = record.state;
        }
        record.uavWrite = false;
    }
}
void ResourceStates::AddressUse(D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_RESOURCE_STATES state,
                                std::vector<ResourceUse> &uses)
{
    if (!address)
        return;
    auto it = impl->addresses.upper_bound(address);
    if (it == impl->addresses.begin())
        return;
    --it;
    auto resource = impl->resources.find(it->second);
    if (resource != impl->resources.end() && address - it->first < resource->second.size)
        uses.push_back({it->second,
                        resource->second.state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
                            ? D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
                            : state,
                        state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
}
RootLayout ResourceStates::Layout(ID3D12RootSignature *root) const
{
    auto it = impl->roots.find(root);
    return it == impl->roots.end() ? RootLayout{} : it->second;
}
void ResourceStates::KeepAlive(IUnknown *object)
{
    if (object)
        impl->usedObjects.try_emplace(object, object);
}
void ResourceStates::Submitted(UINT64 fence)
{
    if (impl->used.empty() && impl->usedObjects.empty())
        return;
    SubmittedBatch batch{fence, {}};
    batch.resources.reserve(impl->used.size() + impl->usedObjects.size());
    for (auto &resource : impl->used)
        batch.resources.push_back(std::move(resource));
    impl->used.clear();
    if (++impl->recordingSerial == 0)
    {
        for (auto &[_, record] : impl->resources)
            record.usedSerial = 0;
        impl->recordingSerial = 1;
    }
    for (auto &[_, object] : impl->usedObjects)
        batch.resources.push_back(std::move(object));
    impl->usedObjects.clear();
    impl->submitted.push_back(std::move(batch));
}
void ResourceStates::Collect(UINT64 completed)
{
    while (!impl->submitted.empty() && impl->submitted.front().fence <= completed)
        impl->submitted.pop_front();
}
size_t ResourceStates::TrackedCount() const
{
    return impl->resources.size();
}

void CreateSrv(ID3D12Device *device, ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
               D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    device->CreateShaderResourceView(resource, desc, h);
    if (auto *owner = FindResourceStates(device))
    {
        View v{ViewKind::Srv};
        v.resource = resource;
        v.hasDesc = desc != nullptr;
        if (desc)
            v.srv = *desc;
        owner->impl->views[h.ptr] = v;
    }
}
void CreateUav(ID3D12Device *device, ID3D12Resource *resource, ID3D12Resource *counter,
               const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    device->CreateUnorderedAccessView(resource, counter, desc, h);
    if (auto *owner = FindResourceStates(device))
    {
        View v{ViewKind::Uav};
        v.resource = resource;
        v.counter = counter;
        v.hasDesc = desc != nullptr;
        if (desc)
            v.uav = *desc;
        owner->impl->views[h.ptr] = v;
    }
}
void CreateRtv(ID3D12Device *device, ID3D12Resource *resource, const D3D12_RENDER_TARGET_VIEW_DESC *desc,
               D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    device->CreateRenderTargetView(resource, desc, h);
    if (auto *owner = FindResourceStates(device))
    {
        View v{ViewKind::Rtv};
        v.resource = resource;
        v.hasDesc = desc != nullptr;
        if (desc)
            v.rtv = *desc;
        owner->impl->views[h.ptr] = v;
    }
}
void CreateDsv(ID3D12Device *device, ID3D12Resource *resource, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
               D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    device->CreateDepthStencilView(resource, desc, h);
    if (auto *owner = FindResourceStates(device))
    {
        View v{ViewKind::Dsv};
        v.resource = resource;
        v.hasDesc = desc != nullptr;
        if (desc)
            v.dsv = *desc;
        owner->impl->views[h.ptr] = v;
    }
}
void CreateCbv(ID3D12Device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    device->CreateConstantBufferView(desc, h);
    if (auto *owner = FindResourceStates(device))
    {
        View v{ViewKind::Cbv};
        v.cbv = *desc;
        owner->impl->views[h.ptr] = v;
    }
}

HRESULT CreateRootSignature(ID3D12Device *device, UINT node, const void *bytes, SIZE_T size, REFIID iid, void **out)
{
    auto hr = device->CreateRootSignature(node, bytes, size, iid, out);
    if (SUCCEEDED(hr))
        if (auto *owner = FindResourceStates(device))
        {
            ComPtr<ID3D12RootSignatureDeserializer> deserializer;
            if (FAILED(D3D12CreateRootSignatureDeserializer(bytes, size, IID_PPV_ARGS(&deserializer))))
                throw std::runtime_error("Cannot decode managed root signature");
            const auto &desc = *deserializer->GetRootSignatureDesc();
            RootLayout layout;
            for (UINT n = 0; n < desc.NumParameters; ++n)
            {
                const auto &p = desc.pParameters[n];
                RootParameterLayout entry;
                entry.type = p.ParameterType;
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                    entry.ranges.assign(p.DescriptorTable.pDescriptorRanges,
                                        p.DescriptorTable.pDescriptorRanges +
                                            p.DescriptorTable.NumDescriptorRanges);
                else if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                {
                    entry.slot = p.Descriptor.ShaderRegister;
                    entry.space = p.Descriptor.RegisterSpace;
                }
                layout.parameters.push_back(std::move(entry));
            }
            owner->impl->roots[static_cast<ID3D12RootSignature *>(*out)] = std::move(layout);
        }
    return hr;
}

HRESULT CreateGpuResource(ID3D12Device *device, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
                          const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial,
                          const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out)
{
    auto hr = device->CreateCommittedResource(heap, flags, desc, initial, clear, iid, out);
    if (SUCCEEDED(hr))
        if (auto *owner = FindResourceStates(device))
            owner->Register(static_cast<ID3D12Resource *>(*out), initial);
    return hr;
}
