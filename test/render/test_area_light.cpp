#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/area_light_component.h"
#include "engine/function/framework/component/camera_component.h"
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

MeshRef make_panel(float x_min, float x_max, float y_min, float y_max, float z) {
    return Mesh::Create({{x_min, y_min, z}, {x_max, y_min, z}, {x_max, y_max, z}, {x_min, y_max, z}},
        std::vector<Vec3>(4, Vec3{0, 0, -1}), {}, {}, {0, 1, 2, 0, 2, 3});
}

bool create_area_light_scene(const std::string& path, bool contact_shadow, bool reverse_disk) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>();

    // The offset source projects the panel's shadow onto the visible wall to its right.
    auto* emitter = scene->create_entity("Off-center disk");
    auto& transform = emitter->add_component<TransformComponent>()->transform;
    transform.set_position({-1.9f, 0.1f, 3.2f});
    if (reverse_disk) transform.set_rotation({0, 180, 0});
    auto* light = emitter->add_component<AreaLightComponent>();
    light->set_disk(true);
    light->set_radius(0.35f);
    light->set_radiance({60.0f, 12.0f, 1.2f});
    light->set_cast_contact_shadow(contact_shadow);

    auto model = std::make_shared<Model>();
    auto wall = std::make_shared<PBRMaterial>();
    wall->set_diffuse({0.65f, 0.65f, 0.65f, 1});
    model->add_slot(make_panel(-4, 4, -3, 3, 5.0f), wall);
    auto blocker = std::make_shared<PBRMaterial>();
    blocker->set_diffuse({0.01f, 0.01f, 0.01f, 1});
    model->add_slot(make_panel(-0.35f, 0.10f, -0.5f, 0.5f, 4.65f), blocker);
    auto* geometry = scene->create_entity("Wall and narrow blocker");
    geometry->add_component<TransformComponent>();
    geometry->add_component<MeshRendererComponent>()->set_model(model);

    auto* assets = EngineContext::asset();
    assets->save_asset(scene, path);
    assets->unload_asset(scene->get_uid());
    return true;
}

bool create_offscreen_shadow_scene(const std::string& path) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>()->set_fov(48.0f);

    auto* emitter = scene->create_entity("Disk");
    emitter->add_component<TransformComponent>()->transform.set_position({-4, 0, 1});
    auto* light = emitter->add_component<AreaLightComponent>();
    light->set_disk(true);
    light->set_radius(0.30f);
    light->set_radiance(Vec3{280.0f});
    light->set_cast_contact_shadow(true);

    auto material = std::make_shared<PBRMaterial>();
    material->set_diffuse({0.65f, 0.65f, 0.65f, 1});
    const auto add_panel = [&](const char* name, MeshRef panel) {
        auto model = std::make_shared<Model>();
        model->add_slot(panel, material);
        auto* entity = scene->create_entity(name);
        entity->add_component<TransformComponent>();
        entity->add_component<MeshRendererComponent>()->set_model(model);
    };
    add_panel("Facing wall", make_panel(-4, 4, -3, 3, 5));
    // This lies outside the left edge of the camera frustum and well beyond the contact ray's reach.
    add_panel("Offscreen blocker", make_panel(-3.6f, -2.4f, -0.45f, 0.45f, 2));
    EngineContext::asset()->save_asset(scene, path);
    return true;
}

} // namespace

