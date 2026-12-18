#include "../../core/Renderer.h"
#include "../../../stb_image.h"

namespace
{
std::vector<float> Downsample2x2f(const float *source, int width, int height)
{
    const int w = (std::max)(1, width / 2), h = (std::max)(1, height / 2);
    std::vector<float> out(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const int x0 = x * width / w, x1 = (x + 1) * width / w;
            const int y0 = y * height / h, y1 = (y + 1) * height / h;
            const float inverseArea = 1.f / ((x1 - x0) * (y1 - y0));
            for (int sy = y0; sy < y1; ++sy)
                for (int sx = x0; sx < x1; ++sx)
                    for (int c = 0; c < 4; ++c)
                        out[(y * w + x) * 4 + c] += source[(sy * width + sx) * 4 + c] * inverseArea;
        }
    return out;
}
}

void UploadEnvironment(RendererState &r)
{
    const auto &scene = r.GetScene();
    const float yaw = scene.environmentYaw;
    if (!std::isfinite(yaw))
        throw std::invalid_argument("Environment yaw must be finite");
    int envmap_w = 0, envmap_h = 0, components = 0;
    std::unique_ptr<float, decltype(&stbi_image_free)> image(nullptr, &stbi_image_free);
    std::vector<float> envmap_rgba;
    if (scene.environment.empty())
    {
        envmap_w = 64;
        envmap_h = 32;
        envmap_rgba.resize(envmap_w * envmap_h * 4);
        for (int y = 0; y < envmap_h; ++y)
            for (int x = 0; x < envmap_w; ++x)
            {
                float *pixel = envmap_rgba.data() + (y * envmap_w + x) * 4;
                float sky = .035f + .16f * (1.f - float(y) / envmap_h);
                pixel[0] = sky;
                pixel[1] = sky * 1.15f;
                pixel[2] = sky * 1.5f;
                pixel[3] = 1;
            }
    }
    else
    {
        image.reset(stbi_loadf(scene.environment.c_str(), &envmap_w, &envmap_h, &components, 4));
        if (!image || components < 3 || envmap_w <= 0 || envmap_h <= 0 ||
            envmap_w > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || envmap_h > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw std::runtime_error("Cannot load RGB environment " + scene.environment);
        envmap_rgba.assign(image.get(), image.get() + size_t(envmap_w) * envmap_h * 4);
    }
    for (float value : envmap_rgba)
        if (!std::isfinite(value))
            throw std::invalid_argument("Environment pixels must be finite");

    if (!std::isfinite(scene.environmentIntensity) || scene.environmentIntensity < 0)
        throw std::invalid_argument("Environment intensity must be finite and nonnegative");
    if (scene.environmentIntensity != 1.f)
        for (size_t i = 0; i < envmap_rgba.size(); i += 4)
            for (size_t c = 0; c < 3; ++c)
                envmap_rgba[i + c] *= scene.environmentIntensity;

    XMFLOAT4 sunDirection{}, sunIrradiance{};
    std::vector<float> skyRows;
    XMFLOAT4 skyRowsUV{};
    UINT skyRowCount = 0;
    if (image && scene.environmentSunSplit)
    {
        const auto sun = RtgiEnvironment::ExtractSun(envmap_rgba.data(), envmap_w, envmap_h);
        if (sun.texels)
        {
            // Preserve the original appearance only where the lighting map was edited.
            // A neighboring row at either edge preserves the bilinear footprint.
            const UINT first = sun.firstRow == 0 ? 0 : sun.firstRow - 1;
            const UINT end = (std::min)(UINT(envmap_h), sun.lastRow + 2);
            skyRowCount = end - first;
            const size_t stride = size_t(envmap_w) * 4;
            skyRows.assign(image.get() + first * stride, image.get() + end * stride);
            for (size_t i = 0; i < skyRows.size(); i += 4)
                for (size_t c = 0; c < 3; ++c)
                    skyRows[i + c] *= scene.environmentIntensity;
            RtgiEnvironment::RotateEnvironment(skyRows, envmap_w, skyRowCount, yaw);
            skyRowsUV = {first ? (first + .5f) / envmap_h : 0.f,
                         end == UINT(envmap_h) ? 1.f : (end - .5f) / envmap_h, float(envmap_h) / skyRowCount,
                         -float(first) / skyRowCount};
        }
        const double sine = std::sin(yaw), cosine = std::cos(yaw);
        const double radius = std::acos(std::clamp(1 - sun.solidAngle / (2 * XM_PI), -1.0, 1.0));
        sunDirection = {float(cosine * sun.direction[0] - sine * sun.direction[2]), float(sun.direction[1]),
                        float(sine * sun.direction[0] + cosine * sun.direction[2]), float(std::cos(radius))};
        sunIrradiance = {float(sun.energy[0]), float(sun.energy[1]), float(sun.energy[2]), 0.f};
        printf("[DXR][SunSplit] dir=(%.4f,%.4f,%.4f) E=(%.6f,%.6f,%.6f) omega=%.6e texels=%zu\n", sunDirection.x,
               sunDirection.y, sunDirection.z, sunIrradiance.x, sunIrradiance.y, sunIrradiance.z, sun.solidAngle,
               sun.texels);
    }
    RtgiEnvironment::RotateEnvironment(envmap_rgba, envmap_w, envmap_h, yaw);
    auto sampling = RtgiEnvironment::BuildSamplingData(envmap_rgba.data(), envmap_w, envmap_h);

    std::vector<std::vector<float>> envmips{envmap_rgba};
    std::vector<D3D12_SUBRESOURCE_DATA> envData;
    for (int w = envmap_w, h = envmap_h;;)
    {
        envData.push_back({envmips.back().data(), LONG_PTR(w) * 16, LONG_PTR(w) * h * 16});
        if (envmips.size() == 10 || (w == 1 && h == 1))
            break;
        envmips.push_back(Downsample2x2f(envmips.back().data(), w, h));
        w = (std::max)(1, w / 2);
        h = (std::max)(1, h / 2);
    }
    CHECK_HR(r.commandList->Reset(r.allocator[r.frameIndex].Get(), nullptr));
    const auto newEnv = r.rm.LoadTexture(r.commandList.Get(), envmap_w, envmap_h, DXGI_FORMAT_R32G32B32A32_FLOAT,
                                         UINT(envData.size()), envData.data());
    TexHandle newSkyRows;
    if (skyRowCount)
    {
        const LONG_PTR pitch = LONG_PTR(envmap_w) * 16;
        const D3D12_SUBRESOURCE_DATA data{skyRows.data(), pitch, pitch * skyRowCount};
        newSkyRows =
            r.rm.LoadTexture(r.commandList.Get(), envmap_w, skyRowCount, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, &data);
    }
    TexHandle newPrefiltered;
    auto newLut = r.hIblBrdfLut;
    ComPtr<ID3D12Resource> newSh;
    // Build SH irradiance, GGX radiance mips and a split-sum LUT from the sun-removed HDR map
    // so the prefilter never spreads the direct sun into the environment term.
    {
        using namespace IblPrecompute;
        const auto tStart = std::chrono::high_resolution_clock::now();
        auto msSince = [](std::chrono::high_resolution_clock::time_point t0)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0)
                .count();
        };

        EnvRadianceData envRad;
        BuildEnvRadianceData(envmap_rgba.data(), envmap_w, envmap_h, envRad);

        const auto tSh = std::chrono::high_resolution_clock::now();
        float shCoeffs[9][3] = {};
        ComputeShIrradianceCoeffs(envRad, shCoeffs);
        const double shMs = msSince(tSh);
        printf("[IBL] SH irradiance: 9 coefficients computed in %.1f ms\n", shMs);
        for (int k = 0; k < 9; ++k)
        {
            printf("[IBL]   SH[%d] = (%.6f, %.6f, %.6f)\n", k, shCoeffs[k][0], shCoeffs[k][1], shCoeffs[k][2]);
        }

        // Prefilter the environment with GGX importance sampling.
        const auto tPreStart = std::chrono::high_resolution_clock::now();
        const int srcLevel = (std::min)(int(envmips.size()) - 1, kPrefilterSourceMip);
        const std::vector<float> &srcMip = envmips[srcLevel];
        const int srcW = (std::max)(1, envmap_w >> srcLevel);
        const int srcH = (std::max)(1, envmap_h >> srcLevel);
        std::vector<std::vector<float>> preMips = ComputeGGXPrefilter(srcMip.data(), srcW, srcH);
        const double preMs = msSince(tPreStart);
        printf("[IBL] GGX prefilter: %d mips (%dx%d base), %d samples/texel, %.1f ms\n", kPrefilterMipCount,
               kPrefilterWidth, kPrefilterHeight, kPrefilterSamples, preMs);

        // Integrate the split-sum BRDF coefficients.
        const auto tLut = std::chrono::high_resolution_clock::now();
        std::vector<float> brdfLutData = newLut.Valid() ? std::vector<float>{} : ComputeBrdfLut();
        const double lutMs = msSince(tLut);
        printf("[IBL] BRDF LUT: %dx%d, %d samples, %.1f ms\n", kBrdfLutSize, kBrdfLutSize, kBrdfLutSamples, lutMs);

        // Raster and compute share these textures.
        D3D12_SUBRESOURCE_DATA preData[kPrefilterMipCount] = {};
        {
            int mw = kPrefilterWidth, mh = kPrefilterHeight;
            for (int m = 0; m < kPrefilterMipCount; ++m)
            {
                preData[m].pData = preMips[(size_t)m].data();
                preData[m].RowPitch = (LONG_PTR)mw * 16;
                preData[m].SlicePitch = (LONG_PTR)mw * mh * 16;
                mw = (std::max)(1, mw / 2);
                mh = (std::max)(1, mh / 2);
            }
        }
        newPrefiltered = r.rm.LoadTexture(r.commandList.Get(), kPrefilterWidth, kPrefilterHeight,
                                          DXGI_FORMAT_R32G32B32A32_FLOAT, kPrefilterMipCount, preData);
        D3D12_SUBRESOURCE_DATA lutData = {};
        lutData.pData = brdfLutData.data();
        lutData.RowPitch = (LONG_PTR)kBrdfLutSize * 8;
        lutData.SlicePitch = (LONG_PTR)kBrdfLutSize * kBrdfLutSize * 8;
        if (!newLut.Valid())
            newLut = r.rm.LoadTexture(r.commandList.Get(), kBrdfLutSize, kBrdfLutSize, DXGI_FORMAT_R32G32_FLOAT, 1,
                                      &lutData);
        r.rm.Get(newPrefiltered).TransitionTo(r.commandList.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        r.rm.Get(newLut).TransitionTo(r.commandList.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);

        // Reserve a 256-byte aligned CB for the 160-byte payload.
        EnvIblConstants iblCb = {};
        for (int k = 0; k < 9; ++k)
        {
            iblCb.sh[k] = DirectX::XMFLOAT4(shCoeffs[k][0], shCoeffs[k][1], shCoeffs[k][2], 0.0f);
        }
        iblCb.iblParams = DirectX::XMFLOAT4((float)kPrefilterMipCount, 0.0f, 0.0f, 0.0f);
        newSh = r.dev.CreateCommonBuffer(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *shCbPtr = nullptr;
        CHECK_HR(newSh->Map(0, nullptr, &shCbPtr));
        memcpy(shCbPtr, &iblCb, sizeof(iblCb));
        newSh->Unmap(0, nullptr);

        uint64_t preBytes = 0;
        {
            int mw = kPrefilterWidth, mh = kPrefilterHeight;
            for (int m = 0; m < kPrefilterMipCount; ++m)
            {
                preBytes += (uint64_t)mw * (uint64_t)mh * 16u;
                mw = (std::max)(1, mw / 2);
                mh = (std::max)(1, mh / 2);
            }
        }
        const uint64_t lutBytes = (uint64_t)kBrdfLutSize * (uint64_t)kBrdfLutSize * 8u;
        const double totalMs = msSince(tStart);
        printf("[IBL] IBL precompute total %.1f ms (SH %.1f + prefilter %.1f + LUT %.1f)\n", totalMs, shMs, preMs,
               lutMs);
        printf("[IBL] extra GPU memory: prefilter=%llu B LUT=%llu B SH-CB=256 B total=%llu B (%.3f MiB)\n",
               (unsigned long long)preBytes, (unsigned long long)lutBytes,
               (unsigned long long)(preBytes + lutBytes + 256u),
               (double)(preBytes + lutBytes + 256u) / (1024.0 * 1024.0));
        fflush(stdout);
    }

    r.SubmitInitializationUploads(r.dev);
    const auto oldEnv = r.hEnvMap;
    const auto oldSkyRows = r.hSkySunRows;
    r.hSkySunRows = newSkyRows;
    r.skySunRowsUV = skyRowsUV;
    const auto oldPrefiltered = r.hIblPrefiltered;
    r.hEnvMap = newEnv;
    r.hIblPrefiltered = newPrefiltered;
    r.hIblBrdfLut = newLut;
    r.envShIblCb = std::move(newSh);
    r.envShIblCbGpu = r.envShIblCb->GetGPUVirtualAddress();
    r.originalEnvSunDirCosR = r.envSunDirCosR = sunDirection;
    r.originalEnvSunIrradiance = r.envSunIrradiance = sunIrradiance;
    r.rtgiEnvironment = std::move(sampling);
    r.environmentScene = scene.Identity();
    r.environmentPath = scene.environment;
    r.environmentRequest = scene.EnvironmentRevision();
    r.environmentIntensity = scene.environmentIntensity;
    r.environmentYaw = yaw;
    r.environmentSunSplit = scene.environmentSunSplit;
    ++r.environmentVersion;
    if (r.srvDynamic)
    {
        r.scenePreparation.SetEnvironment(newEnv);
        auto update = [&](TexHandle handle, UINT slot)
        {
            const auto &texture = r.rm.Get(handle);
            const auto view = TextureSrvDesc(texture, texture.res->GetDesc().Format, texture.mipLevels);
            CreateSrv(NativeDevice(r.device), texture.res.Get(), &view, r.dev.srvSlots.Cpu(slot));
        };
        update(newEnv, r.frameTableBase + 6);
        update(newPrefiltered, r.envIblSrvBase);
        r.rm.Destroy(oldEnv, r.fenceValue);
        if (r.rm.Alive(oldSkyRows))
            r.rm.Destroy(oldSkyRows, r.fenceValue);
        r.rm.Destroy(oldPrefiltered, r.fenceValue);
    }
}
