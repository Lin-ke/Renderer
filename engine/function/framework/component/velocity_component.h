#pragma once

#include "engine/core/math/math.h"
#include "engine/function/framework/component.h"

class VelocityComponent : public Component {
    CLASS_DEF(VelocityComponent, Component)
public:
    VelocityComponent() = default;
    explicit VelocityComponent(const Vec3& local_velocity) : local_velocity_(local_velocity) {}

    const Vec3& get_local_velocity() const { return local_velocity_; }
    void set_local_velocity(const Vec3& local_velocity) { local_velocity_ = local_velocity; }

    static void register_class();

private:
    // Units per second in the same coordinate space as the local transform's position.
    Vec3 local_velocity_ = Vec3::Zero();
};
