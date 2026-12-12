#pragma once

#include "engine/core/math/math.h"
#include "engine/function/framework/component.h"

#include <cstdint>

class ColliderComponent : public Component {
    CLASS_DEF(ColliderComponent, Component)
public:
    ColliderComponent();
    explicit ColliderComponent(const Vec3& half_extents, float restitution = 0.0f);
    explicit ColliderComponent(float radius, float restitution = 0.0f);
    ColliderComponent(const ColliderComponent&) = delete;
    ColliderComponent& operator=(const ColliderComponent&) = delete;

    // Collider dimensions are in world units. Transform scale applies to rendering.
    bool is_sphere() const { return sphere_; }
    const Vec3& get_half_extents() const { return half_extents_; }
    float get_radius() const { return radius_; }
    float get_restitution() const { return restitution_; }
    uint64_t get_instance_id() const { return instance_id_; }

    static void register_class();

private:
    bool sphere_ = false;
    Vec3 half_extents_{0.5f, 0.5f, 0.5f};
    float radius_ = 0.5f;
    float restitution_ = 0.0f;
    uint64_t instance_id_;
};

// A collider with this component is dynamic. A collider by itself is static.
class RigidBodyComponent : public Component {
    CLASS_DEF(RigidBodyComponent, Component)
public:
    RigidBodyComponent() = default;
    explicit RigidBodyComponent(float mass, const Vec3& initial_velocity = Vec3::Zero())
        : mass_(mass), initial_velocity_(initial_velocity) {}

    float get_mass() const { return mass_; }
    const Vec3& get_initial_velocity() const { return initial_velocity_; }

    static void register_class();

private:
    float mass_ = 1.0f;
    Vec3 initial_velocity_ = Vec3::Zero();
};
