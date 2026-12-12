#pragma once

#include "engine/function/asset/asset.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/prefab.h"
#include "engine/function/framework/component/prefab_component.h"
#include <memory>
#include <vector>
#include <cereal/archives/binary.hpp>
#include <sstream>
#include <tuple>

// Forward declarations for components
class CameraComponent;
class DirectionalLightComponent;
class PointLightComponent;
class VolumeLightComponent;

class Scene : public Asset {
public:
    std::vector<std::unique_ptr<Entity>> entities_;
    
    /**
     * @brief Get the virtual path where this scene was loaded from
     * @return Virtual path string, empty if not loaded from disk
     */
    const std::string& get_virtual_path() const { return virtual_path_; }
    
    /**
     * @brief Set the virtual path for this scene (called when loading)
     * @param path The virtual path
     */
    void set_virtual_path(const std::string& path) { virtual_path_ = path; }

    std::string_view get_asset_type_name() const override { return "Scene"; }
    AssetType get_asset_type() const override { return AssetType::Scene; }

    Entity* create_entity(const std::string& name = "") {
        auto entity = std::make_unique<Entity>();
        Entity* ptr = entity.get();
        ptr->set_name(name);
        entities_.push_back(std::move(entity));
        return ptr;
    }

    Entity* instantiate(std::shared_ptr<Prefab> prefab) {
        if (!prefab || !prefab->get_root_entity()) return nullptr;

        auto new_entity = prefab->get_root_entity()->clone();

        auto* prefab_comp = new_entity->get_component<PrefabComponent>();
        if (!prefab_comp) {
            prefab_comp = new_entity->add_component<PrefabComponent>();
        }
        prefab_comp->prefab = prefab;

        Entity* ptr = new_entity.get();
        entities_.push_back(std::move(new_entity));
        return ptr;
    }

    friend class cereal::access;

    template <class Archive>
    void serialize(Archive &ar) {
        ar(cereal::base_class<Asset>(this));
        ar(cereal::make_nvp("entities", entities_));
    }

    virtual void traverse_deps(std::function<void(std::shared_ptr<Asset>)> callback) const override {
        for (const auto& entity : entities_) {
            entity->traverse_deps(callback);
        }
    }

    virtual void on_load() override {
        for (auto& entity : entities_) {
            if (!entity) continue;
            // Restore parent_ pointers lost during deserialization
            entity->restore_hierarchy();
            init_entity_recursive(entity.get());
        }
    }

    virtual void load_asset_deps() override {
        for (auto& entity : entities_) {
            setup_owner_recursive(entity.get());
            entity->load_asset_deps();
        }
    }

    virtual void save_asset_deps() override {
        for (auto& entity : entities_) {
            entity->save_asset_deps();
        }
    }

    /**
     * @brief Get all components of a specific type from all entities in the scene
     * @tparam TComponent The component type to search for
     * @return Vector of pointers to found components
     */
    template<typename TComponent>
    std::vector<TComponent*> get_components() const {
        std::vector<TComponent*> components;
        visit_entities([&components](const Entity& entity) {
            if (auto* component = entity.get_component<TComponent>()) {
                components.push_back(component);
            }
        });
        return components;
    }

    // Visits each root and descendant that has all requested components. Use const T for read-only access.
    // Component values may be edited in the callback. Apply entity and component structure changes after the query.
    template<typename... TComponents, typename Callback>
    requires (sizeof...(TComponents) > 0)
    void query(Callback&& callback) {
        visit_entities([&callback](Entity& entity) {
            const auto components = std::tuple{entity.get_component<TComponents>()...};
            std::apply([&callback, &entity](auto*... matches) {
                if ((matches && ...)) {
                    callback(entity, *matches...);
                }
            }, components);
        });
    }

    /**
     * @brief Get the first camera component in the scene
     * @return Pointer to camera, or nullptr if none exists
     */
    CameraComponent* get_camera() const;

    /**
     * @brief Get the first directional light component in the scene
     * @return Pointer to directional light, or nullptr if none exists
     */
    DirectionalLightComponent* get_directional_light() const;

    /**
     * @brief Get all point light components in the scene
     * @return Vector of point light component pointers
     */
    std::vector<PointLightComponent*> get_point_lights() const {
        return get_components<PointLightComponent>();
    }

    /**
     * @brief Get all volume light components in the scene
     * @return Vector of volume light component pointers
     */
    std::vector<VolumeLightComponent*> get_volume_lights() const {
        return get_components<VolumeLightComponent>();
    }

    /**
     * @brief Tick all entities in the scene
     * @param delta_time Time since last frame in seconds
     */
    void tick(float delta_time) {
        for (auto& entity : entities_) {
            if (entity) {
                entity->tick(delta_time);
            }
        }
    }

private:
    std::string virtual_path_; ///< Runtime virtual path (not serialized)
    
    // Recursively call on_init for all components in entity and its children
    static void init_entity_recursive(Entity* entity) {
        if (!entity) return;
        for (auto& comp : entity->get_components()) {
            if (comp) {
                comp->on_init();
            }
        }
        for (auto& child : entity->get_children()) {
            init_entity_recursive(child.get());
        }
    }

    // Recursively set owner for all components in entity and its children
    static void setup_owner_recursive(Entity* entity) {
        if (!entity) return;
        for (auto& comp : entity->get_components()) {
            if (comp) {
                comp->set_owner(entity);
            }
        }
        for (auto& child : entity->get_children()) {
            setup_owner_recursive(child.get());
        }
    }

    template<typename Visitor>
    void visit_entities(Visitor&& visit) const {
        for (const auto& entity : entities_) {
            visit_entity_recursive(entity.get(), visit);
        }
    }

    template<typename Visitor>
    static void visit_entity_recursive(Entity* entity, Visitor& visit) {
        if (!entity) return;
        visit(*entity);
        for (const auto& child : entity->get_children()) {
            visit_entity_recursive(child.get(), visit);
        }
    }
};

CEREAL_REGISTER_TYPE(Scene);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Asset, Scene);


