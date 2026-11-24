#include "gpu_driven_pass.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_system/render_system.h"
#include <algorithm>
#include "hi_z_pyramid.h"
#include <unordered_map>
#include <unordered_set>
#include "engine/function/render/render_pass/draw_material.h"

namespace render {

bool GpuDrivenPass::init() {
    auto backend = EngineContext::rhi();
    if (!backend) return false;
    const auto shader = [&](const char* entry, ShaderFrequency frequency) {
        return backend->create_shader({.entry = entry, .frequency = frequency,
            .code = ShaderUtils::load_builtin_shader("gpu_driven", entry)});
    };
    const auto reset = shader("ResetCS", SHADER_FREQUENCY_COMPUTE);
    const auto cull = shader("CullCS", SHADER_FREQUENCY_COMPUTE);
    const auto vertex = shader("VSMain", SHADER_FREQUENCY_VERTEX);
    const auto fragment = shader("PSMain", SHADER_FREQUENCY_FRAGMENT);
    if (!reset || !cull || !vertex || !fragment) return false;
    RHIRootSignatureInfo reset_layout, cull_layout, raster_layout;
    reset_layout.add_entry_from_reflect(reset); cull_layout.add_entry_from_reflect(cull);
    raster_layout.add_entry_from_reflect(vertex).add_entry_from_reflect(fragment);
    reset_root_ = backend->create_root_signature(reset_layout);
    cull_root_ = backend->create_root_signature(cull_layout);
    raster_root_ = backend->create_root_signature(raster_layout);
    if (!reset_root_ || !cull_root_ || !raster_root_) return false;
    reset_pipeline_ = backend->create_compute_pipeline({.compute_shader = reset, .root_signature = reset_root_});
    cull_pipeline_ = backend->create_compute_pipeline({.compute_shader = cull, .root_signature = cull_root_});
    RHIGraphicsPipelineInfo info{};
    info.vertex_shader = vertex; info.fragment_shader = fragment; info.root_signature = raster_root_;
    info.vertex_input_state.vertex_elements = {
        {.stream_index = 0, .format = FORMAT_R32_UINT, .stride = sizeof(uint32_t), .use_instance_index = true, .semantic_name = "INSTANCE_ID"}};
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = true; info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS_EQUAL;
    info.color_attachment_formats[0] = FORMAT_R8G8B8A8_UNORM;
    info.depth_stencil_attachment_format = FORMAT_D32_SFLOAT;
    raster_pipeline_ = backend->create_graphics_pipeline(info);
    if (backend->supports_direct_resource_indexing()) {
        init_gbuffer(*backend);
        const auto create_compute = [&](const char* file, const char* entry, RHIRootSignatureRef& root, RHIComputePipelineRef& pipeline) {
            const auto compute = backend->create_shader({.entry = entry, .frequency = SHADER_FREQUENCY_COMPUTE,
                .code = ShaderUtils::load_builtin_shader(file, entry)});
            if (!compute || compute->get_reflect_info().resources.empty()) return;
            RHIRootSignatureInfo layout;
            layout.add_entry_from_reflect(compute);
            root = backend->create_root_signature(layout);
            if (root) pipeline = backend->create_compute_pipeline({.compute_shader = compute, .root_signature = root});
        };
        create_compute("hi_z", "ReduceHiZCS", hi_z_root_, hi_z_pipeline_);
        create_compute("gpu_driven", "CullHiZCS", occlusion_root_, occlusion_pipeline_);
    }
    return reset_pipeline_ && cull_pipeline_ && raster_pipeline_;
}

std::shared_ptr<GpuSceneFrame> GpuDrivenPass::build(RDGBuilder& graph, const std::vector<DrawBatch>& instances,
    const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent, bool debug_colors) {
    if (!raster_pipeline_) return nullptr;
    auto frame = GpuSceneFrame::create(instances, view_projection);
    if (!frame) return nullptr;
    frame->debug_colors_ = debug_colors;
    const auto [arguments, visible_ids, counter] = build_draw_list(graph, frame);
    auto raster = graph.create_render_pass("GpuDrivenRaster").root_signature(raster_root_)
        .read(0,0,0,frame->view_handle_)
        .read(0,0,0,frame->instances_handle_,0,0,RESOURCE_TYPE_BUFFER)
        .vertex_read(visible_ids)
        .indirect_read(arguments).indirect_read(counter)
        .color(0,color,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE,{0,0,0,1})
        .depth_stencil(depth,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE,1,0);
    for (const auto& group : frame->groups_) {
        const auto positions = graph.create_buffer("GeometryPositions").import(group.attributes[0], RESOURCE_STATE_COMMON).finish();
        raster.read(0,1,0,positions,0,0,RESOURCE_TYPE_BUFFER).index_read(group.indices);
    }
    raster.execute([frame, pipeline = raster_pipeline_, extent, arguments, visible_ids, counter](RDGPassContext context) {
            auto command = context.command;
            if (frame->groups_.empty()) return;
            command->set_graphics_pipeline(pipeline);
            command->set_viewport({0,0},{extent.width,extent.height});
            command->set_scissor({0,0},{extent.width,extent.height});
            command->bind_vertex_buffer(context.builder->resolve(visible_ids),0,0);
            auto descriptors = context.descriptors[0];
            auto args = context.builder->resolve(arguments);
            auto counts = context.builder->resolve(counter);
            for (size_t i = 0; i < frame->groups_.size(); ++i) {
                const auto& group = frame->groups_[i];
                descriptors->write_buffer(1, group.attributes[0], RESOURCE_TYPE_BUFFER);
                command->bind_descriptor_set(descriptors,0);
                command->bind_index_buffer(group.indices,0);
                command->draw_indexed_indirect({.arguments = args,
                    .offset = uint64_t(group.first_draw) * sizeof(RHIIndexedIndirectCommand),
                    .max_draw_count = group.capacity, .count_buffer = counts, .count_offset = i * sizeof(uint32_t)});
            }
        }).finish();
    return frame;
}

GpuDrivenPass::DrawList GpuDrivenPass::build_draw_list(RDGBuilder& graph, const std::shared_ptr<GpuSceneFrame>& frame) {
    frame->instances_handle_ = graph.create_buffer("GpuSceneInstances").import(frame->instance_info_, RESOURCE_STATE_COMMON).finish();
    frame->upload_handle_ = graph.create_buffer("GpuSceneUpload").import(frame->upload_info_, RESOURCE_STATE_COMMON).finish();
    frame->view_handle_ = graph.create_buffer("GpuSceneView").import(frame->view_info_, RESOURCE_STATE_COMMON).finish();
    auto upload = graph.create_copy_pass("GpuSceneUpload")
        .read_buffer(frame->upload_handle_).write_buffer(frame->instances_handle_);
    upload.execute([frame](RDGPassContext context) { frame->record_uploads(context); }).finish();
    return build_arguments(graph, *frame);
}

GpuDrivenPass::DrawList GpuDrivenPass::build_arguments(RDGBuilder& graph, const GpuSceneFrame& frame,
    std::optional<RDGTextureHandle> hi_z) {
    const auto capacity = std::max(1u, frame.instance_count());
    const auto arguments = graph.create_buffer(hi_z ? "GpuOcclusionDrawArguments" : "GpuDrawArguments")
        .size(uint64_t(capacity) * sizeof(RHIIndexedIndirectCommand))
        .allow_read_write().allow_indirect().finish();
    const auto visible_ids = graph.create_buffer(hi_z ? "GpuOcclusionVisibleInstances" : "GpuVisibleInstances")
        .size(uint64_t(capacity) * sizeof(uint32_t))
        .stride(sizeof(uint32_t)).allow_read_write().allow_vertex_buffer().finish();
    const uint32_t counter_count = std::max(1u, frame.view_.group_count);
    const auto counter = graph.create_buffer(hi_z ? "GpuOcclusionDrawCount" : "GpuDrawCount")
        .size(uint64_t(counter_count) * sizeof(uint32_t))
        .allow_read_write().allow_indirect().finish();

    graph.create_compute_pass(hi_z ? "GpuResetOcclusionDrawCount" : "GpuResetDrawCount").root_signature(reset_root_)
        .read(0,0,0,frame.view_handle_)
        .read_write(0,2,0,counter)
        .execute([pipeline = reset_pipeline_, counter_count](RDGPassContext context) {
            context.command->set_compute_pipeline(pipeline);
            context.command->bind_descriptor_set(context.descriptors[0],0);
            context.command->dispatch((counter_count + 63) / 64,1,1);
        }).finish();
    auto cull = graph.create_compute_pass(hi_z ? "GpuCullHiZAndBuildArgs" : "GpuCullAndBuildArgs")
        .root_signature(hi_z ? occlusion_root_ : cull_root_)
        .read(0,0,0,frame.view_handle_)
        .read(0,0,0,frame.instances_handle_,0,0,RESOURCE_TYPE_BUFFER)
        .read_write(0,0,0,arguments).read_write(0,1,0,visible_ids).read_write(0,2,0,counter);
    if (hi_z) cull.read(0, 2, 0, *hi_z);
    cull.execute([pipeline = hi_z ? occlusion_pipeline_ : cull_pipeline_, count = frame.instance_count()](RDGPassContext context) {
            context.command->set_compute_pipeline(pipeline);
            context.command->bind_descriptor_set(context.descriptors[0],0);
            if (count) context.command->dispatch((count+63)/64,1,1);
        }).finish();
    return {arguments, visible_ids, counter};
}

void GpuDrivenPass::init_gbuffer(RHIBackend& backend) {
    const auto shader = [&](const char* entry, ShaderFrequency frequency) {
        return backend.create_shader({.entry = entry, .frequency = frequency,
            .code = ShaderUtils::load_builtin_shader("g_buffer_gpu", entry)});
    };
    const auto vertex = shader("VSMain", SHADER_FREQUENCY_VERTEX);
    const auto fragment = shader("PSMain", SHADER_FREQUENCY_FRAGMENT);
    const auto depth_vertex = shader("DepthVS", SHADER_FREQUENCY_VERTEX);
    if (!vertex || !fragment || !depth_vertex || vertex->get_reflect_info().resources.empty() ||
        fragment->get_reflect_info().resources.empty() || depth_vertex->get_reflect_info().resources.empty()) return;

    RHIRootSignatureInfo gbuffer_layout, depth_layout;
    gbuffer_layout.directly_indexed_resources = true;
    gbuffer_layout.add_entry_from_reflect(vertex).add_entry_from_reflect(fragment);
    depth_layout.add_entry_from_reflect(depth_vertex);
    gbuffer_root_ = backend.create_root_signature(gbuffer_layout);
    depth_root_ = backend.create_root_signature(depth_layout);
    if (!gbuffer_root_ || !depth_root_) return;

    RHIGraphicsPipelineInfo info{};
    info.vertex_shader = depth_vertex;
    info.root_signature = depth_root_;
    info.vertex_input_state.vertex_elements = {{
        .stream_index = 0, .format = FORMAT_R32_UINT, .stride = sizeof(uint32_t),
        .use_instance_index = true, .semantic_name = "INSTANCE_ID"
    }};
    info.rasterizer_state.cull_mode = CULL_MODE_BACK;
    info.rasterizer_state.fill_mode = FILL_MODE_SOLID;
    info.rasterizer_state.depth_clip_mode = DEPTH_CLIP;
    info.depth_stencil_state.enable_depth_test = true;
    info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS;
    info.depth_stencil_attachment_format = GBufferPass::get_depth_format();
    depth_pipeline_ = backend.create_graphics_pipeline(info);
    if (!depth_pipeline_) return;
    info.vertex_shader = vertex;
    info.fragment_shader = fragment;
    info.root_signature = gbuffer_root_;
    info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS_EQUAL;
    info.color_attachment_formats[0] = GBufferPass::get_albedo_ao_format();
    info.color_attachment_formats[1] = GBufferPass::get_normal_roughness_format();
    info.color_attachment_formats[2] = GBufferPass::get_material_emission_format();
    for (const auto mode : {CULL_MODE_NONE, CULL_MODE_FRONT, CULL_MODE_BACK}) {
        info.rasterizer_state.cull_mode = mode;
        gbuffer_pipelines_[mode] = backend.create_graphics_pipeline(info);
        if (!gbuffer_pipelines_[mode]) return;
    }
    material_sampler_ = GBufferPass::create_material_sampler();
    if (material_sampler_) indexed_textures_ = gbuffer_root_->create_descriptor_set(0);
}

std::shared_ptr<GpuSceneFrame> GpuDrivenPass::build_gbuffer(RDGBuilder& graph, const std::vector<DrawBatch>& instances,
    const Mat4& view, const Mat4& proj, RDGTextureHandle depth, Extent2D extent, bool depth_prepass,
    GBufferOutputHandles& targets, bool occlusion_culling) {
    if (!indexed_textures_ || instances.empty()) return nullptr;
    auto frame = GpuSceneFrame::create(instances, view * proj, indexed_textures_);
    if (!frame) return nullptr;
    frame->view_.view = view;
    frame->view_.proj = proj;
    frame->view_.viewport_size = extent;
    const auto frustum_draws = build_draw_list(graph, frame);
    frame->material_handle_ = graph.create_buffer("GpuSceneMaterials").import(frame->material_info_, RESOURCE_STATE_COMMON).finish();

    std::unordered_map<const RHIBuffer*, RDGBufferHandle> pages;
    const auto declare_draw_inputs = [&](RDGRenderPassBuilder& pass, DrawList draws, bool depth_only) {
        pass.read(0, 0, 0, frame->view_handle_)
            .read(0, 0, 0, frame->instances_handle_, 0, 0, RESOURCE_TYPE_BUFFER)
            .vertex_read(draws.visible_ids).indirect_read(draws.arguments).indirect_read(draws.counter);
        std::array<std::unordered_set<const RHIBuffer*>, 4> declared;
        for (const auto& group : frame->groups_) {
            if (depth_only && !group.writes_prepass) continue;
            pass.index_read(group.indices);
            for (uint32_t i = 0; i < (depth_only ? 1 : group.attributes.size()); ++i) {
                const auto& attribute = group.attributes[i];
                if (!declared[i].insert(attribute.get()).second) continue;
                auto [entry, inserted] = pages.try_emplace(attribute.get(), RDGBufferHandle{UINT32_MAX});
                if (inserted) entry->second = graph.create_buffer("GeometryAttributePage").import(attribute, RESOURCE_STATE_COMMON).finish();
                pass.read(0, i + 1, 0, entry->second, 0, 0, RESOURCE_TYPE_BUFFER);
            }
        }
    };
    const auto record = [frame, pipelines = gbuffer_pipelines_, prepass = depth_pipeline_, sampler = material_sampler_,
                            extent](RDGPassContext context, DrawList draws, bool depth_only) {
        auto command = context.command;
        auto descriptors = context.descriptors[0];
        command->set_viewport({0, 0}, {extent.width, extent.height});
        command->set_scissor({0, 0}, {extent.width, extent.height});
        command->bind_vertex_buffer(context.builder->resolve(draws.visible_ids), 0, 0);
        if (!depth_only) descriptors->write_sampler(0, sampler);
        auto args = context.builder->resolve(draws.arguments);
        auto counts = context.builder->resolve(draws.counter);
        RHIGraphicsPipelineRef bound_pipeline;
        for (size_t i = 0; i < frame->groups_.size(); ++i) {
            const auto& group = frame->groups_[i];
            if (depth_only && !group.writes_prepass) continue;
            const auto& pipeline = depth_only ? prepass : pipelines[group.cull_mode];
            if (pipeline != bound_pipeline) {
                command->set_graphics_pipeline(pipeline);
                bound_pipeline = pipeline;
            }
            for (uint32_t binding = 0; binding < (depth_only ? 1 : group.attributes.size()); ++binding)
                descriptors->write_buffer(binding + 1, group.attributes[binding], RESOURCE_TYPE_BUFFER);
            command->bind_descriptor_set(descriptors, 0);
            command->bind_index_buffer(group.indices, 0);
            command->draw_indexed_indirect({.arguments = args,
                .offset = uint64_t(group.first_draw) * sizeof(RHIIndexedIndirectCommand),
                .max_draw_count = group.capacity, .count_buffer = counts, .count_offset = i * sizeof(uint32_t)});
        }
    };

    auto gbuffer_draws = frustum_draws;
    if (depth_prepass) {
        auto pass = graph.create_render_pass("GpuDepthPrePass").root_signature(depth_root_)
            .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f, 0);
        declare_draw_inputs(pass, frustum_draws, true);
        pass.execute([record, frustum_draws](RDGPassContext context) { record(context, frustum_draws, true); }).finish();
        if (occlusion_culling && supports_hi_z() && extent.width && extent.height) {
            const auto hi_z = build_hi_z_pyramid(graph, depth, extent, TEXTURE_ASPECT_DEPTH, hi_z_root_, hi_z_pipeline_);
            gbuffer_draws = build_arguments(graph, *frame, hi_z);
        }
    }

