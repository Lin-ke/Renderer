#pragma once

#include "engine/function/render/rhi/rhi_structs.h"
#include "engine/function/render/graph/rdg_handle.h"
#include "engine/function/render/render_pass/forward_pass.h"
#include "engine/function/render/render_pass/npr_forward_pass.h"
#include "engine/function/render/render_pass/mesh_pass.h"
#include "engine/function/render/render_pass/ambient_occlusion_pass.h"
#include <functional>
#include <memory>
#include <vector>
#include <optional>

// Forward declarations
class MeshRendererComponent;
class CameraComponent;
class RDGBuilder;
class Scene;
struct RenderCamera;
struct RenderLights;

namespace render {
    class ForwardPass;
    class NPRForwardPass;
    class GBufferPass;
    class DeferredLightingPass;
    class DiffuseBouncePass;
    struct DrawBatch;
    struct GBufferOutputHandles;
    struct DirectionalShadowMap;
    struct AreaShadowMap;
    struct FilteredEnvironment;
}

/**
 * @brief Manages mesh rendering for the engine
 * 
 * RenderMeshManager is responsible for:
 * - Managing render passes (ForwardPass, etc.)
 * - Collecting draw batches from MeshRendererComponents in the scene
 * - Building and executing the render graph
 * - Camera management and per-frame data setup
 */
class RenderMeshManager {
public:
    void init();
    void destroy();
    void prepare_batches(const std::vector<render::DrawBatch>& instances, const RenderCamera* camera);

    /**
     * @brief Register a mesh renderer component for rendering
     * @param component The component to register
     */
    void register_mesh_renderer(MeshRendererComponent* component);

    /**
     * @brief Unregister a mesh renderer component
     * @param component The component to unregister
     */
    void unregister_mesh_renderer(MeshRendererComponent* component);

    /**
     * @brief Get the forward pass for configuration
     */
    std::shared_ptr<render::ForwardPass> get_forward_pass() { return forward_pass_; }

    /**
     * @brief Get the PBR forward pass for configuration
     */


    /**
     * @brief Get the NPR forward pass for configuration
     */
    std::shared_ptr<render::NPRForwardPass> get_npr_forward_pass() { return npr_forward_pass_; }

    /**
     * @brief Set wireframe rendering mode
     * @param enable true for wireframe, false for solid
     */
    void set_wireframe(bool enable);

    /**
     * @brief Set the active camera for rendering
     * @param camera The active camera component
     */
    void set_active_camera(CameraComponent* camera) { active_camera_ = camera; }

    /**
     * @brief Get the active camera
     */
    CameraComponent* get_active_camera() const { return active_camera_; }

    /**
     * @brief Collect draw batches for rendering
     * @param batches Output vector to fill with draw batches
     */
    void collect_draw_batches(std::vector<render::DrawBatch>& batches);
    void collect_draw_batches(const Scene* scene, std::vector<render::DrawBatch>& batches,
                              const Mat4* view_projection = nullptr, bool cluster_geometry = false, bool pvs_geometry = false);
    const std::vector<render::DrawBatch>& get_current_batches() const { return current_batches_; }

    /**
     * @brief Build RDG for rendering all collected batches
     * @param builder RDG builder
     * @param color_target Color attachment target handle
     * @param depth_target Depth attachment target handle (optional)
     * @param enable_pbr Enable PBR deferred rendering path
     * @param enable_npr Enable NPR forward rendering path
     */
    void build_rdg(RDGBuilder& builder, RDGTextureHandle color_target,
                   RDGTextureHandle depth_target, const RenderCamera& camera,
                   const RenderLights& lights, bool enable_pbr, bool enable_npr,
                   const render::GBufferOutputHandles* existing_gbuffer = nullptr,
                   const render::DirectionalShadowMap* shadow = nullptr,
                   const render::FilteredEnvironment* environment = nullptr, float diffuse_bounce_strength = 0.0f,
                   const render::AreaShadowMap* area_shadow = nullptr, float ambient_occlusion_strength = 0.0f,
                   float distant_normal_filter = 0.0f, const std::function<void(RDGTextureHandle)>& build_virtual_shadow = {},
                   render::AmbientOcclusionMode ambient_occlusion_mode = render::AmbientOcclusionMode::Graphics);
    void build_deferred_lighting(RDGBuilder& builder, RDGTextureHandle color_target,
        const render::GBufferOutputHandles& gbuffer, const RenderCamera& camera, const RenderLights& lights,
        const render::DirectionalShadowMap* shadow = nullptr,
        const render::FilteredEnvironment* environment = nullptr, float diffuse_bounce_strength = 0.0f,
        const render::AreaShadowMap* area_shadow = nullptr, float ambient_occlusion_strength = 0.0f,
        float distant_normal_filter = 0.0f,
        render::AmbientOcclusionMode ambient_occlusion_mode = render::AmbientOcclusionMode::Graphics);
    
    /**
     * @brief Cleanup runtime state for testing (keeps passes initialized)
     * 
     * This clears per-test state like registered renderers and batches
     * without destroying the passes, allowing fast test reset.
     */
    void cleanup_for_test();

private:
    void collect_draw_batches(std::vector<render::DrawBatch>& batches, const Mat4* view_projection);
    std::vector<render::DrawBatch> current_batches_;

    std::shared_ptr<render::ForwardPass> forward_pass_;
    std::shared_ptr<render::NPRForwardPass> npr_forward_pass_;
    std::shared_ptr<render::GBufferPass> g_buffer_pass_;
    std::shared_ptr<render::DeferredLightingPass> deferred_lighting_pass_;
    std::shared_ptr<render::DiffuseBouncePass> diffuse_bounce_pass_;
    std::shared_ptr<render::AmbientOcclusionPass> ambient_occlusion_pass_;

    std::vector<MeshRendererComponent*> mesh_renderers_;
    CameraComponent* active_camera_ = nullptr;
    
    bool initialized_ = false;
};
