// renderer/GaussianLoader.h
#pragma once
#include <DirectXMath.h>
#include <DirectXCollision.h>
#include <wrl.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <span>
#include <algorithm>
#include <stdexcept>
using namespace DirectX;
using Microsoft::WRL::ComPtr;

struct GaussianCloud
{
    bool materialSurfels = false;
    bool hasShadingNormals = false;
    BoundingBox materialCenterBounds{}; // World-space centers in the uploaded material cloud.
    std::vector<XMFLOAT4> pos;
    std::vector<float> cov3d;
    std::vector<XMFLOAT4> shDC;
    std::vector<float> shRest;
    std::vector<float> opacity;
    uint32_t count = 0;
    ComPtr<ID3D12Resource> bufPos, bufCov3d, bufShDC, bufShRest, bufOpacity;
    int srvPos = -1, srvCov3d = -1, srvShDC = -1, srvShRest = -1, srvOpacity = -1;
};

// Exported by prepare_materialref.py. In material mode the five existing
// input buffers hold center/metal, covariance, linear albedo/roughness,
// two inverse tangent vectors and opacity. No trained SH is needed.
// Octahedral direction stored as an exact integer in an otherwise unused float.
// Zero means use the surfel plane. Both lanes use 11 bits.
inline float PackSurfelNormal(XMFLOAT3 n)
{
    const float l = fabsf(n.x) + fabsf(n.y) + fabsf(n.z);
    if (!(l > 1e-12f))
        return 0;
    float x = n.x / l, y = n.y / l;
    if (n.z < 0)
    {
        const float oldX = x;
        x = copysignf(1 - fabsf(y), x);
        y = copysignf(1 - fabsf(oldX), y);
    }
    const auto quantize = [](float v)
    { return uint32_t(std::lround((std::clamp)(v * .5f + .5f, 0.f, 1.f) * 2047.f)); };
    return float(1 + quantize(x) + (quantize(y) << 11));
}
inline XMVECTOR UnpackSurfelNormal(float value)
{
    const uint32_t bits = uint32_t(value) - 1;
    float x = float(bits & 2047) * (2.f / 2047) - 1, y = float(bits >> 11) * (2.f / 2047) - 1;
    const float z = 1 - fabsf(x) - fabsf(y);
    const float t = (std::max)(-z, 0.f);
    return XMVector3Normalize(XMVectorSet(x - copysignf(t, x), y - copysignf(t, y), z, 0));
}
inline GaussianCloud DecodeMaterialSurfels(std::span<const uint8_t> bytes)
{
    uint32_t header[4]{};
    if (bytes.size() >= sizeof(header))
        memcpy(header, bytes.data(), sizeof(header));
    const uint32_t n = header[1];
    const bool normals = memcmp(header, "MGS2", 4) == 0;
    if ((!normals && memcmp(header, "MGS1", 4)) || !n || header[2] != 64 || bytes.size() != 16ull + 64ull * n)
        throw std::runtime_error("Invalid MaterialRefGS surfel payload");
    GaussianCloud cloud;
    cloud.materialSurfels = true;
    cloud.count = n;
    cloud.pos.resize(n);
    cloud.shDC.resize(n);
    cloud.opacity.resize(n);
    cloud.cov3d.resize(size_t(n) * 9);
    cloud.shRest.resize(size_t(n) * 8);
    for (size_t i = 0; i < n; ++i)
    {
        XMFLOAT4 data[4];
        memcpy(data, bytes.data() + 16 + 64 * i, sizeof(data));
        for (const auto &v : data)
            if (XMVector4IsNaN(XMLoadFloat4(&v)) || XMVector4IsInfinite(XMLoadFloat4(&v)))
                throw std::runtime_error("Nonfinite MaterialRefGS surfel");
        const auto u = XMLoadFloat4(&data[1]), v = XMLoadFloat4(&data[2]);
        const float uu = XMVectorGetX(XMVector3LengthSq(u)), vv = XMVectorGetX(XMVector3LengthSq(v));
        if (!(uu > 0 && vv > 0))
            throw std::runtime_error("Invalid MaterialRefGS tangent axes");
        cloud.pos[i] = data[0];
        cloud.shDC[i] = data[3];
        cloud.shDC[i].w = data[2].w;
        cloud.opacity[i] = data[1].w;
        XMFLOAT4 invU, invV;
        XMStoreFloat4(&invU, u / uu);
        XMStoreFloat4(&invV, v / vv);
        invU.w = 0; // Stable owner is assigned on placement.
        invV.w = normals ? data[3].w : 0;
        if (!(invV.w >= 0 && invV.w <= 4194304 && floorf(invV.w) == invV.w))
            throw std::runtime_error("Invalid encoded surfel normal");
        cloud.hasShadingNormals |= invV.w != 0;
        memcpy(&cloud.shRest[i * 8], &invU, 16);
        memcpy(&cloud.shRest[i * 8 + 4], &invV, 16);
        const float a[] = {data[1].x, data[1].y, data[1].z}, b[] = {data[2].x, data[2].y, data[2].z};
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k)
                cloud.cov3d[i * 9 + j * 3 + k] = a[j] * a[k] + b[j] * b[k];
    }
    return cloud;
}
inline GaussianCloud LoadMaterialSurfels(const std::string &path)
{
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    const auto size = f.tellg();
    if (size < 16 || size > UINT32_MAX)
        throw std::runtime_error("Invalid surfel file: " + path);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char *>(bytes.data()), size))
        throw std::runtime_error("Cannot read " + path);
    return DecodeMaterialSurfels(bytes);
}

