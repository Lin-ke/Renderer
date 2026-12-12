#include "engine/function/framework/component/velocity_component.h"

#include "engine/core/reflect/class_db.h"
#include "engine/core/reflect/math_reflect.h"

void VelocityComponent::register_class() {
    static const bool registered = Registry::add<VelocityComponent>("VelocityComponent")
        .member("local_velocity", &VelocityComponent::local_velocity_);
}

CEREAL_REGISTER_TYPE(VelocityComponent);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Component, VelocityComponent);
