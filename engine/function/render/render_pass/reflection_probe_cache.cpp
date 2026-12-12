#include "engine/function/render/render_pass/reflection_probe_cache.h"
#include "engine/core/utils/profiler.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/render/render_pass/area_shadow_cache.h"
#include "engine/function/render/render_pass/cubemap_capture.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_system/render_system.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace render {
namespace {

constexpr uint32_t face_count = 6;
constexpr Extent3D capture_extent{192, 192, 1};

bool same_vector(Vec3 a, Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

bool same_draw(const DrawBatch& a, const DrawBatch& b) {
    const auto& ma = *a.material_snapshot;
    const auto& mb = *b.material_snapshot;
    return a.vertex_buffer == b.vertex_buffer && a.normal_buffer == b.normal_buffer && a.tangent_buffer == b.tangent_buffer &&
        a.texcoord_buffer == b.texcoord_buffer && a.index_buffer == b.index_buffer && a.index_count == b.index_count &&
        a.index_offset == b.index_offset && std::memcmp(a.model_matrix.m, b.model_matrix.m, sizeof(a.model_matrix.m)) == 0 &&
        same_vector(a.bounds.min, b.bounds.min) && same_vector(a.bounds.max, b.bounds.max) &&
        ma.cull_mode == mb.cull_mode && ma.textures == mb.textures &&
        std::memcmp(&*ma.pbr, &*mb.pbr, sizeof(GBufferMaterialData)) == 0;
}

bool same_lights(const RenderLights& a, const RenderLights& b) {
    return same_vector(a.direction, b.direction) && same_vector(a.color, b.color) && a.intensity == b.intensity &&
        std::ranges::equal(a.additional, b.additional, [](const ShaderLightData& left, const ShaderLightData& right) {
            return std::memcmp(&left, &right, sizeof(ShaderLightData)) == 0;
        });
}

} // namespace

struct ReflectionProbeFrame {
    ReflectionProbeMap map;
    std::vector<DrawBatch> batches;
    RenderLights lights;
};

std::shared_ptr<const ReflectionProbeFrame> ReflectionProbeCache::declare(RDGBuilder& graph, std::span<const Vec3> positions,
    std::span<const DrawBatch> batches, const RenderLights& lights, ReflectionProbeMap& map) {
    for (const auto& position : positions.first(std::min(positions.size(), size_t{ReflectionProbeMap::max_probes}))) {
        if (std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z)) {
            map.positions[map.count++] = {position.x, position.y, position.z, 0};
        }
    }
    if (map.count == 0) return nullptr;

    auto frame = std::make_shared<ReflectionProbeFrame>();
    frame->lights = lights;
    for (auto& light : frame->lights.additional) light.shadow_flags &= ~1u;
    for (const auto& batch : batches) {
        const auto& material = batch.material_snapshot;
        if (material && material->pbr && (material->pass_mask & PASS_MASK_DEFERRED_PASS) &&
            !(material->pass_mask & PASS_MASK_NPR_FORWARD)) frame->batches.push_back(batch);
    }
    if (frame->batches.empty()) return nullptr;

    const uint32_t layers = map.count * face_count;
    const RHITextureInfo radiance{.format = HDR_COLOR_FORMAT, .extent = capture_extent, .array_layers = layers,
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET};
    const RHITextureInfo depth{.format = DEPTH_FORMAT, .extent = capture_extent, .array_layers = layers,
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_DEPTH_STENCIL};
    map.color = graph.create_texture("ReflectionProbeRadiance").import(radiance, RESOURCE_STATE_SHADER_RESOURCE).finish();
    map.depth = graph.create_texture("ReflectionProbeDepth").import(depth, RESOURCE_STATE_SHADER_RESOURCE).finish();
    frame->map = map;
    return frame;
}

