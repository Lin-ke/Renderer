#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/test_utils.h"
#include "engine/main/engine_context.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/framework/world.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/framework/component/skybox_component.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/skybox_material.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/core/log/Log.h"

/**
 * @file test/render/test_pbr.cpp
 * @brief PBR rendering tests using deferred pipeline.
 */

DEFINE_LOG_TAG(LogPBRTest, "PBR");

static const std::string PBR_SCENE_PATH = "/Game/pbr_scene.asset";
static const std::string MODEL_PATH = "/Engine/models/material_ball/material_ball.fbx";

static bool create_pbr_scene(const std::string& scene_path) {
    auto scene = std::make_shared<Scene>();
    
    // Camera
    auto* cam_ent = scene->create_entity();
    auto* cam_trans = cam_ent->add_component<TransformComponent>();
    cam_trans->transform.set_position({0.0f, 1.0f, -12.0f});
    cam_trans->transform.set_rotation({5.0f, 0.0f, 0.0f});
    
    auto* cam = cam_ent->add_component<CameraComponent>();
    cam->set_fov(60.0f);
    
    // Light
    auto* light_ent = scene->create_entity();
    auto* light_trans = light_ent->add_component<TransformComponent>();
    light_trans->transform.set_position({5.0f, 10.0f, 5.0f});
    light_trans->transform.set_rotation({45.0f, -45.0f, 0.0f});
    
    auto* light = light_ent->add_component<DirectionalLightComponent>();
    light->set_color({1.0f, 0.98f, 0.95f});
    light->set_intensity(2.0f);
    light->set_enable(true);
    
    // Model
    ModelProcessSetting setting;
    setting.smooth_normal = true;
    setting.load_materials = true;
    
    auto model = test_utils::import_test_model(MODEL_PATH, scene_path + ".model", setting);
    if (!model || model->get_submesh_count() == 0) {
        ERR(LogPBRTest, "Failed to load model");
        return false;
    }
    
    auto* model_ent = scene->create_entity();
    auto* model_trans = model_ent->add_component<TransformComponent>();
    model_trans->transform.set_position({0.0f, 0.0f, 0.0f});
    auto bounds = model->get_bounding_box();
    const float diagonal = (bounds.max - bounds.min).length();
    const float scale = 8.0f / std::max(diagonal, 0.001f);
    model_trans->transform.set_scale({scale,scale,scale});
    model_trans->transform.set_position(-(bounds.min + bounds.max) * (0.5f * scale));
    
    auto* mesh = model_ent->add_component<MeshRendererComponent>();
    mesh->set_model(model);
    
    INFO(LogPBRTest, "Scene created with {} submeshes", model->get_submesh_count());
    
    EngineContext::asset()->save_asset(scene, scene_path);
    return true;
}

TEST_CASE("PBR deferred rendering", "[pbr]") {
    test_utils::TestContext::reset();
    
    REQUIRE(EngineContext::rhi() != nullptr);
    REQUIRE(EngineContext::render_system() != nullptr);
    
    test_utils::RenderTestApp::Config config;
    config.scene_path = PBR_SCENE_PATH;
    config.max_frames = 60;
    config.capture_frame = 30;
    config.create_scene_func = create_pbr_scene;
    
    std::vector<uint8_t> screenshot;
    REQUIRE(test_utils::RenderTestApp::run(config, screenshot));
    const float brightness = test_utils::calculate_average_brightness(screenshot);
    CHECK(brightness > 1.0f);
    CHECK(brightness < 255.0f);

    test_utils::TestContext::reset();
}

