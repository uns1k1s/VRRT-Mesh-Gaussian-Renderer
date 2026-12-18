#include "Replay.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace
{
[[noreturn]] void Invalid(std::string_view flag, std::string_view value)
{
    throw std::invalid_argument("Invalid " + std::string(flag) + " value: " + std::string(value));
}

template <class T> T Number(std::string_view flag, std::string_view value, T min, T max)
{
    T result{};
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !(result >= min && result <= max))
        Invalid(flag, value);
    return result;
}

int Choice(std::string_view flag, std::string_view value, std::initializer_list<std::string_view> names)
{
    const auto found = std::ranges::find(names, value);
    if (found == names.end())
        Invalid(flag, value);
    return int(found - names.begin());
}

void SelectOutput(std::filesystem::path &path, std::string_view flag, std::string_view value)
{
    if (value.empty())
        throw std::invalid_argument("Missing output path for " + std::string(flag));
    if (!path.empty())
        throw std::invalid_argument("Duplicate output option " + std::string(flag));
    path = value;
}
}

void Replay::SelectFrames(std::string_view list)
{
    while (!list.empty())
    {
        const auto comma = list.find(',');
        const auto tick = Number("--spp-capture", list.substr(0, comma), 0u, 1000000u);
        if (!sppFrames_.try_emplace(tick).second || sppFrames_.size() > 16)
            throw std::invalid_argument("Select no more than sixteen distinct SPP capture frames");
        if (comma == list.npos)
            return;
        list.remove_prefix(comma + 1);
    }
    throw std::invalid_argument("Expected a comma-separated list of SPP capture frames");
}

