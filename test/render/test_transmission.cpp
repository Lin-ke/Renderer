#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/main/engine_context.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_system/render_system.h"

#include <algorithm>
#include <cmath>

namespace {

MeshRef transmission_slab(float front, float back, float half_extent) {
    const float s = half_extent;
    return Mesh::Create({{-s, -s, front}, {s, -s, front}, {s, s, front}, {-s, s, front},
        {-s, -s, back}, {s, -s, back}, {s, s, back}, {-s, s, back}},
        {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}},
        {}, {}, {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6});
}

bool create_transmission_scene(const std::string& path) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>();

    auto model = std::make_shared<Model>();
    auto background = std::make_shared<PBRMaterial>();
    background->set_cull_mode(CULL_MODE_NONE);
    background->set_diffuse({0, 0, 0, 1});
    background->set_emission({0.5f, 0.5f, 0.5f, 1});
    const auto panel = Mesh::Create({{-4, -3, 4}, {4, -3, 4}, {4, 3, 4}, {-4, 3, 4}},
        std::vector<Vec3>(4, Vec3{0, 0, -1}), {}, {}, {0, 1, 2, 0, 2, 3});
    model->add_slot(panel, background);

    auto outside = std::make_shared<PBRMaterial>();
    outside->set_transmission({1.0f, 0.0f, {0, 2, 0}, 5});
    model->add_slot(transmission_slab(2.0f, 2.6f, 0.6f), outside);
    auto inside = std::make_shared<PBRMaterial>();
    inside->set_transmission({1.0f, 0.0f, {0, 0, 2}, 1});
    model->add_slot(transmission_slab(2.2f, 2.4f, 0.42f), inside);
    auto* meshes = scene->create_entity("Nested media and background");
    meshes->add_component<TransformComponent>();
    meshes->add_component<MeshRendererComponent>()->set_model(model);
    EngineContext::asset()->save_asset(scene, path);
    return true;
}

bool create_offscreen_reflection_scene(const std::string& path) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>();

    const auto add_panel = [&](const char* name, const MaterialRef& material, float z, float width, float height) {
        const auto mesh = Mesh::Create({{-width, -height, z}, {width, -height, z}, {width, height, z}, {-width, height, z}},
            std::vector<Vec3>(4, Vec3{0, 0, -1}), {}, {}, {0, 1, 2, 0, 2, 3});
        auto model = std::make_shared<Model>();
        model->add_slot(mesh, material);
        auto* entity = scene->create_entity(name);
        entity->add_component<TransformComponent>();
        entity->add_component<MeshRendererComponent>()->set_model(model);
    };

    auto glass = std::make_shared<PBRMaterial>();
    glass->set_transmission({1.5f, 0.0f, Vec3::Zero(), 1, true});
    add_panel("Glass", glass, 3.0f, 1.25f, 1.0f);
    auto dark = std::make_shared<PBRMaterial>();
    dark->set_diffuse({0, 0, 0, 1});
    dark->set_cull_mode(CULL_MODE_NONE);
    add_panel("Glass background", dark, 5.0f, 5.0f, 4.0f);
    add_panel("Wall behind camera", dark, -2.06f, 3.0f, 2.0f);
    auto emitter = std::make_shared<PBRMaterial>();
    emitter->set_diffuse({0, 0, 0, 1});
    emitter->set_cull_mode(CULL_MODE_NONE);
    emitter->set_emission({8.0f, 0.0f, 0.0f, 1.0f});
    add_panel("Offscreen emitter", emitter, -2.0f, 0.3f, 0.4f);
    EngineContext::asset()->save_asset(scene, path);
    return true;
}

} // namespace

TEST_CASE("Nested transmission attenuates the linear background by each medium's visible length", "[render][pbr][transmission]") {
    test_utils::TestContext::reset();
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/nested_transmission/scene.asset";
    config.screenshot_path = (utils::get_engine_path() / "build/test-results/nested-transmission.png").string();
    config.create_scene_func = create_transmission_scene;
    config.max_frames = 3;
    config.capture_frame = 3;
    std::vector<uint8_t> pixels;
    REQUIRE(test_utils::RenderTestApp::run(config, pixels));
    const auto extent = EngineContext::render_system()->get_swapchain()->get_extent();
    REQUIRE(pixels.size() == size_t(extent.width) * extent.height * 4);
    const size_t center = (size_t(extent.height / 2) * extent.width + extent.width / 2) * 4;
    const size_t unoccluded = center + size_t(extent.width / 4) * 4;
    // The outer volume contributes 0.4 m and the higher-priority inner volume contributes 0.2 m.
    const auto display = [](float radiance) {
        return 255.0f * (1.055f * std::pow(radiance - 0.04f, 1.0f / 2.4f) - 0.055f);
    };
    CHECK(std::abs(pixels[center] - display(0.5f)) < 3.0f);
    CHECK(std::abs(pixels[center + 1] - display(0.5f * std::exp(-0.8f))) < 3.0f);
    CHECK(std::abs(pixels[center + 2] - display(0.5f * std::exp(-0.4f))) < 3.0f);
    CHECK(pixels[unoccluded] == pixels[unoccluded + 1]);
    CHECK(pixels[unoccluded] == pixels[unoccluded + 2]);
    CHECK(pixels[unoccluded] == pixels[center]);
    test_utils::TestContext::reset();
}

TEST_CASE("Probe depth recovers a parallax-corrected reflection of an offscreen emitter", "[render][transmission][reflection_probe]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/reflection_probe/scene.asset";
    config.create_scene_func = create_offscreen_reflection_scene;
    config.max_frames = 3;
    config.capture_frame = 3;
    config.screenshot_path = (output / "reflection-probe-disabled.png").string();
    std::vector<uint8_t> baseline, reflected, edited;
    REQUIRE(test_utils::RenderTestApp::run(config, baseline));

    // An uncorrected lookup along -Z from this probe would miss the small emitter at X=0.
    const Vec3 probes[] = {{0.8f, 0.1f, 0.4f}};
    renderer->set_transmission_reflection_probes(probes);
    config.create_scene_func = nullptr;
    config.screenshot_path = (output / "reflection-probe-offscreen.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, reflected));

    const auto scene = EngineContext::asset()->load_asset<Scene>(config.scene_path);
    REQUIRE(scene);
    const auto found = std::ranges::find_if(scene->entities_, [](const auto& entity) {
        return entity->get_name() == "Offscreen emitter";
    });
    REQUIRE(found != scene->entities_.end());
    const auto model = (*found)->get_component<MeshRendererComponent>()->get_model();
    const auto material = std::dynamic_pointer_cast<PBRMaterial>(model->get_material(0));
    REQUIRE(material);
    material->set_emission({0.0f, 0.0f, 8.0f, 1.0f});
    config.screenshot_path = (output / "reflection-probe-edited.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, edited));

    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(baseline.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(reflected.size() == baseline.size());
    REQUIRE(edited.size() == baseline.size());
    const auto center = (size_t(extent.height / 2) * extent.width + extent.width / 2) * 4;
    const auto outside = (size_t(extent.height / 2) * extent.width + extent.width * 19 / 20) * 4;
    CHECK(reflected[center] > baseline[center] + 100);
    CHECK(reflected[center + 2] == baseline[center + 2]);
    CHECK(edited[center + 2] > reflected[center + 2] + 100);
    CHECK(edited[center] == baseline[center]);
    CHECK(std::equal(reflected.begin() + outside, reflected.begin() + outside + 4, baseline.begin() + outside));
    test_utils::TestContext::reset();
}
