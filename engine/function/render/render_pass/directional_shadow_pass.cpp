#include "engine/function/render/render_pass/directional_shadow_pass.h"
#include "engine/core/utils/cpu_profiler.h"
#include "engine/core/utils/profile_probe.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_pass/g_buffer_pass.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace render {
namespace {

constexpr uint32_t shadow_size = virtual_shadow_size;
constexpr RHITextureInfo fallback_depth_info{.format = FORMAT_D32_SFLOAT, .extent = {shadow_size, shadow_size, 1},
    .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_DEPTH_STENCIL};
constexpr float receiver_distance = 45.0f;
constexpr float caster_distance = 75.0f;
constexpr auto draw_frequency = SHADER_FREQUENCY_VERTEX | SHADER_FREQUENCY_FRAGMENT;

struct alignas(16) ShadowDrawConstants {
    Mat4 model_to_light_clip;
    float alpha_clip;
    float padding[3]{};
};

bool can_cache_caster(const ShadowCaster& caster) {
    const auto immutable_geometry = [](const RHIBufferRef& buffer) {
        return !buffer || (buffer->get_info().memory_usage == MEMORY_USAGE_GPU_ONLY &&
            !(buffer->get_info().type & (RESOURCE_TYPE_RW_BUFFER | RESOURCE_TYPE_RW_TEXEL_BUFFER)));
    };
    return immutable_geometry(caster.positions) && immutable_geometry(caster.indices) && immutable_geometry(caster.texcoords) &&
        (!caster.albedo || !(caster.albedo->get_info().type &
            (RESOURCE_TYPE_RW_TEXTURE | RESOURCE_TYPE_RENDER_TARGET | RESOURCE_TYPE_DEPTH_STENCIL)));
}

bool same_caster(const ShadowCaster& a, const ShadowCaster& b) {
    const auto same_point = [](const Vec3& left, const Vec3& right) {
        return left.x == right.x && left.y == right.y && left.z == right.z;
    };
    return a.positions == b.positions && a.indices == b.indices && a.texcoords == b.texcoords && a.albedo == b.albedo &&
        a.model == b.model && same_point(a.bounds.min, b.bounds.min) && same_point(a.bounds.max, b.bounds.max) &&
        a.count == b.count && a.offset == b.offset && a.alpha_clip == b.alpha_clip;
}

Mat4 shadow_view_projection(const RenderCamera& camera, Vec3 direction) {
    const Vec3 up = std::abs(direction.y) > 0.98f ? Vec3::UnitZ() : Vec3::UnitY();
    const Mat4 light_view = Math::look_at(Vec3::Zero(), direction, up);
    const Mat4 clip_to_light = (camera.view * camera.projection).inverse() * light_view;
    const float far_distance = std::min(camera.far_plane, std::max(receiver_distance, camera.near_plane + 0.1f));
    const Vec4 far_clip = Vec4(0, 0, far_distance, 1) * camera.projection;
    const float infinity = std::numeric_limits<float>::infinity();
    Vec3 minimum(infinity, infinity, infinity);
    Vec3 maximum(-infinity, -infinity, -infinity);
    for (float z : {0.0f, far_clip.z / far_clip.w}) {
        for (float y : {-1.0f, 1.0f}) {
            for (float x : {-1.0f, 1.0f}) {
                const Vec4 corner = Vec4(x, y, z, 1) * clip_to_light;
                const Vec3 point(corner.x / corner.w, corner.y / corner.w, corner.z / corner.w);
                minimum = {std::min(minimum.x, point.x), std::min(minimum.y, point.y), std::min(minimum.z, point.z)};
                maximum = {std::max(maximum.x, point.x), std::max(maximum.y, point.y), std::max(maximum.z, point.z)};
            }
        }
    }
    // Fit XY to visible receivers, but include geometry toward the light beyond the camera frustum.
    const float half_extent = std::ceil(0.5f * std::max(maximum.x - minimum.x, maximum.y - minimum.y)) + 1.0f;
    const float texel = 2.0f * half_extent / shadow_size;
    const float center_x = std::round(0.5f * (minimum.x + maximum.x) / texel) * texel;
    const float center_y = std::round(0.5f * (minimum.y + maximum.y) / texel) * texel;
    return light_view * Math::ortho(center_x - half_extent, center_x + half_extent,
        center_y - half_extent, center_y + half_extent, minimum.z - caster_distance, maximum.z + 2.0f);
}

VirtualShadowClipmap shadow_clipmap(const RenderCamera& camera, Vec3 direction) {
    const Vec3 up = std::abs(direction.y) > 0.98f ? Vec3::UnitZ() : Vec3::UnitY();
    const Mat4 light_view = Math::look_at(Vec3::Zero(), direction, up);
    const Vec4 center = Vec4(camera.position.x, camera.position.y, camera.position.z, 1.0f) * light_view;
    constexpr float near_half_extent = 40.0f;
    constexpr float far_half_extent = near_half_extent * 2.0f;
    constexpr float depth_slab = 64.0f;
    const float depth_anchor = std::floor(center.z / depth_slab) * depth_slab;
    const float near_depth = depth_anchor - far_half_extent - caster_distance;
    const float far_depth = depth_anchor + depth_slab + far_half_extent + 2.0f;
    VirtualShadowClipmap result;
    constexpr std::array half_extents{near_half_extent, far_half_extent};
    for (uint32_t level = 0; level < virtual_shadow_level_count; ++level) {
        const float span = half_extents[level] * 2.0f;
        const float page_span = span / virtual_shadow_pages_per_axis;
        constexpr int32_t half_pages = virtual_shadow_pages_per_axis / 2;
        auto& entry = result[level];
        entry.page_origin = {int32_t(std::floor(center.x / page_span)) - half_pages,
            int32_t(std::floor(-center.y / page_span)) - half_pages};
        const float left = float(entry.page_origin[0]) * page_span;
        const float top = -float(entry.page_origin[1]) * page_span;
        entry.view_projection = light_view * Math::ortho(left, left + span, top - span, top, near_depth, far_depth);
    }
    return result;
}

} // namespace