LaunchOptions LaunchOptions::Parse(int argc, char **argv)
{
    LaunchOptions options;
    auto &s = options.settings;
    std::filesystem::path rgbaPath, countPath;
    wchar_t assets[32768];
    const auto length = GetEnvironmentVariableW(L"FASTVRRT_ASSETS", assets, 32768);
    if (length >= 32768)
        throw std::invalid_argument("FASTVRRT_ASSETS path exceeds the Windows limit");
    if (length)
        options.assetRoot = std::filesystem::absolute(assets);
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view flag = argv[i];
        auto value = [&]() -> std::string_view
        {
            if (++i >= argc)
                throw std::invalid_argument("Missing argument for " + std::string(flag));
            return argv[i];
        };
        if (flag == "--profiling-no-ui")
            options.profilingNoUi = true;
        else if (flag == "--gpu-validation")
            options.app.gpuValidation = true;
        else if (flag == "--fullscreen")
            options.fullscreen = true;
        else if (flag == "--no-vsync")
            options.app.vsync = false;
        else if (flag == "--ply")
            options.ply = std::filesystem::absolute(value());
        else if (flag == "--scene")
            options.initialScene = value();
        else if (flag == "--assets" || flag == "--asset-root")
            options.assetRoot = std::filesystem::absolute(value());
        else if (flag == "--seed")
            s.rtgiSeed = Number(flag, value(), uint32_t{0}, UINT32_MAX);
        else if (flag == "--target-spp")
            s.vrrtTargetSpp = Number(flag, value(), .0625f, 16.f);
        else if (flag == "--max-spp")
            s.vrrtMaxSpp = Number(flag, value(), 1, 16);
        else if (flag == "--width")
            options.width = Number(flag, value(), 320u, 16384u);
        else if (flag == "--height")
            options.height = Number(flag, value(), 180u, 16384u);
        else if (flag == "--panel-roughness")
            options.roughness = Number(flag, value(), 0.f, 1.f);
        else if (flag == "--panel-metallic")
            options.metallic = Number(flag, value(), 0.f, 1.f);
        else if (flag == "--vrrt-psr")
            s.vrrtPsr = VrrtPsr(Choice(flag, value(), {"off", "strict", "approx"}));
        else if (flag == "--vrrt-omm")
            options.opacity = Choice(flag, value(), {"off", "mip2"}) != 0;
        else if (flag == "--vrrt-specular-prepass")
            s.reblurSpecularPrepassRadius = Number(flag, value(), 0.f, 64.f);
        else if (flag == "--pipeline")
            throw std::invalid_argument("FastVRRT is the only pipeline. Remove the pipeline selector.");
        else if (flag == "--replay")
        {
            if (options.replay)
                throw std::invalid_argument("Only one replay can be selected");
            auto &replay = options.replay.emplace();
            replay.scene = value();
            const auto size = value();
            const auto x = size.find('x');
            if (x == size.npos)
                throw std::invalid_argument("Expected --replay SCENE WIDTHxHEIGHT OUTPUT");
            options.width = replay.width = Number(flag, size.substr(0, x), 1u, 16384u);
            options.height = replay.height = Number(flag, size.substr(x + 1), 1u, 16384u);
            replay.output = std::filesystem::absolute(value());
        }
        else if (options.replay)
        {
            auto &replay = *options.replay;
            if (flag == "--timing-only")
                replay.timingOnly = true;
            else if (flag == "--capture-all")
                replay.captureAll = true;
            else if (flag == "--show-panel")
                replay.showPanel = true;
            else if (flag == "--show-editor")
                replay.showEditor = replay.showPanel = true;
            else if (flag == "--warmup")
                replay.warmup = Number(flag, value(), 0u, 1000000u);
            else if (flag == "--frames")
                replay.count = Number(flag, value(), 1u, 1000000u);
            else if (flag == "--camera-track")
                replay.ReadCameraTrack(value());
            else if (flag == "--rgba")
                SelectOutput(rgbaPath, flag, value());
            else if (flag == "--count-sidecar")
                SelectOutput(countPath, flag, value());
            else if (flag == "--view")
            {
                const auto view = value();
                if (view == "count")
                    s.vrrtDebug = 11;
                else if (view == "classification")
                    s.vrrtDebug = 15;
                else
                    Invalid(flag, view);
            }
            else if (flag == "--light-sweep")
                replay.lightFrames_ = Number(flag, value(), 2u, 1000000u);
            else if (flag == "--sunset-heading")
                replay.sunsetHeading_ = Number(flag, value(), -6.3f, 6.3f);
            else if (flag == "--lantern-travel")
                replay.lanternTravel_ = Number(flag, value(), -6.3f, 6.3f);
            else if (flag == "--spp-capture")
                replay.SelectFrames(value());
            else if (flag == "--motion")
            {
                replay.motion = value();
                if (replay.motion != "cycle" && replay.motion != "static" && replay.motion != "round-trip" &&
                    replay.motion != "sunset")
                    Invalid(flag, replay.motion);
            }
            else
                throw std::invalid_argument("Unsupported replay option " + std::string(flag));
        }
        else
            throw std::invalid_argument("Unknown option " + std::string(flag) +
                                        ". Replay options follow --replay SCENE WIDTHxHEIGHT OUTPUT.");
    }
    if ((options.initialScene == "truck" || (options.replay && options.replay->scene == "truck")) &&
        options.ply.empty())
        throw std::invalid_argument("The truck scene requires --ply PATH to a local standard 3DGS PLY file");
    if (options.replay)
    {
        auto &replay = *options.replay;
        if (!options.initialScene.empty())
            throw std::invalid_argument("Replay already selects a scene");
        if (options.width != replay.width || options.height != replay.height)
            throw std::invalid_argument("Replay already sets the resolution");
        if (replay.timingOnly &&
            (replay.CapturesSpp() || replay.captureAll || !rgbaPath.empty() || !countPath.empty()))
            throw std::invalid_argument(
                "--timing-only conflicts with --rgba, --count-sidecar, --spp-capture and --capture-all");
        if (replay.CapturesSpp() && replay.sppFrames_.rbegin()->first >= replay.count)
            throw std::invalid_argument("--spp-capture frame numbers must be in [0, --frames)");
        if (replay.captureAll && !replay.CapturesSpp())
            throw std::invalid_argument("--capture-all requires --spp-capture");
        if (!countPath.empty() && (rgbaPath.empty() || s.vrrtDebug))
            throw std::invalid_argument("--count-sidecar requires --rgba with the final view");
        if (!countPath.empty() && countPath.lexically_normal() == rgbaPath.lexically_normal())
            throw std::invalid_argument("--rgba and --count-sidecar require separate outputs");
        if (replay.lightFrames_ && replay.scene != "hybrid-garden")
            throw std::invalid_argument("--light-sweep requires hybrid-garden");
        if (replay.motion == "round-trip" && replay.scene != "moving-panel")
            throw std::invalid_argument("round-trip requires moving-panel");
        if ((replay.motion == "sunset" && (replay.scene != "hybrid-garden" || replay.lightFrames_)) ||
            (replay.motion != "sunset" && (replay.sunsetHeading_ || replay.lanternTravel_)))
            throw std::invalid_argument("Use --motion sunset on hybrid-garden without --light-sweep");
        // Opening a file can truncate it or block on a pipe. Validate the whole command first.
        replay.samples_.resize(replay.count);
        std::filesystem::create_directories(replay.output);
        if (!rgbaPath.empty())
        {
            replay.rgba_.open(rgbaPath, std::ios::binary);
            if (!replay.rgba_)
                throw std::runtime_error("Could not open the RGBA output");
        }
        if (!countPath.empty())
        {
            replay.counts_.open(countPath, std::ios::binary);
            if (!replay.counts_)
                throw std::runtime_error("Could not open the Count output");
        }
        options.app.vsync = false;
        options.app.deterministic = true;
        options.app.fixedCaptureHistory = replay.CapturesSpp() || replay.rgba_.is_open();
        options.app.frames = replay.TotalPresents();
    }
    return options;
}

