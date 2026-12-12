#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cstdlib>

namespace {

bool create_diffuse_bounce_scene(const std::string& path) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>();

    auto* light = scene->create_entity("No direct light")->add_component<DirectionalLightComponent>();
    light->set_enable(true);
    light->set_intensity(0.0f);

    auto model = std::make_shared<Model>();
    auto floor = std::make_shared<PBRMaterial>();
    floor->set_diffuse({0.7f, 0.7f, 0.7f, 1});
    model->add_slot(Mesh::Create({{-3, -1, 1}, {3, -1, 1}, {3, -1, 4.5f}, {-3, -1, 4.5f}},
        std::vector<Vec3>(4, Vec3{0, 1, 0}), {}, {}, {0, 1, 2, 0, 2, 3}), floor);

    auto emitter = std::make_shared<PBRMaterial>();
    emitter->set_diffuse({0, 0, 0, 1});
    emitter->set_emission({1.5f, 0.0f, 0.0f, 1});
    model->add_slot(Mesh::Create({{-2, -1, 4.5f}, {0.9f, -1, 4.5f}, {0.9f, 1.3f, 4.5f}, {-2, 1.3f, 4.5f}},
        std::vector<Vec3>(4, Vec3{0, 0, -1}), {}, {}, {0, 1, 2, 0, 2, 3}), emitter);
    auto* room = scene->create_entity("Emissive wall and diffuse floor");
    room->add_component<TransformComponent>();
    room->add_component<MeshRendererComponent>()->set_model(model);
    EngineContext::asset()->save_asset(scene, path);
    return true;
}

} // namespace

TEST_CASE("Visible emissive surfaces cast diffuse bounce light on nearby geometry", "[render][pbr][diffuse_bounce]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    renderer->set_display_exposure(0.0f);
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/diffuse_bounce/scene.asset";
    config.create_scene_func = create_diffuse_bounce_scene;
    config.max_frames = 3;
    config.capture_frame = 3;
    config.screenshot_path = (output / "diffuse-bounce-disabled.png").string();
    std::vector<uint8_t> baseline;
    REQUIRE(test_utils::RenderTestApp::run(config, baseline));

    renderer->set_diffuse_bounce_strength(1.0f);
    config.create_scene_func = nullptr;
    config.screenshot_path = (output / "diffuse-bounce-enabled.png").string();
    std::vector<uint8_t> lit;
    REQUIRE(test_utils::RenderTestApp::run(config, lit));
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(lit.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(baseline.size() == lit.size());

    uint64_t red_gain = 0;
    size_t colored_pixels = 0;
    size_t compared_pixels = 0;
    for (uint32_t y = extent.height * 2 / 3; y < extent.height * 5 / 6; ++y) {
        for (uint32_t x = extent.width / 3; x < extent.width / 2; ++x) {
            const auto index = (size_t(y) * extent.width + x) * 4;
            red_gain += std::max<int>(0, lit[index] - baseline[index]);
            if (lit[index] > baseline[index] + 10 && std::abs(lit[index + 1] - baseline[index + 1]) < 5 &&
                std::abs(lit[index + 2] - baseline[index + 2]) < 5) ++colored_pixels;
            ++compared_pixels;
        }
    }
    CAPTURE(red_gain, colored_pixels, compared_pixels);
    CHECK(red_gain > compared_pixels * 15);
    CHECK(colored_pixels > compared_pixels / 2);
    const auto sky = (size_t(extent.height / 6) * extent.width + extent.width * 7 / 8) * 4;
    CHECK(std::equal(lit.begin() + sky, lit.begin() + sky + 4, baseline.begin() + sky));
    test_utils::TestContext::reset();
}
