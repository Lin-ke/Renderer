#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "test_utils.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/world.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_resource/model_importer.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/render/render_system/render_mesh_manager.h"
#include "engine/function/input/input.h"
#include "engine/core/window/window.h"
#include "engine/core/utils/profiler.h"
#include "engine/core/utils/cpu_profiler.h"
#include "engine/core/utils/path_utils.h"
#include <fstream>
#include <chrono>
#include <cstdio>
#include <iomanip>

namespace test_utils {

// TestContext static members
bool TestContext::engine_initialized_ = false;
std::filesystem::path TestContext::project_dir_;

bool TestContext::init_engine() {
    if (engine_initialized_) return true;

    const auto work_dir = utils::get_engine_path() / "build/test-work";
    std::error_code error;
    std::filesystem::create_directories(work_dir, error);
    if (error) {
        std::cerr << "Cannot create test workspace: " << error.message() << '\n';
        return false;
    }
    project_dir_ = work_dir / UID::generate().to_string();
    if (!std::filesystem::create_directory(project_dir_, error)) {
        std::cerr << "Cannot create test project " << project_dir_ << ' ' << error.message() << '\n';
        return false;
    }

    std::bitset<8> mode;
    mode.set(EngineContext::StartMode::Asset);
    mode.set(EngineContext::StartMode::Window);
    mode.set(EngineContext::StartMode::HiddenWindow);
    mode.set(EngineContext::StartMode::Render);
    mode.set(EngineContext::StartMode::SingleThread);
    
    EngineContext::init(mode);
    if (auto* render_system = EngineContext::render_system()) render_system->set_show_ui(false);
    
    if (auto am = EngineContext::asset()) {
        am->init(project_dir_);
    }
    
    engine_initialized_ = true;
    return true;
}

void TestContext::shutdown_engine() {
    if (!engine_initialized_) return;
    
    EngineContext::exit();
    engine_initialized_ = false;

    std::error_code error;
    const auto workspace = std::filesystem::canonical(utils::get_engine_path(), error);
    if (error) return;
    const auto project = std::filesystem::canonical(project_dir_, error);
    if (!error && project.parent_path() == workspace / "build/test-work" &&
        project.filename() == project_dir_.filename()) {
        std::filesystem::remove_all(project, error);
    }
    if (error) std::cerr << "Cannot clean test project " << project_dir_ << ' ' << error.message() << '\n';
    project_dir_.clear();
}

void TestContext::reset() {
    if (!engine_initialized_) return;
    
    // 1. Clear active scene first
    if (auto world = EngineContext::world()) {
        world->set_active_scene(nullptr);
    }
    
    // 2. Wait for GPU and cleanup render system state
    if (auto rs = EngineContext::render_system()) {
        rs->cleanup_for_test();
    }
    
    if (auto am = EngineContext::asset()) {
        am->tick();
    }
}

std::shared_ptr<Model> import_test_model(const std::string& source_path, const std::string& asset_path,
    const ModelProcessSetting& settings) {
    const auto source = EngineContext::asset()->get_physical_path(source_path);
    if (!source) return nullptr;
    ModelImporter importer;
    return importer.import_model(source->string(), asset_path, settings);
}

SceneLoadResult SceneLoader::load(const std::string& virtual_path, 
                                   bool set_active) {
    SceneLoadResult result;
    
    auto am = EngineContext::asset();
    if (!am) {
        result.error_msg = "AssetManager is null";
        return result;
    }
    
    // Resolve virtual path to physical path
    auto phys_path_opt = am->get_physical_path(virtual_path);
    if (!phys_path_opt) {
        result.error_msg = "Failed to resolve physical path for: " + virtual_path;
        return result;
    }
    
    std::string phys_path = phys_path_opt->generic_string();
    
    // Check if file exists
    std::ifstream check_file(phys_path);
    if (!check_file.is_open()) {
        result.error_msg = "Scene file does not exist: " + phys_path;
        return result;
    }
    check_file.close();
    
    // Get UID from registered path
    UID scene_uid = am->get_uid_by_path(phys_path);
    
    // Load scene
    auto scene = am->load_asset<Scene>(scene_uid);
    if (!scene) {
        result.error_msg = "Failed to load scene from UID: " + scene_uid.to_string();
        return result;
    }
    
    // Find camera
    CameraComponent* camera = scene->get_camera();
    if (!camera) {
        result.error_msg = "No camera found in loaded scene";
        return result;
    }
    
    // Set as active scene if requested
    if (set_active) {
        EngineContext::world()->set_active_scene(scene, virtual_path);
        if (auto mesh_manager = EngineContext::render_system()->get_mesh_manager()) {
            mesh_manager->set_active_camera(camera);
        }
    }
    
    result.scene = scene;
    result.camera = camera;
    result.success = true;
    return result;
}

bool export_chrome_tracing(const std::string& filename,
                           const std::vector<const CpuProfileFrame*>& frames) {
    const auto parent = std::filesystem::path(filename).parent_path();
    if (!parent.empty()) {
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) return false;
    }
    std::ofstream ofs(filename);
    if (!ofs.is_open()) return false;
    