bool ReflectionProbeCache::prepare(const std::shared_ptr<const ReflectionProbeFrame>& frame, RDGExecution& execution,
    const RHIQueueRef& queue, const RHITextureRef& area_shadow) {
    const auto& map = frame->map;
    const auto bind = [&] {
        return execution.bind_external_texture(map.color, color_) && execution.bind_external_texture(map.depth, depth_);
    };
    if (cached_frame_ && color_ && depth_ && area_shadow_ == area_shadow && map.count == cached_frame_->map.count &&
        std::memcmp(map.positions.data(), cached_frame_->map.positions.data(), map.count * sizeof(Vec4)) == 0 &&
        same_lights(frame->lights, cached_frame_->lights) && std::ranges::equal(frame->batches, cached_frame_->batches, same_draw)) {
        return bind();
    }

    PROFILE_SCOPE("BakeReflectionProbes");
    if (!geometry_ || !lighting_) {
        geometry_ = std::make_shared<GBufferPass>();
        geometry_->init();
        lighting_ = std::make_shared<DeferredLightingPass>();
        lighting_->init();
    }
    if (!geometry_->is_ready() || !lighting_->is_ready()) return false;

    RDGBuilder bake;
    const auto color = bake.create_texture("BakeProbeRadiance").extent(capture_extent).format(HDR_COLOR_FORMAT)
        .array_layers(map.count * face_count).allow_render_target().finish();
    const auto depth = bake.create_texture("BakeProbeDepth").extent(capture_extent).format(DEPTH_FORMAT)
        .array_layers(map.count * face_count).allow_depth_stencil().finish();
    const auto face_depth = bake.create_texture("ProbeFaceDepth").extent(capture_extent).format(DEPTH_FORMAT)
        .allow_depth_stencil().finish();
    const auto face_targets = GBufferPass::create_targets(bake, {capture_extent.width, capture_extent.height}, face_depth);

    AreaShadowMap shadows;
    if (area_shadow) {
        shadows.depth = bake.create_texture("ProbeAreaShadows").import(area_shadow, RESOURCE_STATE_SHADER_RESOURCE).finish();
        shadows.layers = area_shadow->get_info().array_layers;
    }
    lighting_->set_main_light(frame->lights.direction, frame->lights.color, frame->lights.intensity);
    lighting_->set_lights(frame->lights.additional);
    const auto projection = Math::perspective(Math::to_radians(90.0f), 1.0f, map.near_plane, map.far_plane);
    std::vector<DrawBatch> visible;
    visible.reserve(frame->batches.size());
    for (uint32_t probe = 0; probe < map.count; ++probe) {
        const auto origin = map.positions[probe].xyz();
        for (uint32_t face = 0; face < face_count; ++face) {
            const auto layer = probe * face_count + face;
            const auto view = Math::look_at(origin, origin + cube_directions[face], cube_up_axes[face]);
            const auto view_projection = view * projection;
            visible.clear();
            for (const auto& batch : frame->batches) {
                if (MeshRendererComponent::is_visible(batch, view_projection)) visible.push_back(batch);
            }
            geometry_->set_per_frame_data(view, projection, origin);
            const auto suffix = std::to_string(layer);
            const auto gbuffer = geometry_->build(bake, face_depth, visible, &face_targets, ATTACHMENT_LOAD_OP_CLEAR,
                "ProbeFaceGeometry" + suffix);
            const TextureSubresourceRange color_range{TEXTURE_ASPECT_COLOR, 0, 1, layer, 1};
            if (gbuffer) {
                lighting_->set_per_frame_data(origin, view, projection);
                lighting_->build(bake, color, *gbuffer, nullptr, nullptr, area_shadow ? &shadows : nullptr, color_range);
                bake.create_copy_pass("ProbeFaceDepthCopy" + suffix).from(face_depth, {TEXTURE_ASPECT_DEPTH, 0, 0, 1})
                    .to(depth, {TEXTURE_ASPECT_DEPTH, 0, layer, 1}).finish();
            } else {
                bake.create_render_pass("ClearEmptyProbeFace" + suffix)
                    .color(0, color, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {}, color_range)
                    .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f, 0,
                        {TEXTURE_ASPECT_DEPTH, 0, 1, layer, 1})
                    .execute([](RDGPassContext) {}).finish();
            }
        }
    }

    RHITextureRef new_color, new_depth;
    if (!bake.extract_texture(color, new_color) || !bake.extract_texture(depth, new_depth) ||
        !bake.set_texture_final_state(color, RESOURCE_STATE_SHADER_RESOURCE) ||
        !bake.set_texture_final_state(depth, RESOURCE_STATE_SHADER_RESOURCE) ||
        !execute_cubemap_capture(bake, queue) || !new_color || !new_depth) return false;
    color_ = std::move(new_color);
    depth_ = std::move(new_depth);
    area_shadow_ = area_shadow;
    cached_frame_ = frame;
    return bind();
}

} // namespace render