TEST_CASE("Deferred lighting preserves colored HDR emission on black surfaces", "[render][pbr]") {
    test_utils::TestContext::reset();
    test_utils::RenderTestApp::Config config;
    RasterizerCullMode cull_mode = CULL_MODE_NONE;
    SECTION("Two-sided materials use the conventional GBuffer") {
        config.scene_path = "/Game/pbr_emission_two_sided.asset";
    }
    SECTION("Backface-culled materials support the cluster GBuffer") {
        cull_mode = CULL_MODE_BACK;
        config.scene_path = "/Game/pbr_emission_backface_culled.asset";
    }
    config.max_frames = 2;
    config.capture_frame = 2;
    config.create_scene_func = [cull_mode](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>();

        const auto mesh = Mesh::Create({{-0.8f, -0.8f, 2.0f}, {0.8f, -0.8f, 2.0f},
            {0.8f, 0.8f, 2.0f}, {-0.8f, 0.8f, 2.0f}}, {}, {}, {}, {0, 1, 2, 0, 2, 3});
        const auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(cull_mode);
        material->set_diffuse({0.0f, 0.0f, 0.0f, 1.0f});
        material->set_emission({0.0f, 1.5f, 4.0f, 1.0f});
        auto model = std::make_shared<Model>();
        model->add_slot(mesh, material);
        auto* panel = scene->create_entity("Emissive panel");
        panel->add_component<TransformComponent>();
        panel->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };
    std::vector<uint8_t> pixels;
    REQUIRE(test_utils::RenderTestApp::run(config, pixels));
    size_t matching = 0;
    for (size_t i = 0; i < pixels.size(); i += 4) {
        // Reinhard and display gamma map (0, 1.5, 4) to approximately (0, 202, 230).
        if (pixels[i] <= 2 && pixels[i + 1] >= 200 && pixels[i + 1] <= 204 &&
            pixels[i + 2] >= 228 && pixels[i + 2] <= 232) ++matching;
    }
    CHECK(matching > pixels.size() / 64);
    test_utils::TestContext::reset();
}

TEST_CASE("Directional shadow maps darken the receiver without changing unrelated pixels", "[render][pbr]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/pbr_directional_shadow.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/pbr-directional-unshadowed.png").string();
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>();

        auto* sun = scene->create_entity("Sun");
        sun->add_component<TransformComponent>()->transform.set_rotation({0, 25, 0});
        auto* light = sun->add_component<DirectionalLightComponent>();
        light->set_intensity(3.0f);
        light->set_cast_shadow(true);
        light->set_enable(true);

        const auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(CULL_MODE_NONE);
        const std::vector<Vec3> normals(4, Vec3{0, 0, 1});
        const auto receiver = Mesh::Create({{-2, -1.5f, 5}, {2, -1.5f, 5}, {2, 1.5f, 5}, {-2, 1.5f, 5}},
            normals, {}, {}, {0, 2, 1, 0, 3, 2});
        const auto blocker = Mesh::Create({{-1, -0.35f, 3}, {-0.3f, -0.35f, 3}, {-0.3f, 0.35f, 3}, {-1, 0.35f, 3}},
            normals, {}, {}, {0, 2, 1, 0, 3, 2});
        auto model = std::make_shared<Model>();
        model->add_slot(receiver, material);
        model->add_slot(blocker, material);
        auto* cards = scene->create_entity("Receiver and blocker");
        cards->add_component<TransformComponent>();
        cards->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };
    std::vector<uint8_t> unshadowed, shadowed;
    REQUIRE(test_utils::RenderTestApp::run(config, unshadowed));
    config.create_scene_func = {};
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/pbr-directional-shadowed.png").string();
    renderer->set_directional_shadows(true);
    REQUIRE(test_utils::RenderTestApp::run(config, shadowed));
    REQUIRE(shadowed.size() == unshadowed.size());
    size_t darkened = 0;
    size_t unchanged = 0;
    for (size_t i = 0; i < shadowed.size(); i += 4) {
        if (int(unshadowed[i]) - int(shadowed[i]) > 50) ++darkened;
        if (unshadowed[i] > 100 && unshadowed[i] == shadowed[i]) ++unchanged;
    }
    CHECK(darkened > shadowed.size() / 3200);
    CHECK(unchanged > darkened * 4);
    test_utils::TestContext::reset();
}