namespace gaussianply
{

enum PlyType
{
    PLY_CHAR,
    PLY_UCHAR,
    PLY_SHORT,
    PLY_USHORT,
    PLY_INT,
    PLY_UINT,
    PLY_FLOAT,
    PLY_DOUBLE,
    PLY_BAD
};

inline int PlyTypeSize(PlyType t)
{
    switch (t)
    {
    case PLY_CHAR:
    case PLY_UCHAR:
        return 1;
    case PLY_SHORT:
    case PLY_USHORT:
        return 2;
    case PLY_INT:
    case PLY_UINT:
    case PLY_FLOAT:
        return 4;
    case PLY_DOUBLE:
        return 8;
    default:
        return 0;
    }
}

inline PlyType ParsePlyType(const char *s)
{
    if (!strcmp(s, "char") || !strcmp(s, "int8"))
        return PLY_CHAR;
    if (!strcmp(s, "uchar") || !strcmp(s, "uint8"))
        return PLY_UCHAR;
    if (!strcmp(s, "short") || !strcmp(s, "int16"))
        return PLY_SHORT;
    if (!strcmp(s, "ushort") || !strcmp(s, "uint16"))
        return PLY_USHORT;
    if (!strcmp(s, "int") || !strcmp(s, "int32"))
        return PLY_INT;
    if (!strcmp(s, "uint") || !strcmp(s, "uint32"))
        return PLY_UINT;
    if (!strcmp(s, "float") || !strcmp(s, "float32"))
        return PLY_FLOAT;
    if (!strcmp(s, "double") || !strcmp(s, "float64"))
        return PLY_DOUBLE;
    return PLY_BAD;
}

inline float ReadAsFloat(const uint8_t *p, PlyType t)
{
    switch (t)
    {
    case PLY_CHAR:
    {
        int8_t v;
        memcpy(&v, p, 1);
        return (float)v;
    }
    case PLY_UCHAR:
    {
        uint8_t v;
        memcpy(&v, p, 1);
        return (float)v;
    }
    case PLY_SHORT:
    {
        int16_t v;
        memcpy(&v, p, 2);
        return (float)v;
    }
    case PLY_USHORT:
    {
        uint16_t v;
        memcpy(&v, p, 2);
        return (float)v;
    }
    case PLY_INT:
    {
        int32_t v;
        memcpy(&v, p, 4);
        return (float)v;
    }
    case PLY_UINT:
    {
        uint32_t v;
        memcpy(&v, p, 4);
        return (float)v;
    }
    case PLY_FLOAT:
    {
        float v;
        memcpy(&v, p, 4);
        return v;
    }
    case PLY_DOUBLE:
    {
        double v;
        memcpy(&v, p, 8);
        return (float)v;
    }
    default:
        return 0.f;
    }
}

struct PlyProp
{
    std::string name;
    PlyType type = PLY_BAD;
    int offset = 0;
};

struct PlyElement
{
    std::string name;
    size_t count = 0;
    int stride = 0;
    bool hasList = false;
    std::vector<PlyProp> props;
};

} // namespace gaussianply

