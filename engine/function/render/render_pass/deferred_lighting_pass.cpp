#include "engine/function/render/render_pass/deferred_lighting_pass.h"
#include "engine/function/render/render_pass/directional_shadow_pass.h"
#include "engine/function/render/render_pass/area_shadow_cache.h"
#include "engine/function/render/render_pass/environment_lighting.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/render/render_system/render_mesh_manager.h"
#include "engine/function/render/rhi/rhi_command_list.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/world.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/core/log/Log.h"
#include "engine/function/render/render_resource/shader_utils.h"

#include <cstring>

DEFINE_LOG_TAG(LogDeferredLighting, "DeferredLighting");

namespace render {

DeferredLightingPass::DeferredLightingPass() = default;

DeferredLightingPass::~DeferredLightingPass() {
    if (pipeline_) pipeline_->destroy();
    if (hdr_pipeline_) hdr_pipeline_->destroy();
    if (hdr_environment_pipeline_) hdr_environment_pipeline_->destroy();
    if (directional_pipeline_) directional_pipeline_->destroy();
    if (hdr_directional_pipeline_) hdr_directional_pipeline_->destroy();
    if (directional_environment_pipeline_) directional_environment_pipeline_->destroy();
    if (hdr_directional_environment_pipeline_) hdr_directional_environment_pipeline_->destroy();
    if (root_signature_) root_signature_->destroy();
    if (environment_pipeline_) environment_pipeline_->destroy();
    if (environment_root_) environment_root_->destroy();
    if (quad_vertex_buffer_) quad_vertex_buffer_->destroy();
    if (quad_index_buffer_) quad_index_buffer_->destroy();
    if (per_frame_buffer_) per_frame_buffer_->destroy();
    if (light_buffer_) light_buffer_->destroy();
    if (gbuffer_sampler_) gbuffer_sampler_->destroy();
}

void DeferredLightingPass::init() {
    INFO(LogDeferredLighting, "Initializing DeferredLightingPass...");
    
    create_quad_geometry();
    if (!quad_vertex_buffer_ || !quad_index_buffer_) {
        ERR(LogDeferredLighting, "Failed to create quad geometry");
        return;
    }
    
    create_uniform_buffers();
    if (!per_frame_buffer_) {
        ERR(LogDeferredLighting, "Failed to create uniform buffers");
        return;
    }
    
    if (!create_pipelines()) {
        ERR(LogDeferredLighting, "Failed to create pipeline");
        return;
    }

    const auto shadow_sampler = EngineContext::rhi()->create_sampler({.min_filter = FILTER_TYPE_LINEAR,
        .mag_filter = FILTER_TYPE_LINEAR, .address_mode_u = ADDRESS_MODE_CLAMP_TO_EDGE,
        .address_mode_v = ADDRESS_MODE_CLAMP_TO_EDGE, .address_mode_w = ADDRESS_MODE_CLAMP_TO_EDGE,
        .compare_function = COMPARE_FUNCTION_LESS_EQUAL});
    if (!shadow_sampler || !descriptor_set_) {
        ERR(LogDeferredLighting, "Failed to create the area shadow comparison sampler");
        return;
    }
    descriptor_set_->write_sampler(1, shadow_sampler);
    if (environment_descriptors_) environment_descriptors_->write_sampler(1, shadow_sampler);
    
    initialized_ = true;
    INFO(LogDeferredLighting, "DeferredLightingPass initialized successfully");
}

void DeferredLightingPass::create_quad_geometry() {
    auto backend = EngineContext::rhi();
    if (!backend) return;
    
    float vertices[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 0.0f
    };
    
    uint32_t indices[] = { 0, 1, 2, 0, 2, 3 };
    
    RHIBufferInfo vb_info = {};
    vb_info.size = sizeof(vertices);
    vb_info.stride = sizeof(float) * 4;
    vb_info.memory_usage = MEMORY_USAGE_GPU_ONLY;
    vb_info.type = RESOURCE_TYPE_VERTEX_BUFFER;
    
    quad_vertex_buffer_ = backend->create_buffer(vb_info);
    if (!quad_vertex_buffer_) {
        ERR(LogDeferredLighting, "Failed to create quad vertex buffer");
        return;
    }
    
    void* mapped = quad_vertex_buffer_->map();
    if (mapped) {
        memcpy(mapped, vertices, sizeof(vertices));
        quad_vertex_buffer_->unmap();
    }
    
    RHIBufferInfo ib_info = {};
    ib_info.size = sizeof(indices);
    ib_info.stride = sizeof(uint32_t);
    ib_info.memory_usage = MEMORY_USAGE_GPU_ONLY;
    ib_info.type = RESOURCE_TYPE_INDEX_BUFFER;
    
    quad_index_buffer_ = backend->create_buffer(ib_info);
    if (!quad_index_buffer_) {
        ERR(LogDeferredLighting, "Failed to create quad index buffer");
        return;
    }
    
    mapped = quad_index_buffer_->map();
    if (mapped) {
        memcpy(mapped, indices, sizeof(indices));
        quad_index_buffer_->unmap();
    }
    
    INFO(LogDeferredLighting, "Quad geometry created successfully");
}

void DeferredLightingPass::create_uniform_buffers() {
    auto backend = EngineContext::rhi();
    if (!backend) return;
    
    // Per-frame buffer
    RHIBufferInfo frame_info = {};
    frame_info.size = sizeof(DeferredLightingPerFrameData);
    frame_info.stride = 0;
    frame_info.memory_usage = MEMORY_USAGE_CPU_TO_GPU;
    frame_info.type = RESOURCE_TYPE_UNIFORM_BUFFER;
    frame_info.creation_flag = BUFFER_CREATION_PERSISTENT_MAP;
    
    per_frame_buffer_ = backend->create_buffer(frame_info);
    if (!per_frame_buffer_) {
        ERR(LogDeferredLighting, "Failed to create per-frame buffer");
        return;
    }
    
    // Light array buffer (cbuffer b1)
    RHIBufferInfo light_info = {};
    light_info.size = sizeof(ShaderLightData) * MAX_LIGHTS;
    light_info.stride = 0;
    light_info.memory_usage = MEMORY_USAGE_CPU_TO_GPU;
    light_info.type = RESOURCE_TYPE_UNIFORM_BUFFER;
    light_info.creation_flag = BUFFER_CREATION_PERSISTENT_MAP;
    
    light_buffer_ = backend->create_buffer(light_info);
    if (!light_buffer_) {
        ERR(LogDeferredLighting, "Failed to create light buffer");
        return;
    }
    
    // Create sampler for GBuffer textures
    RHISamplerInfo sampler_info = {};
    sampler_info.min_filter = FILTER_TYPE_LINEAR;
    sampler_info.mag_filter = FILTER_TYPE_LINEAR;
    sampler_info.mipmap_mode = MIPMAP_MODE_LINEAR;
    sampler_info.address_mode_u = ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_v = ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_w = ADDRESS_MODE_CLAMP_TO_EDGE;
    
    gbuffer_sampler_ = backend->create_sampler(sampler_info);
    if (!gbuffer_sampler_) {
        ERR(LogDeferredLighting, "Failed to create GBuffer sampler");
        return;
    }
    
    INFO(LogDeferredLighting, "Uniform buffers created successfully");
}

bool DeferredLightingPass::create_pipelines() {
    auto backend = EngineContext::rhi();
    if (!backend) return false;

    struct PipelinePair {
        RHIRootSignatureRef root;
        RHIDescriptorSetRef descriptors;
        RHIGraphicsPipelineRef display;
        RHIGraphicsPipelineRef hdr;
    };

    auto* render_system = EngineContext::render_system();
    const auto display_format = render_system ? render_system->get_color_format() : FORMAT_R8G8B8A8_UNORM;
    RHIGraphicsPipelineInfo pipe_info{};
    pipe_info.primitive_type = PRIMITIVE_TYPE_TRIANGLE_LIST;
    pipe_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    pipe_info.rasterizer_state.fill_mode = FILL_MODE_SOLID;
    pipe_info.rasterizer_state.depth_clip_mode = DEPTH_CLIP;
    pipe_info.depth_stencil_state.enable_depth_test = false;
    pipe_info.depth_stencil_state.enable_depth_write = false;

    const auto create_variant = [&](std::string_view name, bool require_complete) {
        const auto load_stage = [&](const char* entry, ShaderFrequency frequency) -> RHIShaderRef {
            auto code = ShaderUtils::load_builtin_shader(name, entry);
            if (code.empty()) return {};
            return backend->create_shader({.entry = entry, .frequency = frequency, .code = std::move(code)});
        };
        const auto vertex = load_stage("VSMain", SHADER_FREQUENCY_VERTEX);
        if (!vertex) return false;

        const auto create_pipeline = [&](const RHIShaderRef& pixel, const RHIRootSignatureRef& root,
            RHIFormat format) -> RHIGraphicsPipelineRef {
            auto info = pipe_info;
            info.vertex_shader = vertex;
            info.fragment_shader = pixel;
            info.root_signature = root;
            info.color_attachment_formats[0] = format;
            return backend->create_graphics_pipeline(info);
        };

        const auto create_pair = [&](const RHIShaderRef& pixel) {
            PipelinePair pair;
            if (!pixel || pixel->get_reflect_info().resources.empty()) return pair;

            RHIRootSignatureInfo layout{};
            layout.add_entry_from_reflect(vertex).add_entry_from_reflect(pixel);
            pair.root = backend->create_root_signature(layout);
            if (!pair.root) return pair;

            pair.display = create_pipeline(pixel, pair.root, display_format);
            pair.hdr = create_pipeline(pixel, pair.root, get_hdr_format());
            pair.descriptors = pair.root->create_descriptor_set(0);
            return pair;
        };

        auto base = create_pair(load_stage("PSMain", SHADER_FREQUENCY_FRAGMENT));
        if (!base.display || !base.descriptors) return false;
        auto environment = create_pair(load_stage("EnvironmentPSMain", SHADER_FREQUENCY_FRAGMENT));
        if (require_complete && (!base.hdr || !environment.display || !environment.hdr || !environment.descriptors))
            return false;
        if (!environment.display || !environment.descriptors)
            ERR(LogDeferredLighting, "Failed to create the environment lighting pipeline");

        if (require_complete) {
            // The directional shaders use a subset of the existing descriptor layouts.
            if (const auto pixel = load_stage("DirectionalPSMain", SHADER_FREQUENCY_FRAGMENT)) {
                directional_pipeline_ = create_pipeline(pixel, base.root, display_format);
                hdr_directional_pipeline_ = create_pipeline(pixel, base.root, get_hdr_format());
            }
            if (const auto pixel = load_stage("DirectionalEnvironmentPSMain", SHADER_FREQUENCY_FRAGMENT)) {
                directional_environment_pipeline_ = create_pipeline(pixel, environment.root, display_format);
                hdr_directional_environment_pipeline_ = create_pipeline(pixel, environment.root, get_hdr_format());
            }
        }

        root_signature_ = std::move(base.root);
        descriptor_set_ = std::move(base.descriptors);
        pipeline_ = std::move(base.display);
        hdr_pipeline_ = std::move(base.hdr);
        environment_root_ = std::move(environment.root);
        environment_descriptors_ = std::move(environment.descriptors);
        environment_pipeline_ = std::move(environment.display);
        hdr_environment_pipeline_ = std::move(environment.hdr);
        INFO(LogDeferredLighting, "Created lighting pipelines from {}", name);
        return true;
    };

    if (backend->supports_direct_resource_indexing()) {
        if (create_variant("deferred_lighting_dxil", true)) return true;
        WARN(LogDeferredLighting, "Could not create the DXIL lighting pipelines, using Shader Model 5");
    }
    return create_variant("deferred_lighting", false);
}

void DeferredLightingPass::set_per_frame_data(const Vec3& camera_pos, const Mat4& view, const Mat4& projection) {
    per_frame_data_.camera_pos = camera_pos;
    per_frame_data_.view_proj = view * projection;
    per_frame_data_.inv_view_proj = per_frame_data_.view_proj.inverse();
    per_frame_data_.depth_unproject = {projection(2, 2), projection(3, 2)};
}

void DeferredLightingPass::set_main_light(const Vec3& dir, const Vec3& color, float intensity) {
    per_frame_data_.main_light_dir = dir;
    per_frame_data_.main_light_color = color;
    per_frame_data_.main_light_intensity = intensity;
}

void DeferredLightingPass::set_lights(const std::vector<ShaderLightData>& lights) {
    lights_data_ = lights;
    per_frame_data_.light_count = static_cast<uint32_t>(std::min(lights.size(), static_cast<size_t>(MAX_LIGHTS)));
}


void DeferredLightingPass::build(RDGBuilder& builder) {
    if (!initialized_ || !pipeline_) {
        return;
    }
    auto render_system = EngineContext::render_system();
    if (!render_system) return;
    
    auto swapchain = render_system->get_swapchain();
    if (!swapchain) return;
    
    uint32_t current_frame = swapchain->get_current_frame_index();
    RHITextureRef back_buffer = swapchain->get_texture(current_frame);
    if (!back_buffer) return;
    
    RDGTextureHandle color_target = builder.create_texture("DeferredLighting_Output")
        .import(back_buffer, RESOURCE_STATE_COLOR_ATTACHMENT)
        .finish();
        
    build(builder, color_target);
}

void DeferredLightingPass::build(RDGBuilder& builder, const GBufferOutputHandles& gbuffer) {
    if (!initialized_ || !pipeline_) {
        return;
    }
    auto render_system = EngineContext::render_system();
    if (!render_system) return;
    
    auto swapchain = render_system->get_swapchain();
    if (!swapchain) return;
    
    uint32_t current_frame = swapchain->get_current_frame_index();
    RHITextureRef back_buffer = swapchain->get_texture(current_frame);
    if (!back_buffer) return;
    
    RDGTextureHandle color_target = builder.create_texture("DeferredLighting_Output")
        .import(back_buffer, RESOURCE_STATE_COLOR_ATTACHMENT)
        .finish();
        
    build(builder, color_target, gbuffer);
}

void DeferredLightingPass::build(RDGBuilder& builder, RDGTextureHandle color_target) {
    // Get GBuffer texture nodes from blackboard (created by GBufferPass)
    auto albedo_node = builder.get_blackboard().texture("GBuffer_AlbedoAO");
    auto normal_node = builder.get_blackboard().texture("GBuffer_NormalRoughness");
    auto material_node = builder.get_blackboard().texture("GBuffer_Material");
    auto emission_node = builder.get_blackboard().texture("GBuffer_Emission");
    RDGTextureNodeRef depth_node = nullptr;
    if (auto* gbuffer_pass = builder.get_blackboard().pass("GBuffer_Pass")) {
        gbuffer_pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef node) {
            if (edge->as_depth_stencil) depth_node = node;
        });
    }
    
    if (!albedo_node || !normal_node || !material_node || !emission_node || !depth_node) {
        ERR(LogDeferredLighting, "Failed to get GBuffer textures from blackboard");
        return;
    }
    
    // Use the handle-based overload with proper RDG dependencies
    GBufferOutputHandles gbuffer{
        albedo_node->get_handle(),
        normal_node->get_handle(),
        material_node->get_handle(),
        emission_node->get_handle(),
        depth_node->get_handle()
    };
    build(builder, color_target, gbuffer);
}

