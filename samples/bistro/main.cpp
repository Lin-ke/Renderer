#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#include "samples/bistro/scene.h"
#include "engine/core/utils/path_utils.h"
#include "engine/core/window/window.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/world.h"
#include "engine/function/input/input.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/render/render_resource/precomputed_visibility.h"
#include "engine/main/engine_context.h"

#include <bitset>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

namespace {

struct CameraView {
    Vec3 eye;
    Vec3 target;
    float vertical_fov;
};

enum class Antialiasing { Off, SSAA, TAA };
constexpr int benchmark_warmup = 16;

bool parse_float(std::string_view value, float& result) {
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(result);
}

std::optional<CameraView> parse_view(char** arguments) {
    float values[7]{};
    for (size_t i = 0; i < std::size(values); ++i) {
        if (!parse_float(arguments[i], values[i])) return std::nullopt;
    }
    const CameraView view{{values[0], values[1], values[2]}, {values[3], values[4], values[5]}, values[6]};
    const Vec3 direction = view.target - view.eye;
    if (std::hypot(direction.x, direction.z) < 1e-4f || view.vertical_fov <= 0.0f || view.vertical_fov >= 180.0f) {
        return std::nullopt;
    }
    return view;
}

bool enter_borderless_fullscreen(HWND window) {
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!window || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
    const auto& bounds = monitor.rcMonitor;
    SetLastError(ERROR_SUCCESS);
    if (SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_VISIBLE) == 0 && GetLastError() != ERROR_SUCCESS)
        return false;
    return SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE;
}

} // namespace

