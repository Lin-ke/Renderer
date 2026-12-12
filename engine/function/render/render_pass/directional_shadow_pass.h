#pragma once

#include "engine/function/render/render_pass/mesh_pass.h"
#include "engine/function/render/render_pass/virtual_shadow_map.h"

#include <optional>
#include <span>

struct RenderCamera;
class RDGExecution;

namespace render {

class GpuClusterPass;
struct GpuClusterFrame;
struct DirectionalShadowFallbackFrame;

struct DirectionalShadowMap {
    RDGTextureHandle depth;
    Mat4 view_projection;
    std::optional<VirtualShadowMap> virtual_map;
    std::optional<VirtualShadowClipmap> clipmap;
    std::shared_ptr<const DirectionalShadowFallbackFrame> fallback;
};

struct ShadowCaster {
    RHIBufferRef positions, texcoords, indices;
    RHITextureRef albedo;
    Mat4 model;
    BoundingBox bounds;
    uint32_t count, offset;
    float alpha_clip;
};

class DirectionalShadowFallbackCache {
public:
    bool prepare(const DirectionalShadowFallbackFrame& frame, RDGExecution& execution, const RHIBackendRef& backend);
    void publish_submitted(const std::shared_ptr<const DirectionalShadowFallbackFrame>& frame);
    void clear();

private:
    RHITextureRef depth_;
    std::shared_ptr<const DirectionalShadowFallbackFrame> submitted_frame_;
    std::vector<uint64_t> albedo_revisions_;
};

class ShadowMapRasterizer {
public:
    void init();
    bool is_ready() const { return pipeline_ && masked_pipeline_ && sampler_; }
    static std::vector<ShadowCaster> collect_casters(std::span<const DrawBatch> batches,
        const GpuClusterPass* clustered = nullptr);
    RDGRenderPassHandle add_depth_pass(RDGBuilder& graph, std::string name, RDGTextureHandle depth, uint32_t size, uint32_t layer,
        const Mat4& view_projection, std::span<const ShadowCaster> casters,
        AttachmentLoadOp load = ATTACHMENT_LOAD_OP_CLEAR) const;
    std::optional<DirectionalShadowMap> build_directional(RDGBuilder& graph, std::span<const DrawBatch> batches,
        const RenderCamera& camera, Vec3 light_direction, const GpuClusterPass* clusters = nullptr,
        GpuClusterFrame* cluster_frame = nullptr, bool virtual_shadow = false, bool cache_virtual_fallback = false) const;

private:
    RHIGraphicsPipelineRef pipeline_;
    RHIGraphicsPipelineRef masked_pipeline_;
    RHIRootSignatureRef root_;
    RHIDescriptorSetRef descriptors_;
    RHISamplerRef sampler_;
};

} // namespace render
