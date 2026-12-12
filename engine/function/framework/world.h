#pragma once

#include "engine/function/framework/scene.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include <functional>
#include <memory>
#include <vector>

class PhysicsSystem;

/**
 * @brief World manages the active scene and provides global game state
 * 
 * World is a singleton that manages:
 * - Active scene reference
 * - Global component queries (all cameras, all mesh renderers, etc.)
 * - Time and tick management
 */
class World {
public:
    using SceneSystem = std::function<void(Scene&, float)>;

    World();
    ~World();

    /**
     * @brief Initialize the world system
     */
    void init();

    /**
     * @brief Shutdown and cleanup
     */
    void destroy();

    /**
     * @brief Set the currently active scene
     * @param scene The scene to activate
     * @param virtual_path Optional virtual path where the scene was loaded from
     */
    void set_active_scene(std::shared_ptr<Scene> scene, const std::string& virtual_path = "");
    
    /**
     * @brief Save the active scene to disk
     * @return true if saved successfully, false otherwise
     */
    bool save_active_scene();

    /**
     * @brief Get the currently active scene
     * @return Pointer to active scene, or nullptr if none
     */
    Scene* get_active_scene() const { return active_scene_.get(); }

    // Systems run in registration order before the scene's component ticks.
    // Returns false for an empty callback or registration during a tick.
    bool add_system(SceneSystem system);
    void enable_physics();

    /**
     * @brief Update all systems (called each frame)
     * @param delta_time Time since last frame in seconds
     */
    void tick(float delta_time);
    bool is_paused() const { return paused_; }
    void set_paused(bool pause) { paused_ = pause; }

    /**
     * @brief Get all mesh renderer components in the active scene
     * @return Vector of mesh renderer components
     */
    std::vector<MeshRendererComponent*> get_mesh_renderers() const;

    /**
     * @brief Get the active camera component
     * @return Pointer to active camera, or nullptr if none
     */
    CameraComponent* get_active_camera() const;

    /**
     * @brief Singleton accessor
     */
    static World& get();

private:
    std::shared_ptr<Scene> active_scene_;
    std::vector<SceneSystem> systems_;
    std::unique_ptr<PhysicsSystem> physics_;
    std::string active_scene_virtual_path_; ///< Virtual path of the active scene
    static std::unique_ptr<World> instance_;

    bool initialized_ = false;
    bool paused_ = false;
    bool ticking_ = false;
};
