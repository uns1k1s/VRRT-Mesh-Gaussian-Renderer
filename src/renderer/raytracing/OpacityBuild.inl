struct Resources
{
    ID3D12Device5 *device;
    ID3D12GraphicsCommandList4 *list;
    ResourceStates *states;
    uint64_t sceneIdentity, topology, material, bytes = 0;
    std::vector<ComPtr<ID3D12Resource>> owned, temporary;
    UINT64 resident = 0;
    ID3D12Resource *top = nullptr, *emitters = nullptr;
    struct ViewerTlas
    {
        ID3D12Resource *result = nullptr, *scratch = nullptr, *descs = nullptr;
        UINT instanceCount = 0;
        bool recorded = false;
    };
    ViewerTlas viewerTop, viewerEmitters;
    std::vector<UINT64> viewerBlas;
    UINT instanceUpdates = 0;
    Mode viewerMode = Mode::Off;
    ComPtr<ID3D12Resource> createBuffer(UINT64 n, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES heap = {type};
        D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 n,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_FLAG_NONE
                                                                : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> r;
        require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                                          IID_PPV_ARGS(&r))),
                "allocation");
        if (states && state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
            states->Register(r.Get(), state);
        auto size = device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
        bytes += size;
        return r;
    }
    ID3D12Resource *allocate(UINT64 n, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
    {
        const auto before = bytes;
        owned.push_back(createBuffer(n, type, state));
        resident += bytes - before;
        return owned.back().Get();
    }
    ID3D12Resource *allocateTemporary(UINT64 n, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
    {
        temporary.push_back(createBuffer(n, type, state));
        return temporary.back().Get();
    }
    template <class T> UINT64 upload(const std::vector<T> &v)
    {
        size_t n = v.size() * sizeof(T);
        auto r = allocateTemporary(n, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *dst;
        require(SUCCEEDED(r->Map(0, nullptr, &dst)), "upload");
        memcpy(dst, v.data(), n);
        r->Unmap(0, nullptr);
        return r->GetGPUVirtualAddress();
    }
    ID3D12Resource *record(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in)
    {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes = {};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &sizes);
        require(sizes.ResultDataMaxSizeInBytes != 0, "prebuild");
        auto r = allocate(sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b = {};
        b.Inputs = in;
        b.DestAccelerationStructureData = r->GetGPUVirtualAddress();
        if (sizes.ScratchDataSizeInBytes)
            b.ScratchAccelerationStructureData =
                allocateTemporary(sizes.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                  D3D12_RESOURCE_STATE_COMMON)
                    ->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = r;
        list->ResourceBarrier(1, &barrier);
        printf("[OMM] AS type=%u result=%llu scratch=%llu\n", in.Type, sizes.ResultDataMaxSizeInBytes,
               sizes.ScratchDataSizeInBytes);
        return r;
    }
    // TLAS refits can change instance descriptors but must keep their count.
    // Each frame writes only the slot whose previous fence the renderer has waited on.
    ID3D12Resource *recordViewerTlas(ViewerTlas &target,
                                     const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances, UINT frameIndex)
    {
        if (instances.empty())
        {
            target.instanceCount = 0;
            return nullptr;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        auto &inputs = build.Inputs;
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
                       D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        const UINT capacity = UINT(viewerBlas.size());
        const UINT64 slotBytes = UINT64(capacity) * sizeof(instances.front());
        if (!target.result)
        {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
            inputs.NumDescs = capacity;
            device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &sizes);
            require(sizes.ResultDataMaxSizeInBytes != 0, "viewer TLAS prebuild");
            target.scratch = allocate((std::max)(sizes.ScratchDataSizeInBytes, sizes.UpdateScratchDataSizeInBytes),
                                      D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            target.descs = allocate(2 * slotBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            target.result = allocate(sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        }
        const UINT64 slot = (frameIndex % 2) * slotBytes;
        void *mapped = nullptr;
        const D3D12_RANGE read{0, 0};
        require(SUCCEEDED(target.descs->Map(0, &read, &mapped)), "viewer TLAS instance upload");
        const size_t bytes = instances.size() * sizeof(instances.front());
        std::memcpy(static_cast<std::byte *>(mapped) + slot, instances.data(), bytes);
        const D3D12_RANGE written{SIZE_T(slot), SIZE_T(slot + bytes)};
        target.descs->Unmap(0, &written);

        inputs.NumDescs = UINT(instances.size());
        inputs.InstanceDescs = target.descs->GetGPUVirtualAddress() + slot;
        build.DestAccelerationStructureData = target.result->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = target.scratch->GetGPUVirtualAddress();
        if (target.instanceCount == inputs.NumDescs)
        {
            inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
        }
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type = barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[0].UAV.pResource = target.result;
        barriers[1].UAV.pResource = target.scratch;
        if (target.recorded)
            list->ResourceBarrier(2, barriers);
        list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        list->ResourceBarrier(1, barriers);
        target.instanceCount = inputs.NumDescs;
        target.recorded = true;
        return target.result;
    }

    void recordViewerInstances(const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &ordinary, UINT frameIndex)
    {
        auto instances = ordinary;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> lights;
        for (size_t i = 0; i < instances.size(); ++i)
        {
            auto &instance = instances[i];
            if (viewerBlas[i])
                instance.AccelerationStructure = viewerBlas[i];
            if ((instance.InstanceMask & 3u) == 3u && instance.AccelerationStructure)
                lights.push_back(instance);
        }
        top = recordViewerTlas(viewerTop, instances, frameIndex);
        emitters = recordViewerTlas(viewerEmitters, lights, frameIndex);
    }

    UINT64 attach(const MeshObject &obj, const Bake &bake)
    {
        const auto format = formatDXR();
        std::array<unsigned, 5> counts{};
        for (auto &d : bake.desc)
            counts.at(d.SubdivisionLevel)++;
        std::vector<D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY> hist;
        for (unsigned i = 0; i < counts.size(); i++)
            if (counts[i])
                hist.push_back({counts[i], i, format});
        D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC array = {
            UINT(hist.size()), hist.data(), upload(bake.data), {upload(bake.desc), 8}};
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
        in.NumDescs = 1;
        in.pOpacityMicromapArrayDesc = &array;
        D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC link = {};
        link.OpacityMicromapArray = record(in)->GetGPUVirtualAddress();
        link.OpacityMicromapIndexFormat = DXGI_FORMAT_R32_UINT;
        link.OpacityMicromapIndexBuffer = {upload(bake.indices), 4};
        D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC t = {};
        t.VertexBuffer = {obj.vbv.BufferLocation, obj.vbv.StrideInBytes};
        t.VertexCount = obj.geometry->vertexCount;
        t.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        t.IndexBuffer = obj.ibv.BufferLocation;
        t.IndexCount = obj.geometry->indexCount;
        t.IndexFormat = obj.ibv.Format;
        D3D12_RAYTRACING_GEOMETRY_DESC g = {};
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
        g.OmmTriangles = {&t, &link};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        in.pGeometryDescs = &g;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        return record(in)->GetGPUVirtualAddress();
    }
};
std::shared_ptr<Resources> build(ID3D12Device5 *device, ID3D12GraphicsCommandList4 *list, const Scene &scene,
                                 const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &original,
                                 GpuResources &resources, ResourceStates *states, UINT frameIndex)
{
    if (mode() == Mode::Off)
        return {};

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opt = {};
    const bool supported = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt, sizeof opt)) &&
                           opt.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
    if (viewerMip2() && !supported)
    {
        puts("[OMM] viewer fallback: DXR 1.2 unavailable");
        return {};
    }
    require(supported, "DXR 1.2 required");
    if (mode() == Mode::Aware)
    {
        puts("[OMM] aware, ordinary AS");
        return {};
    }
    auto start = std::chrono::steady_clock::now();
    auto r = std::make_shared<Resources>();
    r->device = device;
    r->list = list;
    r->states = states;
    r->sceneIdentity = scene.Identity();
    r->topology = scene.topologyVersion;
    r->material = scene.materialVersion;
    auto instances = original;
    if (viewerMip2())
        r->viewerBlas.resize(instances.size());
    unsigned covered = 0, masks = 0;
    require(instances.size() == scene.ObjectCount(), "instance count");
    struct MaskInput
    {
        size_t instance;
        const AlphaSource *alpha;
    };
    std::vector<MaskInput> maskInputs;
    for (size_t i = 0; i < instances.size(); i++)
    {
        const auto &obj = scene.ObjectAt(i);
        if (obj.materialIndex >= scene.materials.size())
            continue;
        auto &mat = scene.materials[obj.materialIndex];
        if (mat.alphaMode != 1)
            continue;
        masks++;
        const auto *tex = resources.TryGet(mat.basecolor);
        const AlphaSource *alpha =
            tex && tex->opacityAlphaVersion == tex->contentVersion ? tex->opacityAlpha.get() : nullptr;
        const float factor = mat.baseColorFactor.w;
        if ((!singleMip() && (instances[i].InstanceMask != 1u || mat.dielectric.transmission > 0 || mat.Emits())) ||
            obj.rayProxy || !(mat.flags & 1) ||
            !(factor > 0 && factor <= 1 && mat.alphaCutoff > 0 && mat.alphaCutoff <= factor) || !alpha ||
            alpha->levels.empty() || obj.ibv.Format != DXGI_FORMAT_R32_UINT ||
            obj.mesh.vertices.size() != obj.geometry->vertexCount ||
            obj.mesh.indicies.size() != obj.geometry->indexCount)
        {
            if (viewerMip2())
            {
                printf("[OMM] MASK object %zu uses software Alpha Test\n", i);
                continue;
            }
            require(!singleMip(), "unsupported MASK in Mip 0 scene");
            continue;
        }
        maskInputs.push_back({i, alpha});
    }
    try
    {
        std::map<const AlphaSource *, Chain> decoded;
        for (const auto &input : maskInputs)
        {
            const size_t i = input.instance;
            const auto &obj = scene.ObjectAt(i);
            const auto &mat = scene.materials[obj.materialIndex];
            const float factor = mat.baseColorFactor.w;
            printf("[OMM] mask=%zu material=%u triangles=%u factor=%g cutoff=%g\n", i, obj.materialIndex,
                   obj.geometry->indexCount / 3, factor, mat.alphaCutoff);
            auto [it, inserted] = decoded.try_emplace(input.alpha);
            if (inserted)
                it->second = DecodeAlpha(*input.alpha);
            const auto &chain = it->second;
            for (unsigned j = 0; j < chain.size(); j++)
            {
                auto &m = chain[j];
                size_t pass = 0;
                for (float a : m.alpha)
                    pass += a * factor >= mat.alphaCutoff;
                printf("[OMM] mip object=%zu level=%u width=%u height=%u pass=%zu total=%zu\n", i, j, m.w, m.h,
                       pass, m.alpha.size());
            }
            fflush(stdout);
            Bake b;
            auto begin = std::chrono::steady_clock::now();
            bakeStatic(b, obj, mat, chain);
            printf("[OMM] bake object=%zu ms=%.3f descriptors=%zu indices=%zu\n", i,
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count(),
                   b.desc.size(), b.indices.size());
            printf("[OMM] states object=%zu T=%llu O=%llu UT=%llu UO=%llu raw=%zu\n", i, b.counts[0], b.counts[1],
                   b.counts[2], b.counts[3], 4 * b.data.size());
            if (!singleMip() && !b.counts[0] && !b.counts[1])
                continue;
            instances[i].AccelerationStructure = r->attach(obj, b);
            if (viewerMip2())
                r->viewerBlas[i] = instances[i].AccelerationStructure;
            covered++;
        }
        if (covered && viewerMip2())
        {
            r->recordViewerInstances(original, frameIndex);
            r->viewerMode = covered == masks ? Mode::Mip2 : Mode::Mixed;
        }
        else if (covered)
        {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {};
            in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            in.NumDescs = UINT(instances.size());
            in.InstanceDescs = r->upload(instances);
            r->top = r->record(in);
            if (singleMip())
            {
                require(covered == masks, "partial MASK coverage");
                // Preserve the ordinary emitter TLAS membership and instance IDs.
                std::vector<D3D12_RAYTRACING_INSTANCE_DESC> lights;
                for (const auto &instance : instances)
                    if ((instance.InstanceMask & 3u) == 3u && instance.AccelerationStructure)
                        lights.push_back(instance);
                if (!lights.empty())
                {
                    in.NumDescs = UINT(lights.size());
                    in.InstanceDescs = r->upload(lights);
                    r->emitters = r->record(in);
                }
            }
        }
        printf("[OMM] linked=%u masks=%u extraAllocated=%llu cpuBakeAndRecordMs=%.3f\n", covered, masks, r->bytes,
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        fflush(stdout);
        if (!viewerMip2())
            require(!masks || covered, "no eligible MASK");
        // Without a linked TLAS all dynamic updates use the ordinary scene.
        return covered ? r : nullptr;
    }
    catch (const std::runtime_error &error)
    {
        if (!viewerMip2())
            throw;
        // Earlier OMM commands may reference these allocations. Keep them alive
        // until this submission completes, while rendering with the ordinary AS.
        r->top = r->emitters = nullptr;
        fprintf(stderr, "[OMM] viewer fallback: %s\n", error.what());
        return r;
    }
}
ID3D12Resource *lights(const std::shared_ptr<Resources> &r)
{
    return r ? r->emitters : nullptr;
}
ID3D12Resource *tlas(const std::shared_ptr<Resources> &r)
{
    return r ? r->top : nullptr;
}
Mode linkedMode(const std::shared_ptr<Resources> &r)
{
    return r && r->top ? r->viewerMode : Mode::Off;
}
bool updateInstances(const std::shared_ptr<Resources> &r, ID3D12GraphicsCommandList4 *list, UINT frameIndex,
                     const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances)
{
    if (!r || r->viewerBlas.size() != instances.size())
        return false;
    try
    {
        r->list = list;
        r->recordViewerInstances(instances, frameIndex);
        if (++r->instanceUpdates == 1 || r->instanceUpdates % 120 == 0)
            printf("[OMM] TLAS instance updates=%u (OMM arrays and BLAS reused)\n", r->instanceUpdates);
        return true;
    }
    catch (const std::runtime_error &error)
    {
        fprintf(stderr, "[OMM] viewer fallback: %s\n", error.what());
        return false;
    }
}
void retireUploads(const std::shared_ptr<Resources> &r)
{
    if (!r)
        return;
    r->temporary.clear();
    printf("[OMM] resident=%llu after build fence\n", r->resident);
    fflush(stdout);
}
void forgetStates(const std::shared_ptr<Resources> &r)
{
    if (r && r->states)
        for (const auto &resource : r->owned)
            r->states->Forget(resource.Get());
}
void validateScene(const std::shared_ptr<Resources> &r, const Scene &scene)
{
    if (r)
        require(scene.Identity() == r->sceneIdentity && scene.topologyVersion == r->topology &&
                    scene.materialVersion == r->material,
                "static study only, restart after edits");
}
}
