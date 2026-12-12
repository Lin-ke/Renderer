#pragma once

#include "samples/bistro/wine_lighting.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/point_light_component.h"
#include "engine/function/framework/component/skybox_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/model_importer.h"
#include "engine/function/render/render_resource/skybox_material.h"

#include <filesystem>
#include <string_view>
#include <unordered_set>

namespace bistro {

struct SceneSource {
    std::string_view name;
    const char* file;
    Vec3 camera_position;
    Vec3 camera_rotation;
};

// FBX camera positions and viewing directions converted to meters and left-handed axes.
inline const SceneSource sources[] = {
    {"exterior", "BistroExterior.fbx", {14.612f, 4.293f, 41.809f}, {3.98f, -161.4f, 0.0f}},
    {"interior", "BistroInterior.fbx", {0.052f, 1.444f, 1.430f}, {2.14f, 83.4f, 0.0f}},
    {"interior_wine", "BistroInterior_Wine.fbx", {3.445f, 2.258f, 2.247f}, {2.14f, 83.4f, 0.0f}},
};

// Dining aisle, space between the tables and bar, and rear seating area.
inline const Vec3 room_reflection_probes[] = {{3.35f, 2.65f, 2.6f}, {7.45f, 2.65f, 2.85f}, {11.15f, 2.65f, -1.1f}};

inline std::string scene_path(const SceneSource& source) {
    return "/Game/bistro/" + std::string(source.name) + "/scene.asset";
}

inline constexpr const char* exterior_panorama_name = "san_giuseppe_bridge_4k.hdr";
inline constexpr float exterior_environment_intensity = 10.0f; // BistroExterior.pyscene
inline constexpr float exterior_display_exposure = -2.5f;

inline bool configure_exterior_daylight(SkyboxMaterial& sky, DirectionalLightComponent& sun,
    TransformComponent& sun_transform, const std::filesystem::path& panorama_path) {
    // Sun luminance centroid and cosine-weighted RGB integral of the supplied HDR's solar lobe.
    // Within 2 degrees, retain a background up to 16 in the environment map and shadow the excess separately.
    const PanoramaConversion conversion{PanoramaLayout::FalcorLeftHanded,
        {0.514422f, 0.479037f, 0.711262f}, 0.999390827f, 16.0f};
    constexpr float solar_irradiance_red = 5.3446f;
    const auto panorama = std::make_shared<Texture>(panorama_path.string());
    if (!panorama->texture_ || panorama->texture_->get_info().format != FORMAT_R32G32B32A32_SFLOAT) return false;
    sky.set_panorama_texture(panorama);
    if (!sky.bake_cubemap(conversion)) return false;
    sky.set_intensity(exterior_environment_intensity);

    sun_transform.transform.set_rotation({28.6225f, -144.1236f, 0.0f});
    sun.set_color({1.0f, 4.3677f / solar_irradiance_red, 2.6331f / solar_irradiance_red});
    sun.set_intensity(solar_irradiance_red * exterior_environment_intensity);
    sun.set_enable(true);
    sun.set_cast_shadow(true);
    return true;
}

inline bool refresh_exterior_daylight(Scene& scene, const std::filesystem::path& panorama_path) {
    SkyboxComponent* sky = nullptr;
    Entity* sun = nullptr;
    for (const auto& entity : scene.entities_) {
        if (!entity) continue;
        if (entity->get_name() == "Sky") {
            sky = entity->get_component<SkyboxComponent>();
        } else if (entity->get_name() == "Sun" && entity->get_component<DirectionalLightComponent>()) {
            sun = entity.get();
        }
    }
    auto* transform = sun ? sun->get_component<TransformComponent>() : nullptr;
    const auto material = sky ? sky->get_material() : nullptr;
    if (!material || !transform ||
        !configure_exterior_daylight(*material, *sun->get_component<DirectionalLightComponent>(), *transform, panorama_path))
        return false;
    sky->set_intensity(exterior_environment_intensity);
    scene.mark_dirty();
    return true;
}

inline bool configure_packed_occlusion(PBRMaterial& material) {
    // The supplied Specular textures leave R empty; Falcor uses their G and B channels.
    const auto packed = material.get_arm_texture();
    if (!packed || !packed->get_name().ends_with("_Specular.dds") || !material.packed_occlusion_enabled()) return false;
    material.set_packed_occlusion_enabled(false);
    return true;
}

inline bool configure_interior_culling(PBRMaterial& material) {
    // Thin panels and canvases in the FBX have inconsistent face winding when viewed from the room.
    const std::string_view name = material.get_name();
    if ((name != "MASTER_Interior_01_Wooden_stuco" && name != "Paris_Paintings") ||
        material.cull_mode() == CULL_MODE_NONE) return false;
    material.set_cull_mode(CULL_MODE_NONE);
    material.mark_dirty();
    return true;
}

inline bool configure_transmission(PBRMaterial& material) {
    // Indices, inverse-meter absorption, and medium priorities are from BistroInterior_Wine.pyscene.
    const std::string_view name = material.get_name();
    MaterialTransmission transmission;
    if (name == "TransparentGlass" || name == "TransparentGlass.DoubleSided") {
        transmission = {1.55f, 0.0f, Vec3::Zero(), 5};
    } else if (name == "TransparentGlassWine") {
        transmission = {1.55f, 0.0f, {102.68063f, 168.015f, 246.80438f}, 5};
    } else if (name == "Water") {
        transmission = {1.33f, 0.0f, Vec3::Zero(), 1};
    } else if (name == "Ice") {
        transmission = {1.31f, 0.1f, Vec3::Zero(), 4};
    } else if (name == "White_Wine") {
        transmission = {1.33f, 0.0f, {12.28758f, 16.51818f, 20.30273f}, 1};
    } else if (name == "Red_Wine") {
        transmission = {1.33f, 0.0f, {117.13133f, 251.91133f, 294.33867f}, 1};
    } else if (name == "Beer") {
        transmission = {1.33f, 0.0f, {11.78552f, 25.45862f, 58.37241f}, 1};
    }
    const auto previous = material.get_transmission();
    if (transmission.ior < 1.0f || (previous.ior == transmission.ior && previous.roughness == transmission.roughness &&
        (previous.absorption - transmission.absorption).squared_length() == 0.0f && previous.priority == transmission.priority &&
        previous.thin == transmission.thin)) return false;
    material.set_transmission(transmission);
    return true;
}

inline bool configure_exterior_glazing(PBRMaterial& material) {
    if (material.get_name() != "MASTER_Glass_Exterior") return false;
    // The shipped map is all zero. PBRT uses the dark BaseColor under a smooth dielectric coat
    // over a rough conductor (alpha = sqrt(0.5) in PBRT, or perceptual roughness 0.8409 here).
    const auto packed = material.get_arm_texture();
    const bool remove_packed = packed && packed->get_name() == "MASTER_Glass_Exterior_Specular.dds";
    constexpr float substrate_roughness = 0.8408964f;
    constexpr float coat_roughness = 0.10f;
    const bool remove_transmission = material.get_transmission().ior >= 1.0f;
    if (!remove_packed && !remove_transmission && material.get_roughness() == substrate_roughness &&
        material.get_metallic() == 1.0f && material.get_clearcoat_roughness() == coat_roughness) return false;

    if (remove_packed) material.set_arm_texture(nullptr);
    if (remove_transmission) material.set_transmission({});
    material.set_metallic(1.0f);
    material.set_roughness(substrate_roughness);
    material.set_clearcoat_roughness(coat_roughness);
    return true;
}

inline size_t refresh_materials(const Scene& scene) {
    std::unordered_set<PBRMaterial*> configured;
    size_t changed = 0;
    for (auto* renderer : scene.get_components<MeshRendererComponent>()) {
        const auto model = renderer->get_model();
        if (!model) continue;
        for (uint32_t i = 0; i < model->get_slot_count(); ++i) {
            auto material = renderer->get_material(i);
            if (!material) material = model->get_material(i);
            const auto pbr = std::dynamic_pointer_cast<PBRMaterial>(material);
            if (!pbr || !configured.insert(pbr.get()).second) continue;
            const bool packed_changed = configure_packed_occlusion(*pbr);
            const bool transmission_changed = configure_transmission(*pbr);
            const bool culling_changed = configure_interior_culling(*pbr);
            const bool glazing_changed = configure_exterior_glazing(*pbr);
            if (packed_changed || transmission_changed || culling_changed || glazing_changed) ++changed;
        }
    }
    return changed;
}

inline std::shared_ptr<Scene> import_scene(const SceneSource& source, const std::filesystem::path& source_dir,
    const std::string& virtual_path) {
    ModelProcessSetting settings;
    settings.load_materials = true;
    settings.smooth_normal = false;
    settings.tangent_space = true;
    settings.flip_uv = true;
    ModelImportOptions options;
    options.convert_to_left_handed = true;
    options.specular_map_is_arm = true;
    ModelImporter importer;
    auto scene = importer.import_scene((source_dir / source.file).string(), virtual_path, settings, options);
    if (!scene) return nullptr;

    const bool exterior = source.name == "exterior";
    const bool wine = source.name == "interior_wine";
    std::unordered_set<PBRMaterial*> configured;
    for (auto* renderer : scene->get_components<MeshRendererComponent>()) {
        const auto model = renderer->get_model();
        for (uint32_t i = 0; i < model->get_slot_count(); ++i) {
            const auto material = std::dynamic_pointer_cast<PBRMaterial>(model->get_material(i));
            if (!material || !configured.insert(material.get()).second) continue;
            configure_packed_occlusion(*material);
            configure_transmission(*material);
            configure_interior_culling(*material);
            configure_exterior_glazing(*material);
            const auto& name = material->get_name();
            const bool two_sided = name.ends_with(".DoubleSided");
            if (two_sided) material->set_cull_mode(CULL_MODE_NONE);
            if ((two_sided && !name.starts_with("TransparentGlass")) || name.ends_with("_MASKED") ||
                name == "Foliage_Paris_Flowers") {
                material->set_alpha_clip(0.5f);
                material->set_use_for_depth_pass(false);
            }
            if (wine) material->set_emission(material->get_emission() * 1000.0f);
            material->mark_dirty();
        }
    }

    auto* camera_entity = scene->create_entity("Camera");
    auto& camera_transform = camera_entity->add_component<TransformComponent>()->transform;
    camera_transform.set_position(source.camera_position);
    camera_transform.set_rotation(source.camera_rotation);
    auto* camera = camera_entity->add_component<CameraComponent>();
    camera->set_fov(60.0f);
    camera->set_near(0.05f);
    camera->set_far(exterior ? 500.0f : 100.0f);

    if (exterior) {
        auto* sun_entity = scene->create_entity("Sun");
        auto* sun_transform = sun_entity->add_component<TransformComponent>();
        auto* sun = sun_entity->add_component<DirectionalLightComponent>();

        const auto material = std::make_shared<SkyboxMaterial>();
        material->set_uid(UID::from_hash(virtual_path + "::skybox"));
        if (!configure_exterior_daylight(*material, *sun, *sun_transform, source_dir / exterior_panorama_name))
            return nullptr;
        auto* sky = scene->create_entity("Sky");
        sky->add_component<TransformComponent>();
        auto* component = sky->add_component<SkyboxComponent>();
        component->set_material(material);
        component->set_intensity(exterior_environment_intensity);
        component->set_skybox_scale(400.0f);
    } else if (wine) {
        refresh_wine_lighting(*scene);
    } else {
        for (const auto& position : interior_point_positions) {
            auto* lamp = scene->create_entity("Interior Lamp");
            lamp->add_component<TransformComponent>()->transform.set_position(position);
            auto* light = lamp->add_component<PointLightComponent>();
            light->set_color(interior_point_color);
            light->set_intensity(interior_point_intensity);
            light->set_cast_shadow(false);
        }
    }
    return scene;
}

} // namespace bistro
