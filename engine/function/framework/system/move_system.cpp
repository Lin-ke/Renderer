#include "engine/function/framework/system/move_system.h"

#include "engine/function/framework/component/physics_components.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/velocity_component.h"
#include "engine/function/framework/scene.h"

void MoveSystem::update(Scene& scene, float delta_time) {
    scene.query<TransformComponent, const VelocityComponent>(
        [delta_time](Entity& entity, TransformComponent& transform, const VelocityComponent& velocity) {
            if (entity.get_component<RigidBodyComponent>() && entity.get_component<ColliderComponent>()) return;
            transform.transform.translate(velocity.get_local_velocity() * delta_time);
        });
}