TEST_CASE("Distant normal filtering lowers narrow shading bands while preserving nearby trim", "[render][pbr][distant_normal_filter]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    renderer->set_distant_normal_filter(0.0f);
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/pbr_distant_normal_filter.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>()->set_fov(60.0f);
        auto* sun = scene->create_entity("Sun");
        sun->add_component<TransformComponent>();
        sun->add_component<DirectionalLightComponent>()->set_intensity(3.0f);

        auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(CULL_MODE_NONE);
        material->set_diffuse({0.6f, 0.6f, 0.6f, 1.0f});
        auto model = std::make_shared<Model>();
        const auto add_quad = [&](float left, float right, float bottom, float top, float z, Vec3 normal) {
            model->add_slot(Mesh::Create({{left, bottom, z}, {right, bottom, z}, {right, top, z}, {left, top, z}},
                std::vector<Vec3>(4, normal), {}, {}, {0, 2, 1, 0, 3, 2}), material);
        };
        add_quad(-9, 1, -7, 7, 48.0f, Vec3::UnitZ());
        add_quad(4, 6, -2, 2, 16.0f, Vec3::UnitZ());
        for (int i = -4; i <= 4; ++i) {
            const float y = i * 0.6f;
            add_quad(-7, 0, y, y + 0.09f, 47.9f, Vec3::UnitY());
            add_quad(4, 6, y / 3.0f, y / 3.0f + 0.03f, 15.97f, Vec3::UnitY());
        }
        auto* facade = scene->create_entity("Walls and trim");
        facade->add_component<TransformComponent>();
        facade->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };

    std::vector<uint8_t> original, filtered;
    REQUIRE(test_utils::RenderTestApp::run(config, original));
    config.create_scene_func = {};
    renderer->set_distant_normal_filter(1.0f);
    const bool captured = test_utils::RenderTestApp::run(config, filtered);
    renderer->set_distant_normal_filter(0.0f);
    REQUIRE(captured);
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(original.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(filtered.size() == original.size());

    uint64_t original_bands = 0, filtered_bands = 0, nearby_difference = 0;
    for (uint32_t y = extent.height * 46 / 100; y < extent.height * 54 / 100; ++y) {
        for (uint32_t x = extent.width * 44 / 100; x < extent.width * 49 / 100; ++x) {
            const size_t pixel = (size_t(y) * extent.width + x) * 4;
            const size_t below = pixel + size_t(extent.width) * 4;
            original_bands += std::abs(int(original[pixel]) - original[below]);
            filtered_bands += std::abs(int(filtered[pixel]) - filtered[below]);
        }
        for (uint32_t x = extent.width * 63 / 100; x < extent.width * 67 / 100; ++x) {
            const size_t pixel = (size_t(y) * extent.width + x) * 4;
            nearby_difference += std::abs(int(original[pixel]) - filtered[pixel]);
        }
    }
    CAPTURE(original_bands, filtered_bands, nearby_difference);
    CHECK(original_bands > 1000);
    CHECK(filtered_bands < original_bands * 4 / 5);
    CHECK(nearby_difference == 0);
    test_utils::TestContext::reset();
}

TEST_CASE("A dielectric coat adds a narrow highlight over a dark rough substrate", "[render][pbr][clearcoat]") {
    test_utils::TestContext::reset();
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/pbr_clearcoat.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/pbr-clearcoat.png").string();
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>()->set_fov(60.0f);
        auto* sun = scene->create_entity("Light");
        sun->add_component<TransformComponent>();
        sun->add_component<DirectionalLightComponent>()->set_intensity(1.0f);

        const auto substrate = [](float clearcoat) {
            auto material = std::make_shared<PBRMaterial>();
            material->set_diffuse({0.025f, 0.025f, 0.025f, 1.0f});
            material->set_metallic(1.0f);
            material->set_roughness(0.85f);
            material->set_clearcoat_roughness(clearcoat);
            material->set_cull_mode(CULL_MODE_NONE);
            return material;
        };
        const auto panel = [](float left, float right) {
            return Mesh::Create({{left, -1, 4}, {right, -1, 4}, {right, 1, 4}, {left, 1, 4}},
                std::vector<Vec3>(4, Vec3::UnitZ()), {}, {}, {0, 2, 1, 0, 3, 2});
        };
        auto model = std::make_shared<Model>();
        model->add_slot(panel(-2.5f, 0.0f), substrate(0.0f));
        model->add_slot(panel(0.0f, 2.5f), substrate(0.3f));
        auto* facade = scene->create_entity("Bare and coated metal");
        facade->add_component<TransformComponent>();
        facade->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };
    std::vector<uint8_t> pixels;
    REQUIRE(test_utils::RenderTestApp::run(config, pixels));
    const auto extent = EngineContext::render_system()->get_swapchain()->get_extent();
    REQUIRE(pixels.size() == size_t(extent.width) * extent.height * 4);
    const auto luminance = [&](float x, float y) {
        int sum = 0;
        for (uint32_t row = uint32_t(y * extent.height) - 5; row < uint32_t(y * extent.height) + 5; ++row) {
            for (uint32_t col = uint32_t(x * extent.width) - 5; col < uint32_t(x * extent.width) + 5; ++col) {
                sum += pixels[(size_t(row) * extent.width + col) * 4];
            }
        }
        return float(sum) / 100.0f;
    };
    const float bare_center = luminance(0.48f, 0.5f);
    const float coated_center = luminance(0.52f, 0.5f);
    const float bare_edge = luminance(0.26f, 0.5f);
    const float coated_edge = luminance(0.74f, 0.5f);
    CAPTURE(bare_center, coated_center, bare_edge, coated_edge);
    CHECK(bare_center > 5.0f);
    CHECK(coated_center > bare_center + 45.0f);
    CHECK(coated_center - bare_center > (coated_edge - bare_edge) * 3.0f);
    test_utils::TestContext::reset();
}

