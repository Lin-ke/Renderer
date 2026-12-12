#pragma once

#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/render_pass/mesh_pass.h"
#include "engine/function/render/render_pass/virtual_shadow_map.h"
#include <optional>
#include <unordered_map>

namespace render {

struct GpuClusterFrame;
struct GpuClusterGeometry;
struct GpuClusterVrsHistory;
struct GBufferOutputHandles;
struct VirtualShadowCache;

struct GpuClusterRasterOptions {
    uint32_t software_edge_limit = 32;
    float lod_pixel_error = 1.0f;
};

class GpuClusterPass {
public:
    bool init(RHIFormat depth_format);
    bool supports_shading() const { return bool(indexed_textures_); }
    bool can_shade(const DrawBatch& batch) const;
    bool can_cast_directional_shadow(const DrawBatch& batch) const;
    std::shared_ptr<GpuClusterFrame> build(RDGBuilder& graph, std::span<const DrawBatch> batches,
        const Mat4& view_projection, RDGTextureHandle depth, Extent2D extent, GBufferOutputHandles& gbuffer,
        GpuClusterRasterOptions options = {}, std::optional<uint64_t> frame_id = std::nullopt,
        bool directional_shadow = false);
    bool prepare(GpuClusterFrame& frame, RDGExecution& execution, uint32_t frame_slot);
    bool add_directional_shadow(RDGBuilder& graph, GpuClusterFrame& frame, RDGTextureHandle depth,
        uint32_t size, const Mat4& view_projection, std::optional<VirtualShadowWork> page_work = std::nullopt) const;
    bool can_build_virtual_shadow(const GpuClusterFrame& frame) const;
    VirtualShadowMap add_virtual_shadow(RDGBuilder& graph, GpuClusterFrame& frame,
        RDGTextureHandle receiver_depth, const Mat4& inverse_view_projection, const VirtualShadowClipmap& clipmap) const;
    void publish_history(const GpuClusterFrame& frame);
    void clear_geometry() { geometry_.reset(); }

private:
    struct Compute {
        RHIRootSignatureRef root;
        RHIComputePipelineRef pipeline;
    };
    struct Graphics {
        RHIRootSignatureRef root;
        RHIGraphicsPipelineRef pipeline;
    };
    Compute clear_, classify_, classify_lod_;
    std::array<Compute, 4> visibility_hi_z_, hi_z_;
    Compute reset_cluster_cull_work_, build_main_cluster_dispatch_, cull_deferred_clusters_, build_post_raster_dispatch_;
    Compute count_raster_ranges_, reserve_raster_ranges_, scatter_raster_ranges_, software_range_;
    Compute reserve_compact_indexed_main_, scan_compact_indexed_main_, finish_compact_indexed_main_, build_compact_indexed_main_;
    Compute prepare_compact_masked_main_, build_compact_masked_main_alpha_;
    Compute classify_vrs_rates_;
    Compute reset_shadow_draws_, cull_shadow_;
    Compute reset_virtual_shadow_requests_, mark_virtual_shadow_pages_, allocate_virtual_shadow_pages_;
    Compute cull_virtual_shadow_, store_virtual_shadow_pages_;
    Graphics hardware_, hardware_masked_, shade_vrs_;
    RHIGraphicsPipelineRef compact_indexed_main_hardware_;
    Graphics compact_indexed_main_fallback_;
    RHIGraphicsPipelineRef compact_masked_main_hardware_;
    Graphics compact_masked_main_fallback_;
    Graphics shadow_opaque_, shadow_masked_;
    RHISamplerRef material_sampler_;
    RHIDescriptorSetRef indexed_textures_;
    std::shared_ptr<GpuClusterGeometry> geometry_;
    std::array<std::array<RHIBufferRef, 6>, FRAMES_IN_FLIGHT> frame_buffers_;
    std::array<RHITextureRef, 2> history_textures_;
    std::optional<uint64_t> history_frame_id_;
    Extent2D history_extent_{};
    uint32_t history_read_index_ = 0;
    Mat4 history_view_projection_;
    std::unordered_map<uint32_t, Mat4> history_models_;
    RHITextureRef vrs_rates_;
    std::shared_ptr<GpuClusterVrsHistory> vrs_history_;
    std::shared_ptr<VirtualShadowCache> virtual_shadow_cache_;
};

}
