#include "engine/function/render/render_pass/temporal_aa_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cmath>

namespace render {
namespace {

constexpr RHIFormat history_format = FORMAT_R16G16B16A16_SFLOAT;

float halton(unsigned index, unsigned base) {
    float value = 0.0f;
    float place = 1.0f;
    for (; index; index /= base) {
        place /= static_cast<float>(base);
        value += static_cast<float>(index % base) * place;
    }
    return value;
}

RHITextureInfo history_texture_info(Extent2D extent) {
    return RHITextureInfo{
        .format = history_format,
        .extent = {extent.width, extent.height, 1},
        .array_layers = 1,
        .mip_levels = 1,
        .memory_usage = MEMORY_USAGE_GPU_ONLY,
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET,
    };
}

} // namespace

std::vector<Vec2> TemporalAAPass::default_jitter_pattern() {
    std::vector<Vec2> pattern;
    pattern.reserve(8);
    // Camera jitter is defined opposite to the displacement of projected geometry.
    for (unsigned i = 1; i <= 8; ++i) {
        pattern.emplace_back(0.5f - halton(i, 2), 0.5f - halton(i, 3));
    }
    return pattern;
}

bool TemporalAAPass::init() {
    const auto backend = EngineContext::rhi();
    if (!backend) return false;

    const auto vs = backend->create_shader({.entry = "VSMain", .frequency = SHADER_FREQUENCY_VERTEX,
        .code = ShaderUtils::load_builtin_shader("temporal_aa", "VSMain")});
    const auto ps = backend->create_shader({.entry = "PSMain", .frequency = SHADER_FREQUENCY_FRAGMENT,
        .code = ShaderUtils::load_builtin_shader("temporal_aa", "PSMain")});
    const auto opaque_ps = backend->create_shader({.entry = "PSOpaqueMain", .frequency = SHADER_FREQUENCY_FRAGMENT,
        .code = ShaderUtils::load_builtin_shader("temporal_aa", "PSOpaqueMain")});
    if (!vs || !ps || !opaque_ps) return false;

    RHIRootSignatureInfo root;
    root.add_push_constant({.size = sizeof(TemporalAAFrame::Constants), .frequency = SHADER_FREQUENCY_FRAGMENT});
    root.add_entry_from_reflect(ps);
    root_ = backend->create_root_signature(root);
    if (!root_) return false;

    RHIRootSignatureInfo opaque_root;
    opaque_root.add_push_constant({.size = sizeof(TemporalAAFrame::Constants), .frequency = SHADER_FREQUENCY_FRAGMENT});
    opaque_root.add_entry_from_reflect(opaque_ps);
    opaque_root_ = backend->create_root_signature(opaque_root);
    if (!opaque_root_) return false;

    RHIGraphicsPipelineInfo info{};
    info.vertex_shader = vs;
    info.fragment_shader = ps;
    info.root_signature = root_;
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = false;
    info.depth_stencil_state.enable_depth_write = false;
    info.color_attachment_formats[0] = history_format;
    pipeline_ = backend->create_graphics_pipeline(info);
    if (!pipeline_) return false;

    info.fragment_shader = opaque_ps;
    info.root_signature = opaque_root_;
    opaque_pipeline_ = backend->create_graphics_pipeline(info);
    if (!opaque_pipeline_) return false;

    sampler_ = backend->create_sampler({
        .min_filter = FILTER_TYPE_LINEAR,
        .mag_filter = FILTER_TYPE_LINEAR,
        .address_mode_u = ADDRESS_MODE_CLAMP_TO_EDGE,
        .address_mode_v = ADDRESS_MODE_CLAMP_TO_EDGE,
    });
    return is_ready();
}

bool TemporalAAPass::is_ready() const {
    return pipeline_ && opaque_pipeline_ && sampler_;
}

std::shared_ptr<TemporalAAFrame> TemporalAAPass::build(RDGBuilder& graph, RDGTextureHandle color, RDGTextureHandle depth,
    std::optional<RDGTextureHandle> transmission_depth, Extent2D extent, const Mat4& inverse_view_projection,
    const Mat4& previous_view_projection, Vec3 camera_position, Vec2 camera_jitter,
    bool reset, uint64_t frame_id, float exposure_ev) const {
    if (!is_ready() || !extent.width || !extent.height) return nullptr;

    const auto info = history_texture_info(extent);
    const auto previous_history = graph.create_texture("TAAHistoryPrev").import(info, RESOURCE_STATE_COMMON).finish();
    const auto output = graph.create_texture("TAAHistoryCurr").import(info, RESOURCE_STATE_COMMON).finish();
    if (!graph.set_texture_final_state(previous_history, RESOURCE_STATE_COMMON) ||
        !graph.set_texture_final_state(output, RESOURCE_STATE_COMMON)) {
        return nullptr;
    }

    const float exposure_scale = std::clamp(std::exp2(exposure_ev), 1e-4f, 1e4f);
    // Detect an exact stationary camera on CPU so far-depth float32 matrix inversion noise
    // cannot synthesize spurious subpixel motion vectors on static geometry.
    bool camera_static = false;
    if (!reset) {
        Mat4 jitter_translation = Mat4::Identity();
        jitter_translation(3, 0) = -2.0f * camera_jitter.x / static_cast<float>(extent.width);
        jitter_translation(3, 1) = 2.0f * camera_jitter.y / static_cast<float>(extent.height);
        const Mat4 product = inverse_view_projection * (previous_view_projection * jitter_translation);
        float max_err = 0.0f;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                const float expected = (r == c) ? 1.0f : 0.0f;
                max_err = std::max(max_err, std::abs(product(r, c) - expected));
            }
        }
        camera_static = max_err < 2e-3f;
    }
    const uint32_t flags = (reset ? 1u : 0u) | (camera_static ? 2u : 0u);
    auto constants = std::make_shared<TemporalAAFrame::Constants>(TemporalAAFrame::Constants{
        inverse_view_projection,
        previous_view_projection,
        camera_position,
        flags,
        {float(extent.width), float(extent.height)},
        camera_jitter,
        exposure_scale,
    });

    const bool use_transmission = transmission_depth.has_value();
    const TextureSubresourceRange depth_range{TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1};
    auto pass = graph.create_render_pass("TemporalAA")
        .root_signature(use_transmission ? root_ : opaque_root_)
        .read(0, 0, 0, color)
        .read(0, 1, 0, previous_history)
        .read(0, 2, 0, depth, VIEW_TYPE_2D, depth_range)
        .color(0, output, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE);
    if (use_transmission) {
        pass.read(0, 3, 0, *transmission_depth, VIEW_TYPE_2D_ARRAY, depth_range);
    }
    pass.execute([pipeline = use_transmission ? pipeline_ : opaque_pipeline_, sampler = sampler_, extent, constants](RDGPassContext context) {
            auto& command = context.command;
            command->set_graphics_pipeline(pipeline);
            command->set_viewport({0, 0}, {extent.width, extent.height});
            command->set_scissor({0, 0}, {extent.width, extent.height});
            context.descriptors[0]->write_sampler(0, sampler);
            command->bind_descriptor_set(context.descriptors[0], 0);
            auto draw_constants = *constants;
            command->push_constants(&draw_constants, sizeof(draw_constants), SHADER_FREQUENCY_FRAGMENT);
            command->draw(3, 1, 0, 0);
        }).finish();

    return std::make_shared<TemporalAAFrame>(TemporalAAFrame{
        previous_history,
        output,
        extent,
        frame_id,
        std::move(constants),
    });
}

