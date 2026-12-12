#include "engine/function/render/render_pass/ambient_occlusion_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

namespace render {
namespace {

struct OcclusionConstants {
    Mat4 pixel_to_view;
    Vec2 projection_scale;
    float strength;
    float padding = 0.0f;
};
static_assert(sizeof(OcclusionConstants) == 80);

} // namespace

void AmbientOcclusionPass::init() {
    const auto backend = EngineContext::rhi();
    const auto load_shader = [&](const char* entry, ShaderFrequency frequency) {
        return backend->create_shader({.entry = entry, .frequency = frequency,
            .code = ShaderUtils::load_builtin_shader("ambient_occlusion", entry)});
    };
    const auto vs = load_shader("VSMain", SHADER_FREQUENCY_VERTEX);
    const auto ps = load_shader("PSMain", SHADER_FREQUENCY_FRAGMENT);
    if (!vs || !ps) return;

    RHIRootSignatureInfo layout{};
    layout.add_push_constant({.size = sizeof(OcclusionConstants), .frequency = SHADER_FREQUENCY_FRAGMENT});
    layout.add_entry_from_reflect(ps);
    root_ = backend->create_root_signature(layout);
    if (!root_) return;

    RHIGraphicsPipelineInfo info{};
    info.vertex_shader = vs;
    info.fragment_shader = ps;
    info.root_signature = root_;
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = false;
    info.depth_stencil_state.enable_depth_write = false;
    info.color_attachment_formats[0] = FORMAT_R8_UNORM;
    pipeline_ = backend->create_graphics_pipeline(info);

    if (!backend->supports_typed_texture_store(FORMAT_R8_UNORM)) return;
    const auto cs = load_shader("CSMain", SHADER_FREQUENCY_COMPUTE);
    if (!cs) return;
    RHIRootSignatureInfo compute_layout{};
    compute_layout.add_push_constant({.size = sizeof(OcclusionConstants), .frequency = SHADER_FREQUENCY_COMPUTE});
    compute_layout.add_entry_from_reflect(cs);
    compute_root_ = backend->create_root_signature(compute_layout);
    if (compute_root_) compute_pipeline_ = backend->create_compute_pipeline({cs, compute_root_});
}

RDGTextureHandle AmbientOcclusionPass::build(RDGBuilder& graph, RDGTextureHandle depth, const RenderCamera& camera,
    float strength, AmbientOcclusionMode mode) const {
    const auto full_extent = graph.get_texture_extent(depth);
    const Extent2D extent{(full_extent.width + 1) / 2, (full_extent.height + 1) / 2};
    const bool compute = mode != AmbientOcclusionMode::Graphics && compute_pipeline_;
    auto output = graph.create_texture("AmbientVisibility").extent({extent.width, extent.height, 1})
        .format(FORMAT_R8_UNORM);
    const auto visibility = (compute ? output.allow_read_write() : output.allow_render_target()).finish();
    Mat4 pixel_to_ndc = Mat4::Identity();
    const float inv_width = 1.0f / float(full_extent.width);
    const float inv_height = 1.0f / float(full_extent.height);
    pixel_to_ndc(0, 0) = 2.0f * inv_width;
    pixel_to_ndc(1, 1) = -2.0f * inv_height;
    pixel_to_ndc(3, 0) = inv_width - 1.0f;
    pixel_to_ndc(3, 1) = 1.0f - inv_height;
    const OcclusionConstants constants{pixel_to_ndc * camera.projection.inverse(),
        {camera.projection(0, 0), camera.projection(1, 1)}, strength};
    if (compute) {
        graph.create_compute_pass("AmbientOcclusion")
            .root_signature(compute_root_)
            .read(0, 0, 0, depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
            .read_write(0, 0, 0, visibility)
            .async_compute(mode == AmbientOcclusionMode::AsyncCompute, RDGAsyncComputePolicy::RequireRenderInput)
            .execute([pipeline = compute_pipeline_, extent, constants](RDGPassContext context) {
                const auto& command = context.command;
                command->set_compute_pipeline(pipeline);
                command->bind_descriptor_set(context.descriptors[0]);
                auto dispatch_constants = constants;
                command->push_constants(&dispatch_constants, sizeof(dispatch_constants), SHADER_FREQUENCY_COMPUTE);
                command->dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            }).finish();
        return visibility;
    }
    graph.create_render_pass("AmbientOcclusion")
        .root_signature(root_)
        .read(0, 0, 0, depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
        .color(0, visibility, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE)
        .execute([pipeline = pipeline_, extent, constants](RDGPassContext context) {
            const auto& command = context.command;
            command->set_graphics_pipeline(pipeline);
            command->set_viewport({0, 0}, {extent.width, extent.height});
            command->set_scissor({0, 0}, {extent.width, extent.height});
            command->bind_descriptor_set(context.descriptors[0]);
            auto draw_constants = constants;
            command->push_constants(&draw_constants, sizeof(draw_constants), SHADER_FREQUENCY_FRAGMENT);
            command->draw(3, 1, 0, 0);
        }).finish();
    return visibility;
}

} // namespace render