TEST_CASE("Filtered HDR sky illuminates metallic geometry through the deferred pass", "[render][pbr][skybox]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/pbr_environment.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/pbr-no-environment.png").string();
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>();
        auto* sun = scene->create_entity("Zero intensity directional light");
        sun->add_component<TransformComponent>();
        auto* light = sun->add_component<DirectionalLightComponent>();
        light->set_intensity(0.0f);
        light->set_enable(true);

        const auto panorama_path = test_utils::TestContext::project_dir() / "assets" / "blue_environment.hdr";
        std::array<float, 4 * 2 * 3> panorama{};
        for (size_t i = 0; i < panorama.size(); i += 3) {
            panorama[i] = 0.0625f;
            panorama[i + 1] = 0.25f;
            panorama[i + 2] = 1.0f;
        }
        if (!stbi_write_hdr(panorama_path.string().c_str(), 4, 2, 3, panorama.data())) return false;
        const auto panorama_texture = std::make_shared<Texture>("/Game/blue_environment.hdr");
        if (!panorama_texture->texture_) return false;
        const auto environment = std::make_shared<SkyboxMaterial>();
        environment->set_panorama_texture(panorama_texture);
        auto* sky = scene->create_entity("Sky");
        sky->add_component<TransformComponent>();
        sky->add_component<SkyboxComponent>()->set_material(environment);

        const std::vector<Vec3> normals(4, Vec3{0, 0, 1});
        const auto mesh = Mesh::Create({{-0.8f, -0.8f, 2}, {0.8f, -0.8f, 2}, {0.8f, 0.8f, 2}, {-0.8f, 0.8f, 2}},
            normals, {}, {{0, 1}, {1, 1}, {1, 0}, {0, 0}}, {0, 2, 1, 0, 3, 2});
        const auto metal = std::make_shared<PBRMaterial>();
        const auto packed_path = test_utils::TestContext::project_dir() / "assets" / "metal_roughness.png";
        const std::array<uint8_t, 4> packed{0, 64, 255, 255};
        if (!stbi_write_png(packed_path.string().c_str(), 1, 1, 4, packed.data(), 4)) return false;
        const auto packed_texture = std::make_shared<Texture>("/Game/metal_roughness.png", FORMAT_R8G8B8A8_UNORM);
        if (!packed_texture->texture_) return false;
        metal->set_cull_mode(CULL_MODE_NONE);
        metal->set_arm_texture(packed_texture);
        metal->set_packed_occlusion_enabled(false);
        metal->set_metallic(1.0f);
        metal->set_roughness(1.0f);
        auto model = std::make_shared<Model>();
        model->add_slot(mesh, metal);
        auto* panel = scene->create_entity("Metal panel");
        panel->add_component<TransformComponent>();
        panel->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };
    std::vector<uint8_t> unlit, lit;
    REQUIRE(test_utils::RenderTestApp::run(config, unlit));
    renderer->set_environment_lighting(true);
    config.create_scene_func = {};
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/pbr-environment.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, lit));
    REQUIRE(lit.size() == unlit.size());
    size_t reflected = 0;
    for (size_t i = 0; i < lit.size(); i += 4) {
        if (unlit[i + 2] <= 2 && lit[i + 2] > 150 &&
            int(lit[i + 2]) - lit[i + 1] > 30 && int(lit[i + 1]) - lit[i] > 20) ++reflected;
    }
    CHECK(reflected > lit.size() / 64);
    test_utils::TestContext::reset();
}
