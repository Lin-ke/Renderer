#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

TEST_CASE("Supersampling preserves partial coverage at a subpixel scene edge", "[render][supersampling]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    renderer->set_display_exposure(0.0f);
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/supersampling/scene.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.screenshot_path = (output / "supersampling-disabled.png").string();
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>()->set_fov(60.0f);

        auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(CULL_MODE_NONE);
        material->set_diffuse({0.0f, 0.0f, 0.0f, 1.0f});
        material->set_emission({1.0f, 0.0f, 0.0f, 1.0f});
        auto triangle = Mesh::Create({{-1.0f, -0.7f, 3.0f}, {1.0f, -0.7f, 3.0f}, {0.83f, 0.85f, 3.0f}},
            std::vector<Vec3>(3, -Vec3::UnitZ()), {}, {}, {0, 1, 2});
        auto model = std::make_shared<Model>();
        model->add_slot(triangle, material);
        auto* surface = scene->create_entity("Emissive triangle");
        surface->add_component<TransformComponent>();
        surface->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };
    std::vector<uint8_t> baseline;
    REQUIRE(test_utils::RenderTestApp::run(config, baseline));

    renderer->set_supersampling(true);
    config.create_scene_func = nullptr;
    config.screenshot_path = (output / "supersampling-enabled.png").string();
    std::vector<uint8_t> antialiased;
    REQUIRE(test_utils::RenderTestApp::run(config, antialiased));
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(baseline.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(antialiased.size() == baseline.size());

    const size_t interior = (size_t(extent.height * 3 / 5) * extent.width + extent.width / 2) * 4;
    const int red = baseline[interior];
    REQUIRE(red > 200);
    CHECK(antialiased[interior] == red);
    CHECK(antialiased.front() == baseline.front());
    const auto partial_coverage = [&](const std::vector<uint8_t>& image) {
        size_t count = 0;
        for (size_t i = 0; i < image.size(); i += 4) {
            if (image[i] > 5 && image[i] < red - 5) ++count;
        }
        return count;
    };
    CHECK(partial_coverage(antialiased) > partial_coverage(baseline) + 100);
    test_utils::TestContext::reset();
}