bool TemporalAAPass::prepare(TemporalAAFrame& frame, RDGExecution& execution) {
    const auto backend = EngineContext::rhi();
    if (!backend || !frame.constants || !frame.extent.width || !frame.extent.height) return false;

    if (!history_textures_[0] || history_extent_ != frame.extent) {
        const auto info = history_texture_info(frame.extent);
        std::array textures{backend->create_texture(info), backend->create_texture(info)};
        if (!textures[0] || !textures[1]) return false;
        history_textures_ = std::move(textures);
        history_extent_ = frame.extent;
        history_read_index_ = 0;
        history_frame_id_.reset();
    }

    if (!execution.bind_external_texture(frame.previous_history, history_textures_[history_read_index_]) ||
        !execution.bind_external_texture(frame.output, history_textures_[history_read_index_ ^ 1])) {
        return false;
    }

    const bool contiguous = history_frame_id_.has_value() && frame.frame_id != UINT64_MAX &&
        *history_frame_id_ + 1 == frame.frame_id;
    if (!contiguous) frame.constants->reset = 1;
    return true;
}

void TemporalAAPass::publish_history(const TemporalAAFrame& frame) {
    history_read_index_ ^= 1;
    history_frame_id_ = frame.frame_id;
}

void TemporalAAPass::reset_history() {
    history_frame_id_.reset();
    history_read_index_ = 0;
}

} // namespace render
