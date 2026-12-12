#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "samples/bistro/scene.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <unordered_set>

TEST_CASE("Bistro exterior renders after importing and reloading native assets", "[.][bistro]") {
    const auto engine_path = utils::get_engine_path();
    const auto* source_override = std::getenv("BISTRO_DIR");
    const auto source_dir = source_override ? std::filesystem::path(source_override) :
        engine_path / "game/assets/bistro/source";
    const auto& source = bistro::sources[0];
    if (!std::filesystem::is_regular_file(source_dir / source.file)) {
        SKIP("Set BISTRO_DIR to the extracted Bistro v5.2 directory");
    }
    test_utils::TestContext::reset();

    const std::string virtual_path = "/Game/bistro_import_test/scene.asset";
    auto scene = bistro::import_scene(source, source_dir, virtual_path);
    REQUIRE(scene);
    auto* assets = EngineContext::asset();
    assets->save_asset(scene, virtual_path);

    std::unordered_set<UID> visited;
    std::function<void(AssetRef)> unload = [&](AssetRef asset) {
        if (!asset || !visited.insert(asset->get_uid()).second) return;
        asset->traverse_deps(unload);
        assets->unload_asset(asset->get_uid());
    };
    unload(scene);
    scene.reset();

    test_utils::RenderTestApp::Config config;
    config.scene_path = virtual_path;
    config.max_frames = 3;
    config.capture_frame = 3;
    config.screenshot_path = (engine_path / "build/test-results/bistro-import-test.png").string();
    auto* renderer = EngineContext::render_system();
    renderer->set_directional_shadows(true);
    renderer->set_environment_lighting(true);
    renderer->set_display_exposure(bistro::exterior_display_exposure);
    renderer->set_transmission_reflection_probes({});
    std::vector<uint8_t> pixels;
    REQUIRE(test_utils::RenderTestApp::run(config, pixels));
    REQUIRE_FALSE(pixels.empty());
    const auto loaded = assets->load_asset<Scene>(virtual_path);
    REQUIRE(loaded);
    size_t mesh_instances = 0;
    size_t textured_slots = 0;
    size_t exterior_glazing_slots = 0;
    size_t coated_glazing_slots = 0;
    for (const auto* instance : loaded->get_components<MeshRendererComponent>()) {
        const auto model = instance->get_model();
        if (!model) continue;
        mesh_instances += model->get_slot_count();
        for (uint32_t i = 0; i < model->get_slot_count(); ++i) {
            const auto material = std::dynamic_pointer_cast<PBRMaterial>(model->get_material(i));
            if (material && material->get_diffuse_texture() && material->get_normal_texture() &&
                material->get_arm_texture()) ++textured_slots;
            if (material && material->get_name() == "MASTER_Glass_Exterior") {
                ++exterior_glazing_slots;
                if (material->get_clearcoat_roughness() > 0.0f && material->get_transmission().ior < 1.0f &&
                    material->get_diffuse_texture() && material->get_normal_texture()) ++coated_glazing_slots;
            }
        }
    }
    CHECK(mesh_instances > 1000);
    CHECK(textured_slots > mesh_instances / 2);
    CHECK(exterior_glazing_slots > 0);
    CHECK(coated_glazing_slots == exterior_glazing_slots);
    const auto brightness = test_utils::calculate_average_brightness(pixels);
    CHECK(brightness > 15.0f);
    CHECK(brightness < 235.0f);
    size_t colored = 0;
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const auto [low, high] = std::minmax({pixels[i], pixels[i + 1], pixels[i + 2]});
        if (high - low > 20) ++colored;
    }
    CHECK(colored > pixels.size() / 40);
    test_utils::TestContext::reset();
}

TEST_CASE("Bistro wine room renders its wall panels and canvases from the dining room", "[.][bistro]") {
    const auto engine_path = utils::get_engine_path();
    const auto* source_override = std::getenv("BISTRO_DIR");
    const auto source_dir = source_override ? std::filesystem::path(source_override) :
        engine_path / "game/assets/bistro/source";
    const auto& source = bistro::sources[2];
    if (!std::filesystem::is_regular_file(source_dir / source.file)) {
        SKIP("Set BISTRO_DIR to the extracted Bistro v5.2 directory");
    }
    test_utils::TestContext::reset();

    const std::string virtual_path = "/Game/bistro_wine_test/scene.asset";
    const auto scene = bistro::import_scene(source, source_dir, virtual_path);
    REQUIRE(scene);
    auto* camera = scene->get_camera();
    REQUIRE(camera);
    auto& transform = camera->get_owner()->get_component<TransformComponent>()->transform;
    transform.set_position({-1.02765f, 3.07284f, 1.70362f});
    transform.set_rotation({5.05879f, 89.06206f, 0.0f});
    camera->set_fov(38.42746f);
    camera->set_external_control(true);
    EngineContext::asset()->save_asset(scene, virtual_path);

    test_utils::RenderTestApp::Config config;
    config.scene_path = virtual_path;
    config.max_frames = 3;
    config.capture_frame = 3;
    config.screenshot_path = (engine_path / "build/test-results/bistro-wine-wall-surfaces.png").string();
    auto* renderer = EngineContext::render_system();
    renderer->set_display_exposure(0.0f);
    renderer->set_area_shadows(true);
    renderer->set_transmission_reflection_probes(bistro::room_reflection_probes);
    std::vector<uint8_t> pixels;
    REQUIRE(test_utils::RenderTestApp::run(config, pixels));
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(pixels.size() == static_cast<size_t>(extent.width) * extent.height * 4);

    size_t paneled_pixels = 0;
    size_t canvas_pixels = 0;
    size_t checked_pixels = 0;
    for (uint32_t y = 0; y < 20; ++y) {
        for (uint32_t x = 0; x < 28; ++x) {
            const auto panel = (size_t((y + 412) * extent.height / 720) * extent.width +
                (x + 93) * extent.width / 1280) * 4;
            const auto canvas = (size_t((y + 206) * extent.height / 720) * extent.width +
                (x + 123) * extent.width / 1280) * 4;
            if (pixels[panel] > 12) ++paneled_pixels;
            if (pixels[canvas + 1] > pixels[canvas] * 0.52f) ++canvas_pixels;
            ++checked_pixels;
        }
    }
    CAPTURE(paneled_pixels, canvas_pixels, checked_pixels);
    CHECK(paneled_pixels > checked_pixels * 3 / 4);
    CHECK(canvas_pixels > checked_pixels / 5);
    test_utils::TestContext::reset();
}
