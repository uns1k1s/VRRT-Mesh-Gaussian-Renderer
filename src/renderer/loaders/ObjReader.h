#pragma once
// Included after MeshData. OBJ indices belong to face corners: positions may have different UVs across seams.
#include <charconv>
#include <filesystem>
#include <sstream>
#include <string_view>

struct ObjReadResult
{
    bool loaded = false;
    size_t firstMissingUv = 0;
};
inline ObjReadResult ReadObj(const char *path, MeshData &out)
{
    std::ifstream file(std::filesystem::u8path(path));
    if (!file)
        return {};
    std::vector<XMFLOAT3> positions, normals, smooth;
    std::vector<XMFLOAT2> texcoords;
    using Corner = std::array<int, 3>;
    struct Hash
    {
        size_t operator()(const Corner &c) const
        {
            return size_t(c[0]) * 73856093u ^ size_t(c[1]) * 19349663u ^ size_t(c[2]) * 83492791u;
        }
    };
    std::unordered_map<Corner, uint32_t, Hash> lookup;
    std::vector<Corner> corners;
    MeshData mesh;
    std::string line;
    size_t lineNumber = 0, firstMissingUv = 0;
    auto invalid = [&]() -> std::runtime_error
    { return std::runtime_error("Invalid OBJ " + std::string(path) + " at line " + std::to_string(lineNumber)); };
    auto index = [&](std::string_view s, size_t count)
    {
        if (s.empty())
            return -1;
        int x = 0;
        auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), x);
        if (ec != std::errc{} || end != s.data() + s.size() || !x)
            throw invalid();
        x = x > 0 ? x - 1 : int(count) + x;
        if (x < 0 || size_t(x) >= count)
            throw invalid();
        return x;
    };
    while (std::getline(file, line))
    {
        ++lineNumber;
        std::istringstream stream(line);
        std::string kind;
        stream >> kind;
        if (kind == "v" || kind == "vn" || kind == "vt")
        {
            XMFLOAT3 v{};
            if (!(stream >> v.x >> v.y) || (kind != "vt" && !(stream >> v.z)) || !std::isfinite(v.x) ||
                !std::isfinite(v.y) || !std::isfinite(v.z))
                throw invalid();
            if (kind == "vt")
                texcoords.push_back({v.x, v.y});
            else if (kind == "vn")
                normals.push_back(v);
            else
            {
                positions.push_back(v);
                smooth.emplace_back(0, 0, 0);
            }
        }
        else if (kind == "f")
        {
            std::vector<uint32_t> polygon;
            std::string token;
            while (stream >> token && token[0] != '#')
            {
                std::string_view s(token);
                const auto first = s.find('/'), second = first == s.npos ? s.npos : s.find('/', first + 1);
                Corner c{index(s.substr(0, first), positions.size()), -1, -1};
                if (first != s.npos)
                    c[1] = index(s.substr(first + 1, second - first - 1), texcoords.size());
                if (second != s.npos)
                    c[2] = index(s.substr(second + 1), normals.size());
                if (c[0] < 0)
                    throw std::runtime_error("Missing OBJ position at line " + std::to_string(lineNumber));
                if (c[1] < 0 && !firstMissingUv)
                    firstMissingUv = lineNumber;
                const auto [it, added] = lookup.try_emplace(c, uint32_t(corners.size()));
                if (added)
                    corners.push_back(c);
                polygon.push_back(it->second);
            }
            if (polygon.size() < 3)
                throw invalid();
            for (size_t i = 2; i < polygon.size(); ++i)
            {
                const uint32_t tri[]{polygon[0], polygon[i - 1], polygon[i]};
                mesh.indicies.insert(mesh.indicies.end(), std::begin(tri), std::end(tri));
                const auto a = XMLoadFloat3(&positions[corners[tri[0]][0]]);
                const auto n = XMVector3Cross(XMLoadFloat3(&positions[corners[tri[1]][0]]) - a,
                                              XMLoadFloat3(&positions[corners[tri[2]][0]]) - a);
                for (auto id : tri)
                {
                    auto &v = smooth[corners[id][0]];
                    XMStoreFloat3(&v, XMLoadFloat3(&v) + n);
                }
            }
        }
    }
    if (corners.empty() || file.bad())
        return {};
    XMVECTOR center = XMVectorZero();
    for (auto &p : positions)
        center += XMLoadFloat3(&p);
    center /= float(positions.size());
    XMStoreFloat3(&mesh.center, center);
    mesh.vertices.reserve(corners.size());
    for (auto c : corners)
    {
        Vertex v{};
        v.pos = positions[c[0]];
        XMStoreFloat3(&v.normal, XMVector3Normalize(XMLoadFloat3(c[2] >= 0 ? &normals[c[2]] : &smooth[c[0]])));
        v.color = {.5f, .5f, .5f};
        if (c[1] >= 0)
            v.uv = texcoords[c[1]];
        mesh.vertices.push_back(v);
        mesh.raidus = (std::max)(mesh.raidus, XMVectorGetX(XMVector3Length(XMLoadFloat3(&v.pos) - center)));
    }
    out = std::move(mesh);
    return {true, firstMissingUv};
}
