#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#include "samples/sun_temple/scene.h"
#include "engine/core/window/window.h"
#include "engine/function/framework/world.h"
#include "engine/function/input/input.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/render/render_system/gpu_profiler.h"
#include "engine/core/utils/cpu_profiler.h"
#include "engine/core/utils/profile_probe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numbers>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr int benchmark_warmup = 30;
void print_benchmark(const std::vector<RenderSystem::FrameStats>& completed) {
    std::vector<float> gpu_times, device_times;
    uint64_t first = 0, last = 0;
    for (const auto& frame : completed) {
        if (frame.frame_id < benchmark_warmup) continue;
        gpu_times.push_back(frame.gpu_ms); device_times.push_back(frame.device_ms);
        if (!first) first = frame.completed_ticks;
        last = frame.completed_ticks;
    }
    if (gpu_times.empty()) return;
    auto summarize = [](std::vector<float>& times) {
        std::sort(times.begin(), times.end());
        const auto count = times.size();
        const auto index = (count * 95 + 99) / 100 - 1;
        return std::array<double, 2>{std::accumulate(times.begin(), times.end(), 0.0) / count, times[index]};
    };
    const auto gpu = summarize(gpu_times), device = summarize(device_times);
    const double seconds = double(last - first) / CpuProfiler::get_cpu_frequency();
    std::printf("Benchmark (%zu completed frames): %.1f FPS; Device wall mean %.2f ms, p95 %.2f ms; GPU mean %.2f ms, p95 %.2f ms\n",
        gpu_times.size(), seconds > 0 ? (gpu_times.size() - 1) / seconds : 0,
        device[0], device[1], gpu[0], gpu[1]);
}

void sample_memory(const char* name) {
    EngineContext::run_device_task([name] {
        ProfileSession::instance().sample_memory(name, EngineContext::rhi()->get_memory_snapshot());
    });
}

bool capture_cluster_buffer(RDGBuilder& graph, const char* source_name, const char* readback_name,
                            const char* pass_name, RHIBufferRef& output) {
    auto source = graph.get_buffer(source_name);
    auto* node = dynamic_cast<RDGBufferNode*>(graph.get_graph()->GetNode(source.id()));
    if (!node) return false;
    const uint64_t bytes = node->get_info().size;
    const auto readback = graph.create_buffer(readback_name).size(bytes)
        .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
    graph.create_copy_pass(pass_name).read_buffer(source).write_buffer(readback)
        .execute([source, readback, bytes](RDGPassContext ctx) {
            ctx.command->copy_buffer(ctx.builder->resolve(source), 0, ctx.builder->resolve(readback), 0, bytes);
        }).finish();
    return graph.extract_buffer(readback, output);
}

bool capture_vrs_rates(RDGBuilder& graph, RHIBufferRef& output) {
    auto rates = graph.get_texture("ClusterVrsRates");
    auto* node = dynamic_cast<RDGTextureNode*>(graph.get_graph()->GetNode(rates.id()));
    if (!node) return true;
    const auto extent = node->get_info().extent;
    const auto readback = graph.create_buffer("ClusterVrsRateCapture")
        .size(uint64_t(extent.width) * extent.height * sizeof(uint32_t)).memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
    const TextureSubresourceLayers layers{TEXTURE_ASPECT_COLOR, 0, 0, 1};
    graph.create_copy_pass("CaptureClusterVrsRates").from(rates, layers).write_buffer(readback)
        .execute([rates, readback, layers](RDGPassContext ctx) {
            ctx.command->copy_texture_to_buffer(ctx.builder->resolve(rates), layers, ctx.builder->resolve(readback), 0);
        }).finish();
    return graph.extract_buffer(readback, output);
}

