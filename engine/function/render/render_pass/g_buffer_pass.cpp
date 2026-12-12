#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_pass/g_buffer_pass.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/render/render_system/render_mesh_manager.h"
#include "engine/function/render/rhi/rhi_command_list.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/core/log/Log.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

DEFINE_LOG_TAG(LogGBufferPass, "GBufferPass");

namespace render {
namespace {

struct GBufferCullInput {
    Mat4 model;
    Vec3 bounds_min;
    uint32_t index_count;
    Vec3 bounds_max;
    uint32_t first_index;
};
static_assert(sizeof(GBufferCullInput) == 96);

struct GBufferCullFrame {
    Mat4 view;
    Mat4 projection;
    Extent2D extent;
    uint32_t draw_count;
    uint32_t padding;
};
static_assert(sizeof(GBufferCullFrame) == 144);

struct GBufferCullArguments {
    RHIIndexedIndirectCommand draw;
    uint32_t command_count;
};
static_assert(sizeof(GBufferCullArguments) == 24 && offsetof(GBufferCullArguments, command_count) == 20);

constexpr uint32_t cull_threads = 64;
constexpr uint32_t max_cull_draws = 65535 * cull_threads;

}

GBufferPass::GBufferPass() = default;

GBufferPass::~GBufferPass() {
    if (pipeline_) pipeline_->destroy();
    if (double_sided_pipeline_) double_sided_pipeline_->destroy();
    if (front_cull_pipeline_) front_cull_pipeline_->destroy();
    if (root_signature_) root_signature_->destroy();
    if (per_frame_buffer_) per_frame_buffer_->destroy();
    if (default_sampler_) default_sampler_->destroy();
}

void GBufferPass::init() {
    INFO(LogGBufferPass, "Initializing GBufferPass...");
    
    create_shaders();
    if (!vertex_shader_ || !fragment_shader_) {
        ERR(LogGBufferPass, "Failed to create shaders");
        return;
    }
    
    create_uniform_buffers();
    if (!per_frame_buffer_) {
        ERR(LogGBufferPass, "Failed to create uniform buffers");
        return;
    }
    
    create_samplers();
    if (!default_sampler_) {
        ERR(LogGBufferPass, "Failed to create samplers");
        return;
    }
    
    create_pipeline();
    if (!pipeline_) {
        ERR(LogGBufferPass, "Failed to create pipeline");
        return;
    }
    
    create_occlusion_pipeline();
    initialized_ = true;
    INFO(LogGBufferPass, "GBufferPass initialized successfully");
}

void GBufferPass::create_occlusion_pipeline() {
    const auto backend = EngineContext::rhi();
    if (!backend || !backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing()) return;
    const auto code = ShaderUtils::load_builtin_shader("g_buffer_cull", "CullGBufferDrawsCS");
    if (code.empty()) return;
    const auto shader = backend->create_shader({.entry = "CullGBufferDrawsCS", .frequency = SHADER_FREQUENCY_COMPUTE, .code = code});
    if (!shader) return;
    RHIRootSignatureInfo root_info;
    root_info.add_push_constant({.size = sizeof(GBufferCullFrame), .frequency = SHADER_FREQUENCY_COMPUTE});
    root_info.add_entry_from_reflect(shader);
    occlusion_root_ = backend->create_root_signature(root_info);
    if (occlusion_root_) occlusion_pipeline_ = backend->create_compute_pipeline({shader, occlusion_root_});
}

void GBufferPass::create_shaders() {
    auto backend = EngineContext::rhi();
    if (!backend) return;
    
    auto vs_code = ShaderUtils::load_builtin_shader("g_buffer", "VSMain");
    if (vs_code.empty()) {
        ERR(LogGBufferPass, "Failed to load vertex shader");
        return;
    }
    
    RHIShaderInfo vs_info = {};
    vs_info.entry = "VSMain";
    vs_info.frequency = SHADER_FREQUENCY_VERTEX;
    vs_info.code = vs_code;
    
    auto vs = backend->create_shader(vs_info);
    if (!vs) {
        ERR(LogGBufferPass, "Failed to create vertex shader");
        return;
    }
    
    vertex_shader_ = std::make_shared<Shader>();
    vertex_shader_->shader_ = vs;
    
    auto ps_code = ShaderUtils::load_builtin_shader("g_buffer", "PSMain");
    if (ps_code.empty()) {
        ERR(LogGBufferPass, "Failed to load pixel shader");
        return;
    }
    
    RHIShaderInfo ps_info = {};
    ps_info.entry = "PSMain";
    ps_info.frequency = SHADER_FREQUENCY_FRAGMENT;
    ps_info.code = ps_code;
    
    auto ps = backend->create_shader(ps_info);
    if (!ps) {
        ERR(LogGBufferPass, "Failed to create pixel shader");
        return;
    }
    
    fragment_shader_ = std::make_shared<Shader>();
    fragment_shader_->shader_ = ps;
    
    INFO(LogGBufferPass, "Shaders created successfully");
}

void GBufferPass::create_uniform_buffers() {
    auto backend = EngineContext::rhi();
    if (!backend) return;
    
    RHIBufferInfo frame_info = {};
    frame_info.size = sizeof(GBufferPerFrameData);
    frame_info.stride = 0;
    frame_info.memory_usage = MEMORY_USAGE_CPU_TO_GPU;
    frame_info.type = RESOURCE_TYPE_UNIFORM_BUFFER;
    frame_info.creation_flag = BUFFER_CREATION_PERSISTENT_MAP;
    
    per_frame_buffer_ = backend->create_buffer(frame_info);
    if (!per_frame_buffer_) {
        ERR(LogGBufferPass, "Failed to create per-frame buffer");
        return;
    }
    
    INFO(LogGBufferPass, "Uniform buffers created successfully");
}

void GBufferPass::create_samplers() {
    default_sampler_ = create_material_sampler();
    if (!default_sampler_) ERR(LogGBufferPass, "Failed to create default sampler");
}

RHISamplerRef GBufferPass::create_material_sampler() {
    auto backend = EngineContext::rhi();
    if (!backend) return nullptr;
    RHISamplerInfo info{};
    info.min_filter = FILTER_TYPE_LINEAR;
    info.mag_filter = FILTER_TYPE_LINEAR;
    info.mipmap_mode = MIPMAP_MODE_LINEAR;
    info.address_mode_u = ADDRESS_MODE_REPEAT;
    info.address_mode_v = ADDRESS_MODE_REPEAT;
    info.address_mode_w = ADDRESS_MODE_REPEAT;
    info.max_anisotropy = 4.0f;
    return backend->create_sampler(info);
}

void GBufferPass::create_pipeline() {
    auto backend = EngineContext::rhi();
    if (!backend || !vertex_shader_ || !fragment_shader_) return;
    
    RHIRootSignatureInfo root_info = {};
    root_info.add_push_constant({
        .size = sizeof(GBufferPerObjectData), .frequency = SHADER_FREQUENCY_VERTEX, .binding = 1
    });
    root_info.add_push_constant({
        .size = sizeof(GBufferMaterialData), .frequency = SHADER_FREQUENCY_FRAGMENT, .binding = 2
    });
    root_info.add_entry_from_reflect(vertex_shader_->shader_);
    root_info.add_entry_from_reflect(fragment_shader_->shader_);
    root_signature_ = backend->create_root_signature(root_info);
    if (root_signature_) descriptor_set_ = root_signature_->create_descriptor_set(0);
    if (!root_signature_) return;
    
    RHIGraphicsPipelineInfo pipe_info = {};
    pipe_info.vertex_shader = vertex_shader_->shader_;
    pipe_info.fragment_shader = fragment_shader_->shader_;
    pipe_info.root_signature = root_signature_;
    pipe_info.primitive_type = PRIMITIVE_TYPE_TRIANGLE_LIST;
    
    pipe_info.vertex_input_state.vertex_elements.resize(4);
    pipe_info.vertex_input_state.vertex_elements[0].stream_index = 0;
    pipe_info.vertex_input_state.vertex_elements[0].semantic_name = "POSITION";
    pipe_info.vertex_input_state.vertex_elements[0].format = FORMAT_R32G32B32_SFLOAT;
    pipe_info.vertex_input_state.vertex_elements[0].offset = 0;
    pipe_info.vertex_input_state.vertex_elements[1].stream_index = 1;
    pipe_info.vertex_input_state.vertex_elements[1].semantic_name = "NORMAL";
    pipe_info.vertex_input_state.vertex_elements[1].format = FORMAT_R32G32B32_SFLOAT;
    pipe_info.vertex_input_state.vertex_elements[1].offset = 0;
    pipe_info.vertex_input_state.vertex_elements[2].stream_index = 2;
    pipe_info.vertex_input_state.vertex_elements[2].semantic_name = "TEXCOORD";
    pipe_info.vertex_input_state.vertex_elements[2].format = FORMAT_R32G32_SFLOAT;
    pipe_info.vertex_input_state.vertex_elements[2].offset = 0;
    pipe_info.vertex_input_state.vertex_elements[3].stream_index = 3;
    pipe_info.vertex_input_state.vertex_elements[3].semantic_name = "TANGENT";
    pipe_info.vertex_input_state.vertex_elements[3].format = FORMAT_R32G32B32A32_SFLOAT;
    pipe_info.vertex_input_state.vertex_elements[3].offset = 0;
    
    pipe_info.rasterizer_state.cull_mode = CULL_MODE_BACK;
    pipe_info.rasterizer_state.fill_mode = FILL_MODE_SOLID;
    pipe_info.rasterizer_state.depth_clip_mode = DEPTH_CLIP;
    
    pipe_info.depth_stencil_state.enable_depth_test = true;
    pipe_info.depth_stencil_state.enable_depth_write = true;
    pipe_info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS_EQUAL;
    
    pipe_info.color_attachment_formats[0] = get_albedo_ao_format();
    pipe_info.color_attachment_formats[1] = get_normal_roughness_format();
    pipe_info.color_attachment_formats[2] = get_material_format();
    pipe_info.color_attachment_formats[3] = get_emission_format();
    pipe_info.depth_stencil_attachment_format = get_depth_format();
    
    pipeline_ = backend->create_graphics_pipeline(pipe_info);
    pipe_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    double_sided_pipeline_ = backend->create_graphics_pipeline(pipe_info);
    pipe_info.rasterizer_state.cull_mode = CULL_MODE_FRONT;
    front_cull_pipeline_ = backend->create_graphics_pipeline(pipe_info);
    if (!pipeline_) {
        ERR(LogGBufferPass, "Failed to create graphics pipeline");
        return;
    }
    
    INFO(LogGBufferPass, "Pipeline created successfully");
}

void GBufferPass::set_per_frame_data(const Mat4& view, const Mat4& proj, const Vec3& camera_pos) {
    per_frame_data_.view = view;
    per_frame_data_.proj = proj;
    per_frame_data_.camera_pos = camera_pos;
}

void GBufferPass::build(RDGBuilder& builder) {
    // Default build does nothing - use the explicit batches version
}

GBufferOutputHandles GBufferPass::create_targets(RDGBuilder& builder, Extent2D extent, RDGTextureHandle depth, bool allow_storage) {
    const Extent3D tex_extent{extent.width, extent.height, 1};
    const auto create = [&](const char* name, RHIFormat format) {
        auto texture = builder.create_texture(name).extent(tex_extent).format(format).allow_render_target();
        if (allow_storage) texture.allow_read_write();
        return texture.finish();
    };
    return {
        create("GBuffer_AlbedoAO", get_albedo_ao_format()),
        create("GBuffer_NormalRoughness", get_normal_roughness_format()),
        create("GBuffer_Material", get_material_format()),
        create("GBuffer_Emission", get_emission_format()),
        depth
    };
}

void GBufferPass::bind_targets(RDGRenderPassBuilder& pass, const GBufferOutputHandles& targets, AttachmentLoadOp depth_load,
                              AttachmentLoadOp color_load) {
    pass.color(GBufferData::ALBEDO_AO_INDEX, targets.albedo_ao,
            color_load, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 1})
        .color(GBufferData::NORMAL_ROUGHNESS_INDEX, targets.normal_roughness,
            color_load, ATTACHMENT_STORE_OP_STORE, {0.5f, 0.5f, 1, 1})
        .color(GBufferData::MATERIAL_INDEX, targets.material,
            color_load, ATTACHMENT_STORE_OP_STORE, {0, 0, 0.5f, 0})
        .color(GBufferData::EMISSION_INDEX, targets.emission,
            color_load, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 0})
        .depth_stencil(targets.depth, depth_load, ATTACHMENT_STORE_OP_STORE, 1.0f, 0);
}

