#include "samples/physics_bucket/bucket_scene.h"

#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/physics_components.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/model.h"

#include <array>
#include <cmath>
#include <numbers>
#include <random>

namespace {
constexpr int ball_count = 500;
constexpr float ball_radius = 0.15f;
constexpr float inner_radius = 2.4f;
constexpr float wall_height = 2.2f;
constexpr float wall_thickness = 0.18f;
constexpr float tau = 2.0f * std::numbers::pi_v<float>;

struct MeshData {
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<uint32_t> indices;

    void add_quad(const std::array<Vec3, 4>& vertices, const std::array<Vec3, 4>& face_normals) {
        const auto base = static_cast<uint32_t>(positions.size());
        positions.insert(positions.end(), vertices.begin(), vertices.end());
        normals.insert(normals.end(), face_normals.begin(), face_normals.end());
        // The renderer uses counter-clockwise front faces in its left-handed scene coordinates.
        if ((vertices[1] - vertices[0]).cross(vertices[2] - vertices[0]).dot(face_normals[0]) < 0.0f) {
            indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        } else {
            indices.insert(indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
        }
    }

    MeshRef create(const char* name) const { return Mesh::Create(positions, normals, {}, {}, indices, name); }
};

Vec3 radial(float angle) {
    return {std::sin(angle), 0.0f, std::cos(angle)};
}

MeshRef make_bucket_mesh() {
    MeshData mesh;
    constexpr int segments = 64;
    constexpr float outer_radius = inner_radius + wall_thickness;
    for (int segment = 0; segment < segments; ++segment) {
        const Vec3 a = radial(tau * segment / segments);
        const Vec3 b = radial(tau * (segment + 1) / segments);
        const Vec3 inner_a = a * inner_radius;
        const Vec3 inner_b = b * inner_radius;
        const Vec3 outer_a = a * outer_radius;
        const Vec3 outer_b = b * outer_radius;
        const Vec3 wall = {0.0f, wall_height, 0.0f};
        const Vec3 base = {0.0f, -wall_thickness, 0.0f};
        const Vec3 up = Vec3::UnitY();
        mesh.add_quad({inner_a, inner_b, inner_b + wall, inner_a + wall}, {-a, -b, -b, -a});
        mesh.add_quad({outer_a + base, outer_b + base, outer_b + wall, outer_a + wall}, {a, b, b, a});
        mesh.add_quad({inner_a + wall, inner_b + wall, outer_b + wall, outer_a + wall}, {up, up, up, up});
        const auto first = static_cast<uint32_t>(mesh.positions.size());
        mesh.positions.insert(mesh.positions.end(), {Vec3::Zero(), inner_a, inner_b});
        mesh.normals.insert(mesh.normals.end(), 3, up);
        mesh.indices.insert(mesh.indices.end(), {first, first + 2, first + 1});
    }
    return mesh.create("Bucket");
}

MeshRef make_ball_mesh() {
    MeshData mesh;
    constexpr int rings = 10;
    constexpr int segments = 16;
    for (int ring = 0; ring <= rings; ++ring) {
        const float pitch = std::numbers::pi_v<float> * ring / rings;
        for (int segment = 0; segment < segments; ++segment) {
            const Vec3 normal = radial(tau * segment / segments) * std::sin(pitch) + Vec3::UnitY() * std::cos(pitch);
            mesh.normals.push_back(normal);
            mesh.positions.push_back(normal * ball_radius);
        }
    }
    for (uint32_t ring = 0; ring < rings; ++ring) {
        for (uint32_t segment = 0; segment < segments; ++segment) {
            const uint32_t a = ring * segments + segment;
            const uint32_t b = ring * segments + (segment + 1) % segments;
            const uint32_t c = b + segments;
            const uint32_t d = a + segments;
            if (ring != 0) mesh.indices.insert(mesh.indices.end(), {a, b, d});
            if (ring + 1 != rings) mesh.indices.insert(mesh.indices.end(), {b, c, d});
        }
    }
    return mesh.create("Shared ball");
}

ModelRef make_model(const MeshRef& mesh, const Vec4& color, float metallic, float roughness) {
    auto material = std::make_shared<PBRMaterial>();
    material->set_diffuse(color);
    material->set_metallic(metallic);
    material->set_roughness(roughness);
    return Model::Create(mesh, material);
}
}

size_t BucketDemo::count_balls_inside() const {
    size_t inside = 0;
    for (const auto* ball : balls) {
        const auto position = ball->transform.get_position();
        if (position.x * position.x + position.z * position.z <= inner_radius * inner_radius &&
            position.y >= ball_radius - 0.03f && position.y <= wall_height - ball_radius) {
            ++inside;
        }
    }
    return inside;
}

BucketDemo make_bucket_demo() {
    BucketDemo result{std::make_shared<Scene>(), {}};
    auto& scene = *result.scene;
    auto* camera_entity = scene.create_entity("Bucket camera");
    const Vec3 eye{4.6f, 9.7f, -6.5f};
    const Vec3 aim = Vec3(0.0f, 1.9f, 0.0f) - eye;
    auto& camera_transform = camera_entity->add_component<TransformComponent>()->transform;
    camera_transform.set_position(eye);
    constexpr float degrees = 180.0f / std::numbers::pi_v<float>;
    camera_transform.set_rotation(Vec3{-std::atan2(aim.y, std::hypot(aim.x, aim.z)) * degrees,
        std::atan2(aim.x, aim.z) * degrees, 0.0f});
    auto* camera = camera_entity->add_component<CameraComponent>();
    camera->set_fov(43.0f);
    camera->set_external_control(true);

    auto* sun = scene.create_entity("Key light");
    sun->add_component<TransformComponent>()->transform.set_rotation(Vec3{55.0f, -35.0f, 0.0f});
    sun->add_component<DirectionalLightComponent>()->set_intensity(2.2f);

    auto* bucket = scene.create_entity("Steel bucket");
    bucket->add_component<TransformComponent>();
    bucket->add_component<MeshRendererComponent>()->set_model(make_model(make_bucket_mesh(), {0.19f, 0.35f, 0.46f, 1.0f}, 0.18f, 0.53f));

    MeshData platform;
    constexpr float platform_height = -wall_thickness;
    constexpr float platform_half_width = 40.0f;
    const Vec3 up = Vec3::UnitY();
    platform.add_quad({Vec3{-platform_half_width, platform_height, -platform_half_width},
        Vec3{platform_half_width, platform_height, -platform_half_width},
        Vec3{platform_half_width, platform_height, platform_half_width},
        Vec3{-platform_half_width, platform_height, platform_half_width}}, {up, up, up, up});
    auto* platform_entity = scene.create_entity("Display floor");
    platform_entity->add_component<TransformComponent>();
    platform_entity->add_component<MeshRendererComponent>()->set_model(
        make_model(platform.create("Display floor"), {0.10f, 0.14f, 0.18f, 1.0f}, 0.0f, 0.9f));

    auto* floor = scene.create_entity("Bucket floor collider");
    floor->add_component<TransformComponent>()->transform.set_position({0.0f, -wall_thickness, 0.0f});
    floor->add_component<ColliderComponent>(Vec3{inner_radius, wall_thickness, inner_radius});
    constexpr int panels = 32;
    for (int panel = 0; panel < panels; ++panel) {
        const float yaw = tau * panel / panels;
        const float center = inner_radius + wall_thickness * 0.5f;
        const float half_width = (inner_radius + wall_thickness) * std::tan(tau * 0.5f / panels) + 0.01f;
        auto* wall = scene.create_entity("Bucket wall collider");
        auto& transform = wall->add_component<TransformComponent>()->transform;
        transform.set_position(radial(yaw) * center + Vec3(0.0f, wall_height * 0.5f, 0.0f));
        transform.set_rotation(Vec3{0.0f, yaw * degrees, 0.0f});
        wall->add_component<ColliderComponent>(Vec3{half_width, wall_height * 0.5f, wall_thickness * 0.5f});
    }

    const auto ball_mesh = make_ball_mesh();
    const std::array models{
        make_model(ball_mesh, {0.89f, 0.25f, 0.075f, 1.0f}, 0.08f, 0.31f),
        make_model(ball_mesh, {0.86f, 0.56f, 0.14f, 1.0f}, 0.08f, 0.31f),
        make_model(ball_mesh, {0.12f, 0.60f, 0.56f, 1.0f}, 0.08f, 0.31f),
    };
    std::mt19937 random(173);
    std::uniform_real_distribution<float> jitter(-0.015f, 0.015f);
    result.balls.reserve(ball_count);
    for (int layer = 0; result.balls.size() < ball_count; ++layer) {
        for (int z = -5; z <= 5 && result.balls.size() < ball_count; ++z) {
            for (int x = -5; x <= 5 && result.balls.size() < ball_count; ++x) {
                if (x * x + z * z > 25) continue;
                const auto index = result.balls.size();
                auto* ball = scene.create_entity("Ball " + std::to_string(index + 1));
                auto* transform = ball->add_component<TransformComponent>();
                transform->transform.set_position({0.36f * x + jitter(random),
                    wall_height + 0.35f * (layer + 1) + jitter(random), 0.36f * z + jitter(random)});
                ball->add_component<ColliderComponent>(ball_radius, 0.28f);
                ball->add_component<RigidBodyComponent>(0.1f, Vec3{7.0f * jitter(random), -0.4f, 7.0f * jitter(random)});
                ball->add_component<MeshRendererComponent>()->set_model(models[index % models.size()]);
                result.balls.push_back(transform);
            }
        }
    }
    return result;
}
