#pragma once
#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace hybrid
{
enum class Semantic
{
    Position,
    Scale,
    Rotation,
    Opacity,
    Normal,
    Albedo,
    Roughness,
    Metallic,
    Count
};
struct Channel
{
    const char *label, *chinese, *components;
    bool optional;
};
inline constexpr Channel channels[] = {{"Position", "位置", "XYZ", false},    {"Scale", "椭圆半径", "XYZ", false},
                                       {"Rotation", "四元数", "WXYZ", false}, {"Opacity", "不透明度", "A", false},
                                       {"Normal", "着色法线", "XYZ", true},   {"Albedo", "反照率", "RGB", false},
                                       {"Roughness", "粗糙度", "R", false},   {"Metallic", "金属度", "M", false}};
enum class Encoding
{
    Linear,
    LogScale,
    Logit,
    Byte,
    SrgbByte,
    ShDC
};
struct Binding
{
    std::array<std::string, 4> field;
    Encoding encoding = Encoding::Linear;
};
struct Schema
{
    std::vector<std::string> properties;
    std::array<Binding, size_t(Semantic::Count)> bindings{};
    uint32_t points = 0;
    bool materialRef = false;
};
struct Inputs
{
    std::filesystem::path ply, mesh, albedo, roughness, metallic;
    bool linearAlbedoTexture = false;
    bool mirrorZ = true;
};
Schema Inspect(const std::filesystem::path &ply);
void Write(const Inputs &input, const Schema &mapping, const std::filesystem::path &output);
} // namespace hybrid
