#include "engine/function/render/render_pass/diffuse_bounce_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

namespace render {
namespace {

struct BounceConstants {
    Mat4 view_projection;
    Mat4 inverse_view_projection;
    float depth_scale;
    float depth_offset;
    float strength;
    float padding = 0.0f;
};
static_assert(sizeof(BounceConstants) == 144);

void draw_fullscreen(RDGPassContext context, const RHIGraphicsPipelineRef& pipeline, Extent2D extent,
    BounceConstants constants) {
    const auto& command = context.command;
    command->set_graphics_pipeline(pipeline);
    command->set_viewport({0, 0}, {extent.width, extent.height});
    command->set_scissor({0, 0}, {extent.width, extent.height});
    command->bind_descriptor_set(context.descriptors[0]);
    command->push_constants(&constants, sizeof(constants), SHADER_FREQUENCY_FRAGMENT);
    command->draw(3, 1, 0, 0);
}

} // namespace

void DiffuseBouncePass::init() {
    const auto backend = EngineContext::rhi();
    const auto vs = backend->create_shader({.entry = "VSMain", .frequency = SHADER_FREQUENCY_VERTEX,
        .code = ShaderUtils::load_builtin_shader("diffuse_bounce", "VSMain")});
    if (!vs) return;
    const auto create = [&](const char* entry, RHIRootSignatureRef& root, RHIGraphicsPipelineRef& pipeline) {
        const auto ps = backend->create_shader({.entry = entry, .frequency = SHADER_FREQUENCY_FRAGMENT,
            .code = ShaderUtils::load_builtin_shader("diffuse_bounce", entry)});
        if (!ps) return;
        RHIRootSignatureInfo layout;
        layout.add_push_constant({.size = sizeof(BounceConstants), .frequency = SHADER_FREQUENCY_FRAGMENT});
        layout.add_entry_from_reflect(ps);
        root = backend->create_root_signature(layout);
        if (!root) return;
        RHIGraphicsPipelineInfo info{};
        info.vertex_shader = vs;
        info.fragment_shader = ps;
        info.root_signature = root;
        info.rasterizer_state.cull_mode = CULL_MODE_NONE;
        info.depth_stencil_state.enable_depth_test = false;
        info.depth_stencil_state.enable_depth_write = false;
        info.color_attachment_formats[0] = HDR_COLOR_FORMAT;
        pipeline = backend->create_graphics_pipeline(info);
    };
    create("GatherPSMain", gather_root_, gather_pipeline_);
    create("CompositePSMain", composite_root_, composite_pipeline_);
}

void DiffuseBouncePass::build(RDGBuilder& graph, RDGTextureHandle direct, RDGTextureHandle output,
    const GBufferOutputHandles& gbuffer, Extent2D extent, const RenderCamera& camera, float strength) const {
    const Extent2D half_extent{(extent.width + 1) / 2, (extent.height + 1) / 2};
    const auto bounce = graph.create_texture("DiffuseBounceRadiance").extent({half_extent.width, half_extent.height, 1})
        .format(HDR_COLOR_FORMAT).allow_render_target().finish();
    const auto view_projection = camera.view * camera.projection;
    const float depth_scale = camera.far_plane / (camera.far_plane - camera.near_plane);
    const BounceConstants constants{view_projection, view_projection.inverse(), depth_scale,
        -camera.near_plane * depth_scale, strength};
    const TextureSubresourceRange depth_range{TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1};
    graph.create_render_pass("DiffuseBounceGather")
        .root_signature(gather_root_)
        .read(0, 0, 0, direct)
        .read(0, 1, 0, gbuffer.depth, VIEW_TYPE_2D, depth_range)
        .read(0, 2, 0, gbuffer.normal_roughness)
        .color(0, bounce, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE)
        .execute([pipeline = gather_pipeline_, half_extent, constants](RDGPassContext context) {
            draw_fullscreen(context, pipeline, half_extent, constants);
        }).finish();
    graph.create_render_pass("DiffuseBounceComposite")
        .root_signature(composite_root_)
        .read(0, 0, 0, direct)
        .read(0, 1, 0, gbuffer.depth, VIEW_TYPE_2D, depth_range)
        .read(0, 2, 0, gbuffer.normal_roughness)
        .read(0, 3, 0, gbuffer.albedo_ao)
        .read(0, 4, 0, gbuffer.material)
        .read(0, 5, 0, bounce)
        .color(0, output, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE)
        .execute([pipeline = composite_pipeline_, extent, constants](RDGPassContext context) {
            draw_fullscreen(context, pipeline, extent, constants);
        }).finish();
}

} // namespace render