struct DirectionalShadowFallbackFrame {
    RDGTextureHandle depth;
    RDGRenderPassHandle pass;
    Mat4 view_projection;
    std::vector<ShadowCaster> casters;
};

bool DirectionalShadowFallbackCache::prepare(const DirectionalShadowFallbackFrame& frame, RDGExecution& execution,
    const RHIBackendRef& backend) {
    ProfileCaptureScope scope("VirtualShadowFallbackCachePrepare");
    // A failed frame can leave the texture's contents and state unknown.
    if (!submitted_frame_) depth_.reset();
    if (!depth_) depth_ = backend->create_texture(fallback_depth_info);
    if (!depth_ || !execution.bind_external_texture(frame.depth, depth_)) return false;

    if (submitted_frame_ && submitted_frame_->view_projection == frame.view_projection &&
        std::ranges::equal(submitted_frame_->casters, frame.casters, same_caster)) {
        size_t index = 0;
        const bool unchanged = std::ranges::all_of(frame.casters, [&](const auto& caster) {
            return !caster.albedo || albedo_revisions_[index++] == caster.albedo->copy_revision();
        });
        if (unchanged && execution.reuse_imported_outputs(frame.pass)) return true;
    }

    // Main-queue ordering protects the previous readers when a miss overwrites the map.
    submitted_frame_.reset();
    albedo_revisions_.clear();
    for (const auto& caster : frame.casters) {
        if (caster.albedo) albedo_revisions_.push_back(caster.albedo->copy_revision());
    }
    return true;
}

void DirectionalShadowFallbackCache::publish_submitted(const std::shared_ptr<const DirectionalShadowFallbackFrame>& frame) {
    if (frame && !submitted_frame_) submitted_frame_ = frame;
}

void DirectionalShadowFallbackCache::clear() {
    depth_.reset();
    submitted_frame_.reset();
    albedo_revisions_.clear();
}