    ofs << "{\"traceEvents\":[";
    bool first = true;
    
    for (const auto* frame : frames) {
        if (!frame) continue;
        uint64_t freq = frame->cpu_frequency;
        if (freq == 0) continue;
        
        for (const auto& td : frame->threads) {
            for (const auto& scope : td.scopes) {
                // Chrome tracing uses microseconds
                double start_us = static_cast<double>(scope.start_ticks) * 1000000.0 / static_cast<double>(freq);
                double dur_us = static_cast<double>(scope.end_ticks - scope.start_ticks) * 1000000.0 / static_cast<double>(freq);
                
                if (!first) ofs << ",";
                first = false;
                
                ofs << "\n{\"name\":\"" << scope.name << "\""
                    << ",\"cat\":\"function\""
                    << ",\"ph\":\"X\""
                    << ",\"ts\":" << std::fixed << std::setprecision(1) << start_us
                    << ",\"dur\":" << dur_us
                    << ",\"pid\":0"
                    << ",\"tid\":" << td.thread_id
                    << "}";
            }
        }
    }
    
    ofs << "\n],\"displayTimeUnit\":\"ms\"}";
    return true;
}

bool export_profiler_trace(const std::string& filename) {
    auto& profiler = CpuProfiler::instance();
    size_t count = profiler.get_history_size();
    std::vector<const CpuProfileFrame*> frames;
    frames.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (auto* f = profiler.get_history_frame(i)) {
            frames.push_back(f);
        }
    }
    return export_chrome_tracing(filename, frames);
}