    targets = GBufferPass::create_targets(graph, extent, depth);
    auto pass = graph.create_render_pass("GpuGBuffer").root_signature(gbuffer_root_)
        .read(0, 5, 0, frame->material_handle_, 0, 0, RESOURCE_TYPE_BUFFER);
    GBufferPass::bind_targets(pass, targets, depth_prepass ? ATTACHMENT_LOAD_OP_LOAD : ATTACHMENT_LOAD_OP_CLEAR);
    declare_draw_inputs(pass, gbuffer_draws, false);
    auto* renderer = EngineContext::render_system();
    const auto fallbacks = GBufferPass::fallback_textures(*renderer);
    std::unordered_set<const RHITexture*> sampled;
    for (const auto& material : frame->materials_) {
        for (size_t slot = 0; slot < material->textures.size(); ++slot) {
            const auto& texture = material->textures[slot] ? material->textures[slot] : fallbacks[slot];
            if (sampled.insert(texture.get()).second) pass.sample(texture);
        }
    }
    pass.execute([record, gbuffer_draws](RDGPassContext context) { record(context, gbuffer_draws, false); }).finish();
    return frame;
}

bool GpuDrivenPass::prepare(GpuSceneFrame& frame, RDGBuilder& graph, uint32_t frame_slot) {
    return scene_.prepare(frame,frame_slot) && frame.bind(graph);
}

}
