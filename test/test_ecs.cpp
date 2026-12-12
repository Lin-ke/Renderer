#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/test_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/velocity_component.h"
#include "engine/function/framework/system/move_system.h"
#include "engine/function/framework/world.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

TEST_CASE("World systems move matching entities in registration order", "[ecs][scene]") {
    test_utils::TestContext::reset();
    auto scene = std::make_shared<Scene>();
    auto* parent = scene->create_entity("Parent");
    auto* parent_transform = parent->add_component<TransformComponent>();
    parent_transform->transform.set_position({3.0f, 0.0f, 0.0f});
    auto* child = parent->create_child("Moving child");
    auto* child_transform = child->add_component<TransformComponent>();
    child_transform->transform.set_position({10.0f, 0.0f, 0.0f});
    child->add_component<VelocityComponent>(Vec3{2.0f, 0.0f, 0.0f});
    scene->create_entity("Velocity only")->add_component<VelocityComponent>();

    World world;
    world.init();
    world.set_active_scene(scene);
    REQUIRE(world.add_system([](Scene& active_scene, float) {
        active_scene.query<VelocityComponent>([](Entity&, VelocityComponent& velocity) {
            velocity.set_local_velocity({4.0f, 0.0f, 0.0f});
        });
    }));
    REQUIRE(world.add_system(MoveSystem::update));

    world.tick(0.25f);
    CHECK(child_transform->get_world_position().x == Catch::Approx(14.0f));
    world.set_paused(true);
    world.tick(1.0f);
    CHECK(child_transform->get_world_position().x == Catch::Approx(14.0f));
    world.set_paused(false);
    world.tick(0.75f);
    CHECK(child_transform->get_world_position().x == Catch::Approx(17.0f));
    CHECK(parent_transform->get_world_position().x == Catch::Approx(3.0f));
    test_utils::TestContext::reset();
}

TEST_CASE("A loaded prefab's movement reaches the camera render packet in the same frame", "[ecs][scene][prefab]") {
    test_utils::TestContext::reset();
    std::string extension;
    SECTION("Editable archives") { extension = ".asset"; }
    SECTION("Binary archives") { extension = ".binasset"; }
    const auto prefab_path = "/Game/ecs/moving_camera" + extension;
    const auto scene_path = "/Game/ecs/camera_scene" + extension;
    auto* assets = EngineContext::asset();

    {
        auto prefab = std::make_shared<Prefab>();
        auto root = std::make_unique<Entity>();
        root->add_component<TransformComponent>()->transform.set_position({3.0f, 0.0f, 0.0f});
        auto* child = root->create_child("Camera");
        child->add_component<TransformComponent>()->transform.set_position({1.0f, 0.0f, 0.0f});
        child->add_component<VelocityComponent>(Vec3{4.0f, 0.0f, 0.0f});
        child->add_component<CameraComponent>();
        prefab->set_root_entity(std::move(root));
        assets->save_asset(prefab, prefab_path);
        assets->unload_asset(prefab->get_uid());
    }

    {
        auto prefab = assets->load_asset<Prefab>(prefab_path);
        REQUIRE(prefab);
        auto scene = std::make_shared<Scene>();
        REQUIRE(scene->instantiate(prefab));
        assets->save_asset(scene, scene_path);
        assets->unload_asset(scene->get_uid());
    }

    auto scene = assets->load_asset<Scene>(scene_path);
    REQUIRE(scene);
    World world;
    world.init();
    world.set_active_scene(scene);
    auto* camera = world.get_active_camera();
    REQUIRE(camera);
    camera->set_external_control(true);
    REQUIRE(world.add_system(MoveSystem::update));

    world.tick(0.5f);
    const auto packet = EngineContext::render_system()->make_render_packet(world.get_active_scene(), nullptr, 0);
    REQUIRE(packet.camera);
    CHECK(packet.camera->position.x == Catch::Approx(6.0f));
    test_utils::TestContext::reset();
}
