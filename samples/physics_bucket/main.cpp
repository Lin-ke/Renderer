#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include "samples/physics_bucket/bucket_scene.h"

#include "engine/core/window/window.h"
#include "engine/function/framework/world.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int measured_frames = 360;
constexpr float fixed_delta_time = 1.0f / 60.0f;

double milliseconds(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

double percentile_95(std::vector<double>& samples) {
    std::sort(samples.begin(), samples.end());
    return samples[(samples.size() * 95 + 99) / 100 - 1];
}

bool capture_png(RenderSystem& renderer, const std::filesystem::path& path) {
    std::vector<uint8_t> pixels;
    Extent2D extent;
    if (!renderer.capture_frame(pixels, extent)) return false;
    std::error_code error;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), error);
    return !error && stbi_write_png(path.string().c_str(), extent.width, extent.height, 4, pixels.data(), extent.width * 4);
}

bool benchmark(const BucketDemo& demo, const std::filesystem::path& capture_path) {
    auto& world = *EngineContext::world();
    auto& renderer = *EngineContext::render_system();
    // Warm up rendering with the balls staged above the bucket, then time the whole drop.
    for (int frame = 0; frame < 12; ++frame) {
        if (!EngineContext::render_frame()) return false;
    }
    if (!EngineContext::wait_for_render()) return false;

    std::vector<double> physics_times;
    std::vector<double> frame_times;
    physics_times.reserve(measured_frames);
    frame_times.reserve(measured_frames);
    const auto start = Clock::now();
    for (int frame = 0; frame < measured_frames; ++frame) {
        const auto frame_start = Clock::now();
        if (!EngineContext::window()->process_messages()) return false;
        const auto tick_start = Clock::now();
        world.tick(fixed_delta_time);
        const auto tick_end = Clock::now();
        if (!EngineContext::render_frame()) return false;
        physics_times.push_back(milliseconds(tick_end - tick_start));
        frame_times.push_back(milliseconds(Clock::now() - frame_start));
    }
    if (!EngineContext::wait_for_render()) return false;
    const double elapsed = milliseconds(Clock::now() - start);
    const size_t inside = demo.count_balls_inside();
    const double fps = measured_frames * 1000.0 / elapsed;
    const double frame_p95 = percentile_95(frame_times);
    std::printf("Physics bucket: %zu/%zu balls inside after %.1f simulated seconds\n",
        inside, demo.balls.size(), measured_frames * fixed_delta_time);
    std::printf("Frame throughput: %.1f FPS, frame p95 %.2f ms, world tick p95 %.2f ms\n",
        fps, frame_p95, percentile_95(physics_times));
    if (!capture_path.empty() && !capture_png(renderer, capture_path)) {
        std::fputs("Could not write bucket screenshot\n", stderr);
        return false;
    }
    const bool realtime = fps >= 60.0 && frame_p95 <= 1000.0 / 60.0;
    if (!realtime) std::fputs("The 60 FPS frame budget was exceeded\n", stderr);
    return demo.balls.size() == 500 && inside == demo.balls.size() && realtime;
}
}

int main(int argc, char** argv) {
    bool benchmark_enabled = false;
    std::filesystem::path capture_path;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--benchmark") {
            benchmark_enabled = true;
        } else if (arg == "--capture" && i + 1 < argc) {
            capture_path = argv[++i];
            benchmark_enabled = true;
        } else {
            std::fputs("Usage: xmake run physics_bucket [--benchmark] [--capture <png-path>]\n", stderr);
            return EXIT_FAILURE;
        }
    }

    std::bitset<8> mode;
    mode.set(EngineContext::StartMode::Asset);
    mode.set(EngineContext::StartMode::Window);
    mode.set(EngineContext::StartMode::Render);
    if (benchmark_enabled) mode.set(EngineContext::StartMode::HiddenWindow);
    EngineContext::init(mode);
    Log::set_min_log_level(1);
    auto* renderer = EngineContext::render_system();
    if (!EngineContext::window() || !EngineContext::window()->get_hwnd() || !renderer || !EngineContext::rhi()) {
        EngineContext::exit();
        return EXIT_FAILURE;
    }

    renderer->set_show_ui(false);
    renderer->set_directional_shadows(false);
    renderer->set_cluster_directional_shadows(false);
    renderer->set_area_shadows(false);
    renderer->set_environment_lighting(false);
    renderer->set_ambient_occlusion_strength(0.0f);
    renderer->set_diffuse_bounce_strength(0.0f);
    renderer->set_temporal_aa(false);
    renderer->set_supersampling(false);

    bool success = true;
    {
        auto demo = make_bucket_demo();
        EngineContext::world()->set_active_scene(demo.scene);
        EngineContext::world()->enable_physics();
        EngineContext::world()->tick(0.0f);
        if (benchmark_enabled) {
            success = benchmark(demo, capture_path);
        } else {
            EngineContext::main_loop();
        }
        EngineContext::world()->set_active_scene(nullptr);
    }
    EngineContext::exit();
    return success ? EXIT_SUCCESS : EXIT_FAILURE;
}