void DeferredLightingPass::build(RDGBuilder& builder, RDGTextureHandle color_target, const GBufferOutputHandles& gbuffer,
    const DirectionalShadowMap* shadow, const FilteredEnvironment* environment, const AreaShadowMap* area_shadow,
    TextureSubresourceRange output_range, std::optional<RDGTextureHandle> ambient_visibility, float distant_normal_filter) {
    if (!initialized_ || !pipeline_) {
        return;
    }
    
    const auto target_extent = builder.get_texture_extent(color_target);
    const Extent2D extent{target_extent.width, target_extent.height};
    if (!extent.width || !extent.height) return;
    const bool hdr = builder.get_texture_format(color_target) == get_hdr_format();
    const auto& environment_pipeline = hdr ? hdr_environment_pipeline_ : environment_pipeline_;
    if (!environment_pipeline || !environment_descriptors_) environment = nullptr;
    auto pipeline = environment ? environment_pipeline : (hdr ? hdr_pipeline_ : pipeline_);
    if (per_frame_data_.light_count == 0) {
        const auto& directional = environment ?
            (hdr ? hdr_directional_environment_pipeline_ : directional_environment_pipeline_) :
            (hdr ? hdr_directional_pipeline_ : directional_pipeline_);
        if (directional) pipeline = directional;
    }
    if (!pipeline) return;
    const auto& root = environment ? environment_root_ : root_signature_;
    const auto& descriptors = environment ? environment_descriptors_ : descriptor_set_;
    const bool use_virtual_shadow = shadow && shadow->virtual_map.has_value();

    // Declare read dependencies on GBuffer textures via RDG
    const auto pass_name = output_range.aspect == TEXTURE_ASPECT_NONE ? "DeferredLighting_Pass" :
        "ProbeFaceLighting" + std::to_string(output_range.base_array_layer);
    auto rp_builder = builder.create_render_pass(pass_name)
        .root_signature(root)
        .color(0, color_target, ATTACHMENT_LOAD_OP_DONT_CARE, ATTACHMENT_STORE_OP_STORE, {}, output_range)
        .read(0, 0, 0, gbuffer.albedo_ao)
        .read(0, 1, 0, gbuffer.normal_roughness)
        .read(0, 2, 0, gbuffer.material)
        .read(0, 4, 0, gbuffer.emission)
        .read(0, 3, 0, gbuffer.depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
        .read(0, 5, 0, shadow ? shadow->depth : gbuffer.depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
        .read(0, 9, 0, area_shadow ? area_shadow->depth : gbuffer.depth, VIEW_TYPE_2D_ARRAY,
            {TEXTURE_ASPECT_DEPTH, 0, 1, 0, area_shadow ? area_shadow->layers : 1});
    if (ambient_visibility) {
        rp_builder.read(0, 10, 0, *ambient_visibility);
    } else {
        rp_builder.read(0, 10, 0, gbuffer.depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1});
    }
    if (use_virtual_shadow) {
        rp_builder.read(0, 11, 0, shadow->virtual_map->atlas)
            .read(0, 12, 0, shadow->virtual_map->page_table);
    } else {
        rp_builder.descriptor_set(0, descriptors);
    }
    if (environment) {
        const auto irradiance = builder.create_texture("EnvironmentIrradiance")
            .import(environment->irradiance, RESOURCE_STATE_SHADER_RESOURCE).finish();
        const auto specular = builder.create_texture("EnvironmentSpecular")
            .import(environment->specular, RESOURCE_STATE_SHADER_RESOURCE).finish();
        const auto brdf = builder.create_texture("EnvironmentBrdf")
            .import(environment->brdf, RESOURCE_STATE_SHADER_RESOURCE).finish();
        rp_builder.read(0, 6, 0, irradiance, VIEW_TYPE_CUBE)
            .read(0, 7, 0, specular, VIEW_TYPE_CUBE).read(0, 8, 0, brdf);
    }

    auto frame_data = per_frame_data_;
    frame_data.shadow_enabled = shadow ? (use_virtual_shadow ? 2.0f : 1.0f) : 0.0f;
    frame_data.light_view_proj = shadow ? shadow->view_projection : Mat4::Identity();
    frame_data.virtual_near_view_proj = shadow && shadow->clipmap ?
        shadow->clipmap->front().view_projection : Mat4::Identity();
    frame_data.environment_intensity = environment ? environment->intensity : 0.0f;
    frame_data.environment_max_lod = environment ? float(environment->specular->get_info().mip_levels - 1) : 0.0f;
    frame_data.linear_output = uint32_t(hdr);
    frame_data.use_ambient_visibility = ambient_visibility.has_value();
    frame_data.distant_normal_filter = distant_normal_filter;
    rp_builder.execute([this, extent, frame_data, lights = lights_data_, pipeline, root](RDGPassContext context) {
        RHICommandListRef cmd = context.command;
        if (!cmd) return;
        const auto& descriptors = context.descriptors[0];
        
        cmd->set_viewport({0, 0}, {extent.width, extent.height});
        cmd->set_scissor({0, 0}, {extent.width, extent.height});
        cmd->set_graphics_pipeline(pipeline);
        
        // Bind sampler for GBuffer textures if reflected
        if (gbuffer_sampler_ && root->get_info().find_entry(0, 0, RESOURCE_TYPE_SAMPLER)) {
            descriptors->write_sampler(0, gbuffer_sampler_);
        }
        
        if (per_frame_buffer_) {
            if (void* mapped = per_frame_buffer_->map()) {
                memcpy(mapped, &frame_data, sizeof(frame_data));
                per_frame_buffer_->unmap();
            }
            descriptors->write_buffer(0, per_frame_buffer_);
        }
        
        // Upload and bind light buffer (cbuffer b1)
        if (light_buffer_) {
            void* mapped = light_buffer_->map();
            if (mapped) {
                size_t copy_count = std::min(lights.size(), static_cast<size_t>(MAX_LIGHTS));
                memset(mapped, 0, sizeof(ShaderLightData) * MAX_LIGHTS);
                if (copy_count > 0) {
                    memcpy(mapped, lights.data(), sizeof(ShaderLightData) * copy_count);
                }
                light_buffer_->unmap();
            }
        }
        if (light_buffer_) {
            descriptors->write_buffer(1, light_buffer_);
        }
        
        cmd->bind_descriptor_set(descriptors, 0);
        cmd->draw(3, 1, 0, 0);  // 3 vertices for full-screen triangle using SV_VertexID
    })
    .finish();
}

} // namespace render
