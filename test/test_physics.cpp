#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/test_utils.h"

#include "engine/function/framework/component/physics_components.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/velocity_component.h"
#include "engine/function/framework/system/move_system.h"
#include "engine/function/framework/world.h"

TEST_CASE("Physics moves a sphere onto the scene floor at a fixed rate", "[physics][ecs]") {
    test_utils::TestContext::reset();
    auto scene = std::make_shared<Scene>();
    auto* floor = scene->create_entity("Floor");
    floor->add_component<TransformComponent>()->transform.set_position({0.0f, -0.25f, 0.0f});
    floor->add_component<ColliderComponent>(Vec3{4.0f, 0.25f, 4.0f});

    auto* ball = scene->create_entity("Ball");
    auto& transform = ball->add_component<TransformComponent>()->transform;
    transform.set_position({0.0f, 2.0f, 0.0f});
    ball->add_component<ColliderComponent>(0.25f);
    ball->add_component<RigidBodyComponent>(1.0f, Vec3{0.0f, 0.0f, 1.0f});
    ball->add_component<VelocityComponent>(Vec3{100.0f, 0.0f, 0.0f});

    World world;
    world.init();
    world.set_active_scene(scene);
    world.enable_physics();
    REQUIRE(world.add_system(MoveSystem::update));

    constexpr float half_step = 1.0f / 120.0f;
    world.tick(half_step);
    CHECK(transform.get_position().y == Catch::Approx(2.0f));
    world.tick(half_step);
    CHECK(transform.get_position().y < 2.0f);
    CHECK(transform.get_position().z > 0.0f);
    for (int frame = 0; frame < 180; ++frame) world.tick(2.0f * half_step);
    CHECK(transform.get_position().x == Catch::Approx(0.0f).margin(0.01f));
    CHECK(transform.get_position().y == Catch::Approx(0.25f).margin(0.02f));

    auto new_scene = std::make_shared<Scene>();
    auto* loose_ball = new_scene->create_entity("Ball in an empty scene");
    auto& loose_transform = loose_ball->add_component<TransformComponent>()->transform;
    loose_transform.set_position({0.0f, 1.0f, 0.0f});
    loose_ball->add_component<ColliderComponent>(0.25f);
    loose_ball->add_component<RigidBodyComponent>();
    world.set_active_scene(new_scene);
    for (int frame = 0; frame < 60; ++frame) world.tick(2.0f * half_step);
    CHECK(loose_transform.get_position().y < -1.0f);
    test_utils::TestContext::reset();
}