void ShadowMapRasterizer::init() {
    const auto backend = EngineContext::rhi();
    const auto shader = [&](const char* entry, ShaderFrequency frequency) {
        return backend->create_shader({.entry = entry, .frequency = frequency,
            .code = ShaderUtils::load_builtin_shader("directional_shadow", entry)});
    };
    const auto vertex = shader("VSMain", SHADER_FREQUENCY_VERTEX);
    const auto masked_vertex = shader("MaskedVS", SHADER_FREQUENCY_VERTEX);
    const auto masked_fragment = shader("MaskedPS", SHADER_FREQUENCY_FRAGMENT);
    if (!vertex || !masked_vertex || !masked_fragment) return;
    RHIRootSignatureInfo root_info{};
    root_info.add_push_constant({.size = sizeof(ShadowDrawConstants), .frequency = draw_frequency, .binding = 0});
    root_info.add_entry_from_reflect(vertex);
    const auto opaque_root = backend->create_root_signature(root_info);
    if (!opaque_root) return;
    root_info.add_entry_from_reflect(masked_vertex);
    root_info.add_entry_from_reflect(masked_fragment);
    root_ = backend->create_root_signature(root_info);
    if (!root_) return;
    descriptors_ = root_->create_descriptor_set(0);
    if (!descriptors_) return;

    RHIGraphicsPipelineInfo info{};
    info.root_signature = opaque_root;
    info.vertex_shader = vertex;
    info.vertex_input_state.vertex_elements = {
        {.stream_index = 0, .format = FORMAT_R32G32B32_SFLOAT, .semantic_name = "POSITION"}
    };
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = true;
    info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS;
    info.depth_stencil_attachment_format = FORMAT_D32_SFLOAT;
    pipeline_ = backend->create_graphics_pipeline(info);
    info.root_signature = root_;
    info.vertex_shader = masked_vertex;
    info.fragment_shader = masked_fragment;
    info.vertex_input_state.vertex_elements.push_back(
        {.stream_index = 1, .format = FORMAT_R32G32_SFLOAT, .semantic_name = "TEXCOORD"});
    masked_pipeline_ = backend->create_graphics_pipeline(info);
    sampler_ = GBufferPass::create_material_sampler();
}

std::vector<ShadowCaster> ShadowMapRasterizer::collect_casters(std::span<const DrawBatch> batches,
    const GpuClusterPass* clustered) {
    std::vector<ShadowCaster> casters;
    casters.reserve(batches.size());
    for (const auto& batch : batches) {
        if (!batch.vertex_buffer || !batch.index_buffer || !batch.index_count) continue;
        if (clustered && clustered->can_cast_directional_shadow(batch)) continue;
        const auto& material = batch.material_snapshot;
        if (material && !material->cast_shadow) continue;
        const auto pbr = material && material->pbr ? &*material->pbr : nullptr;
        if (!pbr && material && !material->use_for_depth_pass) continue;
        const float alpha = pbr && material->textures[0] && batch.texcoord_buffer ? pbr->alpha_clip : 0.0f;
        casters.push_back({batch.vertex_buffer, alpha > 0.0f ? batch.texcoord_buffer : nullptr, batch.index_buffer,
            alpha > 0.0f ? material->textures[0] : nullptr, batch.model_matrix, batch.bounds,
            batch.index_count, batch.index_offset, alpha});
    }
    return casters;
}

