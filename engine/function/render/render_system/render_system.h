#pragma once

#include "engine/function/render/rhi/rhi.h"
#include "engine/core/dependency_graph/dependency_graph.h"
// #include "engine/function/render/render_pass/render_pass.h" //####TODO####

#include "engine/function/render/render_system/render_light_manager.h"
#include "engine/function/render/render_system/render_mesh_manager.h"
#include "engine/function/render/render_system/gizmo_manager.h"
#include "engine/function/render/render_system/gpu_profiler.h"
#include "engine/function/render/render_pass/forward_pass.h"
#include "engine/function/render/render_pass/depth_pre_pass.h"
#include "engine/function/render/render_pass/depth_visualize_pass.h"
#include "engine/function/render/render_pass/skybox_pass.h"
#include "engine/function/render/render_pass/editor_ui_pass.h"
#include "engine/function/render/render_pass/deferred_lighting_pass.h"
#include "engine/function/render/render_pass/bloom_pass.h"
#include "engine/function/render/render_pass/gpu_driven_pass.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
// #include "engine/function/render/render_system/render_surface_cache_manager.h"
#include <imgui.h>

// Forward declarations
class RDGBuilder;
class ThreadPool;
#include "engine/core/utils/profile_session.h"
#include <array>
#include <memory>
#include <deque>

//####TODO####: Move to config
static const Extent2D WINDOW_EXTENT = { 1280, 720 };
static const RHIFormat HDR_COLOR_FORMAT = FORMAT_R16G16B16A16_SFLOAT;
static const RHIFormat COLOR_FORMAT = FORMAT_R8G8B8A8_UNORM;
static const RHIFormat DEPTH_FORMAT = FORMAT_D32_SFLOAT;

struct RenderCamera {
    Mat4 view;
    Mat4 projection;
    Vec3 position;
    float near_plane;
    float far_plane;
};

struct RenderLights {
    Vec3 direction{0.0f, -1.0f, 0.0f};
    Vec3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    std::vector<render::ShaderLightData> additional;
};

// Game-thread snapshot consumed by the render thread.
struct RenderPacket {
    uint64_t frame_id = 0;
    uint64_t profile_operation_id = 0, profile_generation = 0, profile_queued_at = 0;
    std::optional<RenderCamera> camera;
    std::vector<render::DrawBatch> instances;
    RenderLights lights;
    std::vector<render::SkyboxDrawData> skyboxes;
    std::shared_ptr<ImDrawData> ui;
    bool depth_prepass = true;
    bool pbr = true;
    bool npr = true;
    bool gpu_driven = false;
    bool gpu_driven_gbuffer = false;
    bool gpu_hi_z = false;
    bool gpu_clusters = false;
    bool gpu_cluster_async = false;
    bool gpu_cluster_shared_visibility = false;
    render::GpuClusterRasterOptions cluster_raster_options;
    bool gpu_driven_debug_colors = true;
    bool wireframe = false;
    bool visualize_depth = false;
    bool visualize_graph = false;
    render::BloomSettings bloom;
};

struct DefaultRenderResource{
    RHITextureRef fallback_white_texture_;
    RHITextureRef fallback_black_texture_;
    RHITextureRef fallback_normal_texture_;
    void init(RHIBackendRef backend);
};

struct RDGDebugInfo{

};


class RenderSystem {
public:
    RenderSystem();
    ~RenderSystem();
    void init(void* window_handle);
    void destroy();

    struct CompiledFrame {
        std::unique_ptr<RDGBuilder> graph;
        RDGTextureHandle back_buffer;
        uint64_t frame_id;
        size_t visible_batches;
        uint64_t profile_operation_id = 0, profile_generation = 0, profile_queued_at = 0;
        std::shared_ptr<render::GpuSceneFrame> gpu_scene;
        std::shared_ptr<render::GpuClusterFrame> cluster_scene;
    };

    struct FrameStats {
        size_t visible_batches = 0; // CPU path only; GPU visibility is not read back during normal rendering.
        float gpu_ms = 0.0f;
        uint64_t frame_id = UINT64_MAX;
        uint64_t completed_ticks = 0;
        float device_ms = 0;
    };

    RenderPacket make_render_packet(Scene* scene, CameraComponent* camera, uint64_t frame_id);
    std::optional<CompiledFrame> build_frame(const RenderPacket& packet);
    bool execute_frame(CompiledFrame frame);
    bool submit_async_frame(RDGBuilder& graph, uint32_t frame_slot);
    void replay_command_batches(std::span<const RHICommandListRef> batches, std::span<const RHICommandContextRef> contexts);
    bool supports_cluster_raster() const { return bool(gpu_cluster_pass_); }
    bool supports_cluster_shared_visibility() const { return gpu_cluster_pass_ && gpu_cluster_pass_->supports_shared_visibility(); }
    bool supports_cluster_native_hardware() const { return gpu_cluster_pass_ && gpu_cluster_pass_->supports_native_hardware(); }
    bool supports_cluster_software_seed_depth() const { return gpu_cluster_pass_ && gpu_cluster_pass_->supports_software_seed_depth(); }
    bool tick(const RenderPacket& packet);
    FrameStats get_frame_stats() const;
    std::vector<FrameStats> take_profile_frame_stats();
    void wait_for_gpu();
    // Capture the completed frame, even after the swapchain has advanced.
    bool capture_frame(std::vector<uint8_t>& rgba, Extent2D& extent);
    void set_show_ui(bool show) { show_ui_ = show; }

