# VRRT-Mesh-Gaussian-Renderer

A DirectX 12 renderer with Variable Rate Ray Tracing (VRRT) for triangle meshes and hybrid scenes with relightable Gaussians, plus a standalone 3D Gaussian Splatting viewer.

![Hybrid Demo with a Gaussian angel and teapot, a mesh cube and three reflective panels](docs/media/cover.png)

## Quick start

On **Windows x64** with a DXR-capable GPU, [set up the build tools](docs/Dependencies.md#tools-and-graphics-support), then run these commands from the project folder.

```powershell
.\build.bat
.\out\Release\FastVRRT.exe
```

The built-in mesh demo runs without scene downloads. To load the cover scene, extract [demo.zip](https://github.com/uns1k1s/VRRT-Mesh-Gaussian-Renderer/releases/download/scenes-v1/demo.zip) into the project folder and launch again.

**Controls** · WASD to move · Space / Ctrl to rise or descend · Shift to move faster · Tab for the panel · F2 for the editor

## Performance

**GeForce RTX 5080 · DirectX 12 · Native 2560 × 1440 · Borderless fullscreen · REBLUR · TAA · SHARC · VSync off**

| Scene | Gaussians | NRD-Sample (FPS) | FastVRRT (FPS) | Speedup |
| --- | ---: | ---: | ---: | ---: |
| Bistro Interior | — | 89.3 | **125.6** | **1.41×** |
| Bistro Exterior | — | 73.7 | **110.8** | **1.50×** |
| Hybrid Garden | 2,430,463 | — | **135.6 static / 121.8 mixed** | — |

Each result is the median FPS of three runs, with 120 warm-up frames and 2,560 measured frames per run. In Hybrid Garden, *static* uses a fixed camera. The *mixed* loop holds the camera still for 25% of the frames and moves or rotates it for the remaining 75%.

Both renderers use the same Bistro assets and camera paths. We adapted [NRD-Sample](https://github.com/NVIDIA-RTX/NRD-Sample/tree/324fd9acc6cb30228c58976d19dafb33e1ab8274) for Bistro import, camera replay, SDR output and timing. NRD-Sample uses 1 sample per pixel. FastVRRT targets an average of 1 sample per active surface pixel. Shading and lighting differ, including the exterior sky model.

## Demos

The previews show each shot in full. The original recordings are 2560 × 1440 at 60 fps.

### Moving Panel

A panel moves back and forth in front of four reflective surfaces with different roughness values. [Download MP4](docs/media/videos/panel-a.mp4)

https://github.com/user-attachments/assets/4aeca5f2-8b82-4c33-b121-76bb05a86b36

### Moving Panel · Allocated SPP

A heatmap shows how the sample count varies from 0 to 16 per pixel as the panel moves. [Download MP4](docs/media/videos/count-b.mp4)

https://github.com/user-attachments/assets/ccdc31f9-47e3-4f6e-a9f2-cc9748dd6e87

### Hybrid Garden

The garden and all 13 props are built from **2,430,463 relightable Gaussians**. As the sun sets, a warm light casts moving shadows across the paving. [Download MP4](docs/media/videos/garden-a.mp4)

https://github.com/user-attachments/assets/73969441-fe82-4aa7-a008-745c4c17b34d

### Bistro Exterior

The camera rounds the street corner and looks back through the stone arch. [Download MP4](docs/media/videos/exterior-b.mp4)

https://github.com/user-attachments/assets/de1ab3d0-4c72-4262-8e57-374aa31d13cb

### Bistro Interior

Reflections shift across the glassware as the camera moves from the dining tables to the bar. [Download MP4](docs/media/videos/interior-a.mp4)

https://github.com/user-attachments/assets/854230ce-0a4c-45ee-899b-078d702485ac

![Bistro Angel with a relightable Gaussian statue in a triangle mesh interior](docs/media/bistro-angel.png)

*The relightable Gaussian angel from the cover appears inside the Bistro dining room.*

### Inside the renderer

- **Adaptive sampling and GPU scheduling.** VRRT allocates a ray budget across pixels, then groups work by ray direction. In the Moving Panel sample-count view, `Allocated SPP (Count)` shows how many samples each pixel actually received, including zero.
- **Shared lighting for meshes and material Gaussians.** Each relightable model pairs Gaussians with a triangle proxy for ray queries. Both representations follow the same object transform. The classification view below shows which surfaces contribute to the camera image.
- **Reflections.** We optimized shading for mirrors and glossy surfaces to reduce noise in reflections.
- **Performance engineering.** The renderer reuses Gaussian ordering when the view and scene permit it, queries [SHARC](https://github.com/NVIDIA-RTX/SHARC) for eligible indirect paths and feeds variable sample counts into its [NRD](https://github.com/NVIDIA-RTX/NRD) integration.

![Mesh and material Gaussian classification from the cover camera](docs/media/mesh-gaussian.png)

![Primary surface G-buffer showing Albedo, Normal, Roughness and Metallic](docs/media/gbuffer.png)

*The four views show albedo, surface normals, roughness and metallic values for the cover scene.*

## Assets

[The scene manifest](tools/assets.json) records archive SHA-256 hashes, file sizes, per-file hashes and Gaussian counts. The installer checks existing files before downloading. Move a modified file aside if you want to restore its packaged version.

| Scene | Inputs |
| --- | --- |
| `demo` | Generated mesh geometry. |
| `hybrid-demo`, `hybrid-demo-b` | `demo.zip` supplies the angel, teapot and `uvs/kloofendal_1k.hdr`. The second layout uses the same files. |
| `hybrid-garden` | Extract `demo.zip` and [garden.zip](https://github.com/uns1k1s/VRRT-Mesh-Gaussian-Renderer/releases/download/scenes-v1/garden.zip) into the project folder. The garden and its 13 props contain 2,430,463 Gaussians across 14 GLBs. |
| `bistro-exterior`, `bistro-interior`, `bistro-angel` | Separate prepared Bistro scene files. The Angel variant also uses `angel.glb` from the demo. |
| `moving-panel` | Separate prepared Intel New Sponza scene and environment. |
| `truck` | Your own standard 3DGS PLY file. |

Run `.\out\Release\FastVRRT.exe --scene hybrid-garden` to open the garden. Use `--assets ".\scene data"` to point to a different folder containing `assets` and `uvs`. See [scene layout and offline installation](docs/Dependencies.md#scene-files).

**Standalone 3DGS** — Supply a PLY exported in the [original 3DGS format](https://github.com/graphdeco-inria/gaussian-splatting). Replace the example path with your file. The [Truck evaluation setup](https://github.com/graphdeco-inria/gaussian-splatting/blob/main/full_eval.py) provides dataset context. The viewer uses a Truck-specific starting pose and orientation, so other reconstructions may require camera adjustments.

```powershell
.\out\Release\FastVRRT.exe --scene truck --ply ".\my-model\point_cloud.ply"
```

## Building from source

The [build guide](docs/Dependencies.md) covers Windows prerequisites, SDK setup, Debug builds, tests and troubleshooting. Keep `FastVRRT.exe` with its DLLs and runtime directories.

## Known limitations

- Standard 3DGS displays the appearance stored in the point cloud. The relighting examples use material Gaussians with ray proxies.
- The Bistro and Sponza recordings use prepared scenes. The source tree includes their scene definitions. The two downloadable packages cover Hybrid Demo and Hybrid Garden.

## References and licensing

**Related work.** Bo et al., [GHPT: Real-Time Relightable Gaussian Splatting using Hybrid Path Tracing](https://openaccess.thecvf.com/content/CVPR2026/html/Bo_GHPT_Real-Time_Relightable_Gaussian_Splatting_using_Hybrid_Path_Tracing_CVPR_2026_paper.html), CVPR 2026. GHPT rasterizes Gaussians into a G-buffer and traces rays against a reconstructed mesh to compute visibility and indirect lighting.

The [Variable Rate Ray Tracing presentation at Advances in Real-Time Rendering](https://advances.realtimerendering.com/s2026/index.html), [NVIDIA NRD-Sample](https://github.com/NVIDIA-RTX/NRD-Sample), [NRD](https://github.com/NVIDIA-RTX/NRD) and [SHARC](https://github.com/NVIDIA-RTX/SHARC) inform the implementation. See the [pass graph](src/main.cpp) and [scene examples](src/examples) to follow the code.

This software contains source code provided by NVIDIA Corporation. The [MIT license](LICENSE) covers original project code. See [third-party notices](THIRD_PARTY_NOTICES.md) for separate SDK, shader, data and scene terms.
