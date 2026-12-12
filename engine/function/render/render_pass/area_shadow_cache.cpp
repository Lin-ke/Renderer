#include "engine/function/render/render_pass/area_shadow_cache.h"
#include "engine/core/utils/profiler.h"
#include "engine/function/render/render_pass/cubemap_capture.h"
#include "engine/function/render/render_pass/deferred_lighting_pass.h"

#include <algorithm>
#include <cstring>

namespace render {
namespace {

constexpr uint32_t resolution = 256;
constexpr uint32_t face_count = 6;
constexpr float shadow_far = 24.0f;

bool equal_vector(const Vec3& a, const Vec3& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

struct Emitter {
    Vec3 position;
    Vec3 disk_axis;
    float near_plane;

    bool operator==(const Emitter& other) const {
        return equal_vector(position, other.position) && equal_vector(disk_axis, other.disk_axis) &&
            near_plane == other.near_plane;
    }
};

bool same_caster(const ShadowCaster& a, const ShadowCaster& b) {
    return a.positions == b.positions && a.indices == b.indices && a.texcoords == b.texcoords && a.albedo == b.albedo &&
        a.count == b.count && a.offset == b.offset && a.alpha_clip == b.alpha_clip &&
        equal_vector(a.bounds.min, b.bounds.min) && equal_vector(a.bounds.max, b.bounds.max) &&
        std::memcmp(a.model.m, b.model.m, sizeof(a.model.m)) == 0;
}

} // namespace

struct AreaShadowFrame {
    AreaShadowMap map;
    std::vector<Emitter> emitters;
    std::vector<ShadowCaster> casters;
};

std::shared_ptr<const AreaShadowFrame> AreaShadowCache::declare(RDGBuilder& graph, std::span<ShaderLightData> lights,
    std::span<const DrawBatch> batches, AreaShadowMap& map) {
    std::vector<Emitter> emitters;
    for (auto& light : lights.first(std::min(lights.size(), size_t{MAX_LIGHTS}))) {
        const bool disk = light.type == static_cast<uint32_t>(LightType::Disk);
        if ((!disk && light.type != static_cast<uint32_t>(LightType::Sphere)) || light.intensity <= 0.0f ||
            light.radius <= 0.0f || light.radius >= shadow_far / 2.0f) continue;
        const float near_plane = disk ? 0.045f : std::max(0.045f, light.radius * 1.18f);
        light.shadow_flags |= (static_cast<uint32_t>(emitters.size()) + 1) << 1;
        light.shadow_near = near_plane;
        emitters.push_back({light.position, disk ? light.direction : Vec3::Zero(), near_plane});
    }
    if (emitters.empty()) return nullptr;
    auto casters = ShadowMapRasterizer::collect_casters(batches);
    map.layers = static_cast<uint32_t>(emitters.size()) * face_count;
    const RHITextureInfo info{.format = FORMAT_D32_SFLOAT, .extent = {resolution, resolution, 1},
        .array_layers = map.layers, .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_DEPTH_STENCIL};
    map.depth = graph.create_texture("AreaShadowAtlas").import(info, RESOURCE_STATE_SHADER_RESOURCE).finish();
    auto frame = std::make_shared<AreaShadowFrame>();
    frame->map = map;
    frame->emitters = std::move(emitters);
    frame->casters = std::move(casters);
    return frame;
}

bool AreaShadowCache::prepare(const std::shared_ptr<const AreaShadowFrame>& frame, RDGExecution& execution,
    const ShadowMapRasterizer& rasterizer, const RHIQueueRef& queue) {
    if (atlas_ && cached_frame_ && frame->emitters == cached_frame_->emitters &&
        std::ranges::equal(frame->casters, cached_frame_->casters, same_caster)) {
        return execution.bind_external_texture(frame->map.depth, atlas_);
    }

    PROFILE_SCOPE("BakeAreaShadowAtlas");
    RDGBuilder bake;
    const auto atlas = bake.create_texture("BakeAreaShadowAtlas").extent({resolution, resolution, 1})
        .format(FORMAT_D32_SFLOAT).array_layers(frame->map.layers).allow_depth_stencil().finish();
    uint32_t layer = 0;
    for (const auto& emitter : frame->emitters) {
        const auto projection = Math::perspective(Math::to_radians(90.0f), 1.0f, emitter.near_plane, shadow_far);
        for (uint32_t face = 0; face < face_count; ++face, ++layer) {
            const auto& direction = cube_directions[face];
            const auto& up = cube_up_axes[face];
            const auto right = up.cross(direction);
            const auto view_projection = Math::look_at(emitter.position, emitter.position + direction, up) * projection;
            // A disk does not illuminate a cube face wholly behind its emitting plane.
            const bool behind_disk = emitter.disk_axis.squared_length() > 0 && emitter.disk_axis.dot(direction) +
                std::abs(emitter.disk_axis.dot(right)) + std::abs(emitter.disk_axis.dot(up)) <= 0;
            const auto casters = behind_disk ? std::span<const ShadowCaster>{} : std::span<const ShadowCaster>{frame->casters};
            rasterizer.add_depth_pass(bake, "AreaShadowFace" + std::to_string(layer), atlas, resolution, layer,
                view_projection, casters);
        }
    }

    RHITextureRef result;
    if (!bake.extract_texture(atlas, result) || !bake.set_texture_final_state(atlas, RESOURCE_STATE_SHADER_RESOURCE) ||
        !execute_cubemap_capture(bake, queue) || !result) return false;
    if (!execution.bind_external_texture(frame->map.depth, result)) return false;
    atlas_ = std::move(result);
    cached_frame_ = frame;
    return true;
}

} // namespace render