    /**
     * @brief Set a custom RDG build function for testing
     * This allows tests to inject custom render passes into the RDG.
     */
    using CustomRDGBuildFunc = std::function<void(RDGBuilder&, const RenderPacket&)>;
    void set_custom_rdg_build_func(CustomRDGBuildFunc func) { custom_rdg_build_func_ = func; }
    void clear_custom_rdg_build_func() { custom_rdg_build_func_ = nullptr; }

    /**
     * @brief Register a custom UI callback for ImGui rendering
     * @param name Unique identifier for this callback (for removal)
     * @param func Callback function that contains ImGui calls
     * @return true if registered successfully, false if name already exists
     */
    bool add_custom_ui_callback(const std::string& name, std::function<void()> func);
    
    /**
     * @brief Remove a custom UI callback by name
     * @param name The unique identifier used when registering
     * @return true if removed, false if not found
     */
    bool remove_custom_ui_callback(const std::string& name);
    
    /**
     * @brief Clear all custom UI callbacks
     */
    void clear_custom_ui_callbacks();

    //####TODO####: RenderPass accessors
    // const std::array<std::shared_ptr<RenderPass>, PASS_TYPE_MAX_CNT>& get_passes() { return passes_; }
    
    void* get_window_handle() { return native_window_handle_; }

    // Fallback resources
    RHITextureRef get_fallback_white_texture() { 
        return fallback_resources_.fallback_white_texture_;
    }
    RHITextureRef get_fallback_black_texture() { 
        return fallback_resources_.fallback_black_texture_; 
    }
    RHITextureRef get_fallback_normal_texture() { 
        return fallback_resources_.fallback_normal_texture_; 
    }

    RHIFormat get_hdr_color_format() { return HDR_COLOR_FORMAT; }
    RHIFormat get_color_format() { return COLOR_FORMAT; }
    RHIFormat get_depth_format() { return DEPTH_FORMAT; }
    RHISwapchainRef get_swapchain() { return swapchain_; }
    RHIBackendRef get_rhi() { return backend_; }

    std::shared_ptr<RenderMeshManager> get_mesh_manager() { return mesh_manager_; }
    std::shared_ptr<RenderLightManager> get_light_manager() { return light_manager_; }
    std::shared_ptr<GizmoManager> get_gizmo_manager() { return gizmo_manager_; }
    RHITextureViewRef get_depth_texture_view() { return depth_texture_view_; }
    RHITextureRef get_depth_texture() { return depth_texture_; }
    RHITextureRef get_prepass_depth_texture() { return depth_texture_; }

    /**
     * @brief Cleanup runtime state for testing (keeps system initialized)
     * 
     * This clears per-test rendering state without destroying the render system,
     * allowing fast test reset.
     */
    void cleanup_for_test();

    // UI Methods
    void render_ui_begin();
    void render_ui(RHICommandContextRef command);
    
private:
    // RDG methods
    void build_fallback_rdg(RDGBuilder& builder);
    
    // RDG Visualization
    void draw_rdg_visualizer();
    void capture_rdg_info(class RDGBuilder& builder);
    
    std::shared_ptr<ImDrawData> build_editor_ui(Scene* scene, CameraComponent* camera);
    bool capture_completed_frame(std::vector<uint8_t>& rgba, Extent2D& extent);
    void collect_completed_frames();

public:
    // Entity selection for gizmo
    void set_selected_entity(Entity* entity) { selected_entity_ = entity; }
    Entity* get_selected_entity() const { return selected_entity_; }
    
    // Debug settings
    bool wireframe_mode_ = false;
    bool show_ui_ = true;
    RHITextureRef last_rendered_texture_;
    bool show_buffer_debug_ = false;  // Toggle for buffer debug visualization (default OFF)
    
    // Pass toggles
    bool enable_depth_prepass_ = true;
    bool enable_pbr_pass_ = true;
    bool enable_npr_pass_ = true;
    bool enable_gpu_driven_ = false;
    bool enable_gpu_driven_gbuffer_ = false;
    bool enable_gpu_hi_z_ = false;
    bool enable_gpu_clusters_ = false;
    bool enable_gpu_cluster_async_ = false;
    bool enable_gpu_cluster_shared_visibility_ = false;
    render::GpuClusterRasterOptions cluster_raster_options_;
    bool supports_async_compute() const { return bool(compute_pool_); }
    bool gpu_driven_debug_colors_ = true;
    bool enable_skybox_pass_ = true;
    bool enable_depth_visualize_ = true;
    render::BloomSettings bloom_settings_;

    // DependencyGraphRef get_rdg_dependency_graph() { return rdg_dependency_graph_; } //####TODO####

private:

    void create_fallback_resources();

