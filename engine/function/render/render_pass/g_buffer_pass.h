#pragma once

#include "engine/function/render/render_pass/render_pass.h"
#include "engine/function/render/render_resource/shader.h"
#include "engine/core/math/math.h"
#include <array>
#include <memory>
#include <optional>
#include <vector>

class RenderSystem;

namespace render {

// Forward declarations
struct DrawBatch;

/**
 * @brief Output handles from G-Buffer pass for downstream passes
 */
struct GBufferOutputHandles {
    RDGTextureHandle albedo_ao{UINT32_MAX};
    RDGTextureHandle normal_roughness{UINT32_MAX};
    RDGTextureHandle material{UINT32_MAX};
    RDGTextureHandle emission{UINT32_MAX};
    RDGTextureHandle depth{UINT32_MAX};
    std::optional<RDGTextureHandle> cluster_occlusion_hi_z;
};

/**
 * @brief G-Buffer data structure for deferred rendering
 * 
 * Layout:
 * - RT0: Albedo (RGB) + AO (A)
 * - RT1: Normal (RGB) + roughness (A) 
 * - RT2: Metallic (R) + clearcoat roughness (G) + specular (B) + nonzero emission flag (A)
 * - RT3: Linear HDR emission (RGB)
 */
struct GBufferData {
    static constexpr uint32_t ALBEDO_AO_INDEX = 0;
    static constexpr uint32_t NORMAL_ROUGHNESS_INDEX = 1;
    static constexpr uint32_t MATERIAL_INDEX = 2;
    static constexpr uint32_t EMISSION_INDEX = 3;
    static constexpr uint32_t COUNT = 4;
};

/**
 * @brief Per-frame uniform data for G-Buffer pass
 */
struct GBufferPerFrameData {
    Mat4 view;
    Mat4 proj;
    Vec3 camera_pos;
    float _padding;
};

/**
 * @brief Per-object uniform data for G-Buffer pass
 */
struct GBufferPerObjectData {
    Mat4 model;
    Mat4 inv_model;
};

/**
 * @brief Material data for G-Buffer pass (matches HLSL cbuffer)
 * 
 * Texture slots:
 * - t0: Albedo/Diffuse map
 * - t1: Normal map
 * - t2: ARM map (AO=R, Roughness=G, Metallic=B) - preferred
 * - t3: Roughness map (when ARM not available)
 * - t4: Metallic map (when ARM not available)
 * - t5: AO map (when ARM not available)
 * - t6: Emission map
 * 
 * The layout is shared by the constant buffer and the Cluster structured buffer.
 */
struct alignas(16) GBufferMaterialData {
    Vec4 albedo;
    Vec3 emission;
    float alpha_clip;
    float roughness;
    float metallic;
    float specular;
    float use_albedo_map;
    float use_normal_map;
    float use_arm_map;
    float use_roughness_map;
    float use_metallic_map;
    float use_ao_map;
    float use_emission_map;
    float use_packed_occlusion = 1.0f;
    float clearcoat_roughness = 0.0f;
};
static_assert(sizeof(GBufferMaterialData) == 80);

/**
 * @brief G-Buffer rendering pass for deferred shading
 * 
 * Renders scene geometry into multiple render targets for deferred lighting.
 */
class GBufferPass : public RenderPass {
public:
    GBufferPass();
    ~GBufferPass() override;

    void init() override;
    void build(RDGBuilder& builder) override;
    
    /**
     * @brief Build G-Buffer pass with explicit batches and depth dependency
     * @param builder RDG builder
     * @param depth_target Depth texture from DepthPrePass (read-only, LOAD op)
     * @param batches Draw batches to render
     * @return Output handles for downstream passes (e.g. DeferredLightingPass)
     */
    std::optional<GBufferOutputHandles> build(RDGBuilder& builder, RDGTextureHandle depth_target,
               const std::vector<DrawBatch>& batches, const GBufferOutputHandles* existing_targets = nullptr,
               AttachmentLoadOp depth_load = ATTACHMENT_LOAD_OP_LOAD, std::string pass_name = "GBuffer_Pass");

    std::string_view get_name() const override { return "GBufferPass"; }
    PassType get_type() const override { return PassType::GBuffer; }

    /**
     * @brief Update per-frame uniforms
     */
    void set_per_frame_data(const Mat4& view, const Mat4& proj, const Vec3& camera_pos);

    /**
     * @brief Check if pass is ready
     */
    bool is_ready() const { return initialized_ && pipeline_ != nullptr; }

    /**
     * @brief Get G-Buffer texture formats
     */
    static RHIFormat get_albedo_ao_format() { return FORMAT_R8G8B8A8_UNORM; }
    static RHIFormat get_normal_roughness_format() { return FORMAT_R8G8B8A8_UNORM; }
    static RHIFormat get_material_format() { return FORMAT_R8G8B8A8_UNORM; }
    static RHIFormat get_emission_format() { return FORMAT_R16G16B16A16_SFLOAT; }
    static RHIFormat get_depth_format() { return FORMAT_D32_SFLOAT; }
    static GBufferOutputHandles create_targets(RDGBuilder& builder, Extent2D extent, RDGTextureHandle depth,
        bool allow_storage = false);
    static void bind_targets(RDGRenderPassBuilder& pass, const GBufferOutputHandles& targets, AttachmentLoadOp depth_load,
        AttachmentLoadOp color_load = ATTACHMENT_LOAD_OP_CLEAR);
    static std::array<RHITextureRef, 7> fallback_textures(RenderSystem& renderer);
    static RHISamplerRef create_material_sampler();

private:
    void create_occlusion_pipeline();
    void create_shaders();
    void create_pipeline();
    void create_uniform_buffers();

    void create_samplers();

    ShaderRef vertex_shader_;
    ShaderRef fragment_shader_;
    RHIGraphicsPipelineRef pipeline_;
    RHIGraphicsPipelineRef double_sided_pipeline_;
    RHIGraphicsPipelineRef front_cull_pipeline_;
    RHIRootSignatureRef root_signature_;
    RHIDescriptorSetRef descriptor_set_;
    RHIRootSignatureRef occlusion_root_;
    RHIComputePipelineRef occlusion_pipeline_;

    // Uniform buffers
    RHIBufferRef per_frame_buffer_;   // Slot b0: view, proj, camera

    // Sampler
    RHISamplerRef default_sampler_;   // Slot s0

    GBufferPerFrameData per_frame_data_;

    // Stored batches for deferred rendering

    bool initialized_ = false;
};

using GBufferPassRef = std::shared_ptr<GBufferPass>;

} // namespace render
