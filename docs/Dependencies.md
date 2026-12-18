# Building FastVRRT

Follow the [quick start](../README.md#quick-start) for the default build. Run the commands here in PowerShell at the repository root. Paths with spaces are supported. Choose a short checkout path so that nested CMake and MSBuild paths fit the Windows path limits.

## Tools and graphics support

| Tool | Configuration |
| --- | --- |
| Windows x64 | DirectX 12 driver with DXR, Shader Model 6.6, native 16-bit operations and 64-bit root-buffer atomics |
| Visual Studio 2022 | Desktop development with C++, x64 MSVC v143 (C++20), Windows SDK 10.0.26100. The reference compiler is MSVC 19.38. |
| CMake | Use 3.31.2 for the reference build. The top-level project declares 3.26, but dependencies can require a newer version. |
| Git | Git for Windows (reference version 2.49.0) on `PATH`. CMake uses Git when fetching NRD. |
| Python | The default source build uses Python 3.11+ and Pillow to prepare the SDK. Install Pillow with `python -m pip install Pillow`. A complete prebuilt SDK skips this step. |
| GitHub CLI | Optional for the scene installer. You can also extract the scene ZIPs manually. |
| Graphics Tools | Install the optional Windows feature for the D3D12 debug layer test. |

## Release build

Run [`build.bat`](../build.bat) from the repository root. On a fresh checkout it prepares the SDK in `out/sdk`, configures the x64 project and builds `out/Release/FastVRRT.exe`. It reuses the SDK selected in the CMake cache on later builds. To use your own [complete SDK](#sdk-layout), set `FASTVRRT_SDK` to its absolute path before the first build.

The executable opens the procedural mesh demo when the optional scene files are absent. To reproduce the cover, extract [`demo.zip`](https://github.com/uns1k1s/VRRT-MESH-GAUSSIAN-Renderer/releases/download/scenes-v1/demo.zip) at the repository root so that `assets` and `uvs` sit beside `build.bat`.

## Dependency preparation

```powershell
python tools/prepare.py
```

[prepare.py](../tools/prepare.py) checks the SHA-256 of each archive against [dependencies.json](../tools/dependencies.json), including cached copies. It downloads missing or mismatched archives, generates the TAA and STBN inputs and builds the CPU Opacity Micro-Map library. The script prints the SDK path on completion. Re-run it after interruption or a change to the manifest or [TAA template](../tools/fast_taa.hlsl.in).

The defaults are `out/downloads` for archives and `out/sdk` for extracted inputs and the OMM build. To reuse a cache across build directories, supply `--cache` and `--sdk`. Point CMake at the same SDK using `-DFASTVRRT_SDK=...`. Keep downloaded archives separate from generated files. The first online build needs access to GitHub, GitHub's archive and release hosts and NuGet.

| Inputs | Pinned sources and use |
| --- | --- |
| DirectX | [DirectX-Headers](https://github.com/microsoft/DirectX-Headers/tree/6064ae312901a77e8700e84a2341470d050fcbca) and [DirectXMath](https://github.com/microsoft/DirectXMath/tree/5618277fa077ab65c60bb677c0275bbccd95914d) supply headers. [Agility 1.620.1](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.620.1) supplies the D3D12 runtime. [DXC v1.9.2609](https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.9.2609) supplies the compiler and matching validator. |
| UI | [Dear ImGui](https://github.com/ocornut/imgui/tree/f1cc2ae15e53a861a874c3034aae6798fde194ab) with Win32 and DX12 backends, and [ImGuizmo](https://github.com/CedricGuillemet/ImGuizmo/tree/105e4fde45e4e74aae8973d98750820ef7aca7e2). |
| Lighting and sampling | [SHARC](https://github.com/NVIDIA-RTX/SHARC/tree/4e21b585c33c83d723ca9a1e11bbb1090d145793), [STBN](https://github.com/NVIDIA-RTX/STBN/tree/48b2839e4d8b7f0202ac72c6b0ae720d235a5b8b) and [NRD-Sample](https://github.com/NVIDIA-RTX/NRD-Sample/tree/324fd9acc6cb30228c58976d19dafb33e1ab8274). See the [shader inventory](Notices.md#renderer-shader-inputs) for generated data and attribution. |
| Opacity | [Opacity Micro-Map SDK](https://github.com/NVIDIAGameWorks/Opacity-MicroMap-SDK/tree/fc55a508ed9786ccaa21d99877142d47504ac994) and its ShaderMake, GLM, LZ4, stb and xxHash inputs. Both application configurations use the x64 Release `omm-lib` DLL. |
| Denoising | [NRD 4.18.0](https://github.com/NVIDIA-RTX/NRD/tree/8f12a22fc90e6a3c7f5da4c9c3103633c842963a), [NRI](https://github.com/NVIDIA-RTX/NRI/tree/46c93d79f97c6def986d1ad655165482fbd566a7), [ShaderMake](https://github.com/NVIDIA-RTX/ShaderMake/tree/3f01623a76b092ac127d2debd79a672f55d77665) and [MathLib](https://github.com/NVIDIA-RTX/MathLib/tree/aa432ad9a80691eb8c3ec4d576bbad5ac100fdc8). NRI's inputs include NVTX, AMD AGS, NVAPI, D3D12MemoryAllocator and Agility. |

The manifest pins ShaderMake separately for OMM and NRD. [FastVrrtNrd.cmake](../cmake/FastVrrtNrd.cmake) pins the NRD Git revision and points FetchContent at the verified source archives for its dependencies.

## Configure and test

```powershell
cmake -S . -B out -G "Visual Studio 17 2022" -A x64 "-DFASTVRRT_SDK=$PWD/out/sdk" -DFASTVRRT_TESTS=ON
cmake --build out --config Release --parallel 6 -- /nr:false
ctest --test-dir out -C Release --output-on-failure
.\out\Release\FastVRRT.exe --scene demo --width 1280 --height 720
```

Omit `-DFASTVRRT_TESTS=ON` for an application-only build. The target `fast_vrrt` produces `FastVRRT.exe`. With tests enabled, CTest checks the custom REBLUR files, editor deletion and registration. Build Debug in the same tree and run the interactive graphics check separately on a Windows desktop.

```powershell
cmake --build out --config Debug --parallel 6 -- /nr:false
ctest --test-dir out -C Debug --output-on-failure
cmake --build out --config Debug --target editor_gpu --parallel 6 -- /nr:false
Push-Location out/Debug
.\editor_gpu.exe --1440p
Pop-Location
```

### NRD providers

Set `-DFASTVRRT_NRD_PROVIDER=FETCH` or `-DFASTVRRT_NRD_PROVIDER=PREBUILT` to choose explicitly. Use a separate build directory for each provider.

- **AUTO** is the default. A clean SDK selects FETCH. Finding a prebuilt NRD header or Release library selects PREBUILT and triggers a completeness check.
- **FETCH** checks out NRD under `out/_deps/nrd-src` and builds static NRD and NRI with stock DXIL embedded. [The REBLUR builder](../tools/vrrt/build_minimal_reblur.py) applies [the project's edits](../shaders/vrrt/nrd/minimal/changes.json) to a temporary copy of the pinned shaders at configure time. It verifies the inputs and writes 27 separate DXIL variants and a manifest to `out/vrrt-sdk/minimal`. The normal and roughness encodings are 2 and 1, respectively.
- **PREBUILT** reads a complete SDK, including the custom variants and their manifest. The application configure step can run offline with those inputs. It skips NRD source fetching and custom shader generation.

[NativeReblurIntegration.cmake](../tools/vrrt/NativeReblurIntegration.cmake) adapts the configured integration header in the build directory. Both modes use the same runtime bindings. To inspect loaded shaders for a process, set `$env:FASTVRRT_LOG_SHADERS = "1"` before launch and clear it with `Remove-Item Env:FASTVRRT_LOG_SHADERS` afterward.

### SDK layout

Paths are relative to `FASTVRRT_SDK`. The preparation script creates these shared inputs.

```text
third_party/
  directx-headers/
  directxmath/Inc/
  dxc/include/
  dxc/bin/{dxc.exe,dxcompiler.dll,dxil.dll}
  imgui/
  ImGuizmo/{ImGuizmo.cpp,ImGuizmo.h}
Agility/{include,bin/x64}/
OMM/include/
OMM/libraries/omm-lib/Release/omm-lib.lib
OMM/bin/Release/omm-lib.dll
external/SHARC/{include,License.md,PROVENANCE.md}
local-shaders/fast_taa.hlsl
local-shaders/vrrt/{stbn.u8,STBN-LICENSE.txt}
sources/
```

To prepare a separate offline SDK, start with the shared inputs and a successful FETCH build of both configurations. Copy the following additions, preserving the directory structure within each source folder. Use `Debug` and `Release` for `<config>`.

| Source in a default build | Destination in the offline SDK |
| --- | --- |
| `out/_deps/nrd-src/{Include,Integration,Shaders}`, including the configured `NRDConfig.hlsli` | `external/NRD/{Include,Integration,Shaders}` |
| `out/sdk/sources/nri/Include` | `NRI/Include` |
| `out/_deps/nrd-build/<config>/NRD.lib` | `lib/<config>/NRD.lib` |
| `out/_deps/nri-build/<config>/{NRI,NRI_D3D12,NRI_Shared,NRI_Validation}.lib` | `lib/<config>/` |
| `out/_deps/shadermake-build/<config>/ShaderMakeBlob.lib` | `lib/<config>/ShaderMakeBlob.lib` |
| `out/vrrt-sdk/minimal` including `manifest.json` | `denoiser/minimal` |

For an SDK assembled at `out/offline-sdk`, configure the offline build with these commands.

```powershell
cmake -S . -B out-prebuilt -G "Visual Studio 17 2022" -A x64 "-DFASTVRRT_SDK=$PWD/out/offline-sdk" -DFASTVRRT_NRD_PROVIDER=PREBUILT -DFASTVRRT_TESTS=ON
cmake --build out-prebuilt --config Release --parallel 6 -- /nr:false
ctest --test-dir out-prebuilt -C Release --output-on-failure
```

## Scene files

[assets.py](../tools/assets.py) reads [assets.json](../tools/assets.json). It verifies installed files and downloads any required archives from [scenes-v1](https://github.com/uns1k1s/VRRT-MESH-GAUSSIAN-Renderer/releases/tag/scenes-v1). For offline installation, put `demo.zip` and optionally `garden.zip` into a local cache. A full garden needs both archives.

```powershell
python tools/assets.py --garden --cache ".\scene cache" --dest ".\scene data"
.\out\Release\FastVRRT.exe --assets ".\scene data" --scene hybrid-garden
```

The default destination is the repository root. `--assets` or `FASTVRRT_ASSETS` selects the parent directory of `assets` and `uvs`. Without an override the viewer looks beside the executable and two directories above it. For a custom build location use an explicit root.

| Scene | Files relative to the asset root |
| --- | --- |
| Hybrid Demo | `assets/MaterialRefGS/{angel,teapot}.glb` and `uvs/kloofendal_1k.hdr` |
| Hybrid Garden | The demo files plus `assets/MaterialRefGS/gardenspheres.glb` and the remaining models in [Scenes.h](../src/examples/Scenes.h) |
| Bistro Exterior | `assets/Bistro_v5_2/{BistroExterior.gltf,exterior-native.hdr}` |
| Bistro Interior and Bistro Angel | `assets/Bistro_v5_2/{BistroInterior.gltf,interior-black.hdr}`. Bistro Angel also needs `assets/MaterialRefGS/angel.glb`. |
| Moving Panel | `assets/intel-sponza/NewSponza_Main_glTF_003.gltf` and `uvs/kloofendal_1k.hdr` |

Keep all referenced glTF buffers and textures together. The Bistro and Sponza paths describe local conversions and can differ from upstream downloads. Hybrid models embed the MGS2 surfel payload through `asset.extras.materialRefSurfelBufferView`. Preserve that buffer view, its material mapping and the ray proxy when processing a GLB. See the [mesh loader](../src/renderer/loaders/MeshLoader.h) and [Gaussian loader](../src/renderer/loaders/GaussianLoader.h).

## Replay and capture

Use `--replay SCENE WIDTHxHEIGHT OUTPUT` to select a scene, native client size and report directory. Put replay options after those three arguments. The default motion is `cycle`. Use `--motion static` to keep the initial camera pose.

```powershell
.\out\Release\FastVRRT.exe --replay moving-panel 2560x1440 out\timing --warmup 64 --frames 160 --timing-only
.\out\Release\FastVRRT.exe --replay hybrid-demo 2560x1440 out\still --motion static --warmup 120 --frames 3 --spp-capture 2 --capture-all
```

- `--timing-only` skips the per-frame allocation readback. It conflicts with `--rgba`, `--count-sidecar`, `--spp-capture` and `--capture-all`. The parser checks these combinations before opening recording files or pipes.
- `--spp-capture` takes up to 16 distinct, comma-separated frame indices. Frame 0 follows warmup. `--capture-all` adds the audit buffers for those selected frames.
- `--rgba PATH` writes raw RGBA8 frames. Add `--count-sidecar OTHER_PATH` to record the same frames as a separate RGBA16F Allocated SPP visualization. This pair requires the final view, so omit `--view count` and `--view classification`. Use distinct output paths.

## Troubleshooting

- **Archive verification failed.** Check the printed URL, network and available disk space. Rerun the same command. A repeat mismatch needs investigation against the pinned source before changing any hash.
- **Scene download failed.** Check `gh auth status` and access to the release, or use a verified local cache. If the installer reports an unexpected local file, move that file aside and retry.
- **Missing TAA or STBN.** Run `python tools/prepare.py` for the SDK path used by CMake. Reconfigure and rebuild.
- **Missing custom REBLUR file.** Reconfigure the FETCH tree and build again. With PREBUILT, restore the matching manifest and variants from your complete SDK. Run `ctest --test-dir out -C Release -R reblur_files --output-on-failure` for the default build.
- **Launch failure after moving the executable.** Keep `dxcompiler.dll`, `dxil.dll`, `omm-lib.dll`, `D3D12`, `external` and `shaders` beside it. The runtime uses local Agility DLLs and the staged SHARC and NRD headers. Rebuild after shader edits so the runtime copy and cache identifier stay in sync. The application stores preferences and caches under `%LOCALAPPDATA%/FastVRRT`.
