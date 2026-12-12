#include "engine/function/framework/component/physics_components.h"

#include "engine/core/reflect/class_db.h"
#include "engine/core/reflect/math_reflect.h"

#include <atomic>

namespace {
uint64_t next_collider_id() {
    static std::atomic<uint64_t> next_id{0};
    return next_id.fetch_add(1, std::memory_order_relaxed);
}
}

ColliderComponent::ColliderComponent() : instance_id_(next_collider_id()) {}

ColliderComponent::ColliderComponent(const Vec3& half_extents, float restitution)
    : half_extents_(half_extents), restitution_(restitution), instance_id_(next_collider_id()) {}

ColliderComponent::ColliderComponent(float radius, float restitution)
    : sphere_(true), radius_(radius), restitution_(restitution), instance_id_(next_collider_id()) {}

void ColliderComponent::register_class() {
    static const bool registered = Registry::add<ColliderComponent>("ColliderComponent")
        .member("sphere", &ColliderComponent::sphere_)
        .member("half_extents", &ColliderComponent::half_extents_)
        .member("radius", &ColliderComponent::radius_)
        .member("restitution", &ColliderComponent::restitution_);
}

void RigidBodyComponent::register_class() {
    static const bool registered = Registry::add<RigidBodyComponent>("RigidBodyComponent")
        .member("mass", &RigidBodyComponent::mass_)
        .member("initial_velocity", &RigidBodyComponent::initial_velocity_);
}

CEREAL_REGISTER_TYPE(ColliderComponent);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Component, ColliderComponent);
CEREAL_REGISTER_TYPE(RigidBodyComponent);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Component, RigidBodyComponent);