std::array<RHITextureRef, 7> GBufferPass::fallback_textures(RenderSystem& renderer) {
    return {renderer.get_fallback_white_texture(), renderer.get_fallback_normal_texture(),
        renderer.get_fallback_black_texture(), renderer.get_fallback_black_texture(),
        renderer.get_fallback_black_texture(), renderer.get_fallback_white_texture(),
        renderer.get_fallback_black_texture()};
}

std::optional<GBufferOutputHandles> GBufferPass::build(RDGBuilder& builder, RDGTextureHandle depth_target,
                        const std::vector<DrawBatch>& batches, const GBufferOutputHandles* existing_targets,
                        AttachmentLoadOp depth_load, std::string pass_name) {
    if (!initialized_ || !pipeline_) {
        return std::nullopt;
    }
    
    if (batches.empty()) {
        return std::nullopt;
    }
    
    auto render_system = EngineContext::render_system();
    if (!render_system) return std::nullopt;
    
    const auto depth_extent = builder.get_texture_extent(depth_target);
    const Extent2D extent{depth_extent.width, depth_extent.height};
    if (!extent.width || !extent.height) return std::nullopt;
    
    const auto targets = existing_targets ? *existing_targets : create_targets(builder, extent, depth_target);
    std::optional<RDGBufferHandle> cull_arguments;
    std::shared_ptr<bool> cull_prepared;
    if (occlusion_pipeline_ && targets.cluster_occlusion_hi_z && targets.depth == depth_target &&
        depth_load == ATTACHMENT_LOAD_OP_LOAD && batches.size() <= max_cull_draws) {
        std::vector<GBufferCullInput> cull_inputs;
        cull_inputs.reserve(batches.size());
        for (const auto& batch : batches) {
            cull_inputs.push_back({batch.model_matrix, batch.bounds.min, batch.index_count, batch.bounds.max, batch.index_offset});
        }
        const uint64_t input_bytes = cull_inputs.size() * sizeof(GBufferCullInput);
        const auto input = builder.create_buffer("FallbackGBufferCullInput").size(input_bytes)
            .stride(sizeof(GBufferCullInput)).memory_usage(MEMORY_USAGE_CPU_TO_GPU).finish();
        const auto arguments = builder.create_buffer("FallbackGBufferDrawArgs").size(batches.size() * sizeof(GBufferCullArguments))
            .allow_read_write().allow_indirect().finish();
        cull_arguments = arguments;
        cull_prepared = std::make_shared<bool>(false);
        GBufferCullFrame constants{per_frame_data_.view, per_frame_data_.proj, extent, uint32_t(batches.size()), 0};
        builder.create_copy_pass("UploadFallbackGBufferCullInput").write_buffer(input)
            .execute([cull_inputs = std::move(cull_inputs), cull_prepared, input, input_bytes](RDGPassContext ctx) {
                *cull_prepared = false;
                const auto upload = ctx.execution->resolve(input);
                if (!upload) return;
                void* mapped = upload->map();
                if (!mapped) return;
                memcpy(mapped, cull_inputs.data(), size_t(input_bytes));
                upload->unmap_written_range(0, input_bytes);
                *cull_prepared = true;
            }).finish();
        builder.create_compute_pass("CullFallbackGBufferHiZ").root_signature(occlusion_root_)
            .read(0, 0, 0, input, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 1, 0, *targets.cluster_occlusion_hi_z)
            .read_write(0, 0, 0, arguments)
            .execute([pipeline = occlusion_pipeline_, cull_prepared, constants](RDGPassContext ctx) mutable {
                const bool uploaded = *cull_prepared;
                *cull_prepared = false;
                const auto& descriptors = ctx.descriptors[0];
                if (!uploaded || !ctx.command || !descriptors) return;
                if (std::ranges::none_of(descriptors->get_descriptors(), [](const RHIDescriptorUpdateInfo& binding) {
                    return binding.texture_view != nullptr;
                })) return;
                ctx.command->set_compute_pipeline(pipeline);
                ctx.command->bind_descriptor_set(descriptors);
                ctx.command->push_constants(&constants, sizeof(constants), SHADER_FREQUENCY_COMPUTE);
                ctx.command->dispatch((constants.draw_count + cull_threads - 1) / cull_threads, 1, 1);
                *cull_prepared = true;
            }).finish();
    }
    const auto fallbacks = fallback_textures(*render_system);
    auto pass = builder.create_render_pass(std::move(pass_name))
        .root_signature(root_signature_).descriptor_set(0, descriptor_set_);
    bind_targets(pass, targets, depth_load,
        existing_targets && depth_load == ATTACHMENT_LOAD_OP_LOAD ? ATTACHMENT_LOAD_OP_LOAD : ATTACHMENT_LOAD_OP_CLEAR);
    if (cull_arguments) pass.indirect_read(*cull_arguments);
    using MaterialViews = std::array<RDGSampledViewHandle, std::tuple_size_v<decltype(fallbacks)>>;
    MaterialViews fallback_views;
    for (size_t slot = 0; slot < fallbacks.size(); ++slot)
        fallback_views[slot] = pass.sample_view(fallbacks[slot]);

    struct Draw {
        DrawBatch batch;
        MaterialViews views;
    };
    std::vector<Draw> draws;
    draws.reserve(batches.size());
    for (const auto& source : batches) {
        auto& [batch, views] = draws.emplace_back(source, fallback_views);
        pass.vertex_read(batch.vertex_buffer).vertex_read(batch.normal_buffer).vertex_read(batch.texcoord_buffer)
            .vertex_read(batch.tangent_buffer).index_read(batch.index_buffer);
        if (!batch.material_snapshot && batch.material)
            batch.material_snapshot = std::make_shared<DrawMaterial>(snapshot_material(*batch.material));
        if (batch.material_snapshot && batch.material_snapshot->pbr) {
            const auto& textures = batch.material_snapshot->textures;
            for (size_t slot = 0; slot < views.size(); ++slot)
                if (textures[slot]) views[slot] = pass.sample_view(textures[slot]);
        }
    }
    pass.execute([this, draws = std::move(draws), extent, cull_arguments, cull_prepared,
                     frame_data = per_frame_data_](RDGPassContext context) {
            RHICommandListRef cmd = context.command;
            if (!cmd) return;
            
            cmd->set_viewport({0, 0}, {extent.width, extent.height});
            cmd->set_scissor({0, 0}, {extent.width, extent.height});
            
            if (per_frame_buffer_) {
                if (void* mapped = per_frame_buffer_->map()) {
                    memcpy(mapped, &frame_data, sizeof(frame_data));
                    per_frame_buffer_->unmap();
                }
                descriptor_set_->write_buffer(0, per_frame_buffer_);
            }
            
            descriptor_set_->write_sampler(0, default_sampler_);
            
            const DrawMaterial default_material;
            RHIGraphicsPipeline* current_pipeline = nullptr;
            const DrawMaterial* current_material = nullptr;
            MaterialViews bound_views;
            bool descriptors_bound = false;
            const auto indirect_arguments = cull_prepared && *cull_prepared ? context.execution->resolve(*cull_arguments) : nullptr;
            uint64_t argument_offset = 0;
            for (const auto& [batch, views] : draws) {
                const auto& material = batch.material_snapshot ? *batch.material_snapshot : default_material;

                if (batch.vertex_buffer) {
                    cmd->bind_vertex_buffer(batch.vertex_buffer, 0, 0);
                }
                if (batch.normal_buffer) {
                    cmd->bind_vertex_buffer(batch.normal_buffer, 1, 0);
                }
                if (batch.texcoord_buffer) {
                    cmd->bind_vertex_buffer(batch.texcoord_buffer, 2, 0);
                }
                if (batch.tangent_buffer) {
                    cmd->bind_vertex_buffer(batch.tangent_buffer, 3, 0);
                }
                
                if (batch.index_buffer) {
                    const auto& variant = material.cull_mode == CULL_MODE_NONE ? double_sided_pipeline_ :
                        material.cull_mode == CULL_MODE_FRONT ? front_cull_pipeline_ : pipeline_;
                    const auto& pipeline = variant ? variant : pipeline_;
                    if (current_pipeline != pipeline.get()) {
                        cmd->set_graphics_pipeline(pipeline);
                        current_pipeline = pipeline.get();
                        current_material = nullptr;
                    }

                    GBufferPerObjectData object{batch.model_matrix, batch.inv_model_matrix};
                    cmd->push_constants(&object, sizeof(object), SHADER_FREQUENCY_VERTEX);
                    if (current_material != &material) {
                        auto parameters = material.pbr.value_or(GBufferMaterialData{});
                        cmd->push_constants(&parameters, sizeof(parameters), SHADER_FREQUENCY_FRAGMENT);
                        current_material = &material;
                    }

                    bool descriptors_changed = !descriptors_bound;
                    for (uint32_t slot = 0; slot < views.size(); ++slot) {
                        if (descriptors_bound && bound_views[slot].index == views[slot].index) continue;
                        descriptor_set_->update_descriptor({
                            .binding = slot, .resource_type = RESOURCE_TYPE_TEXTURE,
                            .texture_view = context.sampled_view(views[slot])
                        });
                        descriptors_changed = true;
                    }
                    if (descriptors_changed) {
                        cmd->bind_descriptor_set(descriptor_set_, 0);
                        bound_views = views;
                        descriptors_bound = true;
                    }

                    cmd->bind_index_buffer(batch.index_buffer, 0);
                    if (indirect_arguments) {
                        cmd->draw_indexed_indirect({.arguments = indirect_arguments, .offset = argument_offset, .max_draw_count = 1,
                            .count_buffer = indirect_arguments, .count_offset = argument_offset + offsetof(GBufferCullArguments, command_count)});
                    } else {
                        cmd->draw_indexed(batch.index_count, 1, batch.index_offset, 0, 0);
                    }
                }
                argument_offset += sizeof(GBufferCullArguments);
            }
        })
        .finish();
    
    return targets;
}

} // namespace render