TEST_CASE("A serialized disk light illuminates the facing wall and respects visible blockers", "[render][pbr][area_light]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    renderer->set_display_exposure(0.0f);
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.max_frames = 3;
    config.capture_frame = 3;

    const auto capture = [&](const std::string& name, bool contact, bool reverse, std::vector<uint8_t>& image) {
        config.scene_path = "/Game/area-light/" + name + ".asset";
        config.screenshot_path = (output / ("area-light-" + name + ".png")).string();
        config.create_scene_func = [contact, reverse](const std::string& path) {
            return create_area_light_scene(path, contact, reverse);
        };
        return test_utils::RenderTestApp::run(config, image);
    };
    std::vector<uint8_t> front, shadowed, back;
    REQUIRE(capture("front", false, false, front));
    REQUIRE(capture("shadowed", true, false, shadowed));
    REQUIRE(capture("back", false, true, back));
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(front.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(shadowed.size() == front.size());
    REQUIRE(back.size() == front.size());

    const auto lit_sample = (size_t(extent.height / 2) * extent.width + extent.width * 3 / 5) * 4;
    CHECK(front[lit_sample] > back[lit_sample] + 45);
    CHECK(front[lit_sample] > front[lit_sample + 1] + 25);
    CHECK(shadowed[lit_sample] == front[lit_sample]);
    size_t contact_pixels = 0;
    for (uint32_t y = extent.height * 9 / 20; y < extent.height * 11 / 20; ++y) {
        for (uint32_t x = extent.width * 52 / 100; x < extent.width * 55 / 100; ++x) {
            const auto sample = (size_t(y) * extent.width + x) * 4;
            if (front[sample] > shadowed[sample] + 10) ++contact_pixels;
        }
    }
    CAPTURE(contact_pixels);
    CHECK(contact_pixels > 20);

    config.scene_path = "/Game/area-light/front.asset";
    config.create_scene_func = nullptr;
    const auto scene = EngineContext::asset()->load_asset<Scene>(config.scene_path);
    REQUIRE(scene);
    const auto emitters = scene->get_components<AreaLightComponent>();
    REQUIRE(emitters.size() == 1);
    emitters.front()->set_enable(false);
    config.screenshot_path = (output / "area-light-disabled.png").string();
    std::vector<uint8_t> disabled, reenabled;
    REQUIRE(test_utils::RenderTestApp::run(config, disabled));
    REQUIRE(disabled.size() == front.size());
    CHECK(front[lit_sample] > disabled[lit_sample] + 45);

    emitters.front()->set_enable(true);
    config.screenshot_path = (output / "area-light-reenabled.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, reenabled));
    REQUIRE(reenabled.size() == front.size());
    CHECK(reenabled[lit_sample] == front[lit_sample]);
    test_utils::TestContext::reset();
}

TEST_CASE("Area shadow maps include offscreen casters and follow caster transforms", "[render][pbr][area_light][area_shadow]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    renderer->set_display_exposure(0.0f);
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/area-shadow/scene.asset";
    config.max_frames = 3;
    config.capture_frame = 3;
    config.create_scene_func = create_offscreen_shadow_scene;
    config.screenshot_path = (output / "area-shadow-contact-only.png").string();
    std::vector<uint8_t> contact_only, shadowed, moved;
    REQUIRE(test_utils::RenderTestApp::run(config, contact_only));

    renderer->set_area_shadows(true);
    config.create_scene_func = nullptr;
    config.screenshot_path = (output / "area-shadow-offscreen.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, shadowed));

    const auto scene = EngineContext::asset()->load_asset<Scene>(config.scene_path);
    REQUIRE(scene);
    const auto blocker = std::ranges::find_if(scene->entities_, [](const auto& entity) {
        return entity->get_name() == "Offscreen blocker";
    });
    REQUIRE(blocker != scene->entities_.end());
    (*blocker)->get_component<TransformComponent>()->transform.set_position({0, 3, 0});
    config.screenshot_path = (output / "area-shadow-moved.png").string();
    REQUIRE(test_utils::RenderTestApp::run(config, moved));

    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(contact_only.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(shadowed.size() == contact_only.size());
    REQUIRE(moved.size() == contact_only.size());
    const auto sample = (size_t(extent.height / 2) * extent.width + extent.width / 2) * 4;
    CHECK(contact_only[sample] > shadowed[sample] + 50);
    CHECK(std::abs(contact_only[sample] - moved[sample]) < 3);
    test_utils::TestContext::reset();
}