namespace {

bool run_render_test_internal(const RenderTestApp::Config& config,
                              std::vector<uint8_t>* out_single_screenshot,
                              std::vector<RenderTestApp::CapturedFrame>* out_sequence,
                              int* out_frames) {
    if (out_frames) *out_frames = 0;
    if (out_single_screenshot) out_single_screenshot->clear();
    if (out_sequence) out_sequence->clear();

    auto& profiler = CpuProfiler::instance();
    profiler.set_enabled(true);
    profiler.begin_frame();

    // 1. Create Scene
    if (config.create_scene_func) {
        PROFILE_SCOPE("CreateScene");
        if (!config.create_scene_func(config.scene_path)) {
            profiler.end_frame();
            return false;
        }
    }

    // 2. Load Scene
    SceneLoadResult result;
    {
        PROFILE_SCOPE("LoadScene");
        result = SceneLoader::load(config.scene_path, true);
    }
    if (!result.success) {
        std::cerr << "Render test scene load failed: " << result.error_msg << '\n';
        profiler.end_frame();
        return false;
    }

    profiler.end_frame();

    std::string trace_path = (utils::get_engine_path() / "build/test-results/profile_trace.json").string();
    export_profiler_trace(trace_path);

    if (config.on_frame && result.camera) {
        result.camera->set_external_control(true);
    }

    // 3. Set up custom RDG build function if provided
    if (config.build_rdg_func) {
        EngineContext::render_system()->set_custom_rdg_build_func(config.build_rdg_func);
    }

    // 4. Render
    int frames = 0;
    bool screenshot_taken = false;
    bool sequence_ok = true;
    const int seq_start = config.capture_start_frame;
    const int seq_end = seq_start > 0 ? (config.capture_end_frame > 0 ? config.capture_end_frame : config.max_frames) : 0;
    const int expected_seq_count = (seq_start > 0 && seq_end >= seq_start && seq_start <= config.max_frames)
        ? (std::min(seq_end, config.max_frames) - seq_start + 1) : 0;
    int seq_captured = 0;

    auto* window = EngineContext::window();

    while (frames < config.max_frames) {
        if (window && !window->process_messages()) {
            break;
        }

        Input::get_instance().tick();
        if (config.on_frame) {
            config.on_frame(frames, *result.scene, *result.camera);
        }
        EngineContext::world()->tick(0.016f);

        auto packet = EngineContext::render_system()->make_render_packet(
            result.scene.get(), result.camera, frames);
        bool should_continue = EngineContext::render_system()->tick(packet);
        if (!should_continue) break;

        const int frame_index = frames;
        frames++;

        const bool capture_single = out_single_screenshot && config.capture_frame > 0 &&
            frames == config.capture_frame && !screenshot_taken;
        const bool capture_seq = out_sequence && seq_start > 0 && frames >= seq_start && frames <= seq_end;

        if (capture_single || capture_seq) {
            std::vector<uint8_t> captured_rgba;
            Extent2D extent{};
            if (!EngineContext::render_system()->capture_frame(captured_rgba, extent)) {
                if (capture_seq) sequence_ok = false;
            } else {
                if (capture_single) {
                    auto path = config.screenshot_path.empty() ?
                        (utils::get_engine_path() / "build/test-results" / (std::filesystem::path(config.scene_path).stem().string() + ".png")).string() : config.screenshot_path;
                    screenshot_taken = save_screenshot_png(path, extent.width, extent.height, captured_rgba);
                    *out_single_screenshot = captured_rgba;
                }
                if (capture_seq) {
                    RenderTestApp::CapturedFrame item;
                    item.frame_index = frame_index;
                    item.width = extent.width;
                    item.height = extent.height;
                    if (!config.sequence_dir.empty()) {
                        char filename[32];
                        std::snprintf(filename, sizeof(filename), "frame_%03d.png", frame_index);
                        item.path = config.sequence_dir / filename;
                        if (!save_screenshot_png(item.path.string(), extent.width, extent.height, captured_rgba)) {
                            sequence_ok = false;
                        }
                    }
                    if (config.keep_captured_pixels) {
                        item.rgba = std::move(captured_rgba);
                    }
                    out_sequence->push_back(std::move(item));
                    ++seq_captured;
                }
            }
        }
    }

    if (config.build_rdg_func) {
        EngineContext::render_system()->clear_custom_rdg_build_func();
    }

    if (out_frames) {
        *out_frames = frames;
    }

    const bool single_ok = !out_single_screenshot || config.capture_frame == 0 || screenshot_taken;
    const bool seq_complete = !out_sequence || (sequence_ok && seq_captured == expected_seq_count);
    return frames == config.max_frames && single_ok && seq_complete;
}

} // namespace

bool RenderTestApp::run(const Config& config, std::vector<uint8_t>& out_screenshot_data, int* out_frames) {
    return run_render_test_internal(config, &out_screenshot_data, nullptr, out_frames);
}

bool RenderTestApp::run_sequence(const Config& config, std::vector<CapturedFrame>& out_frames, int* out_total_frames) {
    return run_render_test_internal(config, nullptr, &out_frames, out_total_frames);
}

ScopedGameProjectMount::ScopedGameProjectMount(const std::filesystem::path& project_dir) {
    if (auto* am = EngineContext::asset(); am && !project_dir.empty()) {
        am->init(project_dir);
        active_ = true;
    }
}

ScopedGameProjectMount::~ScopedGameProjectMount() {
    if (!active_) return;
    if (auto* world = EngineContext::world()) {
        world->set_active_scene(nullptr);
    }
    if (auto* rs = EngineContext::render_system()) {
        rs->cleanup_for_test();
    }
    if (auto* am = EngineContext::asset(); am && !TestContext::project_dir().empty()) {
        am->init(TestContext::project_dir());
    }
}

} // namespace test_utils
