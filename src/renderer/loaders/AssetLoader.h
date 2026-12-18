#pragma once
#include "MeshLoader.h"
#include "GaussianLoader.h"
#include "../../stb_image.h"
#include <filesystem>
#include <fstream>
#include <cctype>

struct LoadedModel
{
    GltfModel model;
    GaussianCloud gaussians;
    bool gaussian = false;
    bool materialRef = false;
};
// CPU parsing only. Initial content and runtime imports share this dispatch.
struct AssetLoader
{
    static LoadedModel Load(const std::string &path)
    {
        auto extension = std::filesystem::u8path(path).extension().string();
        for (auto &c : extension)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        LoadedModel result;
        const auto location = std::filesystem::u8path(path);
        if (std::filesystem::is_directory(location))
        {
            const auto entry = location / "proxy.gltf";
            if (!std::filesystem::is_regular_file(entry))
                throw std::runtime_error("MaterialRef directory is missing proxy.gltf: " + path);
            const auto utf8 = entry.u8string();
            return Load(reinterpret_cast<const char *>(utf8.c_str()));
        }
        else if (extension == ".surfels")
        {
            result.gaussians = LoadMaterialSurfels(path);
            result.gaussian = true;
        }
        else if (extension == ".obj")
        {
            GltfPart part;
            if (!ReadObj(path.c_str(), part.mesh).loaded)
                throw std::runtime_error("Cannot load mesh: " + path);
            part.material.metallic = .2f;
            part.material.roughness = .6f;
            part.materialIndex = 0;
            result.model.center = part.mesh.center;
            result.model.raidus = part.mesh.raidus;
            result.model.parts.push_back(std::move(part));
        }
        else if (extension == ".gltf" || extension == ".glb")
        {
            if (!LoadGltf(path.c_str(), result.model))
                throw std::runtime_error("Cannot load glTF: " + path);
            if (!result.model.materialSurfelPayload.empty())
            {
                std::vector<uint8_t> payload;
                payload.swap(result.model.materialSurfelPayload);
                result.gaussians = DecodeMaterialSurfels(payload);
                result.materialRef = true;
            }
            else if (!result.model.materialSurfelUri.empty())
            {
                const auto utf8 =
                    (location.parent_path() / std::filesystem::u8path(result.model.materialSurfelUri)).u8string();
                result.gaussians = LoadMaterialSurfels(reinterpret_cast<const char *>(utf8.c_str()));
                result.materialRef = true;
            }
        }
        else if (extension == ".ply")
        {
            std::ifstream file(location, std::ios::binary);
            std::string line, header;
            while (std::getline(file, line))
            {
                header += line + '\n';
                if (line == "end_header" || line == "end_header\r")
                    break;
                if (header.size() > 1024 * 1024)
                    throw std::runtime_error("PLY header is too large");
            }
            if (header.find("opacity") == std::string::npos || header.find("scale_0") == std::string::npos ||
                header.find("rot_0") == std::string::npos)
                throw std::runtime_error("PLY is not a supported Gaussian model: " + path);
            if (!LoadGaussianPly(path.c_str(), result.gaussians))
                throw std::runtime_error("Cannot load Gaussian model: " + path);
            result.gaussian = true;
        }
        else
            throw std::runtime_error("Unsupported model format: " + extension);
        return result;
    }
    static GltfImage Image(const std::string &path)
    {
        int width = 0, height = 0, channels = 0;
        auto *pixels = stbi_load(path.c_str(), &width, &height, &channels, 4);
        if (!pixels)
            throw std::runtime_error("Cannot load image: " + path);
        auto data = std::make_shared<GltfImageData>();
        data->w = width;
        data->h = height;
        data->rgba.assign(pixels, pixels + size_t(width) * height * 4);
        GltfImage image;
        image.image = std::move(data);
        image.w = width;
        image.h = height;
        stbi_image_free(pixels);
        return image;
    }
};
