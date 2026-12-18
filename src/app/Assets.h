#pragma once
#include "../renderer/scene/Scene.h"
#include <filesystem>
#include <windows.h>

class Assets
{
  public:
    explicit Assets(const std::filesystem::path &root) : root_(root)
    {
        wchar_t executable[32768];
        const DWORD count = GetModuleFileNameW(nullptr, executable, 32768);
        if (!count || count >= 32768)
            throw std::runtime_error("Cannot locate the executable");
        const auto bin = std::filesystem::path(executable).parent_path();
        if (!std::filesystem::is_regular_file(bin / "shaders/common.hlsli"))
            throw std::runtime_error(
                "Missing shaders/common.hlsli beside the executable. Install the runtime first.");
        std::filesystem::current_path(bin);
        if (root_.empty())
        {
            const auto source = bin.parent_path().parent_path();
            root_ = std::filesystem::exists(bin / "assets") || !std::filesystem::exists(source / "assets") ? bin
                                                                                                           : source;
        }
    }

    void Load(Scene &scene) const
    {
        if (!scene.initialized)
            Initialize(scene);
        if (!scene.environment.empty())
            Check(scene.environment);
    }

  private:
    std::filesystem::path root_;

    static void Check(const std::filesystem::path &path)
    {
        if (!std::filesystem::is_regular_file(path))
            throw std::runtime_error("Missing " + path.string() +
                                     ". Set --assets to the directory containing assets and uvs.");
    }

    void Initialize(Scene &scene) const
    {
        if (scene.config.models.empty())
        {
            scene.Initialize();
            return;
        }
        for (const auto &path : scene.config.models)
            Check(root_ / path);
        if (scene.config.name.starts_with("hybrid-"))
            Check(root_ / scene.environment);

        // Relative glTF references resolve against the asset root only during loading.
        struct RestoreDirectory
        {
            std::filesystem::path path = std::filesystem::current_path();
            ~RestoreDirectory()
            {
                std::error_code ignored;
                std::filesystem::current_path(path, ignored);
            }
        } restore;
        std::filesystem::current_path(root_);
        scene.Initialize();
        if (!scene.environment.empty())
            scene.environment = std::filesystem::absolute(scene.environment).string();
    }
};
