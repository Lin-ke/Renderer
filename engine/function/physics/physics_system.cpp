#include "engine/function/physics/physics_system.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include "engine/core/log/Log.h"
#include "engine/function/framework/component/physics_components.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <thread>
#include <unordered_map>

DEFINE_LOG_TAG(LogPhysics, "Physics");

namespace {
constexpr JPH::ObjectLayer static_layer = 0;
constexpr JPH::ObjectLayer dynamic_layer = 1;
constexpr JPH::uint layer_count = 2;
constexpr float fixed_step = 1.0f / 60.0f;
constexpr int max_steps_per_frame = 4;
constexpr float min_extent = 0.001f;

class JoltRuntime {
public:
    JoltRuntime() {
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    }

    ~JoltRuntime() {
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;
    }
};

std::shared_ptr<const JoltRuntime> get_jolt_runtime() {
    static const auto runtime = std::make_shared<JoltRuntime>();
    return runtime;
}

// Reflect the Z axis at the boundary. The corresponding quaternion reflects its axis as a pseudovector.
JPH::Vec3 to_jolt_vector(const Vec3& v) {
    return {v.x, v.y, -v.z};
}

JPH::RVec3 to_jolt_position(const Vec3& v) {
    return {v.x, v.y, -v.z};
}

JPH::Quat to_jolt_rotation(const Quaternion& q) {
    return {-q.x, -q.y, q.z, q.w};
}

struct BodyConfig {
    Vec3 half_extents;
    float radius;
    float restitution;
    float mass;
    bool sphere;
    bool dynamic;

    bool operator==(const BodyConfig& other) const {
        return half_extents.x == other.half_extents.x && half_extents.y == other.half_extents.y &&
            half_extents.z == other.half_extents.z && radius == other.radius && restitution == other.restitution &&
            mass == other.mass && sphere == other.sphere && dynamic == other.dynamic;
    }
};

struct BodyEntry {
    JPH::BodyID id;
    BodyConfig config;
    uint64_t last_seen;
};
}

class PhysicsSystem::Impl {
public:
    Impl() {
        broad_layers_.MapObjectToBroadPhaseLayer(static_layer, JPH::BroadPhaseLayer(0));
        broad_layers_.MapObjectToBroadPhaseLayer(dynamic_layer, JPH::BroadPhaseLayer(1));
        object_pairs_.EnableCollision(static_layer, dynamic_layer);
        object_pairs_.EnableCollision(dynamic_layer, dynamic_layer);
        broad_filter_.emplace(broad_layers_, layer_count, object_pairs_, layer_count);
        physics_.Init(4096, 0, 16384, 8192, broad_layers_, *broad_filter_, object_pairs_);
        auto settings = physics_.GetPhysicsSettings();
        settings.mPenetrationSlop = 0.005f;
        physics_.SetPhysicsSettings(settings);
    }

    ~Impl() { clear(); }

    void clear() {
        for (const auto& [collider, body] : bodies_) remove_body(body.id);
        bodies_.clear();
        dynamic_transforms_.clear();
        accumulator_ = 0.0f;
    }

    void update(Scene& scene, float delta_time) {
        const bool first_frame = bodies_.empty();
        ++update_index_;
        dynamic_transforms_.clear();
        scene.query<TransformComponent, const ColliderComponent>(
            [this](Entity& entity, TransformComponent& transform, const ColliderComponent& collider) {
                if (!entity.get_parent()) sync_body(entity, transform.transform, collider);
            });
        std::erase_if(bodies_, [this](const auto& pair) {
            if (pair.second.last_seen == update_index_) return false;
            remove_body(pair.second.id);
            return true;
        });
        if (first_frame && !bodies_.empty()) physics_.OptimizeBroadPhase();

        if (bodies_.empty()) {
            accumulator_ = 0.0f;
            return;
        }
        if (std::isfinite(delta_time) && delta_time > 0.0f) {
            accumulator_ = std::min(accumulator_ + delta_time, fixed_step * max_steps_per_frame);
        }
        if (accumulator_ < fixed_step) return;

        while (accumulator_ >= fixed_step) {
            if (physics_.Update(fixed_step, 1, &temp_allocator_, &jobs_) != JPH::EPhysicsUpdateError::None) {
                ERR(LogPhysics, "Jolt simulation exceeded a contact or body-pair limit");
            }
            accumulator_ -= fixed_step;
        }
        for (const auto& [id, transform] : dynamic_transforms_) {
            JPH::RVec3 position;
            JPH::Quat rotation;
            body_interface().GetPositionAndRotation(id, position, rotation);
            transform->set_position({float(position.GetX()), float(position.GetY()), -float(position.GetZ())});
            transform->set_rotation(Quaternion{-rotation.GetX(), -rotation.GetY(), rotation.GetZ(), rotation.GetW()});
        }
    }

private:
    JPH::BodyInterface& body_interface() {
        // The game thread owns body access and Jolt jobs have joined when Update returns.
        return physics_.GetBodyInterfaceNoLock();
    }

