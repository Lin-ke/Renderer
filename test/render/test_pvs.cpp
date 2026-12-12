#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/precomputed_visibility.h"
#include "engine/main/engine_context.h"

TEST_CASE("A reloaded PVS drives the main view and fails open for changed blockers", "[render][pvs][dx12]") {
    test_utils::TestContext::reset();
    auto scene = std::make_shared<Scene>();
    scene->set_uid(UID::generate());
    auto* camera_entity = scene->create_entity("Camera");
    auto* camera_transform = camera_entity->add_component<TransformComponent>();
    camera_transform->transform.set_position({0.25f, 0.25f, 0.25f});
    auto* camera = camera_entity->add_component<CameraComponent>();
    camera->set_near(0.05f);
    camera->set_external_control(true);

    const auto make_card = [&](float radius, float z, const char* name) {
        const auto mesh = Mesh::Create({{-radius, -radius, z}, {radius, -radius, z}, {radius, radius, z}, {-radius, radius, z}},
            std::vector<Vec3>(4, {0, 0, -1}), {}, {}, {0, 1, 2, 0, 2, 3});
        auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(CULL_MODE_NONE);
        auto model = std::make_shared<Model>();
        model->add_slot(mesh, material);
        auto* entity = scene->create_entity(name);
        auto* transform = entity->add_component<TransformComponent>();
        entity->add_component<MeshRendererComponent>()->set_model(model);
        return std::pair{mesh, transform};
    };
    const auto [wall, wall_transform] = make_card(2.0f, 2.0f, "Wall");
    const auto [target, target_transform] = make_card(0.2f, 4.0f, "Behind wall");
    (void)target_transform;
    const auto pvs = std::make_shared<render::PrecomputedVisibility>();
    REQUIRE(pvs->set_data(scene->get_uid(), {.dimensions = {1, 1, 1}},
        {{render::pvs_instance_key(wall->visibility_geometry_hash(), Mat4::Identity()), 1},
         {render::pvs_instance_key(target->visibility_geometry_hash(), Mat4::Identity()), 0}}, {2}));
    constexpr auto pvs_path = "/Game/runtime-pvs.binasset";
    auto* assets = EngineContext::asset();
    assets->save_asset(pvs, pvs_path);
    assets->unload_asset(pvs->get_uid());
    const auto loaded = assets->load_asset<render::PrecomputedVisibility>(pvs_path);
    REQUIRE(loaded);
    REQUIRE(loaded->matches_scene(scene->get_uid()));

    auto* renderer = EngineContext::render_system();
    scene->tick(0.0f);
    const auto baseline = renderer->make_render_packet(scene.get(), camera, 0);
    REQUIRE(baseline.instances.size() == 2);
    renderer->set_precomputed_visibility(loaded);
    const auto culled = renderer->make_render_packet(scene.get(), camera, 1);
    REQUIRE(culled.instances.size() == 2);
    CHECK(culled.instances[0].pvs_visible);
    CHECK_FALSE(culled.instances[1].pvs_visible);
    CHECK(renderer->last_pvs_rejected() == 1);

    wall_transform->transform.set_position({5, 0, 0});
    const auto changed = renderer->make_render_packet(scene.get(), camera, 2);
    CHECK(changed.instances[1].pvs_visible);
    CHECK(renderer->last_pvs_rejected() == 0);
    wall_transform->transform.set_position({0, 0, 0});
    camera_transform->transform.set_position({-0.01f, 0.25f, 0.25f});
    scene->tick(0.0f);
    const auto outside = renderer->make_render_packet(scene.get(), camera, 3);
    CHECK(outside.instances[1].pvs_visible);
    CHECK(renderer->last_pvs_rejected() == 0);
    test_utils::TestContext::reset();
}
