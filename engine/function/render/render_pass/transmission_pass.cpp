#include "engine/function/render/render_pass/transmission_pass.h"
#include "engine/core/log/Log.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_pass/reflection_probe_cache.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cstring>

DEFINE_LOG_TAG(LogTransmission, "Transmission");

namespace render {
namespace {

constexpr uint32_t layer_count = 6;
constexpr auto draw_stages = SHADER_FREQUENCY_VERTEX | SHADER_FREQUENCY_FRAGMENT;
constexpr auto depth_format = FORMAT_D32_SFLOAT;
constexpr auto surface_format = FORMAT_R32G32_UINT;
constexpr auto color_format = FORMAT_R16G16B16A16_SFLOAT;

struct alignas(16) PeelConstants {
    Mat4 model_to_clip;
    Mat4 inverse_model;
    uint32_t medium;
    uint32_t has_previous = 0;
    uint32_t padding[2]{};
};
static_assert(sizeof(PeelConstants) == 144);

struct alignas(16) ResolveConstants {
    Mat4 view_projection;
    Mat4 inverse_view_projection;
    Vec3 eye;
    uint32_t layers;
    std::array<Vec4, ReflectionProbeMap::max_probes> probe_positions{};
    uint32_t probe_count = 0;
    float probe_near = 0.0f;
    float probe_far = 0.0f;
    float sky_intensity = 0.0f;
};
static_assert(sizeof(ResolveConstants) == 208);

struct alignas(16) Medium {
    Vec3 absorption = Vec3::Zero();
    float ior = 1.0f;
    float roughness = 0.0f;
    uint32_t priority = 0;
    uint32_t thin = 0;
    uint32_t padding = 0;
};
static_assert(sizeof(Medium) == 32);

struct SurfaceDraw {
    RHIBufferRef positions;
    RHIBufferRef normals;
    RHIBufferRef indices;
    PeelConstants constants;
    uint32_t count;
    uint32_t offset;
};

void set_extent(const RHICommandListRef& command, Extent2D extent) {
    command->set_viewport({0, 0}, {extent.width, extent.height});
    command->set_scissor({0, 0}, {extent.width, extent.height});
}

} // namespace

struct TransmissionFrame {
    std::vector<Medium> media;
    RHIBufferInfo info;
    RDGBufferHandle buffer;
};

void TransmissionPass::init() {
    const auto backend = EngineContext::rhi();
    const auto create = [&](const char* name, bool peel, RHIRootSignatureRef& root, RHIGraphicsPipelineRef& pipeline) {
        const auto vs = backend->create_shader({.entry = "VSMain", .frequency = SHADER_FREQUENCY_VERTEX,
            .code = ShaderUtils::load_builtin_shader(name, "VSMain")});
        const auto ps = backend->create_shader({.entry = "PSMain", .frequency = SHADER_FREQUENCY_FRAGMENT,
            .code = ShaderUtils::load_builtin_shader(name, "PSMain")});
        if (!vs || !ps) return;
        RHIRootSignatureInfo layout;
        layout.add_push_constant({.size = peel ? sizeof(PeelConstants) : sizeof(ResolveConstants),
            .frequency = peel ? draw_stages : SHADER_FREQUENCY_FRAGMENT});
        if (peel) layout.add_entry_from_reflect(vs);
        layout.add_entry_from_reflect(ps);
        root = backend->create_root_signature(layout);
        if (!root) return;
        RHIGraphicsPipelineInfo info{};
        info.vertex_shader = vs;
        info.fragment_shader = ps;
        info.root_signature = root;
        info.rasterizer_state.cull_mode = CULL_MODE_NONE;
        info.depth_stencil_state.enable_depth_test = peel;
        info.depth_stencil_state.enable_depth_write = peel;
        info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS;
        info.color_attachment_formats[0] = peel ? surface_format : color_format;
        if (peel) {
            info.depth_stencil_attachment_format = depth_format;
            info.vertex_input_state.vertex_elements = {
                {.stream_index = 0, .format = FORMAT_R32G32B32_SFLOAT, .semantic_name = "POSITION"},
                {.stream_index = 1, .format = FORMAT_R32G32B32_SFLOAT, .semantic_name = "NORMAL"}
            };
        }
        pipeline = backend->create_graphics_pipeline(info);
    };
    create("transmission_peel", true, peel_root_, peel_pipeline_);
    create("transmission_resolve", false, resolve_root_, resolve_pipeline_);
    sampler_ = backend->create_sampler({.address_mode_u = ADDRESS_MODE_CLAMP_TO_EDGE,
        .address_mode_v = ADDRESS_MODE_CLAMP_TO_EDGE, .address_mode_w = ADDRESS_MODE_CLAMP_TO_EDGE});
    if (!peel_pipeline_ || !resolve_pipeline_ || !sampler_) {
        ERR(LogTransmission, "Failed to initialize transmission pipelines or sampler");
    }
}

std::optional<RDGTextureHandle> TransmissionPass::build(RDGBuilder& graph, RDGTextureHandle opaque_color,
    RDGTextureHandle opaque_depth, Extent2D extent, const RenderCamera& camera, std::span<const DrawBatch> batches,
    std::shared_ptr<TransmissionFrame>& frame, const ReflectionProbeMap* probes, const FilteredEnvironment* environment,
    std::optional<RDGTextureHandle>* nearest_depth) const {
    if (!peel_pipeline_ || !resolve_pipeline_ || !sampler_) return std::nullopt;
    const auto view_projection = camera.view * camera.projection;
    auto draws = std::make_shared<std::vector<SurfaceDraw>>();
    std::vector<Medium> media(1); // Index zero is air.
    for (const auto& batch : batches) {
        if (!batch.material_snapshot || !batch.material_snapshot->transmission || !batch.vertex_buffer ||
            !batch.normal_buffer || !batch.index_buffer || !batch.index_count ||
            !MeshRendererComponent::is_visible(batch, view_projection)) continue;
        const auto& transmission = *batch.material_snapshot->transmission;
        const auto medium = static_cast<uint32_t>(media.size());
        media.push_back({transmission.absorption, transmission.ior, transmission.roughness,
            transmission.priority, uint32_t(transmission.thin)});
        draws->push_back({batch.vertex_buffer, batch.normal_buffer, batch.index_buffer,
            {batch.model_matrix * view_projection, batch.inv_model_matrix, medium}, batch.index_count, batch.index_offset});
    }
    if (draws->empty()) return opaque_color;

    const Extent3D texture_extent{extent.width, extent.height, 1};
    const auto peel_depth = graph.create_texture("TransmissionDepth").extent(texture_extent)
        .format(depth_format).array_layers(layer_count).allow_depth_stencil().finish();
    if (nearest_depth) *nearest_depth = peel_depth;
    const auto surfaces = graph.create_texture("TransmissionSurfaces").extent(texture_extent)
        .format(surface_format).array_layers(layer_count).allow_render_target().finish();
    for (uint32_t layer = 0; layer < layer_count; ++layer) {
        auto peel = graph.create_render_pass("TransmissionPeel" + std::to_string(layer))
            .root_signature(peel_root_)
            .read(0, 0, 0, opaque_depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
            .read(0, 1, 0, layer == 0 ? opaque_depth : peel_depth, VIEW_TYPE_2D_ARRAY,
                {TEXTURE_ASPECT_DEPTH, 0, 1, layer == 0 ? 0 : layer - 1, 1})
            .color(0, surfaces, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE, {},
                {TEXTURE_ASPECT_COLOR, 0, 1, layer, 1})
            .depth_stencil(peel_depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f, 0,
                {TEXTURE_ASPECT_DEPTH, 0, 1, layer, 1});
        for (const auto& draw : *draws) peel.vertex_read(draw.positions).vertex_read(draw.normals).index_read(draw.indices);
        peel.execute([draws, extent, has_previous = uint32_t(layer != 0), pipeline = peel_pipeline_](RDGPassContext context) {
            auto& command = context.command;
            command->set_graphics_pipeline(pipeline);
            set_extent(command, extent);
            command->bind_descriptor_set(context.descriptors[0]);
            for (const auto& draw : *draws) {
                command->bind_vertex_buffer(draw.positions, 0, 0);
                command->bind_vertex_buffer(draw.normals, 1, 0);
                command->bind_index_buffer(draw.indices, 0);
                auto constants = draw.constants;
                constants.has_previous = has_previous;
                command->push_constants(&constants, sizeof(constants), draw_stages);
                command->draw_indexed(draw.count, 1, draw.offset, 0, 0);
            }
        }).finish();
    }

    const RHIBufferInfo medium_info{.size = media.size() * sizeof(Medium), .stride = sizeof(Medium),
        .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER};
    const auto medium_buffer = graph.create_buffer("TransmissionMedia").import(medium_info, RESOURCE_STATE_COMMON).finish();
    frame = std::make_shared<TransmissionFrame>(TransmissionFrame{std::move(media), medium_info, medium_buffer});
    const auto result = graph.create_texture("SceneTransmissionHDR").extent(texture_extent)
        .format(color_format).allow_render_target().finish();
    ResolveConstants view{view_projection, view_projection.inverse(), camera.position, layer_count};
    uint32_t probe_layers = 1;
    if (probes) {
        view.probe_positions = probes->positions;
        view.probe_count = probes->count;
        view.probe_near = probes->near_plane;
        view.probe_far = probes->far_plane;
        probe_layers = probes->count * 6;
    }
    auto sky = opaque_color;
    uint32_t sky_mips = 1, sky_layers = 1;
    if (environment && environment->specular) {
        sky = graph.create_texture("TransmissionSky").import(environment->specular, RESOURCE_STATE_SHADER_RESOURCE).finish();
        const auto& info = environment->specular->get_info();
        sky_mips = info.mip_levels;
        sky_layers = info.array_layers;
        view.sky_intensity = environment->intensity;
    }
    graph.create_render_pass("TransmissionResolve")
        .root_signature(resolve_root_)
        .read(0, 0, 0, opaque_color)
        .read(0, 1, 0, opaque_depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
        .read(0, 2, 0, peel_depth, VIEW_TYPE_2D_ARRAY, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, layer_count})
        .read(0, 3, 0, surfaces, VIEW_TYPE_2D_ARRAY, {TEXTURE_ASPECT_COLOR, 0, 1, 0, layer_count})
        .read(0, 4, 0, medium_buffer, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 5, 0, probes ? probes->color : opaque_color, VIEW_TYPE_2D_ARRAY,
            {TEXTURE_ASPECT_COLOR, 0, 1, 0, probe_layers})
        .read(0, 6, 0, probes ? probes->depth : opaque_depth, VIEW_TYPE_2D_ARRAY,
            {TEXTURE_ASPECT_DEPTH, 0, 1, 0, probe_layers})
        .read(0, 7, 0, sky, VIEW_TYPE_2D_ARRAY, {TEXTURE_ASPECT_COLOR, 0, sky_mips, 0, sky_layers})
        .color(0, result, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE)
        .execute([pipeline = resolve_pipeline_, sampler = sampler_, extent, view](RDGPassContext context) {
            auto& command = context.command;
            command->set_graphics_pipeline(pipeline);
            set_extent(command, extent);
            const auto& descriptors = context.descriptors[0];
            descriptors->write_sampler(0, sampler);
            command->bind_descriptor_set(descriptors);
            auto constants = view;
            command->push_constants(&constants, sizeof(constants), SHADER_FREQUENCY_FRAGMENT);
            command->draw(3, 1, 0, 0);
        }).finish();
    return result;
}

bool TransmissionPass::prepare(const TransmissionFrame& frame, RDGExecution& execution) const {
    const auto buffer = EngineContext::rhi()->create_buffer(frame.info);
    if (!buffer) return false;
    void* mapped = buffer->map();
    if (!mapped) return false;
    std::memcpy(mapped, frame.media.data(), frame.info.size);
    buffer->unmap_written_range(0, frame.info.size);
    return execution.bind_external_buffer(frame.buffer, buffer);
}

} // namespace render
