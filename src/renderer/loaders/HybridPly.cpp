#include "HybridAsset.h"
#include "GaussianLoader.h"
#include <bit>
#include <cctype>
#include <sstream>
#include <unordered_map>

namespace hybrid
{
namespace
{
using namespace gaussianply;
struct Header
{
    std::vector<PlyProp> fields;
    size_t count = 0, stride = 0;
    bool ascii = false, bigEndian = false;
};
Header ReadHeader(std::istream &f)
{
    Header h;
    std::string line, element;
    auto next = [&]
    {
        if (!std::getline(f, line))
            return false;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        return true;
    };
    if (!next() || line != "ply" || !next())
        throw std::runtime_error("Expected a PLY header");
    h.ascii = line == "format ascii 1.0";
    h.bigEndian = line == "format binary_big_endian 1.0";
    if (!h.ascii && !h.bigEndian && line != "format binary_little_endian 1.0")
        throw std::runtime_error("Unknown PLY encoding");
    size_t headerBytes = 0;
    while (next())
    {
        headerBytes += line.size() + 1;
        if (headerBytes > 1024 * 1024)
            throw std::runtime_error("PLY header exceeds 1 MiB");
        if (line == "end_header")
            break;
        std::istringstream words(line);
        std::string key;
        words >> key;
        if (key == "element")
        {
            uint64_t count;
            if (!(words >> element >> count))
                throw std::runtime_error("Invalid PLY element");
            if (element == "vertex")
            {
                if (h.count || !count || count > (UINT32_MAX - 16) / 64)
                    throw std::runtime_error("Invalid Gaussian count");
                h.count = size_t(count);
            }
            else if (!h.count && count)
                throw std::runtime_error("Expected PLY vertex data before other elements");
        }
        else if (key == "property" && element == "vertex")
        {
            std::string type, name;
            words >> type >> name;
            const auto t = ParsePlyType(type.c_str());
            if (t == PLY_BAD || name.empty())
                throw std::runtime_error("Unsupported PLY vertex attribute: " + type + " " + name);
            h.fields.push_back({name, t, int(h.stride)});
            h.stride += PlyTypeSize(t);
        }
    }
    if (line != "end_header" || !h.count || h.fields.empty())
        throw std::runtime_error("Incomplete Gaussian PLY header");
    return h;
}
std::string Key(std::string s)
{
    std::string out;
    for (unsigned char c : s)
        if (std::isalnum(c))
            out += char(std::tolower(c));
    return out;
}
float Decode(float x, Encoding e)
{
    if (!std::isfinite(x))
        throw std::runtime_error("Nonfinite Gaussian attribute");
    switch (e)
    {
    case Encoding::LogScale:
        return expf(x);
    case Encoding::Logit:
        return 1.f / (1.f + expf(-std::clamp(x, -80.f, 80.f)));
    case Encoding::Byte:
        return x / 255.f;
    case Encoding::SrgbByte:
        x /= 255.f;
        return x <= .04045f ? x / 12.92f : powf((x + .055f) / 1.055f, 2.4f);
    case Encoding::ShDC:
        return std::clamp(.5f + .2820947918f * x, 0.f, 1.f);
    default:
        return x;
    }
}
} // namespace
Schema Inspect(const std::filesystem::path &ply)
{
    std::ifstream f(ply, std::ios::binary);
    if (!f)
        throw std::runtime_error("Cannot open Gaussian PLY");
    auto header = ReadHeader(f);
    Schema s;
    s.points = uint32_t(header.count);
    std::unordered_map<std::string, std::string> names;
    for (auto &p : header.fields)
    {
        s.properties.push_back(p.name);
        auto [i, unique] = names.try_emplace(Key(p.name), p.name);
        if (!unique)
            i->second.clear(); // Do not guess when normalized spellings collide.
    }
    auto assign =
        [&](Semantic semantic, std::initializer_list<const char *> aliases, Encoding encoding = Encoding::Linear)
    {
        // Each alternative describes the order used by the renderer (in particular W X Y Z).
        auto &binding = s.bindings[size_t(semantic)];
        for (auto group : aliases)
        {
            std::istringstream tokens(group);
            std::array<std::string, 4> fields{};
            std::string token;
            int n = 0;
            bool matched = true;
            while (tokens >> token)
            {
                const auto it = names.find(Key(token));
                if (it == names.end() || it->second.empty())
                {
                    matched = false;
                    break;
                }
                fields[n++] = it->second;
            }
            if (matched)
            {
                binding = {fields, encoding};
                return true;
            }
        }
        return false;
    };
    assign(Semantic::Position,
           {"x y z", "position_x position_y position_z", "pos_x pos_y pos_z", "center_x center_y center_z",
            "means_0 means_1 means_2", "px py pz", "position_0 position_1 position_2"});
    const bool logs =
        assign(Semantic::Scale,
               {"scale_0 scale_1 scale_2", "scale_0 scale_1", "log_scale_x log_scale_y log_scale_z",
                "log_scale_x log_scale_y", "log_scale_0 log_scale_1 log_scale_2", "log_scale_0 log_scale_1"},
               Encoding::LogScale);
    if (!logs)
        assign(Semantic::Scale, {"scale_x scale_y scale_z", "scale_x scale_y", "radius_x radius_y radius_z",
                                 "radius_u radius_v", "sigma_x sigma_y"});
    assign(Semantic::Rotation, {"rot_0 rot_1 rot_2 rot_3", "qw qx qy qz", "rot_w rot_x rot_y rot_z",
                                "rotation_w rotation_x rotation_y rotation_z", "quat_w quat_x quat_y quat_z",
                                "quaternion_w quaternion_x quaternion_y quaternion_z"});
    s.materialRef = names.contains("oricolor0") && names.contains("metallic0") && names.contains("rot0");
    assign(Semantic::Opacity, {"opacity", "opacity_logit", "alpha", "transparency_alpha"},
           logs && names.contains("opacity") ? Encoding::Logit : Encoding::Linear);
    if (Key(s.bindings[size_t(Semantic::Opacity)].field[0]) == "opacitylogit")
        s.bindings[size_t(Semantic::Opacity)].encoding = Encoding::Logit;
    if (!assign(Semantic::Normal,
                {"normal_x normal_y normal_z", "normal_0 normal_1 normal_2", "norm_x norm_y norm_z"}) &&
        !s.materialRef)
        assign(Semantic::Normal, {"nx ny nz"});
    if (!assign(Semantic::Albedo, {"ori_color_0 ori_color_1 ori_color_2"}, Encoding::Logit) &&
        !assign(Semantic::Albedo,
                {"albedo_r albedo_g albedo_b", "albedo_0 albedo_1 albedo_2", "albedo_x albedo_y albedo_z",
                 "base_color_r base_color_g base_color_b", "base_color_0 base_color_1 base_color_2",
                 "diffuse_r diffuse_g diffuse_b", "color_r color_g color_b", "color_0 color_1 color_2",
                 "red green blue", "r g b"}))
        assign(Semantic::Albedo, {"f_dc_0 f_dc_1 f_dc_2"}, Encoding::ShDC);
    assign(Semantic::Roughness, {"roughness", "roughness_0", "rough", "material_roughness"},
           s.materialRef ? Encoding::Logit : Encoding::Linear);
    assign(Semantic::Metallic, {"metallic_0", "metallic", "metalness", "metal", "material_metallic"},
           s.materialRef ? Encoding::Logit : Encoding::Linear);
    for (auto channel : {Semantic::Opacity, Semantic::Albedo, Semantic::Roughness, Semantic::Metallic})
    {
        auto &b = s.bindings[size_t(channel)];
        for (const auto &p : header.fields)
            if (b.field[0] == p.name && p.type == PLY_UCHAR && b.encoding == Encoding::Linear)
                b.encoding = channel == Semantic::Albedo ? Encoding::SrgbByte : Encoding::Byte;
    }
    return s;
}

// This block can be loaded directly from a GLB bufferView, with the same 64-byte point layout as MGS1.
std::vector<uint8_t> EncodeSplats(const Inputs &in, const Schema &schema)
{
    std::ifstream f(in.ply, std::ios::binary);
    if (!f)
        throw std::runtime_error("Cannot read Gaussian PLY");
    const Header h = ReadHeader(f);
    std::array<std::array<int, 4>, size_t(Semantic::Count)> indices;
    for (size_t k = 0; k < indices.size(); ++k)
    {
        auto &group = indices[k];
        group.fill(-1);
        const auto &b = schema.bindings[k];
        const bool none = std::all_of(b.field.begin(), b.field.end(), [](auto &name) { return name.empty(); });
        if (channels[k].optional && none)
            continue;
        for (size_t j = 0; j < strlen(channels[k].components); ++j)
        {
            if (k == size_t(Semantic::Scale) && j == 2 && b.field[j].empty())
                continue;
            auto p = std::find_if(h.fields.begin(), h.fields.end(),
                                  [&](auto &field) { return field.name == b.field[j]; });
            if (p == h.fields.end())
                throw std::runtime_error(std::string("Select field for ") + channels[k].label + " " +
                                         channels[k].components[j]);
            if (std::find(group.begin(), group.begin() + j, int(p - h.fields.begin())) != group.begin() + j)
                throw std::runtime_error(std::string("Repeated field in ") + channels[k].label);
            group[j] = int(p - h.fields.begin());
        }
    }
    const auto dataStart = f.tellg();
    if (!h.ascii)
    {
        f.seekg(0, std::ios::end);
        if (f.tellg() - dataStart < std::streamoff(h.count * h.stride))
            throw std::runtime_error("Truncated Gaussian PLY");
        f.seekg(dataStart);
    }
    std::vector<uint8_t> out(16 + h.count * 64);
    const uint32_t header[]{0, uint32_t(h.count), 64, 0};
    memcpy(out.data(), header, 16);
    memcpy(out.data(), "MGS2", 4);
    std::vector<uint8_t> row(h.stride);
    std::vector<float> ascii(h.fields.size());
    for (size_t i = 0; i < h.count; ++i)
    {
        if (h.ascii)
        {
            for (auto &x : ascii)
                if (!(f >> x))
                    throw std::runtime_error("Invalid ASCII Gaussian vertex");
        }
        else if (!f.read(reinterpret_cast<char *>(row.data()), h.stride))
            throw std::runtime_error("Truncated Gaussian vertex");
        auto read = [&](Semantic semantic, int axis = 0)
        {
            auto ch = size_t(semantic);
            int col = indices[ch][axis];
            const auto &p = h.fields[col];
            float x;
            if (h.ascii)
                x = ascii[col];
            else if (h.bigEndian)
            {
                uint8_t b[8];
                std::reverse_copy(row.data() + p.offset, row.data() + p.offset + PlyTypeSize(p.type), b);
                x = ReadAsFloat(b, p.type);
            }
            else
                x = ReadAsFloat(row.data() + p.offset, p.type);
            return Decode(x, schema.bindings[ch].encoding);
        };
        auto scalar = [&](Semantic ch, int a = 0)
        {
            const float v = read(ch, a);
            if (!(v >= 0 && v <= 1))
                throw std::runtime_error(std::string(channels[size_t(ch)].label) +
                                         " is outside [0,1]; check its encoding");
            return v;
        };
        const float sign = in.mirrorZ ? -1.f : 1.f;
        XMFLOAT4 d[4];
        d[0] = {read(Semantic::Position, 0), read(Semantic::Position, 1), sign * read(Semantic::Position, 2),
                scalar(Semantic::Metallic)};
        auto q = XMVectorSet(read(Semantic::Rotation, 1), read(Semantic::Rotation, 2), read(Semantic::Rotation, 3),
                             read(Semantic::Rotation, 0));
        const float q2 = XMVectorGetX(XMVector4LengthSq(q));
        if (!(q2 > 1e-12f) || !std::isfinite(q2))
            throw std::runtime_error("Invalid Gaussian quaternion");
        const auto rotation = XMMatrixRotationQuaternion(XMQuaternionNormalize(q));
        float radii[]{read(Semantic::Scale, 0), read(Semantic::Scale, 1), 0};
        size_t u = 0, v = 1;
        if (indices[size_t(Semantic::Scale)][2] >= 0)
        {
            radii[2] = read(Semantic::Scale, 2);
            if (!(radii[2] > 0) || !std::isfinite(radii[2]))
                throw std::runtime_error("Invalid Gaussian third radius");
            if (radii[0] < radii[2] && radii[0] <= radii[1])
            {
                u = 1;
                v = 2;
            }
            else if (radii[1] < radii[2])
            {
                u = 2;
                v = 0;
            }
        }
        auto validRadius = [](float r) { return r > 0 && std::isnormal(r * r); };
        if (!validRadius(radii[u]) || !validRadius(radii[v]) || !(radii[0] > 0 && radii[1] > 0))
            throw std::runtime_error("Invalid Gaussian radius; check scale encoding");
        XMStoreFloat4(&d[1], rotation.r[u] * radii[u]);
        XMStoreFloat4(&d[2], rotation.r[v] * radii[v]);
        d[1].z *= sign;
        d[2].z *= sign;
        d[1].w = scalar(Semantic::Opacity);
        d[2].w = scalar(Semantic::Roughness);
        d[3] = {scalar(Semantic::Albedo, 0), scalar(Semantic::Albedo, 1), scalar(Semantic::Albedo, 2), 0};
        if (indices[size_t(Semantic::Normal)][0] >= 0)
            d[3].w = PackSurfelNormal(
                {read(Semantic::Normal, 0), read(Semantic::Normal, 1), sign * read(Semantic::Normal, 2)});
        memcpy(out.data() + 16 + i * 64, d, 64);
    }
    return out;
}
} // namespace hybrid