RDGRenderPassHandle ShadowMapRasterizer::add_depth_pass(RDGBuilder& graph, std::string name, RDGTextureHandle depth,
    uint32_t size, uint32_t layer, const Mat4& view_projection, std::span<const ShadowCaster> casters,
    AttachmentLoadOp load) const {
    auto pass = graph.create_render_pass(std::move(name)).root_signature(root_).descriptor_set(0, descriptors_)
        .depth_stencil(depth, load, ATTACHMENT_STORE_OP_STORE, 1.0f, 0,
            {TEXTURE_ASPECT_DEPTH, 0, 1, layer, 1});
    struct Draw {
        RHIBufferRef positions, texcoords, indices;
        uint32_t count, offset;
        ShadowDrawConstants constants;
        std::optional<RDGSampledViewHandle> albedo;
    };
    std::vector<Draw> draws;
    for (const auto& caster : casters) {
        const auto model_to_clip = caster.model * view_projection;
        if (!MeshRendererComponent::is_visible(caster.bounds, model_to_clip)) continue;
        std::optional<RDGSampledViewHandle> albedo;
        if (caster.albedo) {
            albedo = pass.sample_view(caster.albedo);
            pass.vertex_read(caster.texcoords);
        }
        pass.vertex_read(caster.positions).index_read(caster.indices);
        draws.push_back({caster.positions, caster.texcoords, caster.indices, caster.count,
            caster.offset, {model_to_clip, caster.alpha_clip}, albedo});
    }
    return pass.execute([draws = std::move(draws), pipeline = pipeline_, masked = masked_pipeline_,
                     sampler = sampler_, size](RDGPassContext context) {
        if (draws.empty()) return;
        auto& command = context.command;
        const auto& descriptors = context.descriptors[0];
        descriptors->write_sampler(0, sampler);
        command->set_viewport({0, 0}, {size, size});
        command->set_scissor({0, 0}, {size, size});
        RHIGraphicsPipelineRef current_pipeline;
        std::optional<uint32_t> bound_albedo;
        for (const auto& draw : draws) {
            const auto& next_pipeline = draw.albedo ? masked : pipeline;
            if (next_pipeline != current_pipeline) {
                command->set_graphics_pipeline(next_pipeline);
                current_pipeline = next_pipeline;
                bound_albedo.reset();
            }
            if (draw.albedo) {
                if (bound_albedo != draw.albedo->index) {
                    descriptors->update_descriptor({.binding = 0, .resource_type = RESOURCE_TYPE_TEXTURE,
                        .texture_view = context.sampled_view(*draw.albedo)});
                    command->bind_descriptor_set(descriptors);
                    bound_albedo = draw.albedo->index;
                }
                command->bind_vertex_buffer(draw.texcoords, 1, 0);
            }
            auto constants = draw.constants;
            command->push_constants(&constants, sizeof(constants), draw_frequency);
            command->bind_vertex_buffer(draw.positions, 0, 0);
            command->bind_index_buffer(draw.indices, 0);
            command->draw_indexed(draw.count, 1, draw.offset, 0, 0);
        }
    }).finish();
}

std::optional<DirectionalShadowMap> ShadowMapRasterizer::build_directional(RDGBuilder& graph,
    std::span<const DrawBatch> batches, const RenderCamera& camera, Vec3 light_direction,
    const GpuClusterPass* clusters, GpuClusterFrame* cluster_frame, bool virtual_shadow, bool cache_virtual_fallback) const {
    if (!is_ready() || batches.empty() || light_direction.squared_length() < 1e-8f) return std::nullopt;
    CPU_PROFILE_SCOPE("DirectionalShadowBuild");
    const auto direction = light_direction.normalized();
    std::optional<VirtualShadowClipmap> clipmap;
    if (virtual_shadow) clipmap = shadow_clipmap(camera, direction);
    const auto view_projection = clipmap ? clipmap->back().view_projection : shadow_view_projection(camera, direction);
    auto depth_builder = graph.create_texture("DirectionalShadowDepth");
    std::vector<ShadowCaster> casters;
    if (virtual_shadow) casters = collect_casters(batches, clusters);
    const bool persistent = virtual_shadow && cache_virtual_fallback && std::ranges::all_of(casters, can_cache_caster);
    const auto depth = persistent ? depth_builder.import(fallback_depth_info, RESOURCE_STATE_COMMON).finish() :
        depth_builder.extent(fallback_depth_info.extent).format(fallback_depth_info.format).allow_depth_stencil().finish();
    if (persistent && !graph.set_texture_final_state(depth, RESOURCE_STATE_COMMON)) return std::nullopt;
    const bool indirect = !virtual_shadow && clusters && cluster_frame &&
        clusters->add_directional_shadow(graph, *cluster_frame, depth, shadow_size, view_projection);
    if (!virtual_shadow) casters = collect_casters(batches, indirect ? clusters : nullptr);
    std::shared_ptr<const DirectionalShadowFallbackFrame> fallback;
    if (!indirect || !casters.empty()) {
        const char* pass_name = virtual_shadow ? "VirtualShadowFallback" : indirect ? "DirectionalShadowFallback" : "DirectionalShadow";
        const auto pass = add_depth_pass(graph, pass_name, depth, shadow_size, 0,
            view_projection, casters, indirect ? ATTACHMENT_LOAD_OP_LOAD : ATTACHMENT_LOAD_OP_CLEAR);
        if (persistent) fallback = std::make_shared<DirectionalShadowFallbackFrame>(depth, pass, view_projection, std::move(casters));
    }
    return DirectionalShadowMap{depth, view_projection, std::nullopt, clipmap, std::move(fallback)};
}

} // namespace render