// 3DGS binary little-endian PLY. Match properties by name to allow extra fields.
inline bool LoadGaussianPly(const char *path, GaussianCloud &out)
{
    using namespace gaussianply;

    printf("LoadGaussianPly: %s ...\n", path);
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f)
    {
        printf("LoadGaussianPly: 打不开文件\n");
        return false;
    }

    std::string line;
    if (!std::getline(f, line) || line.rfind("ply", 0) != 0)
    {
        printf("LoadGaussianPly: 不是 ply 文件\n");
        return false;
    }
    bool isAscii = false, isLittle = true;
    std::vector<PlyElement> elements;
    int curElement = -1;

    while (std::getline(f, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == "end_header")
            break;

        if (line.rfind("format", 0) == 0)
        {
            if (line.find("ascii") != std::string::npos)
                isAscii = true;
            else if (line.find("big_endian") != std::string::npos)
                isLittle = false;
        }
        else if (line.rfind("element", 0) == 0)
        {
            char nm[64] = {};
            long long n = 0;
            if (sscanf_s(line.c_str(), "element %63s %lld", nm, static_cast<unsigned>(sizeof(nm)), &n) == 2)
            {
                PlyElement e;
                e.name = nm;
                e.count = (size_t)n;
                elements.push_back(std::move(e));
                curElement = (int)elements.size() - 1;
            }
        }
        else if (line.rfind("property", 0) == 0)
        {
            char type[32] = {}, nm[64] = {};
            if (sscanf_s(line.c_str(), "property %31s %63s", type, static_cast<unsigned>(sizeof(type)), nm,
                         static_cast<unsigned>(sizeof(nm))) != 2)
            {
                if (curElement >= 0)
                    elements[curElement].hasList = true; // "property list ..."
                continue;
            }
            if (curElement >= 0)
            {
                PlyProp p;
                p.name = nm;
                p.type = ParsePlyType(type);
                p.offset = elements[curElement].stride;
                elements[curElement].stride += PlyTypeSize(p.type);
                elements[curElement].props.push_back(std::move(p));
            }
        }
    }

    if (isAscii)
    {
        printf("LoadGaussianPly: 只支持 binary_little_endian（这个是 ascii），先用 plyfile 转一下\n");
        return false;
    }
    if (!isLittle)
    {
        printf("LoadGaussianPly: 只支持 little_endian\n");
        return false;
    }

    int vIdx = -1;
    size_t skipBytes = 0;
    for (size_t i = 0; i < elements.size(); i++)
    {
        if (elements[i].name == "vertex")
        {
            vIdx = (int)i;
            break;
        }
        if (elements[i].hasList)
        {
            printf("LoadGaussianPly: vertex 之前有变长属性的元素，无法跳过\n");
            return false;
        }
        skipBytes += elements[i].count * (size_t)elements[i].stride;
    }
    if (vIdx < 0)
    {
        printf("LoadGaussianPly: 没有 vertex 元素\n");
        return false;
    }
    const PlyElement &ve = elements[vIdx];
    if (ve.hasList)
    {
        printf("LoadGaussianPly: vertex 里有变长属性，不支持\n");
        return false;
    }
    const size_t N = ve.count;
    if (N == 0 || ve.stride <= 0)
    {
        printf("LoadGaussianPly: vertex 数量为 0\n");
        return false;
    }

    auto findProp = [&](const char *nm) -> const PlyProp *
    {
        for (const PlyProp &p : ve.props)
            if (p.name == nm)
                return &p;
        return nullptr;
    };

    const PlyProp *pX = findProp("x");
    const PlyProp *pY = findProp("y");
    const PlyProp *pZ = findProp("z");
    const PlyProp *pOp = findProp("opacity");
    const PlyProp *pS0 = findProp("scale_0");
    const PlyProp *pS1 = findProp("scale_1");
    const PlyProp *pS2 = findProp("scale_2");
    const PlyProp *pR0 = findProp("rot_0");
    const PlyProp *pR1 = findProp("rot_1");
    const PlyProp *pR2 = findProp("rot_2");
    const PlyProp *pR3 = findProp("rot_3");

    if (!pX || !pY || !pZ || !pOp || !pS0 || !pS1 || !pS2 || !pR0 || !pR1 || !pR2 || !pR3)
    {
        printf("LoadGaussianPly: 缺少 3DGS 必需的属性（x/y/z/opacity/scale_*/rot_*）\n");
        return false;
    }

    const PlyProp *pDC[3] = {findProp("f_dc_0"), findProp("f_dc_1"), findProp("f_dc_2")};
    const PlyProp *pRest[45] = {};
    char nmBuf[32];
    for (int i = 0; i < 45; i++)
    {
        sprintf_s(nmBuf, sizeof(nmBuf), "f_rest_%d", i);
        pRest[i] = findProp(nmBuf); // Missing coefficients default to zero.
    }

    std::vector<uint8_t> buf(N * (size_t)ve.stride);
    if (skipBytes)
        f.seekg((std::streamoff)skipBytes, std::ios::cur);
    f.read((char *)buf.data(), (std::streamsize)buf.size());
    if (!f || f.gcount() != (std::streamsize)buf.size())
    {
        printf("LoadGaussianPly: 数据不足（读到的比头里声明的少）\n");
        return false;
    }

    const size_t padCount = (4 - (N % 4)) % 4;
    const size_t M = N + padCount;

    out.pos.resize(M);
    out.cov3d.resize(M * 9);
    out.shDC.resize(M);
    out.shRest.resize(M * 45);
    out.opacity.resize(M);
    out.count = (uint32_t)M;

    // A homogeneous float row avoids per-property conversion.
    bool allFloat = true;
    for (const PlyProp &p : ve.props)
        if (p.type != PLY_FLOAT)
        {
            allFloat = false;
            break;
        }

    // Specialize the decoder once per layout so the common case needs no format switch.
    auto ProcessGaussian = [&](size_t g, auto &&F)
    {
        out.pos[g] = XMFLOAT4(F(pX), F(pY), F(pZ), 0.f);

        out.opacity[g] = 1.f / (1.f + expf(-F(pOp)));

        // Stored scales are logarithmic.
        const float s[3] = {expf(F(pS0)), expf(F(pS1)), expf(F(pS2))};

        // PLY stores the scalar part first, followed by x, y and z.
        float w = F(pR0), x = F(pR1), y = F(pR2), z = F(pR3);
        const float len = sqrtf(w * w + x * x + y * y + z * z);
        if (len > 1e-12f)
        {
            w /= len;
            x /= len;
            y /= len;
            z /= len;
        }
        else
        {
            w = 1.f;
            x = y = z = 0.f;
        }

        // Row-major rotation.
        float R[3][3];
        R[0][0] = 1.f - 2.f * (y * y + z * z);
        R[0][1] = 2.f * (x * y - w * z);
        R[0][2] = 2.f * (x * z + w * y);
        R[1][0] = 2.f * (x * y + w * z);
        R[1][1] = 1.f - 2.f * (x * x + z * z);
        R[1][2] = 2.f * (y * z - w * x);
        R[2][0] = 2.f * (x * z - w * y);
        R[2][1] = 2.f * (y * z + w * x);
        R[2][2] = 1.f - 2.f * (x * x + y * y);

        // M = R * diag(scale)
        float Mm[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                Mm[i][j] = R[i][j] * s[j];

        // Store all nine entries of M * transpose(M) in row-major order.
        for (int i = 0; i < 3; i++)
        {
            for (int j = 0; j < 3; j++)
            {
                float sum = 0.f;
                for (int k = 0; k < 3; k++)
                    sum += Mm[i][k] * Mm[j][k];
                out.cov3d[g * 9 + i * 3 + j] = sum;
            }
        }

        // The 15 non-DC coefficients are grouped by channel in PLY.
        out.shDC[g] = XMFLOAT4(F(pDC[0]), F(pDC[1]), F(pDC[2]), 0.f);
        for (int i = 0; i < 15; i++)
        {
            out.shRest[g * 45 + i * 3 + 0] = F(pRest[i]);
            out.shRest[g * 45 + i * 3 + 1] = F(pRest[i + 15]);
            out.shRest[g * 45 + i * 3 + 2] = F(pRest[i + 30]);
        }
    };

    if (allFloat)
    {
        printf("LoadGaussianPly: 全 float 属性（%d 个）→ 整行特化\n", (int)ve.props.size());
        for (size_t g = 0; g < N; g++)
        {
            // All offsets are multiples of sizeof(float) in this layout.
            const float *row = (const float *)(buf.data() + g * (size_t)ve.stride);
            ProcessGaussian(g, [row](const PlyProp *p) -> float { return p ? row[p->offset >> 2] : 0.f; });
        }
    }
    else
    {
        printf("LoadGaussianPly: 属性类型混合 → 逐属性解析\n");
        for (size_t g = 0; g < N; g++)
        {
            const uint8_t *rec = buf.data() + g * (size_t)ve.stride;
            ProcessGaussian(g, [rec](const PlyProp *p) -> float
                            { return p ? ReadAsFloat(rec + p->offset, p->type) : 0.f; });
        }
    }

    // XMFLOAT4 default construction leaves padding uninitialized.
    for (size_t g = N; g < M; g++)
    {
        out.pos[g] = XMFLOAT4(0.f, 0.f, 0.f, 0.f);
        out.shDC[g] = XMFLOAT4(0.f, 0.f, 0.f, 0.f);
        out.opacity[g] = 0.f;
        for (int k = 0; k < 9; k++)
            out.cov3d[g * 9 + k] = 0.f;
        for (int k = 0; k < 45; k++)
            out.shRest[g * 45 + k] = 0.f;
    }

    printf("LoadGaussianPly: %zu 个高斯，pad %zu → count = %u\n", N, padCount, out.count);
    return true;
}