bool write_captured_buffer(const std::filesystem::path& path, const RHIBufferRef& readback) {
    if (!readback) return false;
    std::error_code error;
    if (const auto parent = path.parent_path(); !parent.empty()) std::filesystem::create_directories(parent, error);
    if (error) return false;
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;
    const auto* data = static_cast<const char*>(readback->map());
    if (!data) return false;
    file.write(data, std::streamsize(readback->get_info().size));
    readback->unmap();
    file.close();
    return bool(file);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::puts("Usage: xmake run sun_temple <source-directory> [--project <directory>] [--reimport] [--cook] [--loose] [--capture <png-path>] [--capture-visibility <bin-path>] [--capture-raster-bins <path-prefix>] [--frames N] [--benchmark] [--benchmark-lite] [--camera-sweep] [--profile] [--profile-probes] [--profile-output <json-path>] [--bloom] [--gpu-driven] [--gpu-driven-gbuffer] [--clusters] [--cluster-lod pixels] [--cluster-packed-attributes] [--cluster-software-vrs] [--cluster-hardware-triangle-bins] [--cluster-cpu-frustum] [--hiz] [--software-edge-limit N] [--verbose]");
        return 1;
    }
    std::filesystem::path source_dir = argv[1];
    auto project_dir = utils::get_engine_path() / "game";
    bool reimport = false;
    bool cook = false;
    bool loose = false;
    bool verbose = false;
    bool benchmark_enabled = false;
    bool benchmark_lite = false;
    bool profile_enabled = false;
    bool profile_probes = false;
    std::filesystem::path profile_path = utils::get_engine_path() / "build/test-results/sun-temple-profile.json";
    bool bloom_enabled = false;
    bool gpu_driven = false;
    bool gpu_driven_gbuffer = false;
    bool hi_z = false;
    bool clusters = false;
    bool camera_sweep = false;
    render::GpuClusterRasterOptions raster_options;
    std::string capture_path;
    std::filesystem::path visibility_path;
    std::filesystem::path raster_bins_path;
    int max_frames = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--project" && i + 1 < argc) project_dir = argv[++i];
        else if (arg == "--reimport") reimport = true;
        else if (arg == "--cook") cook = true;
        else if (arg == "--loose") loose = true;
        else if (arg == "--verbose") verbose = true;
        else if (arg == "--benchmark") benchmark_enabled = true;
        else if (arg == "--benchmark-lite") benchmark_lite = true;
        else if (arg == "--camera-sweep") camera_sweep = true;
        else if (arg == "--profile") profile_enabled = true;
        else if (arg == "--profile-probes") { profile_enabled = true; profile_probes = true; }
        else if (arg == "--profile-output" && i + 1 < argc) { profile_enabled = true; profile_path = argv[++i]; }
        else if (arg == "--bloom") bloom_enabled = true;
        else if (arg == "--gpu-driven") gpu_driven = true;
        else if (arg == "--gpu-driven-gbuffer") gpu_driven_gbuffer = true;
        else if (arg == "--hiz") { gpu_driven_gbuffer = true; hi_z = true; }
        else if (arg == "--clusters") clusters = true;
        else if (arg == "--cluster-packed-attributes") { raster_options.packed_material_vertices = true; clusters = true; }
        else if (arg == "--cluster-software-vrs") { raster_options.software_vrs = true; clusters = true; }
        else if (arg == "--cluster-hardware-triangle-bins") { raster_options.hardware_triangle_bins = true; clusters = true; }
        else if (arg == "--cluster-cpu-frustum") { raster_options.cpu_instance_frustum = true; clusters = true; }
        else if (arg == "--cluster-lod" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, raster_options.lod_pixel_error);
            if (parsed.ec != std::errc() || parsed.ptr != end || !std::isfinite(raster_options.lod_pixel_error) ||
                raster_options.lod_pixel_error <= 0.0f) {
                std::fprintf(stderr, "--cluster-lod expects a positive pixel error.\n");
                return 1;
            }
            clusters = true;
        }
        else if (arg == "--software-edge-limit" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, raster_options.software_edge_limit);
            if (parsed.ec != std::errc() || parsed.ptr != end || !raster_options.software_edge_limit ||
                raster_options.software_edge_limit > 64) {
                std::fprintf(stderr, "--software-edge-limit expects an integer between 1 and 64.\n");
                return 1;
            }
            clusters = true;
        }
        else if (arg == "--capture" && i + 1 < argc) capture_path = argv[++i];
        else if (arg == "--capture-visibility" && i + 1 < argc) visibility_path = argv[++i];
        else if (arg == "--capture-raster-bins" && i + 1 < argc) raster_bins_path = argv[++i];
        else if (arg == "--frames" && i + 1 < argc) max_frames = std::atoi(argv[++i]);
        else { std::printf("Unknown/incomplete argument: %s\n", argv[i]); return 1; }
    }
    if (max_frames < 0) { std::puts("Frame count must be positive"); return 1; }
    if (!visibility_path.empty()) clusters = true;
    if (!raster_bins_path.empty()) {
        raster_options.hardware_triangle_bins = true;
        clusters = true;
    }
    const bool capture_cluster_buffers = !visibility_path.empty() || !raster_bins_path.empty();
    profile_enabled |= benchmark_enabled;
    if ((profile_enabled || benchmark_lite) && max_frames == 0) max_frames = profile_probes ? 40 : benchmark_warmup + 300;
    if ((benchmark_enabled || benchmark_lite) && max_frames <= benchmark_warmup) {
        std::printf("Benchmark needs more than %d frames for warmup.\n", benchmark_warmup);
        return 1;
    }
    std::bitset<8> mode;
    mode.set(EngineContext::StartMode::Asset);
    const auto pack_path = project_dir / "assets" / "sun_temple" / "scene.assetpack";
    const auto loose_scene_path = pack_path.parent_path() / "scene.asset";
    if (cook && !reimport) {
        EngineContext::init(mode);
        if (!verbose) Log::set_min_log_level(1);
        auto* assets = EngineContext::asset();
        assets->init(project_dir);
        const bool cooked = assets->cook_game_pack(sun_temple::scene_path, pack_path);
        if (cooked) std::printf("Cooked Sun Temple asset pack: %s\n", pack_path.string().c_str());
        else std::fprintf(stderr, "Could not cook Sun Temple asset pack: %s\n", pack_path.string().c_str());
        EngineContext::exit();
        return cooked ? 0 : 1;
    }
    mode.set(EngineContext::StartMode::Window);
    mode.set(EngineContext::StartMode::Render);
    if (!capture_path.empty() || capture_cluster_buffers) mode.set(EngineContext::StartMode::HiddenWindow);
    auto& profile = ProfileSession::instance();
    if (profile_enabled && !profile.begin("SunTemple")) return 1;
    if (profile_enabled) {
        profile.set_metadata("source", source_dir.string());
        profile.set_metadata("load_mode", reimport ? "import" : "native asset if available");
        profile.set_metadata("bloom", bloom_enabled ? "enabled" : "disabled");
        profile.set_metadata("renderer", clusters ? "Cluster hybrid raster + PBR" : gpu_driven_gbuffer ? "GPU Driven PBR GBuffer requested" :
            gpu_driven ? "GPU Driven object ID colors" : "deferred PBR");
        if (clusters) profile.set_metadata("occlusion", "temporal two-pass Hi-Z");
        else if (hi_z) profile.set_metadata("occlusion", "same-frame Hi-Z requested");
        profile.set_metadata("resolution", "1280x720");
        profile.set_metadata("camera_sweep", camera_sweep ? "yaw ±15 degrees, period 120 frames" : "disabled");
        profile.set_metadata("threading", "Game / Render / Device");
#ifdef _DEBUG_
        profile.set_metadata("build", "debug");
#else
        profile.set_metadata("build", "release");
#endif
    }
    ProfileProbe::set_enabled(profile_probes);
    if (profile_enabled) profile.set_metadata("profile_probes", profile_probes ? "frame 30" : "disabled");
    if (profile_enabled) profile.set_metadata("pipeline_statistics", "all captured frames");
    const auto startup = profile.begin_operation("StartupToFirstFrame");
    const auto engine_init = profile.begin_operation("EngineInit");
    {
        ProfileContextScope scope(engine_init.context);
        EngineContext::init(mode);
    }
    profile.end_operation(engine_init);
    if (profile_enabled) profile.set_metadata("rhi_debug", EngineContext::rhi()->get_backend_info().enable_debug ? "enabled" : "disabled");
    if (!verbose) Log::set_min_log_level(1);
    auto* assets = EngineContext::asset();
    const auto asset_index = profile.begin_operation("AssetIndex");
    {
        ProfileContextScope scope(asset_index.context);
        const bool use_pack = !reimport && !loose && std::filesystem::is_regular_file(pack_path) &&
            (!std::filesystem::exists(loose_scene_path) ||
                std::filesystem::last_write_time(loose_scene_path) <= std::filesystem::last_write_time(pack_path));
        assets->init(project_dir, use_pack ? pack_path : std::filesystem::path{});
    }
    profile.end_operation(asset_index);
    const bool packed = assets->uses_game_pack();
    const bool can_save_scene = !packed || std::filesystem::exists(loose_scene_path);
    auto* renderer = EngineContext::render_system();
    if (clusters && !renderer->supports_cluster_raster()) {
        std::fprintf(stderr, "Cluster PBR requires SM 6.6 buffer int64 atomics and directly indexed textures.\n");
        EngineContext::exit();
        return 1;
    }
    renderer->set_show_ui(false);
    renderer->bloom_settings_.enabled = bloom_enabled;
    renderer->enable_gpu_driven_ = gpu_driven;
    renderer->enable_gpu_driven_gbuffer_ = gpu_driven_gbuffer;
    renderer->enable_gpu_hi_z_ = hi_z;
    renderer->enable_gpu_clusters_ = clusters;
    renderer->cluster_raster_options_ = raster_options;
    if (profile_enabled && clusters) {
        profile.set_metadata("cluster_visibility", "shared UAV, graphics queue");
        profile.set_metadata("cluster_lod_pixel_error", std::to_string(raster_options.lod_pixel_error));
        profile.set_metadata("cluster_hardware_depth", "D32");
        profile.set_metadata("cluster_hardware_order", "depth and coverage buckets");
        profile.set_metadata("cluster_hardware_triangle_bins", raster_options.hardware_triangle_bins ? "32/64/96/124 requested" : "124");
        profile.set_metadata("cluster_cpu_frustum", raster_options.cpu_instance_frustum ? "requested" : "disabled");
        profile.set_metadata("cluster_binning", "Main sorted ranges, Post append");
        profile.set_metadata("cluster_material_shading", raster_options.software_vrs ? "software VRS requested" : "fullscreen graphics");
        profile.set_metadata("cluster_material_vertices", raster_options.packed_material_vertices ? "packed requested" : "FP32");
        profile.set_metadata("cluster_software_edge_limit", std::to_string(raster_options.software_edge_limit));
    }

    RHIBufferRef visibility_readback, vrs_rate_readback, raster_bin_cursors_readback, raster_draws_readback;
    std::atomic_bool visibility_capture_ok{true};
    std::atomic_bool raster_bins_capture_ok{true};
    if (capture_cluster_buffers) {
        const uint64_t capture_frame = max_frames > 0 && max_frames < 3 ? uint64_t(max_frames - 1) : 2;
        renderer->set_custom_rdg_build_func([&, capture_frame](RDGBuilder& graph, const RenderPacket& packet) {
            if (packet.frame_id != capture_frame) return;
            if (!visibility_path.empty()) {
                visibility_capture_ok = capture_cluster_buffer(graph, "ClusterSharedVisibility", "ClusterVisibilityCapture",
                    "CaptureClusterVisibility", visibility_readback) &&
                    (!raster_options.software_vrs || capture_vrs_rates(graph, vrs_rate_readback));
            }
            if (!raster_bins_path.empty()) {
                auto ranges = graph.get_buffer("ClusterHardwareRangesMain");
                auto* node = dynamic_cast<RDGBufferNode*>(graph.get_graph()->GetNode(ranges.id()));
                raster_bins_capture_ok = node && (node->get_info().type & RESOURCE_TYPE_VERTEX_BUFFER) &&
                    capture_cluster_buffer(graph, "ClusterRasterBinCursorsMain", "ClusterRasterBinCursorCapture",
                        "CaptureClusterRasterBinCursors", raster_bin_cursors_readback) &&
                    capture_cluster_buffer(graph, "ClusterHardwareDrawMain", "ClusterRasterDrawCapture",
                        "CaptureClusterRasterDraws", raster_draws_readback);
            }
        });
    }

    if (profile_enabled) sample_memory("EngineReady");
    int result = 0;
    {
        const auto loading = profile.begin_operation("LoadScene");
        auto first_frame = loading; first_frame.name = "FirstFrameReady";
        std::shared_ptr<Scene> scene;
        {
        ProfileContextScope loading_scope(loading.context);
        auto scene_physical_path = assets->get_physical_path(sun_temple::scene_path);
        if (!reimport && (packed || (scene_physical_path && std::filesystem::exists(*scene_physical_path)))) {
            profile.set_metadata("load_mode", packed ? "asset pack" : "native asset");
            scene = assets->load_asset<Scene>(sun_temple::scene_path);
        } else if (std::filesystem::is_regular_file(source_dir / "SunTemple.fbx")) {
            std::printf("Importing Sun Temple from %s\n", source_dir.string().c_str());
            profile.set_metadata("load_mode", "import");
            scene = sun_temple::import_scene(source_dir);
            if (scene) {
                assets->save_asset(scene, sun_temple::scene_path);
                if (!assets->cook_game_pack(sun_temple::scene_path, pack_path)) {
                    std::fprintf(stderr, "Could not cook Sun Temple asset pack: %s\n", pack_path.string().c_str());
                    if (cook) result = 1;
                }
            }
        } else {
            std::fprintf(stderr, "SunTemple.fbx is missing from %s. See docs/sun_temple.md for download and import instructions.\n",
                source_dir.string().c_str());
        }
        profile.end_operation(loading);
        if (profile_enabled) {
            EngineContext::run_device_task([] { EngineContext::rhi()->get_immediate_command()->flush(); });
            sample_memory("SceneLoaded");
        }
        }
        if (!scene) {
            result = 1;
        } else {
            const auto renderers = scene->get_components<MeshRendererComponent>();
            size_t mesh_count = 0;
            for (auto* component : renderers) mesh_count += component->get_submesh_count();
            std::printf("Sun Temple ready: %zu mesh instances in %zu entities. WASD: move; RMB: look; Space/Ctrl: up/down.%s\n",
                mesh_count, renderers.size(), can_save_scene ? " Ctrl+S: save." : "");
            EngineContext::world()->set_active_scene(scene, sun_temple::scene_path);
            auto* camera = scene->get_camera();
            if (camera) camera->set_input_smoothing(0.06f);
            auto* sweep_entity = camera_sweep && camera ? camera->get_owner() : nullptr;
            auto* sweep_transform = sweep_entity ? sweep_entity->get_component<TransformComponent>() : nullptr;
            const Vec3 sweep_rotation = sweep_transform ? sweep_transform->transform.get_euler_angle() : Vec3::Zero();
            if (sweep_transform) camera->set_external_control(true);
            if (camera_sweep && !sweep_transform) {
                std::fputs("Camera sweep requires a camera transform.\n", stderr);
                result = 1;
            }
            renderer->get_mesh_manager()->set_active_camera(camera);
            auto last = std::chrono::steady_clock::now();
            int frames = 0;
            std::optional<std::chrono::steady_clock::time_point> benchmark_start;
            bool captured = false;
            renderer->take_profile_frame_stats();
            auto& cpu_profiler = CpuProfiler::instance();
            while (!camera_sweep || sweep_transform) {
                if (profile_enabled) cpu_profiler.begin_frame();
                if (!EngineContext::window()->process_messages()) break;
                const auto now = std::chrono::steady_clock::now();
                const float delta_time = std::chrono::duration<float>(now - last).count();
                last = now;
                Input::get_instance().tick();
                if (can_save_scene && Input::get_instance().is_key_down(Key::LeftControl) && Input::get_instance().is_key_pressed(Key::S)) {
                    EngineContext::world()->save_active_scene();
                }
                if (sweep_transform) {
                    const float phase = float(frames % 120) * (2.0f * std::numbers::pi_v<float> / 120.0f);
                    sweep_transform->transform.set_rotation(sweep_rotation + Vec3(0.0f, 15.0f * std::sin(phase), 0.0f));
                }
                EngineContext::world()->tick(delta_time);
                if (!EngineContext::render_frame()) { result = 1; break; }
                ++frames;
                if (benchmark_lite && frames == benchmark_warmup) {
                    if (!EngineContext::wait_for_render()) { result = 1; break; }
                    benchmark_start = std::chrono::steady_clock::now();
                }
                if (profile_enabled) {
                    cpu_profiler.end_frame();
                    if (frames == 1) {
                        if (!EngineContext::wait_for_render()) { result = 1; break; }
                        profile.end_operation(first_frame);
                        profile.end_operation(startup);
                        sample_memory("FirstFrameReady");
                    }
                }
                if (!capture_path.empty() && frames == 3) {
                    std::vector<uint8_t> pixels;
                    Extent2D extent;
                    if (renderer->capture_frame(pixels, extent)) {
                        auto parent = std::filesystem::path(capture_path).parent_path();
                        if (!parent.empty()) std::filesystem::create_directories(parent);
                        captured = stbi_write_png(capture_path.c_str(), extent.width, extent.height, 4,
                            pixels.data(), extent.width * 4) != 0;
                    }
                    if (!captured) result = 1;
                    std::printf("Sun Temple screenshot %s: %s\n", captured ? "saved" : "failed", capture_path.c_str());
                    if (max_frames == 0) break;
                }
                if (capture_cluster_buffers && frames == 3 && max_frames == 0) break;
                if (max_frames > 0 && frames >= max_frames) break;
            }
            if (!capture_path.empty() && !captured) result = 1;
            if (!EngineContext::wait_for_render()) result = 1;
            if (!visibility_path.empty()) {
                bool saved = false;
                if (visibility_capture_ok) {
                    EngineContext::run_device_task([&] {
                        saved = write_captured_buffer(visibility_path, visibility_readback);
                        if (saved && vrs_rate_readback) {
                            auto rate_path = visibility_path;
                            rate_path += ".rates";
                            saved = write_captured_buffer(rate_path, vrs_rate_readback);
                        }
                    });
                }
                if (!saved) result = 1;
                std::printf("Sun Temple visibility %s: %s\n", saved ? "saved" : "failed", visibility_path.string().c_str());
            }
            if (!raster_bins_path.empty()) {
                bool saved = false;
                if (raster_bins_capture_ok) {
                    EngineContext::run_device_task([&] {
                        auto cursors_path = raster_bins_path;
                        cursors_path += ".cursors";
                        auto draws_path = raster_bins_path;
                        draws_path += ".draws";
                        saved = write_captured_buffer(cursors_path, raster_bin_cursors_readback) &&
                            write_captured_buffer(draws_path, raster_draws_readback);
                    });
                }
                if (!saved) result = 1;
                std::printf("Sun Temple raster bins %s: %s\n", saved ? "saved" : "failed", raster_bins_path.string().c_str());
            }
            if (benchmark_start && frames > benchmark_warmup) {
                const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - *benchmark_start).count();
                const int completed = frames - benchmark_warmup;
                std::printf("Wall benchmark (%d completed frames, Profile %s): %.1f FPS; %.3f ms/frame\n",
                    completed,profile_enabled ? "enabled" : "disabled",completed / seconds,seconds * 1000 / completed);
            }
            bool rhi_errors = false;
            EngineContext::run_device_task([&] { rhi_errors = EngineContext::rhi()->check_debug_messages("Sun Temple completed frames"); });
            if (rhi_errors) result = 1;
            if (profile_enabled) sample_memory("SteadyState");
            if (benchmark_enabled) print_benchmark(renderer->take_profile_frame_stats());
            EngineContext::world()->set_active_scene(nullptr);
        }
    }
    if (capture_cluster_buffers) {
        renderer->clear_custom_rdg_build_func();
        EngineContext::run_device_task([&] {
            visibility_readback.reset();
            vrs_rate_readback.reset();
            raster_bin_cursors_readback.reset();
            raster_draws_readback.reset();
        });
    }
    EngineContext::exit();
    if (profile_enabled) {
        profile.sample_memory("EngineStopped");
        profile.end();
        profile.print();
        if (!profile.write(profile_path)) { std::puts("Failed to write profile report"); result = 1; }
        else std::printf("Profile saved (JSON + offline HTML): %s\n", profile_path.string().c_str());
    }
    return result;
}
