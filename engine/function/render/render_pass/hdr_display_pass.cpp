#include "engine/function/render/render_pass/hdr_display_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"

#include <algorithm>

namespace render {
namespace {

struct DisplayConstants {
    float exposure_ev;
    uint32_t sample_scale;
    float sharpen_strength;
    float padding = 0.0f;
};
static_assert(sizeof(DisplayConstants) == 16);

} // namespace

void HDRDisplayPass::init(RHIFormat output_format) {
    const auto backend = EngineContext::rhi();
    const auto vs = backend->create_shader({.entry = "VSMain", .frequency = SHADER_FREQUENCY_VERTEX,
        .code = ShaderUtils::load_builtin_shader("hdr_display", "VSMain")});
    const auto ps = backend->create_shader({.entry = "PSMain", .frequency = SHADER_FREQUENCY_FRAGMENT,
        .code = ShaderUtils::load_builtin_shader("hdr_display", "PSMain")});
    if (!vs || !ps) return;
    RHIRootSignatureInfo root;
    root.add_push_constant({.size = sizeof(DisplayConstants), .frequency = SHADER_FREQUENCY_FRAGMENT});
    root.add_entry_from_reflect(ps);
    root_ = backend->create_root_signature(root);
    if (!root_) return;
    RHIGraphicsPipelineInfo info{};
    info.vertex_shader = vs;
    info.fragment_shader = ps;
    info.root_signature = root_;
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = false;
    info.depth_stencil_state.enable_depth_write = false;
    info.color_attachment_formats[0] = output_format;
    pipeline_ = backend->create_graphics_pipeline(info);
}

bool HDRDisplayPass::build(RDGBuilder& graph, RDGTextureHandle scene, RDGTextureHandle output,
    Extent2D extent, float exposure_ev, bool supersample, float sharpen_strength) const {
    if (!pipeline_) return false;
    const float clamped_sharpen = supersample ? 0.0f : std::clamp(sharpen_strength, 0.0f, 1.0f);
    graph.create_render_pass("HDRDisplay")
        .root_signature(root_)
        .read(0, 0, 0, scene)
        .color(0, output, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE)
        .execute([pipeline = pipeline_, extent,
            constants = DisplayConstants{exposure_ev, supersample ? 2u : 1u, clamped_sharpen}](RDGPassContext context) {
            auto& command = context.command;
            command->set_graphics_pipeline(pipeline);
            command->set_viewport({0, 0}, {extent.width, extent.height});
            command->set_scissor({0, 0}, {extent.width, extent.height});
            command->bind_descriptor_set(context.descriptors[0]);
            auto draw_constants = constants;
            command->push_constants(&draw_constants, sizeof(draw_constants), SHADER_FREQUENCY_FRAGMENT);
            command->draw(3, 1, 0, 0);
        }).finish();
    return true;
}

} // namespace render
