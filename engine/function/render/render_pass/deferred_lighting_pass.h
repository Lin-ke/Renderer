#pragma once

#include "engine/function/render/render_pass/render_pass.h"
#include "engine/function/render/render_pass/g_buffer_pass.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/core/math/math.h"
#include <memory>
#include <vector>

namespace render {

// Forward declarations
struct DrawBatch;
struct DirectionalShadowMap;
struct AreaShadowMap;
struct FilteredEnvironment;

/**
 * @brief Light type enumeration
 */
enum class LightType : uint32_t {
    Directional = 0,
    Point = 1,
    Spot = 2,
    Disk = 3,
    Sphere = 4
};

/**
 * @brief Light data for shader (matches HLSL Light struct)
 */
struct ShaderLightData {
    Vec3 position;
    float radius;      // For disk/sphere, in world-space meters
    
    Vec3 color;
    float intensity;
    
    Vec3 direction;     // Light travel direction for directional/spot/disk
    union {
        float range;        // For point/spot
        float shadow_near;  // For a shadow-mapped area light
    };
    
    uint32_t type;      // LightType
    float inner_angle;  // For spot light (cosine)
    float outer_angle;  // For spot light (cosine)
    uint32_t shadow_flags; // Bit 0 enables contact shadows. The upper bits hold the atlas slot plus one.
};
static_assert(sizeof(ShaderLightData) == 64);

static constexpr uint32_t MAX_LIGHTS = 32;

/**
 * @brief Per-frame data for deferred lighting
 */
struct DeferredLightingPerFrameData {
    Vec3 camera_pos;
    float shadow_enabled;
    
    uint32_t light_count;
    float environment_intensity;
    float environment_max_lod;
    uint32_t linear_output;
    
    // First directional light (main light)
    Vec3 main_light_dir;
    float _padding2;
    Vec3 main_light_color;
    float main_light_intensity;
    
    Mat4 inv_view_proj;  // For reconstructing world position from depth
    Mat4 light_view_proj;
    Mat4 virtual_near_view_proj;
    Mat4 view_proj;
    Vec2 depth_unproject;
    uint32_t use_ambient_visibility;
    float distant_normal_filter;
};
static_assert(sizeof(DeferredLightingPerFrameData) == 336);

/**
 * @brief Deferred lighting pass
 * 
 * Computes lighting from G-Buffer data using PBR BRDF.
 * Supports multiple light types and IBL.
 */
class DeferredLightingPass : public RenderPass {
public:
    DeferredLightingPass();
    ~DeferredLightingPass() override;

    void init() override;
    void build(RDGBuilder& builder) override;
    void build(RDGBuilder& builder, RDGTextureHandle color_target);
    void build(RDGBuilder& builder, const GBufferOutputHandles& gbuffer);
    void build(RDGBuilder& builder, RDGTextureHandle color_target, const GBufferOutputHandles& gbuffer,
        const DirectionalShadowMap* shadow = nullptr, const FilteredEnvironment* environment = nullptr,
        const AreaShadowMap* area_shadow = nullptr, TextureSubresourceRange output_range = {},
        std::optional<RDGTextureHandle> ambient_visibility = std::nullopt, float distant_normal_filter = 0.0f);

    std::string_view get_name() const override { return "DeferredLightingPass"; }
    PassType get_type() const override { return PassType::DeferredLighting; }

    /**
     * @brief Update per-frame data
     */
    void set_per_frame_data(const Vec3& camera_pos, const Mat4& view, const Mat4& projection);
    
    /**
     * @brief Set main directional light
     */
    void set_main_light(const Vec3& dir, const Vec3& color, float intensity);
    
    /**
     * @brief Set additional lights (point, spot, extra directional)
     */
    void set_lights(const std::vector<ShaderLightData>& lights);
    
    /**
     * @brief Check if pass is ready
     */
    bool is_ready() const { return initialized_ && pipeline_ != nullptr; }

    /**
     * @brief Get output format
     */
    static RHIFormat get_hdr_format() { return FORMAT_R16G16B16A16_SFLOAT; }

private:
    bool create_pipelines();
    void create_uniform_buffers();
    void create_quad_geometry();

    RHIGraphicsPipelineRef pipeline_;
    RHIGraphicsPipelineRef hdr_pipeline_;
    RHIRootSignatureRef root_signature_;
    RHIDescriptorSetRef descriptor_set_;
    RHIGraphicsPipelineRef environment_pipeline_;
    RHIGraphicsPipelineRef hdr_environment_pipeline_;
    RHIRootSignatureRef environment_root_;
    RHIDescriptorSetRef environment_descriptors_;
    RHIGraphicsPipelineRef directional_pipeline_;
    RHIGraphicsPipelineRef hdr_directional_pipeline_;
    RHIGraphicsPipelineRef directional_environment_pipeline_;
    RHIGraphicsPipelineRef hdr_directional_environment_pipeline_;
    
    // Full-screen quad
    RHIBufferRef quad_vertex_buffer_;
    RHIBufferRef quad_index_buffer_;
    
    // Uniform buffers
    RHIBufferRef per_frame_buffer_;
    RHIBufferRef light_buffer_;  // SSBO for multiple lights
    
    // Sampler for GBuffer textures
    RHISamplerRef gbuffer_sampler_;
    
    DeferredLightingPerFrameData per_frame_data_;
    
    std::vector<ShaderLightData> lights_data_;
    
    bool initialized_ = false;
};

using DeferredLightingPassRef = std::shared_ptr<DeferredLightingPass>;

} // namespace render