void Replay::PrepareBudgetJournal(unsigned submitted, RendererState &state)
{
    auto &ctx = state.renderContext;
    const bool measured = submitted >= TimingStart() && submitted < TimingStart() + count;
    ctx.recording = measured && rgba_.is_open() ? &recording_[submitted % recording_.size()] : nullptr;
    ctx.countRecording = measured && counts_.is_open() ? &countViews_[submitted % countViews_.size()] : nullptr;
    const auto tick = submitted >= TimingStart() ? sppFrames_.find(submitted - TimingStart()) : sppFrames_.end();
    ctx.sppCapture = tick == sppFrames_.end() ? nullptr : &tick->second;
    if (ctx.sppCapture)
    {
        auto &capture = *ctx.sppCapture;
        capture.crop = {0, 0, 0, width, height, 1};
        capture.audit = captureAll;
    }
    ctx.replayBudgetJournal = nullptr;
    if (timingOnly || submitted < TimingStart() || submitted >= TimingStart() + count)
        return;
    const UINT stride = kBudgetJournalWords * sizeof(UINT);
    if (!budgetJournal_)
        budgetJournal_ = state.dev.CreateCommonBuffer(UINT64(count) * stride, D3D12_HEAP_TYPE_READBACK,
                                                      D3D12_RESOURCE_STATE_COPY_DEST);
    ctx.replayBudgetJournal = budgetJournal_.Get();
    ctx.replayBudgetOffset = UINT64(submitted - TimingStart()) * stride;
}

void Replay::InitializeCamera(Scene &s)
{
    if (lightFrames_)
    {
        // Use the extracted HDR sun. Changing its yaw re-evaluates lighting confidence
        // without invalidating the previous frame's surfaces or rebuilding the light list.
        sun_ = &s.sunMotion;
        sun_->skyYaw = -XM_PIDIV4;
    }
    if (motion == "sunset")
    {
        sun_ = &s.sunMotion;
        LightDesc lamp;
        lamp.position = {-.65f, 1.55f, -.94f};
        lamp.color = {1.f, .54f, .22f};
        lamp.intensity = 0;
        lantern_ = &s.Lights().Create(lamp);
        AnimateSunset(0);
    }
    start_ = BenchmarkCamera::StartCamera(s.cam, scene);
    if (!cameraTrack_.empty())
        SetTrackedPose(start_, cameraTrack_.front());
}

