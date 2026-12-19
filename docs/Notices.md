# Third-party notices and shader provenance

This software contains source code provided by NVIDIA Corporation.

The [MIT license](../LICENSE) applies to original FastVRRT code and its original documentation. Each third-party component retains its own terms. Preserve file-level copyright and license notices when copying source. Check the contents of a built runtime separately, including DLLs, shaders, data and scene files.

## Included in the source tree

| Component and source | Files and notices |
| --- | --- |
| [TinyGLTF](https://github.com/syoyo/tinygltf), header marked 2.9.* | [tiny_gltf.h](../src/tinygltf/tiny_gltf.h) includes the MIT notice for Syoyo Fujita, Aurélien Chatelain and contributors, the base64 notice for René Nyffenegger and the Boost Software License 1.0 notice for Davis E. King's dlib code. |
| [JSON for Modern C++](https://github.com/nlohmann/json), 3.10.4 | [json.hpp](../src/tinygltf/json.hpp) carries the MIT notice for Niels Lohmann and embedded third-party notices including the CC0 declaration for Hedley. |
| [stb](https://github.com/nothings/stb), Sean Barrett and contributors | [stb_image 2.30](../src/stb_image.h), [stb_image 2.28](../src/tinygltf/stb_image.h) and [stb_image_write 1.16](../src/tinygltf/stb_image_write.h) contain both the MIT and public-domain alternatives at the end of each header. |
| [GPUPrefixSums](https://github.com/b0nes164/GPUPrefixSums) and [GPUSorting](https://github.com/b0nes164/GPUSorting), Thomas Smith | `shaders/gpu/{ChainedScanDecoupledLookback,ScanCommon}.hlsl`, `shaders/gpu/sort/{OneSweep,SortCommon,SweepCommon}.hlsl` and their D3D12 integrations use the prefix scan and OneSweep sort. See the [MIT notice](licenses/GpuAlgorithms.txt). File headers record the dates. The precise upstream revisions are unverified. |
| [MathLib](https://github.com/NVIDIA-RTX/MathLib), NVIDIA Corporation | [ml.hlsli](../shaders/vendor/MathLib/ml.hlsli) and display and sampling helpers use the accompanying [MIT notice](../shaders/vendor/MathLib/LICENSE.txt). The header came from the sample checkout. Its revision is independent of the MathLib version used to build NRD. |
| [ACES Filmic Tone Mapping Curve](https://knarkowicz.wordpress.com/2016/01/06/aces-filmic-tone-mapping-curve/), Krzysztof Narkowicz, 2016 | [display_transfer.hlsli](../shaders/display_transfer.hlsli) uses the author’s CC0 option for the fitted curve. The separate John Hable curve uses MathLib coefficients. |

The project also credits [NewTypeEngine](https://github.com/seph14/NewTypeEngine/tree/e9b871c5236c3e6a07bc892baaf05e984e9e4aed), copyright © 2026 seph. Preserve its MIT notice with any retained adaptations.

## Renderer shader inputs

The source references [NVIDIA NRD-Sample at 324fd9ac](https://github.com/NVIDIA-RTX/NRD-Sample/tree/324fd9acc6cb30228c58976d19dafb33e1ab8274). That revision has no standalone root license. The [NVIDIA RTX SDKs terms for NRD](licenses/NRD.txt) accompany the denoiser SDK. Check permissions separately for sample-derived material before redistribution.

[prepare.py](../tools/prepare.py) checks upstream archive hashes against [dependencies.json](../tools/dependencies.json) and generates three runtime inputs under `FASTVRRT_SDK/local-shaders`. [FastVrrtShaders.cmake](../cmake/FastVrrtShaders.cmake) stages these with eight files from `shaders`. The final row below describes the build input for custom REBLUR variants.

| Input | Source and handling |
| --- | --- |
| `fast_taa.hlsl` | Generated locally from [the TAA template](../tools/fast_taa.hlsl.in) and selected lines of `Taa.cs.hlsl` and `Shared.hlsli` from the pinned NRD-Sample archive. The generated file preserves NVIDIA's credit. |
| [cached_bsdf.hlsli](../shaders/cached_bsdf.hlsli) | Adapted from NVIDIA NRD-Sample `RaytracingShared.hlsli`. Uses the separately licensed MathLib helpers. |
| [cached_emitter_bvh.hlsli](../shaders/cached_emitter_bvh.hlsli) | Directional resampling for emitter proposals based on the sample's `GenerateRayAndUpdateThroughput`. |
| [glass_transport.hlsl](../shaders/glass_transport.hlsl) | Dielectric transport following the sample's `TraceTransparent.cs.hlsl`. |
| [radiance_cache_transport.hlsli](../shaders/radiance_cache_transport.hlsli) | Cache training and surface selection, including adaptations of `SharcUpdate.cs.hlsl`. |
| [radiance_history_confidence.hlsl](../shaders/radiance_history_confidence.hlsl) | History confidence filtering adapted from `ConfidenceBlur.cs.hlsl`, © 2024 NVIDIA Corporation. |
| [ray_footprint.hlsli](../shaders/ray_footprint.hlsli) | Ray cones and texture footprints reference the sample's `GetConeAngleFromRoughness` and `CastRay`. |
| [vrrt/path_sampling.hlsli](../shaders/vrrt/path_sampling.hlsli) | Candidate sampling with a MathLib hash stream and the sample's emitter strategy. |
| [vrrt/path_sampling_math.hlsli](../shaders/vrrt/path_sampling_math.hlsli) | Local direction and lobe evaluation using the [vendored MathLib](../shaders/vendor/MathLib/LICENSE.txt). |
| `vrrt/stbn.u8` | Generated locally from 64 scalar textures in NVIDIA's STBN archive. Packing and checksum details follow below. |
| `vrrt/STBN-LICENSE.txt` | Copied from the same archive's `License.txt`. Keep the full notice with the packed data. |
| [vrrt/nrd/minimal/changes.json](../shaders/vrrt/nrd/minimal/changes.json) | Line edits with input and output hashes for pinned NRD shaders. FETCH applies the edits locally. PREBUILT consumes the compiled DXIL and matching manifest. |

### NVIDIA data and SDKs

- [Spatiotemporal Blue Noise](https://github.com/NVIDIA-RTX/STBN/tree/48b2839e4d8b7f0202ac72c6b0ae720d235a5b8b) supplies `Assets/STBN.zip`. The packer reads `stbn_scalar_2Dx1Dx1D_128x128x64x1_0.png` through `_63.png` in numeric order. Each 128 × 128 slice contributes its first channel in row-major order, x fastest. The 1,048,576-byte volume has SHA-256 `51f52f21e5578384585050390821a0a486dcb81e11a716fa7b92fbb6515ba852`. The [STBN license](https://github.com/NVIDIA-RTX/STBN/blob/48b2839e4d8b7f0202ac72c6b0ae720d235a5b8b/License.txt) has separate sections for non-commercial research and evaluation and for commercial use. Review the applicable section for your intended use.
- [NVIDIA NRD 4.18.0](https://github.com/NVIDIA-RTX/NRD/tree/8f12a22fc90e6a3c7f5da4c9c3103633c842963a) supplies the REBLUR source. [The builder](../tools/vrrt/build_minimal_reblur.py) extracts the pinned revision, checks normalized source hashes, applies the edits, verifies the result and builds the custom permutations. Keep the [NRD notice](licenses/NRD.txt) and check terms for source, compiled variants and static libraries before redistribution.
- [SHARC](https://github.com/NVIDIA-RTX/SHARC/tree/4e21b585c33c83d723ca9a1e11bbb1090d145793) supplies the radiance cache headers. Keep `License.md` and `PROVENANCE.md` in the staged `external/SHARC` directory. [Opacity Micro-Map SDK](https://github.com/NVIDIAGameWorks/Opacity-MicroMap-SDK/tree/fc55a508ed9786ccaa21d99877142d47504ac994) supplies the CPU library under its own NVIDIA RTX SDKs terms.

### Other dependencies

The [dependency guide](Dependencies.md) and [archive manifest](../tools/dependencies.json) identify versions and sources. Keep the Microsoft licenses and redistributable lists for DXC and Agility. Preserve upstream notices for DirectX-Headers, DirectXMath, Dear ImGui, ImGuizmo, NRI, ShaderMake, MathLib and their dependencies, including D3D12MemoryAllocator. Windows fonts are local system resources.

## Scenes and recordings

- **Cover image and Hybrid Garden.** The [scene manifest](../tools/assets.json) lists the project's finished material Gaussian models, ray proxies and environment map supplied in the scene packages. The project code license excludes asset data. Preserve attribution for underlying models, textures and environments. Check separate asset permissions before repackaging the GLBs or media.
- **Environment.** `uvs/kloofendal_1k.hdr` is the 1K [Kloofendal 48d Partly Cloudy (Pure Sky)](https://polyhaven.com/a/kloofendal_48d_partly_cloudy_puresky) environment from Poly Haven, [CC0](https://creativecommons.org/publicdomain/zero/1.0/).
- **Bistro.** [Amazon Lumberyard Bistro 5.2](https://developer.nvidia.com/orca/amazon-lumberyard-bistro), Amazon Lumberyard, 2017, provided through NVIDIA ORCA under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). The recorded scenes use converted FBX/DDS data, adjusted normal maps, lighting and glass parameters. Bistro Angel adds the project's material Gaussian statue.
- **Moving Panel.** The recording uses Intel's [New Sponza](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html) with added reflective panels and an animated blocker. Obtain the original scene separately under Intel's terms.
- **Truck.** The standalone recording uses a local standard 3DGS reconstruction. See the [original 3DGS project](https://github.com/graphdeco-inria/gaussian-splatting) and [evaluation setup](https://github.com/graphdeco-inria/gaussian-splatting/blob/main/full_eval.py) for context. The repository and scene downloads exclude the point cloud, reconstruction directory and camera data.

The [build guide](Dependencies.md#scene-files) lists the required paths for optional scenes. Access to an example recording or source file does not grant rights to its underlying assets.
