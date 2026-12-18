// Trust only local files keyed by the exact static bake inputs. The digest
// also covers the output, so a partial file or wrong-key copy cannot be used.
struct Digest
{
    BCRYPT_HASH_HANDLE h{};
    Digest()
    {
        require(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0) >= 0, "SHA256 init");
    }
    ~Digest() { BCryptDestroyHash(h); }
    void add(const void *p, size_t n)
    {
        require(n <= UINT32_MAX && (!n || BCryptHashData(h, (PUCHAR)p, ULONG(n), 0) >= 0), "SHA256 data");
    }
    template <class T> void value(const T &x) { add(&x, sizeof x); }
    template <class T> void array(const std::vector<T> &v)
    {
        value(v.size());
        add(v.data(), sizeof(T) * v.size());
    }
    std::string finish()
    {
        unsigned char bytes[32];
        require(BCryptFinishHash(h, bytes, 32, 0) >= 0, "SHA256 finish");
        std::string s;
        for (auto b : bytes)
        {
            s += "0123456789abcdef"[b >> 4];
            s += "0123456789abcdef"[b & 15];
        }
        return s;
    }
};
static void bakeStatic(Bake &b, const MeshObject &obj, const Material &mat, const Chain &chain)
{
    std::filesystem::path folder;
    if (viewerMip2())
    {
        wchar_t local[MAX_PATH];
        const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        if (length && length < MAX_PATH)
            folder = std::filesystem::path(local) / "FastVRRT" / "Opacity";
    }
    if (folder.empty())
    {
        b.run(obj, mat, chain);
        return;
    }
    Digest d;
    d.value("fc55a508ed9786ccaa21d99877142d47504ac994/OC1-4/dynamic2/max4/wrap-linear/srgb8-alpha/all-visible-mips/"
            "guard1/GE-margin005/v1");
    if (singleMip())
    {
        d.value("mip0-v1");
        d.value(mode());
    }
    d.value(mat.alphaMode);
    d.value(mat.flags);
    d.value(mat.alphaCutoff);
    d.value(mat.baseColorFactor.w);
    d.array(obj.mesh.vertices);
    d.array(obj.mesh.indicies);
    for (auto &m : chain)
    {
        d.value(m.w);
        d.value(m.h);
        d.array(m.alpha);
    }
    auto key = d.finish();
    std::filesystem::create_directories(folder);
    auto path = std::filesystem::path(folder) / (key + ".omm");
    auto checksum = [&]()
    {
        Digest c;
        c.add(key.data(), key.size());
        c.value(b.counts);
        c.array(b.data);
        c.array(b.indices);
        c.array(b.desc);
        return c.finish();
    };
    const size_t triangles = obj.mesh.indicies.size() / 3;
    if (std::ifstream in(path, std::ios::binary); in)
    {
        auto get = [&](void *p, size_t n) { require(!n || bool(in.read((char *)p, n)), "short OMM cache"); };
        auto read = [&](auto &v, size_t maxCount)
        {
            size_t n;
            get(&n, sizeof n);
            require(n <= maxCount, "cache bounds");
            v.resize(n);
            get(v.data(), sizeof(v[0]) * n);
        };
        get(b.counts, sizeof b.counts);
        read(b.data, 16 * triangles);
        read(b.indices, triangles);
        read(b.desc, triangles);
        std::string expected(64, ' ');
        get(expected.data(), 64);
        require(expected == checksum() && in.peek() == EOF, "OMM cache checksum mismatch");
        printf("[OMM] cache hit %s\n", key.c_str());
        return;
    }
    b.run(obj, mat, chain);
    auto tmp = path;
    tmp += std::to_string(GetCurrentProcessId()) + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    auto put = [&](const void *p, size_t n)
    {
        if (n)
            out.write((const char *)p, n);
    };
    auto write = [&](auto &v)
    {
        size_t n = v.size();
        put(&n, sizeof n);
        put(v.data(), sizeof(v[0]) * n);
    };
    put(b.counts, sizeof b.counts);
    write(b.data);
    write(b.indices);
    write(b.desc);
    put(checksum().data(), 64);
    out.close();
    require(bool(out), "OMM cache write");
    std::filesystem::rename(tmp, path);
    printf("[OMM] cache miss %s\n", key.c_str());
}