namespace
{
float Transition(float start, float end, float time)
{
    const float t = std::clamp((time - start) / (end - start), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

XMFLOAT3 Twilight(XMFLOAT3 dusk, XMFLOAT3 night, float setting, float fading)
{
    XMFLOAT3 result;
    const auto warm = XMVectorLerp(XMVectorReplicate(1.f), XMLoadFloat3(&dusk), setting);
    XMStoreFloat3(&result, XMVectorLerp(warm, XMLoadFloat3(&night), fading));
    return result;
}
} // namespace

void Replay::AnimateSunset(float seconds) const
{
    const float sunset = Transition(3, 10, seconds);
    const float fade = Transition(9, 13, seconds);
    sun_->skyYaw = sunsetHeading_ + sunset * .72f;
    sun_->elevationDelta = -.69f * sunset - .19f * fade;
    sun_->sunScale = Twilight({.72f, .32f, .105f}, {}, sunset, fade);
    sun_->skyScale = Twilight({.41f, .235f, .19f}, {.071f, .112f, .208f}, sunset, fade);
    auto lamp = lantern_->GetDesc();
    lamp.intensity = 5.6f * Transition(9, 13, seconds);
    lamp.position.x = -.65f + lanternTravel_ * Transition(11, 16, seconds);
    lantern_->Animate(lamp);
}

void Replay::Position(Camera &camera, unsigned submitted) const
{
    if (lantern_)
        AnimateSunset(submitted > TimingStart() ? float(submitted - TimingStart()) / 60.f : 0.f);
    if (sun_ && submitted >= TimingStart() && submitted - TimingStart() < lightFrames_)
    {
        const float t = float(submitted - TimingStart()) / (lightFrames_ - 1);
        sun_->skyYaw = -XM_PIDIV4 * cosf(XM_PI * t);
    }
    if (panel)
    {
        const auto tick = motion == "cycle" && submitted > warmup ? submitted - warmup - 1 : 0;
        if (motion == "round-trip")
            panel->ApplyRoundTrip(submitted > TimingStart() ? submitted - TimingStart() : 0);
        else
            panel->ApplyFrame(tick);
        if (cameraTrack_.empty())
            return;
    }
    if (!cameraTrack_.empty())
    {
        camera = start_;
        SetTrackedPose(camera, cameraTrack_[(std::min)(size_t(submitted), cameraTrack_.size() - 1)]);
        return;
    }
    if (submitted == 0)
        return; // Match the native replay bootstrap and frame-seed index.
    camera = start_;
    if (motion == "cycle")
        BenchmarkCamera::Cycle(camera, start_, submitted - 1);
}

void Replay::CheckWindow(HWND window, const RendererState &state) const
{
    RECT client{};
    DXGI_SWAP_CHAIN_DESC1 swap{};
    CHECK_HR(state.swapChain->GetDesc1(&swap));
    if (!IsWindowVisible(window) || IsIconic(window) || !GetClientRect(window, &client) ||
        unsigned(client.right) != width || unsigned(client.bottom) != height || state.width != width ||
        state.height != height || swap.Width != width || swap.Height != height)
        throw std::runtime_error(
            "Visible Win32 client, render target and DXGI swap chain must all match the requested native size");
}

void Replay::Record(unsigned submitted, const RendererState &r, const Camera &camera)
{
    if (r.lastPresentResult != S_OK)
        throw std::runtime_error("Present did not return S_OK; check that the app is on the interactive desktop");
    const unsigned first = TimingStart();
    const auto now =
        std::chrono::duration_cast<std::chrono::nanoseconds>(r.presentReturned.time_since_epoch()).count();
    if (submitted % 120 == 0)
    {
        if (!memoryAdapter_)
        {
            Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
            if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                factory->EnumAdapterByLuid(r.device->GetAdapterLuid(), IID_PPV_ARGS(&memoryAdapter_));
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (memoryAdapter_ &&
            SUCCEEDED(memoryAdapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
            residency_.push_back({submitted, memory.CurrentUsage, memory.Budget});
    }
    if (submitted >= first && submitted < first + count)
    {
        auto &s = samples_[submitted - first];
        s.previous = lastReturn_;
        s.current = now;
        s.fence = r.fenceValue;
        s.wait = r.frameWaitCpuMs;
        s.present = r.presentCpuMs;
        XMStoreFloat3(&s.eye, camera.eye);
        s.yaw = camera.yaw;
        s.pitch = camera.pitch;
        s.sunYaw = sun_ ? sun_->skyYaw : 0.f;
        if (panel)
            s.panelZ = panel->BlockerZ();
        if (lantern_)
        {
            s.elevation = sun_->elevationDelta;
            s.sunScale = sun_->sunScale;
            s.skyScale = sun_->skyScale;
            const auto light = lantern_->GetDesc();
            s.lanternX = light.position.x;
            s.lanternIntensity = light.intensity;
        }
        s.historyReset = r.renderContext.nrdSignals.reset;
        if (s.previous >= s.current)
            throw std::runtime_error("Non-increasing Present timestamp");
    }
    lastReturn_ = now;
    if (submitted >= first + RendererState::kFrames)
    {
        auto &s = samples_[submitted - first - RendererState::kFrames];
        if (!r.profiler.HasResults() || r.profiler.ResultFence() != s.fence)
            throw std::runtime_error("GPU timestamp mismatch for presented frame");
        // The existing profiler fence also covers the back-buffer copy on this queue.
        if (rgba_.is_open())
            recording_[(submitted - RendererState::kFrames) % recording_.size()].WriteRgba(rgba_);
        if (counts_.is_open())
            countViews_[(submitted - RendererState::kFrames) % countViews_.size()].WriteRgba(counts_);
        s.gpu = r.profiler.FrameMs();
        s.passes = {r.profiler.PassMs(2),
                    r.profiler.SectionMs(GpuSection::SharcTrain),
                    r.profiler.SectionMs(GpuSection::SharcResolve),
                    r.profiler.SectionMs(GpuSection::CachedTrace),
                    r.profiler.SectionMs(GpuSection::NrdSignals),
                    r.profiler.PassMs(17),
                    r.profiler.PassMs(5),
                    r.profiler.SectionMs(GpuSection::GlassTransport),
                    r.profiler.SectionMs(GpuSection::CachedTraceProbe),
                    r.profiler.SectionMs(GpuSection::VrrtGradient),
                    r.profiler.SectionMs(GpuSection::VrrtBudget),
                    r.profiler.SectionMs(GpuSection::VrrtIntegration),
                    r.profiler.SectionMs(GpuSection::VrrtReconstruction),
                    r.profiler.SectionMs(GpuSection::MappingTotal),
                    r.profiler.SectionMs(GpuSection::MappingPublish),
                    r.profiler.SectionMs(GpuSection::MappingArgs),
                    r.profiler.SectionMs(GpuSection::MappingTrace),
                    r.profiler.SectionMs(GpuSection::MappingResolve),
                    r.profiler.SectionMs(GpuSection::MappingDirect),
                    r.profiler.SectionMs(GpuSection::MappingOrder),
                    r.profiler.SectionMs(GpuSection::MappingInner),
                    r.profiler.SectionMs(GpuSection::SharcClear),
                    r.profiler.SectionMs(GpuSection::VrrtSppDisplay)};
        s.gaussian = {r.profiler.PassMs(6),
                      r.profiler.SectionMs(GpuSection::GaussianPreprocess),
                      r.profiler.SectionMs(GpuSection::GaussianDLB),
                      r.profiler.SectionMs(GpuSection::GaussianGenerateKeys),
                      r.profiler.SectionMs(GpuSection::GaussianOneSweep),
                      r.profiler.SectionMs(GpuSection::GaussianTileRanges),
                      r.profiler.SectionMs(GpuSection::GaussianSplatter)};
    }
}

void Replay::Save(unsigned submitted, HWND window, const RendererState &r, const Pipeline &pipeline) const
{
    const auto &settings = pipeline.Settings();
    if (submitted != TotalPresents())
        throw std::runtime_error("Window closed before all Present intervals were recorded");
    CheckWindow(window, r);
    if ((rgba_.is_open() && !rgba_) || (counts_.is_open() && !counts_))
        throw std::runtime_error("Incomplete frame recording");
    for (const auto &[tick, frame] : sppFrames_)
        frame.Write(output / "spp" / std::to_string(tick));
    if (budgetJournal_)
    {
        std::ofstream file(output / "mapping-frame-status.csv");
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file << "trajectory_frame,allocated\n";
        const UINT *words = nullptr;
        const UINT stride = kBudgetJournalWords;
        D3D12_RANGE range{0, SIZE_T(count) * stride * sizeof(UINT)};
        void *data = nullptr;
        CHECK_HR(budgetJournal_->Map(0, &range, &data));
        words = static_cast<const UINT *>(data);
        for (UINT i = 0; i < count; ++i)
            file << TimingStart() - 1 + i << ',' << words[stride * i] << '\n';
        D3D12_RANGE empty{};
        budgetJournal_->Unmap(0, &empty);
    }
    std::ofstream rows;
    rows.exceptions(std::ios::badbit | std::ios::failbit);
    rows.open(output / "present.csv");
    rows << std::setprecision(11)
         << "trajectory_frame,fence,previous_present_ns,present_ns,interval_ms,gpu_ms,cpu_fence_wait_ms,cpu_"
            "present_ms,eye_x,eye_y,eye_z,yaw,pitch,"
         << "geometry_ms,sharc_train_ms,sharc_resolve_ms,path_trace_ms,nrd_signals_ms,nrd_ms,compose_ms,glass_ms,"
            "trace_probe_ms,"
            "vrrt_gradient_ms,vrrt_budget_ms,vrrt_integration_ms,vrrt_reconstruction_ms,"
            "mapping_total_ms,mapping_apply_publish_ms,mapping_args_ms,mapping_trace_ms,mapping_resolve_ms,mapping_"
            "direct_ms,order_ms,gi_inner_ms,sharc_clear_ms,spp_display_ms"
            ",gaussian_ms,gaussian_preprocess_ms,gaussian_scan_ms,gaussian_keys_ms,gaussian_sort_ms,gaussian_"
            "ranges_ms,gaussian_splatter_ms,sun_yaw_rad,nrd_reset,panel_z,sun_elevation_delta,sun_r,sun_g,sun_b,"
            "sky_r,sky_g,sky_b,lamp_x,lamp_intensity"
            "\n";
    std::vector<double> intervals, gpu;
    intervals.reserve(count);
    gpu.reserve(count);
    unsigned late = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        const auto &s = samples_[i];
        const double ms = double(s.current - s.previous) * 1e-6;
        intervals.push_back(ms);
        gpu.push_back(s.gpu);
        if (ms > 16.67)
            ++late;
        rows << TimingStart() - 1 + i << ',' << s.fence << ',' << s.previous << ',' << s.current << ',' << ms << ','
             << s.gpu << ',' << s.wait << ',' << s.present << ',' << s.eye.x << ',' << s.eye.y << ',' << s.eye.z
             << ',' << s.yaw << ',' << s.pitch;
        for (double msGpu : s.passes)
            rows << ',' << msGpu;
        for (double msGpu : s.gaussian)
            rows << ',' << msGpu;
        rows << ',' << s.sunYaw << ',' << s.historyReset << ',' << s.panelZ << ',' << s.elevation << ','
             << s.sunScale.x << ',' << s.sunScale.y << ',' << s.sunScale.z << ',' << s.skyScale.x << ','
             << s.skyScale.y << ',' << s.skyScale.z << ',' << s.lanternX << ',' << s.lanternIntensity << '\n';
    }
    rows.close();
    if (!residency_.empty())
    {
        std::ofstream file(output / "video-memory.csv");
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file << "submitted_frame,process_local_bytes,local_budget_bytes\n";
        for (auto &v : residency_)
            file << v[0] << ',' << v[1] << ',' << v[2] << '\n';
    }
    std::sort(intervals.begin(), intervals.end());
    std::sort(gpu.begin(), gpu.end());
    auto percentile = [](const auto &sorted, unsigned p) { return sorted[(sorted.size() * p + 99) / 100 - 1]; };
    const double seconds = double(samples_.back().current - samples_.front().previous) * 1e-9;
    std::ofstream summary;
    summary.exceptions(std::ios::badbit | std::ios::failbit);
    summary.open(output / "present-summary.csv");
    summary
        << std::setprecision(11)
        << "scene,motion,client_width,client_height,render_width,render_height,monitor_width,monitor_height,vsync,"
           "rtgi_seed,warmup,intervals,wall_s,fps,p50_ms,p95_ms,over_16_67_fraction,gpu_p50_ms,gpu_p95_ms\n"
        << scene << ',' << motion << ',' << width << ',' << height << ',' << r.width << ',' << r.height << ','
        << GetSystemMetrics(SM_CXSCREEN) << ',' << GetSystemMetrics(SM_CYSCREEN) << ',' << r.config.vsync << ','
        << settings.rtgiSeed << ',' << warmup << ',' << count << ',' << seconds << ',' << count / seconds << ','
        << percentile(intervals, 50) << ',' << percentile(intervals, 95) << ',' << double(late) / count << ','
        << percentile(gpu, 50) << ',' << percentile(gpu, 95) << '\n';
    summary.close();
    {
        const auto *trace = pipeline.TryFind<CachedPathTracingPass>();
        const auto *sampling = trace ? trace->VariableSampling() : nullptr;
        const char *actual = "inactive";
        const char *entry = "";
        bool batch = false;
        UINT slots = 0;
        if (sampling && trace->UsesPathMapping() && sampling->paths.plan.slots)
        {
            const auto &paths = sampling->paths;
            slots = paths.plan.slots;
            batch = paths.plan.batched;
            entry = "CSTracePath";
            actual = paths.Ordered() ? "st2" : "native";
        }
        std::ofstream config(output / "vrrt-config.json");
        config.exceptions(std::ios::badbit | std::ios::failbit);
        config << "{\"pipeline\":\"fast_vrrt\",\"mode\":" << settings.vrrtMode
               << ",\"target_spp\":" << settings.vrrtTargetSpp << ",\"max_spp\":" << settings.vrrtMaxSpp
               << ",\"trace_mapping\":\"per_path\",\"entry\":\"" << entry << "\",\"seed\":" << settings.rtgiSeed
               << ",\"requested_gi\":\"st2\",\"actual_gi\":\"" << actual << "\""
               << ",\"specular_prepass\":" << settings.reblurSpecularPrepassRadius
               << ",\"psr\":" << int(settings.vrrtPsr) << ",\"request\":" << kVrrtRequestFullRange
               << ",\"gradient\":" << kVrrtGradientLocalRelative
               << ",\"dynamic_shadow\":" << settings.vrrtGradientDynamicShadow << ",\"l1\":" << settings.cachedL1
               << ",\"l2\":" << settings.cachedL2 << ",\"bounce\":" << int(settings.vrrtInterobjectBounce)
               << ",\"glass\":" << settings.glassTransport << ",\"taa\":" << settings.fastTaa
               << ",\"timing_only\":" << timingOnly << ",\"spp_captures\":" << sppFrames_.size()
               << ",\"batch\":" << (batch ? "true" : "false") << ",\"slot_capacity\":" << slots
               << ",\"split_lighting\":true"
               << ",\"prepared_directions\":true"
               << ",\"budget_basis\":\"active\"}\n";
    }
}

void Replay::SetTrackedPose(Camera &camera, const Pose &pose)
{
    camera.eye = XMVectorSet(pose[0], pose[1], pose[2], 1);
    camera.yaw = pose[3];
    camera.pitch = pose[4];
    camera.useTarget = false;
}

void Replay::ReadCameraTrack(const std::filesystem::path &path)
{
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line))
    {
        std::istringstream record(line);
        Pose pose{};
        for (size_t i = 0; i < pose.size(); ++i)
        {
            char separator{};
            if ((i && (!(record >> separator) || separator != ',')) || !(record >> pose[i]) ||
                !std::isfinite(pose[i]))
                throw std::invalid_argument("Invalid camera-track pose in " + path.string());
        }
        if (!(record >> std::ws).eof())
            throw std::invalid_argument("Unexpected camera-track column");
        cameraTrack_.push_back(pose);
    }
    if (cameraTrack_.empty())
        throw std::invalid_argument("Camera track is empty or unreadable: " + path.string());
}