    void* native_window_handle_ = nullptr;
    DefaultRenderResource fallback_resources_ = {};

    RHIBackendRef backend_;
    RHISurfaceRef surface_;
    RHIQueueRef queue_;
    RHICommandPoolRef compute_pool_;
    RHISwapchainRef swapchain_;
    RHITextureInfo back_buffer_info_ = {};
    uint32_t next_frame_slot_ = 0;
    mutable std::mutex frame_stats_mutex_;
    FrameStats frame_stats_;
    std::vector<FrameStats> profile_frame_stats_;
    struct PendingFrame {
        FrameStats stats;
        RHIFenceRef fence;
        uint64_t profile_generation = 0;
    };
    std::deque<PendingFrame> pending_gpu_frames_;
    RHITextureRef depth_texture_;
    RHITextureViewRef depth_texture_view_;

    
public:
    RHICommandPoolRef pool_;
    std::unique_ptr<ThreadPool> recording_workers_;
    
    // Cached swapchain back buffer views - one per frame in flight
    std::array<RHITextureViewRef, FRAMES_IN_FLIGHT> swapchain_buffer_views_;
    std::array<RHIRenderPassRef, FRAMES_IN_FLIGHT> swapchain_render_passes_;
    bool swapchain_views_initialized_ = false;

    static constexpr size_t MAX_RECORDING_BATCHES = 4;
    std::array<RHICommandListRef, MAX_RECORDING_BATCHES> recorded_batches_;

    struct PerFrameCommonResource {
        std::array<RHICommandContextRef, MAX_RECORDING_BATCHES> commands;
        std::vector<RHICommandContextRef> async_graphics_commands;
        std::vector<RHICommandContextRef> async_compute_commands;
        RHISemaphoreRef start_semaphore;
        RHISemaphoreRef finish_semaphore;
        RHIFenceRef fence;
    };
    std::array<PerFrameCommonResource, FRAMES_IN_FLIGHT> per_frame_common_resources_;
    
    // RenderGlobalSetting global_setting_ = {}; //####TODO####
    // DependencyGraphRef rdg_dependency_graph_;

    // std::array<std::shared_ptr<RenderPass>, PASS_TYPE_MAX_CNT> passes_; //####TODO####

    void init_passes();
    void init_base_resource();
    void update_global_setting();
    
    // Custom RDG build function for testing
    CustomRDGBuildFunc custom_rdg_build_func_ = nullptr;

    // Custom UI callbacks for game-side ImGui drawing (name -> callback)
    std::unordered_map<std::string, std::function<void()>> custom_ui_callbacks_;
    std::mutex custom_ui_callbacks_mutex_;
    
    // UI Helpers
    void draw_scene_hierarchy(class Scene* scene);
    void draw_entity_node(class Entity* entity);
    void draw_mesh_submeshes(class MeshRendererComponent* mesh_renderer);
    void draw_inspector_panel();
    void draw_buffer_debug();
    void draw_light_gizmo(class CameraComponent* camera, class Entity* entity, const Extent2D& extent);
    void move_camera_to_view_entity(class Entity* target_entity);

    std::shared_ptr<RenderMeshManager> mesh_manager_;
    std::shared_ptr<RenderLightManager> light_manager_;
    std::shared_ptr<GizmoManager> gizmo_manager_;

    std::shared_ptr<render::DepthVisualizePass> depth_visualize_pass_;
    std::shared_ptr<render::SkyboxPass> skybox_pass_;
    std::shared_ptr<render::ForwardPass> forward_pass_;
    std::shared_ptr<render::DepthPrePass> depth_prepass_;
    std::shared_ptr<render::EditorUIPass> editor_ui_pass_;
    std::shared_ptr<render::BloomPass> bloom_pass_;
    std::shared_ptr<render::GpuDrivenPass> gpu_driven_pass_;
    std::shared_ptr<render::GpuClusterPass> gpu_cluster_pass_;
    
    // Depth buffer visualization
    RHITextureRef depth_visualize_texture_;
    
    // RDG Visualization data
    struct RDGNodeInfo {
        std::string name;
        std::string type;
        uint32_t id;
        bool is_pass;
        float x, y;
        std::vector<std::string> inputs;
        std::vector<std::string> outputs;
    };
    struct RDGEdgeInfo {
        uint32_t from_id;
        uint32_t to_id;
        std::string label;
    };
    std::vector<RDGNodeInfo> last_rdg_nodes_;
    std::vector<RDGEdgeInfo> last_rdg_edges_;
    std::mutex rdg_info_mutex_;
    bool show_rdg_visualizer_ = false;
    bool rdg_graph_layout_dirty_ = true;
    ImVec2 rdg_graph_offset_ = ImVec2(50, 50);
    float rdg_graph_scale_ = 1.0f;
    RHITextureViewRef depth_visualize_texture_view_;
    bool depth_visualize_initialized_ = false;

    Entity* selected_entity_ = nullptr;

    // GPU Profiler
    std::unique_ptr<GPUProfiler> gpu_profiler_;
public:
    GPUProfiler* get_gpu_profiler() { return gpu_profiler_.get(); }
};
