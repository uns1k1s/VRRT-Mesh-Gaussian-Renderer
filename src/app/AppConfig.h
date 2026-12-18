#pragma once
#include <string>

// Edit startup/runtime options here or pass an AppConfig object to RenderLoop::Run.
// Scene, Pass order and algorithm parameters belong to their own objects.
struct AppConfig
{
    bool vsync = true;                // false: measure unconstrained throughput.
    unsigned frames = 0;              // 0: run until the window closes.
    std::string capture;              // Optional screenshot path; set frames > 0 too.
    bool deterministic = false;       // Fixed rendering clock for comparisons.
    bool fixedCaptureHistory = false; // Exclude diagnostic readback stalls from the temporal filter.
    bool gpuValidation = false;       // Extra D3D12 GPU-based validation.
    bool dumpPipeline = false;        // Write the current Pass order under build/.
    bool verifyGaussian = false;      // Opt-in Gaussian stage readback diagnostics.
    unsigned fpsLimit = 0;            // Optional interactive frame cap. Zero runs at native speed.
};
