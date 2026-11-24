#pragma once

#include "engine/function/render/render_system/gpu_scene.h"

namespace render {

class GpuDrivenPass {
public:
    bool init();
    std::shared_ptr<GpuSceneFrame> build(RDGBuilder& graph, const std::vector<DrawBatch>& instances,
        const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent, bool debug_colors = false);
    bool prepare(GpuSceneFrame& frame, RDGBuilder& graph, uint32_t frame_slot);
    bool supports_gbuffer() const { return bool(indexed_textures_); }
    bool supports_hi_z() const { return hi_z_pipeline_ && occlusion_pipeline_; }
    std::shared_ptr<GpuSceneFrame> build_gbuffer(RDGBuilder& graph, const std::vector<DrawBatch>& instances,
        const Mat4& view, const Mat4& proj, RDGTextureHandle depth, Extent2D extent, bool depth_prepass,
        GBufferOutputHandles& targets, bool occlusion_culling = false);
private:
    struct DrawList { RDGBufferHandle arguments, visible_ids, counter; };
    DrawList build_draw_list(RDGBuilder& graph, const std::shared_ptr<GpuSceneFrame>& frame);
    DrawList build_arguments(RDGBuilder& graph, const GpuSceneFrame& frame, std::optional<RDGTextureHandle> hi_z = {});
    void init_gbuffer(RHIBackend& backend);
    GpuScene scene_;
    RHIRootSignatureRef reset_root_, cull_root_, raster_root_;
    RHIComputePipelineRef reset_pipeline_, cull_pipeline_;
    RHIRootSignatureRef hi_z_root_, occlusion_root_;
    RHIComputePipelineRef hi_z_pipeline_, occlusion_pipeline_;
    RHIGraphicsPipelineRef raster_pipeline_;
    RHIRootSignatureRef gbuffer_root_, depth_root_;
    std::array<RHIGraphicsPipelineRef, CULL_MODE_MAX_ENUM> gbuffer_pipelines_;
    RHIGraphicsPipelineRef depth_pipeline_;
    RHISamplerRef material_sampler_;
    RHIDescriptorSetRef indexed_textures_;
};

}