    void remove_body(JPH::BodyID id) {
        body_interface().RemoveBody(id);
        body_interface().DestroyBody(id);
    }

    void sync_body(Entity& entity, Transform& transform, const ColliderComponent& collider) {
        const auto* rigid_body = entity.get_component<RigidBodyComponent>();
        const BodyConfig config{
            collider.get_half_extents(), collider.get_radius(), collider.get_restitution(),
            rigid_body ? rigid_body->get_mass() : 0.0f, collider.is_sphere(), rigid_body != nullptr,
        };
        const auto position = transform.get_position();
        const bool valid_size = config.sphere ? std::isfinite(config.radius) && config.radius >= min_extent
            : config.half_extents.allFinite() && std::min({config.half_extents.x, config.half_extents.y,
                config.half_extents.z}) >= min_extent;
        if (!valid_size || !position.allFinite() || !std::isfinite(config.restitution) ||
            (config.dynamic && (!std::isfinite(config.mass) || config.mass <= 0.0f))) return;

        const uint64_t collider_id = collider.get_instance_id();
        auto entry = bodies_.find(collider_id);
        const auto jolt_position = to_jolt_position(position);
        const auto jolt_rotation = to_jolt_rotation(transform.get_rotation());
        const bool recreate = entry == bodies_.end() || entry->second.config != config;
        if (recreate) {
            JPH::Vec3 velocity = JPH::Vec3::sZero();
            if (rigid_body && rigid_body->get_initial_velocity().allFinite()) {
                velocity = to_jolt_vector(rigid_body->get_initial_velocity());
            }
            if (entry != bodies_.end()) {
                if (config.dynamic && entry->second.config.dynamic) {
                    velocity = body_interface().GetLinearVelocity(entry->second.id);
                }
                remove_body(entry->second.id);
                bodies_.erase(entry);
            }
            JPH::ShapeRefC shape;
            if (config.sphere) {
                shape = new JPH::SphereShape(config.radius);
            } else {
                const Vec3& half = config.half_extents;
                const float convex_radius = std::min(0.05f, 0.25f * std::min({half.x, half.y, half.z}));
                shape = new JPH::BoxShape(JPH::Vec3(half.x, half.y, half.z), convex_radius);
            }
            JPH::BodyCreationSettings settings(shape, jolt_position, jolt_rotation,
                config.dynamic ? JPH::EMotionType::Dynamic : JPH::EMotionType::Static,
                config.dynamic ? dynamic_layer : static_layer);
            settings.mRestitution = std::clamp(config.restitution, 0.0f, 1.0f);
            if (config.dynamic) {
                settings.mLinearVelocity = velocity;
                settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
                settings.mMassPropertiesOverride.mMass = config.mass;
            }
            const auto id = body_interface().CreateAndAddBody(settings,
                config.dynamic ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
            if (id.IsInvalid()) {
                ERR(LogPhysics, "Unable to create a physics body for '{}'", entity.get_name());
                return;
            }
            entry = bodies_.emplace(collider_id, BodyEntry{id, config, update_index_}).first;
        }
        const auto id = entry->second.id;
        entry->second.last_seen = update_index_;
        if (config.dynamic) {
            dynamic_transforms_.emplace_back(id, &transform);
        } else if (!recreate) {
            body_interface().SetPositionAndRotationWhenChanged(id, jolt_position, jolt_rotation, JPH::EActivation::DontActivate);
        }
    }

    std::shared_ptr<const JoltRuntime> runtime_ = get_jolt_runtime();
    JPH::BroadPhaseLayerInterfaceTable broad_layers_{layer_count, layer_count};
    JPH::ObjectLayerPairFilterTable object_pairs_{layer_count};
    std::optional<JPH::ObjectVsBroadPhaseLayerFilterTable> broad_filter_;
    JPH::TempAllocatorImplWithMallocFallback temp_allocator_{16 * 1024 * 1024};
    JPH::JobSystemThreadPool jobs_{JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers,
        int(std::clamp(std::thread::hardware_concurrency(), 1u, 4u)) - 1};
    JPH::PhysicsSystem physics_;
    std::unordered_map<uint64_t, BodyEntry> bodies_;
    std::vector<std::pair<JPH::BodyID, Transform*>> dynamic_transforms_;
    uint64_t update_index_ = 0;
    float accumulator_ = 0.0f;
};

PhysicsSystem::PhysicsSystem() : impl_(std::make_unique<Impl>()) {}
PhysicsSystem::~PhysicsSystem() = default;

void PhysicsSystem::update(Scene& scene, float delta_time) {
    impl_->update(scene, delta_time);
}

void PhysicsSystem::clear() {
    impl_->clear();
}
