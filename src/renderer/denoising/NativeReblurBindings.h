#pragma once
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Only the private REBLUR-radiance instance uses these additional slots. The
// externally supplied textures pass through NRDIntegration's normal barrier,
// view, descriptor-set and restoreInitialState machinery.
namespace NativeReblur
{
inline constexpr char instanceName[] = "FastVRRT.REBLUR";
inline bool IsEnabled(const char *name)
{
    return std::strcmp(name, instanceName) == 0;
}

enum class Stage
{
    HitDistReconstruction,
    PrePass,
    TemporalAccumulation,
    HistoryFix,
    Blur,
    PostBlur,
    TemporalStabilization
};
struct Shader
{
    Stage stage;
    bool diffuse, specular;
    std::string_view filename;
    unsigned inputs, outputs;
    bool finalPass;
};
struct Record
{
    std::string_view file, signal, permutation;
    Shader shader;
};
inline constexpr Record table[] = {
#include "MinimalReblurManifest.inc"
};
inline const Shader *Find(std::string_view id)
{
    const auto filename = id.substr(0, id.find('|'));
    for (const auto &entry : table)
        if (filename == entry.file && id.find(entry.signal) != id.npos && id.find(entry.permutation) != id.npos &&
            id.find("NRD_MODE=NRD_MODE_RADIANCE") != id.npos)
            return &entry.shader;
    return nullptr;
}
inline std::vector<char> Load(std::string_view id)
{
    const auto *shader = Find(id);
    if (!shader)
        return {};
    const auto path = std::string("shaders/vrrt/nrd/minimal/") + std::string(shader->filename);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0)
        throw std::runtime_error("Missing native REBLUR shader " + path);
    std::vector<char> code(size_t(in.tellg()));
    in.seekg(0);
    if (!in.read(code.data(), code.size()))
        throw std::runtime_error("Incomplete native REBLUR shader " + path);
    if (std::getenv("FASTVRRT_LOG_SHADERS"))
        std::fprintf(stderr, "[REBLUR] loaded %s (%zu bytes)\n", path.c_str(), code.size());
    return code;
}
struct ExtraBindings
{
    nrd::DispatchDesc dispatch;
    nrd::PipelineDesc pipeline;
    nrd::ResourceDesc resources[40];
    nrd::ResourceRangeDesc ranges[2];

    void Extend(const Shader &shader, const nrd::DispatchDesc &original, const nrd::PipelineDesc &layout)
    {
        using Type = nrd::ResourceType;
        using Desc = nrd::DescriptorType;
        if (layout.resourceRangesNum != 2 || layout.resourceRanges[0].descriptorType != Desc::TEXTURE ||
            layout.resourceRanges[1].descriptorType != Desc::STORAGE_TEXTURE ||
            layout.resourceRanges[0].descriptorsNum != shader.inputs ||
            layout.resourceRanges[1].descriptorsNum != shader.outputs ||
            original.resourcesNum != shader.inputs + shader.outputs ||
            original.resourcesNum + 2 > std::size(resources))
            throw std::runtime_error("Private shader resource layout does not match the pinned REBLUR dispatch");
        dispatch = original;
        pipeline = layout;
        std::copy_n(layout.resourceRanges, 2, ranges);
        unsigned n = shader.inputs;
        std::copy_n(original.resources, n, resources);
        if (shader.stage == Stage::HitDistReconstruction || shader.stage == Stage::PrePass ||
            shader.stage == Stage::TemporalAccumulation)
            resources[n++] = {Desc::TEXTURE, Type::IN_DIFF_SH0, 0};
        if (shader.stage == Stage::TemporalAccumulation && shader.diffuse)
            resources[n++] = {Desc::TEXTURE, Type::IN_DIFF_RADIANCE_HITDIST, 0};
        ranges[0].descriptorsNum = n;

        std::copy_n(original.resources + shader.inputs, shader.outputs, resources + n);
        n += shader.outputs;
        if (shader.finalPass && shader.diffuse)
            resources[n++] = {Desc::STORAGE_TEXTURE, Type::OUT_DIFF_SH0, 0};
        if (shader.finalPass && shader.specular)
            resources[n++] = {Desc::STORAGE_TEXTURE, Type::OUT_SPEC_SH0, 0};
        ranges[1].descriptorsNum = n - ranges[0].descriptorsNum;
        pipeline.resourceRanges = ranges;
        dispatch.resources = resources;
        dispatch.resourcesNum = n;
    }
};
}
