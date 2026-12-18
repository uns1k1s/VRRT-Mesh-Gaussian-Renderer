#include "HybridAsset.h"
#include "MeshLoader.h"
#include "../../stb_image.h"
#include "../../tinygltf/stb_image_write.h"
#include "../../tinygltf/json.hpp"
#include <windows.h>
#include <span>
#include <system_error>

namespace hybrid
{
std::vector<uint8_t> EncodeSplats(const Inputs &, const Schema &);
namespace
{
using Json = nlohmann::json;
using Bytes = std::vector<uint8_t>;
struct Picture
{
    int width = 0, height = 0, channels = 0;
    Bytes pixels;
};
Picture ReadPicture(const std::filesystem::path &path, int channels)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto n = file.tellg();
    if (n <= 0 || n > INT_MAX)
        throw std::runtime_error("Cannot read material texture: " + path.filename().string());
    Bytes source(static_cast<size_t>(n));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(source.data()), n))
        throw std::runtime_error("Incomplete texture");
    Picture pic;
    pic.channels = channels;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> p(
        stbi_load_from_memory(source.data(), int(n), &pic.width, &pic.height, nullptr, channels), stbi_image_free);
    if (!p)
        throw std::runtime_error("Unsupported or invalid material image: " + path.filename().string());
    pic.pixels.assign(p.get(), p.get() + size_t(pic.width) * pic.height * channels);
    return pic;
}
Bytes PNG(const Picture &p)
{
    Bytes bytes;
    auto append = [](void *ctx, void *data, int n)
    {
        auto &b = *static_cast<Bytes *>(ctx);
        const auto *src = static_cast<uint8_t *>(data);
        b.insert(b.end(), src, src + n);
    };
    if (!stbi_write_png_to_func(append, &bytes, p.width, p.height, p.channels, p.pixels.data(),
                                p.width * p.channels))
        throw std::runtime_error("PNG encoding failed");
    return bytes;
}
// glTF stores these two scalar maps in one image. Sample in UV space if their source sizes differ.
uint8_t MaskAt(const Picture &p, int x, int y, int width, int height)
{
    if (p.width == width && p.height == height)
        return p.pixels[size_t(y) * width + x];
    const float sx = (x + .5f) * p.width / width - .5f, sy = (y + .5f) * p.height / height - .5f;
    const int ix = int(floorf(sx)), iy = int(floorf(sy));
    auto tap = [&](int col, int row)
    { return float(p.pixels[size_t((row + p.height) % p.height) * p.width + (col + p.width) % p.width]); };
    const float tx = sx - ix, ty = sy - iy;
    return uint8_t(std::lround(std::lerp(std::lerp(tap(ix, iy), tap(ix + 1, iy), tx),
                                         std::lerp(tap(ix, iy + 1), tap(ix + 1, iy + 1), tx), ty)));
}
struct Document
{
    Json root;
    Bytes binary;
    int View(std::span<const uint8_t> data)
    {
        binary.resize((binary.size() + 3) & ~size_t(3), 0);
        if (data.size() > UINT32_MAX - binary.size())
            throw std::runtime_error("Hybrid asset exceeds the GLB size limit");
        auto &views = root["bufferViews"];
        views.push_back({{"buffer", 0}, {"byteOffset", binary.size()}, {"byteLength", data.size()}});
        binary.insert(binary.end(), data.begin(), data.end());
        return int(views.size() - 1);
    }
    template <class T> int Accessor(const std::vector<T> &values, const char *type, int component)
    {
        int v = View({reinterpret_cast<const uint8_t *>(values.data()), values.size() * sizeof(T)});
        auto &a = root["accessors"];
        a.push_back({{"bufferView", v}, {"count", values.size()}, {"componentType", component}, {"type", type}});
        return int(a.size() - 1);
    }
    int Texture(const Picture &p)
    {
        int view = View(PNG(p));
        auto &images = root["images"];
        images.push_back({{"bufferView", view}, {"mimeType", "image/png"}});
        auto &textures = root["textures"];
        textures.push_back({{"source", images.size() - 1}});
        return int(textures.size() - 1);
    }
    void Save(const std::filesystem::path &dst)
    {
        root["buffers"] = Json::array({{{"byteLength", binary.size()}}});
        std::string json = root.dump();
        json.resize((json.size() + 3) & ~size_t(3), ' ');
        binary.resize((binary.size() + 3) & ~size_t(3), 0);
        const size_t total = 28 + json.size() + binary.size();
        if (total > UINT32_MAX)
            throw std::runtime_error("GLB exceeds four GiB");
        wchar_t temp[MAX_PATH]{};
        auto folder = std::filesystem::absolute(dst).parent_path();
        if (!GetTempFileNameW(folder.c_str(), L"mgs", 0, temp))
            throw std::system_error(int(GetLastError()), std::system_category(), "Cannot create temporary GLB");
        struct Temp
        {
            const wchar_t *path;
            ~Temp() { DeleteFileW(path); }
        } cleanup{temp};
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        const uint32_t head[]{0x46546c67, 2, uint32_t(total), uint32_t(json.size()), 0x4e4f534a};
        const uint32_t binHead[]{uint32_t(binary.size()), 0x004e4942};
        out.write(reinterpret_cast<const char *>(head), sizeof(head));
        out.write(json.data(), json.size());
        out.write(reinterpret_cast<const char *>(binHead), sizeof(binHead));
        out.write(reinterpret_cast<const char *>(binary.data()), binary.size());
        out.close();
        if (!MoveFileExW(temp, dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::system_error(int(GetLastError()), std::system_category(), "Cannot save GLB");
    }
};
} // namespace
void Write(const Inputs &in, const Schema &mapping, const std::filesystem::path &output)
{
    auto ext = output.extension().wstring();
    if (_wcsicmp(ext.c_str(), L".glb") != 0)
        throw std::runtime_error("Use .glb for the output file");
    for (const auto *p : {&in.ply, &in.mesh, &in.albedo, &in.roughness, &in.metallic})
    {
        if (p->empty())
            throw std::runtime_error("Select the PLY, OBJ and all three material textures");
        if (std::filesystem::exists(output) && std::filesystem::equivalent(*p, output))
            throw std::runtime_error("Choose a different file for output");
    }
    const auto u8 = in.mesh.u8string();
    MeshData mesh;
    const auto obj = ReadObj(reinterpret_cast<const char *>(u8.c_str()), mesh);
    if (!obj.loaded)
        throw std::runtime_error("Could not read a UV-mapped OBJ proxy");
    if (obj.firstMissingUv)
        throw std::runtime_error("Missing OBJ proxy UV at line " + std::to_string(obj.firstMissingUv));
    Document doc;
    auto &r = doc.root;
    r["asset"] = {{"version", "2.0"}, {"generator", "D3D12Hello Hybrid Asset"}};
    r["asset"]["extras"]["materialRefSurfelBufferView"] = doc.View(EncodeSplats(in, mapping));
    std::vector<XMFLOAT3> positions, normals;
    std::vector<XMFLOAT2> uvs;
    XMFLOAT3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (auto &v : mesh.vertices)
    {
        auto p = v.pos, n = v.normal;
        if (in.mirrorZ)
        {
            p.z = -p.z;
            n.z = -n.z;
        }
        positions.push_back(p);
        normals.push_back(n);
        uvs.push_back({v.uv.x, 1 - v.uv.y});
        XMStoreFloat3(&lo, XMVectorMin(XMLoadFloat3(&lo), XMLoadFloat3(&p)));
        XMStoreFloat3(&hi, XMVectorMax(XMLoadFloat3(&hi), XMLoadFloat3(&p)));
    }
    if (in.mirrorZ)
        for (size_t i = 0; i < mesh.indicies.size(); i += 3)
            std::swap(mesh.indicies[i + 1], mesh.indicies[i + 2]);
    const int pos = doc.Accessor(positions, "VEC3", 5126);
    r["accessors"][pos]["min"] = {lo.x, lo.y, lo.z};
    r["accessors"][pos]["max"] = {hi.x, hi.y, hi.z};
    const int norm = doc.Accessor(normals, "VEC3", 5126), uv = doc.Accessor(uvs, "VEC2", 5126);
    const int idx = doc.Accessor(mesh.indicies, "SCALAR", 5125);
    const Json primitive = {{"attributes", {{"POSITION", pos}, {"NORMAL", norm}, {"TEXCOORD_0", uv}}},
                            {"indices", idx},
                            {"material", 0}};
    r["meshes"] = Json::array({{{"primitives", Json::array({primitive})}}});
    const auto nodeName = output.stem().u8string();
    r["nodes"] = Json::array({{{"mesh", 0}, {"name", reinterpret_cast<const char *>(nodeName.c_str())}}});
    r["scene"] = 0;
    r["scenes"] = Json::array({{{"nodes", {0}}}});
    auto base = ReadPicture(in.albedo, 3);
    if (in.linearAlbedoTexture)
    {
        uint8_t lut[256];
        for (int i = 0; i < 256; ++i)
        {
            float v = i / 255.f;
            lut[i] = uint8_t(std::lround(255 * (v <= .0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - .055f)));
        }
        for (auto &v : base.pixels)
            v = lut[v];
    }
    const int baseTexture = doc.Texture(base);
    auto rough = ReadPicture(in.roughness, 1), metal = ReadPicture(in.metallic, 1);
    const int width = (std::max)(rough.width, metal.width), height = (std::max)(rough.height, metal.height);
    if (uint64_t(width) * height * 3 > INT_MAX)
        throw std::runtime_error("Combined PBR texture is too large");
    Picture mr{width, height, 3, Bytes(size_t(width) * height * 3)};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            auto *pixel = mr.pixels.data() + (size_t(y) * width + x) * 3;
            pixel[0] = 255;
            pixel[1] = MaskAt(rough, x, y, width, height);
            pixel[2] = MaskAt(metal, x, y, width, height);
        }
    const int mrTexture = doc.Texture(mr);
    r["materials"] = Json::array({{{"pbrMetallicRoughness",
                                    {{"baseColorTexture", {{"index", baseTexture}}},
                                     {"metallicRoughnessTexture", {{"index", mrTexture}}}}}}});
    doc.Save(output);
}
} // namespace hybrid
