#pragma once

#include "engine/core/math/math.h"
#include "engine/core/reflect/class_db.h"
#include "engine/core/reflect/math_reflect.h"
#include "engine/function/framework/component.h"

class AreaLightComponent : public Component {
    CLASS_DEF(AreaLightComponent, Component)
public:
    ~AreaLightComponent() override;

    Vec3 get_radiance() const { return radiance_; }
    float get_radius() const { return radius_; }
    bool is_disk() const { return disk_; }
    bool casts_contact_shadow() const { return cast_contact_shadow_; }
    bool enable() const { return enable_; }

    void set_radiance(Vec3 radiance) { radiance_ = radiance; }
    void set_radius(float radius) { radius_ = radius; }
    void set_disk(bool disk) { disk_ = disk; }
    void set_cast_contact_shadow(bool cast) { cast_contact_shadow_ = cast; }
    void set_enable(bool enable) { enable_ = enable; }

    static void register_class() {
        Registry::add<AreaLightComponent>("AreaLightComponent")
            .member("radiance", &AreaLightComponent::radiance_)
            .member("radius", &AreaLightComponent::radius_)
            .member("disk", &AreaLightComponent::disk_)
            .member("cast_contact_shadow", &AreaLightComponent::cast_contact_shadow_)
            .member("enable", &AreaLightComponent::enable_);
    }

private:
    Vec3 radiance_{10.0f, 10.0f, 10.0f};
    float radius_ = 0.25f; // World-space meters.
    bool disk_ = false; // A disk emits along the entity's world forward axis.
    bool cast_contact_shadow_ = true;
    bool enable_ = true;
};

CEREAL_REGISTER_TYPE(AreaLightComponent);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Component, AreaLightComponent);
