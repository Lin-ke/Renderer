#pragma once

#include "engine/function/framework/component/area_light_component.h"
#include "engine/function/framework/component/point_light_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <unordered_set>

namespace bistro {

inline const Vec3 interior_point_positions[] = {
    {4.991f, 3.031f, 0.489f}, {7.989f, 3.074f, -1.015f},
    {4.263f, 3.095f, 4.920f}, {6.107f, 2.939f, 8.468f},
};
inline const Vec3 interior_point_color{1.0f, 0.81f, 0.55f};
inline constexpr float interior_point_intensity = 32.0f;

struct WineEmitter {
    const char* name;
    Vec3 position;
    Vec3 radiance;
    float radius;
    Vec3 disk_axis{};
};

// Fits to the Wine FBX's emission-weighted surface centroid, extent and integrated flux.
// The corresponding emissive textures are integrated in linear RGB and use the Falcor 1000x multiplier.
inline const WineEmitter wine_emitters[] = {
    {"Wine Ceiling Lamp 1", {9.000f, 4.301f, 12.386f}, Vec3{218.5f}, 0.2321f, {0, -1, 0}},
    {"Wine Ceiling Lamp 2", {6.275f, 4.513f, 7.188f}, Vec3{218.5f}, 0.2321f, {0, -1, 0}},
    {"Wine Ceiling Lamp 3", {7.373f, 4.513f, 0.716f}, Vec3{218.5f}, 0.2321f, {0, -1, 0}},
    {"Wine Ceiling Lamp 4", {11.731f, 4.513f, -1.483f}, Vec3{218.5f}, 0.2321f, {0, -1, 0}},
    {"Wine Fan Lamp 1", {5.033f, 5.151f, 1.416f}, {322.5f, 229.1f, 95.8f}, 0.1486f, {-0.0007f, -0.9999f, 0.011f}},
    {"Wine Fan Lamp 2", {9.414f, 5.151f, -1.309f}, {322.5f, 229.1f, 95.8f}, 0.1486f, {-0.0007f, -0.9999f, 0.011f}},
    {"Wine Wall Lamp 1", {2.869f, 3.749f, 11.828f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Lamp 2", {0.799f, 3.749f, 8.030f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Lamp 3", {-1.316f, 3.749f, 4.129f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Lamp 4", {0.667f, 3.749f, -0.827f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Lamp 5", {4.972f, 3.749f, -2.861f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Lamp 6", {9.086f, 3.749f, -4.478f}, Vec3{403.9f}, 0.1639f},
    {"Wine Wall Bulb", {11.360f, 3.579f, 6.745f}, {990.8f, 768.3f, 577.6f}, 0.0456f},
    {"Wine Bar Lantern 1", {9.901f, 3.678f, 6.099f}, Vec3{175.1f}, 0.1426f},
    {"Wine Bar Lantern 2", {15.505f, 3.678f, 1.384f}, Vec3{175.1f}, 0.1426f},
    {"Wine Bar Lantern 3", {13.151f, 3.678f, 2.679f}, Vec3{175.1f}, 0.1426f},
    {"Wine Bar Lantern 4", {10.798f, 3.678f, 3.973f}, Vec3{175.1f}, 0.1426f},
};

inline size_t refresh_wine_lighting(Scene& scene) {
    size_t changes = 0;
    for (auto* light : scene.get_point_lights()) {
        const auto* owner = light->get_owner();
        if (!light->enable() || owner->get_name() != "Interior Lamp" || owner->get_parent() ||
            light->cast_shadow() || light->get_intensity() != interior_point_intensity ||
            (light->get_color() - interior_point_color).squared_length() > 1e-8f) continue;
        const auto* transform = owner->get_component<TransformComponent>();
        if (!transform) continue;
        const auto position = transform->get_world_position();
        if (std::ranges::any_of(interior_point_positions, [&](Vec3 original) {
            return (position - original).squared_length() < 1e-6f;
        })) {
            light->set_enable(false);
            ++changes;
        }
    }

    std::unordered_set<std::string_view> existing;
    for (const auto* light : scene.get_components<AreaLightComponent>()) existing.insert(light->get_owner()->get_name());
    for (const auto& emitter : wine_emitters) {
        if (existing.contains(emitter.name)) continue;
        auto* entity = scene.create_entity(emitter.name);
        auto& transform = entity->add_component<TransformComponent>()->transform;
        transform.set_position(emitter.position);
        const bool disk = emitter.disk_axis.squared_length() > 0.0f;
        if (disk) {
            const auto direction = emitter.disk_axis;
            transform.set_rotation({DirectX::XMConvertToDegrees(-std::atan2(direction.y, std::hypot(direction.x, direction.z))),
                DirectX::XMConvertToDegrees(std::atan2(direction.x, direction.z)), 0.0f});
        }
        auto* light = entity->add_component<AreaLightComponent>();
        light->set_disk(disk);
        light->set_radiance(emitter.radiance);
        light->set_radius(emitter.radius);
        ++changes;
    }
    if (changes) scene.mark_dirty();
    return changes;
}

} // namespace bistro