// Merge only CPU arrays. The caller uploads the merged cloud and reuses GPU descriptors.
inline bool AppendGaussianCloud(GaussianCloud &dst, const GaussianCloud &src)
{
    if (&dst == &src || src.count == 0)
        return true;
    if (dst.count && dst.materialSurfels != src.materialSurfels)
        return false;

    auto sizeOk = [](const GaussianCloud &c)
    {
        return c.pos.size() == (size_t)c.count && c.cov3d.size() == (size_t)c.count * 9 &&
               c.shDC.size() == (size_t)c.count &&
               c.shRest.size() == (size_t)c.count * (c.materialSurfels ? 8 : 45) &&
               c.opacity.size() == (size_t)c.count;
    };
    if (!sizeOk(dst))
    {
        printf("AppendGaussianCloud: dst 数组长度与 count 不一致（count=%u），拒绝合并\n", dst.count);
        return false;
    }
    if (!sizeOk(src))
    {
        printf("AppendGaussianCloud: src 数组长度与 count 不一致（count=%u），拒绝合并\n", src.count);
        return false;
    }

    dst.pos.insert(dst.pos.end(), src.pos.begin(), src.pos.end());
    dst.cov3d.insert(dst.cov3d.end(), src.cov3d.begin(), src.cov3d.end());
    dst.shDC.insert(dst.shDC.end(), src.shDC.begin(), src.shDC.end());
    dst.shRest.insert(dst.shRest.end(), src.shRest.begin(), src.shRest.end());
    dst.opacity.insert(dst.opacity.end(), src.opacity.begin(), src.opacity.end());
    dst.materialSurfels = src.materialSurfels;
    dst.hasShadingNormals |= src.hasShadingNormals;
    dst.count += src.count;
    return true;
}