int main(int argc, char** argv) {
    const auto* source = &bistro::sources[0];
    int arg = 1;
    if (arg < argc && !std::string_view(argv[arg]).starts_with("--")) {
        const std::string_view variant = argv[arg++];
        source = nullptr;
        for (const auto& candidate : bistro::sources) {
            if (candidate.name == variant) source = &candidate;
        }
    }

    std::filesystem::path import_dir;
    std::filesystem::path daylight_dir;
    std::filesystem::path profile_path;
    std::string capture_path;
    std::string pvs_path;
    std::optional<CameraView> view;
    std::optional<float> exposure_ev;
    std::optional<float> diffuse_bounce_strength;
    std::optional<float> ambient_occlusion_strength;
    std::optional<render::AmbientOcclusionMode> ambient_occlusion_mode;
    std::optional<float> distant_normal_filter;
    std::optional<Antialiasing> antialiasing;
    int benchmark_frames = 0;
    bool benchmark_lite = false;
    bool benchmark_visible = false;
    bool camera_sweep = false;
    bool camera_sweep_translation = false;
    bool fullscreen = false;
    bool refresh_materials = false;
    bool refresh_lighting = false;
    bool no_directional_shadows = false;
    bool gpu_directional_shadows = false;
    bool directional_vsm_requested = false;
    bool no_area_shadows = false;
    bool no_reflection_fallback = false;
    bool valid = source != nullptr;
    while (valid && arg < argc) {
        const std::string_view option = argv[arg++];
        if (option == "--import" && arg < argc && import_dir.empty()) {
            import_dir = argv[arg++];
            valid = !import_dir.empty();
        } else if (option == "--capture" && arg < argc && capture_path.empty()) {
            capture_path = argv[arg++];
            valid = !capture_path.empty();
        } else if (option == "--look-at" && arg + 7 <= argc && !view) {
            view = parse_view(argv + arg);
            arg += 7;
            valid = view.has_value();
        } else if (option == "--refresh-materials" && !refresh_materials) {
            refresh_materials = true;
        } else if (option == "--refresh-lighting" && !refresh_lighting && source->name == "interior_wine") {
            refresh_lighting = true;
        } else if (option == "--refresh-daylight" && source->name == "exterior" && arg < argc && daylight_dir.empty()) {
            daylight_dir = argv[arg++];
            valid = !daylight_dir.empty();
        } else if (option == "--no-directional-shadows" && !no_directional_shadows) {
            no_directional_shadows = true;
        } else if (option == "--gpu-directional-shadows" && !gpu_directional_shadows) {
            gpu_directional_shadows = true;
        } else if (option == "--directional-vsm" && !directional_vsm_requested) {
            directional_vsm_requested = true;
        } else if (option == "--pvs" && pvs_path.empty() && arg < argc) {
            pvs_path = argv[arg++];
            valid = pvs_path.starts_with("/Game/") && pvs_path.ends_with(".binasset");
        } else if (option == "--no-area-shadows" && !no_area_shadows && source->name == "interior_wine") {
            no_area_shadows = true;
        } else if (option == "--no-reflection-fallback" && !no_reflection_fallback) {
            no_reflection_fallback = true;
        } else if (option == "--exposure" && arg < argc && !exposure_ev) {
            exposure_ev = 0.0f;
            valid = parse_float(argv[arg++], *exposure_ev) && std::abs(*exposure_ev) <= 16.0f;
        } else if (option == "--diffuse-bounce" && arg < argc && !diffuse_bounce_strength) {
            diffuse_bounce_strength = 0.0f;
            valid = parse_float(argv[arg++], *diffuse_bounce_strength) &&
                *diffuse_bounce_strength >= 0.0f && *diffuse_bounce_strength <= 2.0f;
        } else if (option == "--ambient-occlusion" && arg < argc && !ambient_occlusion_strength) {
            ambient_occlusion_strength = 0.0f;
            valid = parse_float(argv[arg++], *ambient_occlusion_strength) &&
                *ambient_occlusion_strength >= 0.0f && *ambient_occlusion_strength <= 1.0f;
        } else if (option == "--ao-mode" && arg < argc && !ambient_occlusion_mode) {
            const std::string_view mode = argv[arg++];
            if (mode == "graphics") ambient_occlusion_mode = render::AmbientOcclusionMode::Graphics;
            else if (mode == "compute") ambient_occlusion_mode = render::AmbientOcclusionMode::Compute;
            else if (mode == "async") ambient_occlusion_mode = render::AmbientOcclusionMode::AsyncCompute;
            else valid = false;
        } else if (option == "--distant-normal-filter" && arg < argc && !distant_normal_filter) {
            distant_normal_filter = 0.0f;
            valid = parse_float(argv[arg++], *distant_normal_filter) &&
                *distant_normal_filter >= 0.0f && *distant_normal_filter <= 1.0f;
        } else if (option == "--aa" && arg < argc && !antialiasing) {
            const std::string_view aa = argv[arg++];
            if (aa == "off") antialiasing = Antialiasing::Off;
            else if (aa == "ssaa") antialiasing = Antialiasing::SSAA;
            else if (aa == "taa") antialiasing = Antialiasing::TAA;
            else valid = false;
        } else if (option == "--benchmark" && arg < argc && !benchmark_frames) {
            const std::string_view count = argv[arg++];
            const auto end = count.data() + count.size();
            const auto parsed = std::from_chars(count.data(), end, benchmark_frames);
            valid = parsed.ec == std::errc{} && parsed.ptr == end && benchmark_frames > 0 && benchmark_frames <= 10000;
        } else if (option == "--benchmark-lite" && !benchmark_lite) {
            benchmark_lite = true;
        } else if (option == "--benchmark-visible" && !benchmark_visible) {
            benchmark_visible = true;
        } else if (option == "--camera-sweep" && !camera_sweep) {
            camera_sweep = true;
        } else if (option == "--camera-sweep-translation" && !camera_sweep_translation) {
            camera_sweep_translation = true;
        } else if (option == "--profile-output" && arg < argc && profile_path.empty()) {
            profile_path = argv[arg++];
            valid = !profile_path.empty();
        } else if (option == "--fullscreen" && !fullscreen) {
            fullscreen = true;
        } else {
            valid = false;
        }
    }
    const bool refresh_daylight = !daylight_dir.empty();
    const bool refresh = refresh_materials || refresh_lighting || refresh_daylight;
    if (!valid || ((!import_dir.empty() || refresh) &&
        (!capture_path.empty() || view || exposure_ev || diffuse_bounce_strength || ambient_occlusion_strength || distant_normal_filter ||
            antialiasing || ambient_occlusion_mode || benchmark_frames || fullscreen || !pvs_path.empty() || no_directional_shadows ||
            gpu_directional_shadows || directional_vsm_requested ||
            no_area_shadows || no_reflection_fallback)) ||
        (refresh && !import_dir.empty()) || (fullscreen && (!capture_path.empty() || benchmark_frames)) ||
        (!benchmark_frames && (benchmark_lite || benchmark_visible || camera_sweep || !profile_path.empty())) ||
        (camera_sweep_translation && !camera_sweep) ||
        (int(no_directional_shadows) + int(gpu_directional_shadows) + int(directional_vsm_requested) > 1) ||
        (benchmark_lite && !profile_path.empty()) || (benchmark_visible && !capture_path.empty())) {
        std::fputs("Usage: xmake run bistro [exterior|interior|interior_wine] "
            "[--import <source-dir> | --refresh-materials | --refresh-lighting | --refresh-daylight <source-dir> | "
            "[--capture <png-path> | --fullscreen] [--aa off|ssaa|taa] "
            "[--benchmark <frames> [--benchmark-lite | --profile-output <path>] [--benchmark-visible] "
            "[--camera-sweep [--camera-sweep-translation]]] "
            "[--exposure <EV>] "
            "[--diffuse-bounce <strength>] [--ambient-occlusion <strength>] [--ao-mode graphics|compute|async] "
            "[--distant-normal-filter <strength>] "
            "[--no-directional-shadows | --gpu-directional-shadows | --directional-vsm (default)] "
            "[--pvs /Game/path.binasset] "
            "[--no-area-shadows] [--no-reflection-fallback] "
            "[--look-at <eye-x eye-y eye-z target-x target-y target-z vertical-fov>]]\n", stderr);
        return 1;
    }
    if (!import_dir.empty() && !std::filesystem::is_regular_file(import_dir / source->file)) {
        std::fprintf(stderr, "Missing FBX: %s\n", (import_dir / source->file).string().c_str());
        return 1;
    }
    const auto panorama_path = (refresh_daylight ? daylight_dir : import_dir) / bistro::exterior_panorama_name;
    if (source->name == "exterior" && (refresh_daylight || !import_dir.empty()) &&
        !std::filesystem::is_regular_file(panorama_path)) {
        std::fprintf(stderr, "Missing panorama: %s\n", panorama_path.string().c_str());
        return 1;
    }

    const auto virtual_path = bistro::scene_path(*source);
    const bool hidden_render = !capture_path.empty() || (benchmark_frames && !benchmark_visible);
    const bool virtual_directional_shadows = !no_directional_shadows && !gpu_directional_shadows;
    const auto aa = antialiasing.value_or(Antialiasing::TAA);
    const char* aa_name = aa == Antialiasing::TAA ? "TAA" : aa == Antialiasing::SSAA ? "SSAA 2x2" : "AA off";
    std::bitset<8> mode;
    mode.set(EngineContext::StartMode::Asset);
    mode.set(EngineContext::StartMode::Window);
    mode.set(EngineContext::StartMode::Render);
    if (!import_dir.empty() || hidden_render || refresh) mode.set(EngineContext::StartMode::HiddenWindow);
    EngineContext::init(mode);
    if (fullscreen && !enter_borderless_fullscreen(EngineContext::window()->get_hwnd())) {
        std::fputs("Could not enter borderless fullscreen\n", stderr);
        EngineContext::exit();
        return 1;
    }
    Log::set_min_log_level(1);
    auto* assets = EngineContext::asset();
    assets->init(utils::get_engine_path() / "game");

    bool success = false;
    if (!import_dir.empty()) {
        std::printf("Importing %s\n", source->file);
        auto scene = bistro::import_scene(*source, import_dir, virtual_path);
        if (scene) {
            assets->save_asset(scene, virtual_path);
            const auto path = assets->get_physical_path(virtual_path);
            success = path && std::filesystem::is_regular_file(*path);
            if (success) std::printf("Saved %s\n", virtual_path.c_str());
        }
    } else {
        auto scene = assets->load_asset<Scene>(virtual_path);
        if (scene && refresh) {
            success = !refresh_daylight || bistro::refresh_exterior_daylight(*scene, panorama_path);
            if (success) {
                const auto materials = refresh_materials ? bistro::refresh_materials(*scene) : 0;
                const auto lighting = refresh_lighting ? bistro::refresh_wine_lighting(*scene) : 0;
                if (materials || lighting || refresh_daylight) assets->save_asset(scene, virtual_path);
                if (refresh_materials) std::printf("Updated rendering settings on %zu Bistro materials\n", materials);
                if (refresh_lighting) std::printf("Updated %zu Bistro emitters or legacy lights\n", lighting);
                if (refresh_daylight) std::printf("Updated Bistro exterior daylight\n");
            }
        } else if (scene && scene->get_camera()) {
            auto* renderer = EngineContext::render_system();
            renderer->set_show_ui(!hidden_render);
            renderer->set_supersampling(aa == Antialiasing::SSAA);
            renderer->set_temporal_aa(aa == Antialiasing::TAA);
            if (aa == Antialiasing::TAA && !renderer->temporal_aa_ready()) {
                std::fputs("Could not initialize Temporal AA for Bistro. Use --aa ssaa or --aa off.\n", stderr);
                EngineContext::exit();
                return 1;
            }
            renderer->set_directional_shadows(!no_directional_shadows);
            renderer->set_cluster_directional_shadows(gpu_directional_shadows);
            renderer->set_virtual_directional_shadows(virtual_directional_shadows);
            const bool wine = source->name == "interior_wine";
            const bool area_shadows = wine && !no_area_shadows;
            renderer->set_area_shadows(area_shadows);
            renderer->set_environment_lighting(true);
            if (!no_reflection_fallback) {
                const auto positions = source->name == "exterior" ? std::span<const Vec3>{} :
                    std::span<const Vec3>{bistro::room_reflection_probes};
                renderer->set_transmission_reflection_probes(positions);
            }
            float default_exposure = area_shadows ? 0.75f : wine ? 0.4f : 0.0f;
            if (source->name == "exterior") default_exposure = bistro::exterior_display_exposure;
            renderer->set_display_exposure(exposure_ev.value_or(default_exposure));
            renderer->set_diffuse_bounce_strength(diffuse_bounce_strength.value_or(source->name == "exterior" ? 0.0f : 0.85f));
            renderer->set_ambient_occlusion_strength(ambient_occlusion_strength.value_or(source->name == "exterior" ? 0.9f : 0.0f));
            const auto ao_mode = ambient_occlusion_mode.value_or(render::AmbientOcclusionMode::Graphics);
            renderer->set_ambient_occlusion_mode(ao_mode);
            renderer->set_distant_normal_filter(distant_normal_filter.value_or(source->name == "exterior" ? 1.0f : 0.0f));
            EngineContext::world()->set_active_scene(scene, virtual_path);
            if (!pvs_path.empty()) {
                const auto pvs = assets->load_asset<render::PrecomputedVisibility>(pvs_path);
                if (!pvs || !pvs->matches_scene(scene->get_uid())) {
                    std::fprintf(stderr, "Cannot use PVS asset %s for %s\n", pvs_path.c_str(), virtual_path.c_str());
                    EngineContext::exit();
                    return 1;
                }
                renderer->set_precomputed_visibility(pvs);
            }
            auto* camera = scene->get_camera();
            auto* camera_transform = camera->get_owner()->get_component<TransformComponent>();
            if ((view || camera_sweep) && !camera_transform) {
                std::fputs("The Bistro camera requires a transform for a fixed view or camera sweep.\n", stderr);
                EngineContext::exit();
                return 1;
            }
            if (view) {
                const Vec3 direction = view->target - view->eye;
                const float pitch = -std::atan2(direction.y, std::hypot(direction.x, direction.z));
                const float yaw = std::atan2(direction.x, direction.z);
                camera_transform->transform.set_position(view->eye);
                constexpr float degrees_per_radian = 180.0f / std::numbers::pi_v<float>;
                camera_transform->transform.set_rotation({pitch * degrees_per_radian, yaw * degrees_per_radian, 0.0f});
                camera->set_fov(view->vertical_fov);
            }
            if (hidden_render || benchmark_frames) camera->set_external_control(true);
            renderer->get_mesh_manager()->set_active_camera(camera);
            camera->set_input_smoothing(0.06f);
            size_t mesh_count = 0;
            const auto instances = scene->get_components<MeshRendererComponent>();
            for (const auto* instance : instances) mesh_count += instance->get_submesh_count();
            std::printf("Bistro %s: %zu mesh instances in %zu entities. WASD: move; RMB: look; Space/Ctrl: up/down.\n",
                source->name.data(), mesh_count, instances.size());
            success = mesh_count > 0;
            auto previous = std::chrono::steady_clock::now();
            auto& profile = ProfileSession::instance();
            std::optional<std::chrono::steady_clock::time_point> benchmark_start;
            const int frame_limit = benchmark_frames ? benchmark_warmup + benchmark_frames :
                capture_path.empty() ? 0 : aa == Antialiasing::TAA ? benchmark_warmup : 3;
            int frames = 0;
            size_t pvs_rejected = 0;
            const auto sweep_rotation = camera_sweep ? camera_transform->transform.get_euler_angle() : Vec3::Zero();
            const auto sweep_position = camera_sweep_translation ? camera_transform->transform.get_position() : Vec3::Zero();
            const auto sweep_right = camera_sweep_translation ? camera_transform->transform.right() : Vec3::Zero();
            while (success && EngineContext::window()->process_messages()) {
                const auto now = std::chrono::steady_clock::now();
                const float delta_time = std::chrono::duration<float>(now - previous).count();
                previous = now;
                auto& input = Input::get_instance();
                input.tick();
                if (fullscreen && input.is_key_pressed(Key::Escape)) break;
                if (input.is_key_down(Key::LeftControl) && input.is_key_pressed(Key::S)) {
                    EngineContext::world()->save_active_scene();
                }
                if (camera_sweep) {
                    const float phase = (2.0f * std::numbers::pi_v<float> / 120.0f) * float(frames % 120);
                    camera_transform->transform.set_rotation(sweep_rotation + Vec3(0.0f, 15.0f * std::sin(phase), 0.0f));
                    if (camera_sweep_translation) {
                        camera_transform->transform.set_position(sweep_position + sweep_right * (6.0f * std::sin(phase)));
                    }
                }
                EngineContext::world()->tick(delta_time);
                success = EngineContext::render_frame();
                if (benchmark_frames && frames >= benchmark_warmup)
                    pvs_rejected += renderer->last_pvs_rejected();
                ++frames;
                if (benchmark_frames && frames == benchmark_warmup && success) {
                    success = EngineContext::wait_for_render() && (benchmark_lite || profile.begin("Bistro benchmark"));
                    if (success && !profile_path.empty()) {
                        const auto extent = renderer->get_swapchain()->get_extent();
                        profile.set_metadata("scene", virtual_path);
                        profile.set_metadata("antialiasing", aa_name);
                        if (!pvs_path.empty()) profile.set_metadata("pvs", pvs_path);
                        profile.set_metadata("output_resolution", std::to_string(extent.width) + "x" + std::to_string(extent.height));
                        profile.set_metadata("window", hidden_render ? "hidden" : "visible with UI");
                        profile.set_metadata("camera", camera_sweep_translation ? "yaw +/-15 degrees, lateral +/-6 units, 120 frames" :
                            camera_sweep ? "yaw +/-15 degrees, 120 frames" :
                            view ? "custom fixed view" : "scene camera, fixed");
                        profile.set_metadata("directional_shadows", no_directional_shadows ? "disabled" :
                            gpu_directional_shadows ? "Cluster indirect when supported" : "Directional VSM clipmap when supported");
                        profile.set_metadata("ambient_occlusion_strength", std::to_string(ambient_occlusion_strength.value_or(
                            source->name == "exterior" ? 0.9f : 0.0f)));
                        profile.set_metadata("ambient_occlusion_mode", ao_mode == render::AmbientOcclusionMode::AsyncCompute ?
                            "async" : ao_mode == render::AmbientOcclusionMode::Compute ? "compute" : "graphics");
                        profile.set_metadata("warmup_frames", std::to_string(benchmark_warmup));
#ifdef NDEBUG
                        profile.set_metadata("build", "release");
#else
                        profile.set_metadata("build", "debug");
#endif
                    }
                    if (success) benchmark_start = std::chrono::steady_clock::now();
                }
                if (frame_limit && frames == frame_limit) break;
            }
            success = EngineContext::wait_for_render() && success;
            if (benchmark_start) {
                const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - *benchmark_start).count();
                success = success && frames == frame_limit;
                const auto extent = renderer->get_swapchain()->get_extent();
                if (success && !pvs_path.empty()) {
                    const auto average = double(pvs_rejected) / benchmark_frames;
                    std::printf("PVS rejected %.2f mesh batches per frame\n", average);
                    if (!profile_path.empty()) profile.set_metadata("pvs_rejected_batches_mean", std::to_string(average));
                }
                if (benchmark_lite && success) {
                    std::printf("Benchmark lite %s %ux%u, %d warmup + %d measured frames: %.2f FPS, %.3f ms wall\n",
                        aa_name, extent.width, extent.height, benchmark_warmup, benchmark_frames,
                        benchmark_frames / seconds, seconds * 1000.0 / benchmark_frames);
                }
                if (!benchmark_lite) {
                    const auto completed = renderer->take_profile_frame_stats();
                    profile.end();
                    success = success && completed.size() == size_t(benchmark_frames);
                    if (success) {
                        double gpu_ms = 0.0;
                        double device_ms = 0.0;
                        for (const auto& frame : completed) {
                            gpu_ms += frame.gpu_ms;
                            device_ms += frame.device_ms;
                        }
                        std::printf("Benchmark %s %ux%u, %d warmup + %d measured frames: %.2f FPS, %.3f ms wall, %.3f ms GPU, %.3f ms device thread\n",
                            aa_name, extent.width, extent.height, benchmark_warmup, benchmark_frames,
                            benchmark_frames / seconds, seconds * 1000.0 / benchmark_frames,
                            gpu_ms / benchmark_frames, device_ms / benchmark_frames);
                        if (!profile_path.empty()) success = profile.write(profile_path);
                    }
                }
            }
            bool debug_errors = false;
            EngineContext::run_device_task([&] { debug_errors = EngineContext::rhi()->check_debug_messages("Bistro completed frames"); });
            success = success && !debug_errors && (!benchmark_frames || benchmark_start.has_value());
            if (success && !capture_path.empty()) {
                std::vector<uint8_t> pixels;
                Extent2D extent{};
                const auto parent = std::filesystem::path(capture_path).parent_path();
                std::error_code error;
                if (!parent.empty()) std::filesystem::create_directories(parent, error);
                success = !error && frames == frame_limit && renderer->capture_frame(pixels, extent) &&
                    stbi_write_png(capture_path.c_str(), extent.width, extent.height, 4,
                        pixels.data(), extent.width * 4) != 0;
                if (success) std::printf("Saved %s\n", capture_path.c_str());
            }
        }
    }
    if (!success) std::fprintf(stderr, "Bistro operation failed for %s\n", virtual_path.c_str());
    EngineContext::exit();
    return success ? 0 : 1;
}
