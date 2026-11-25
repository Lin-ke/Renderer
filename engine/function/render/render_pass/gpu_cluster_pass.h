#pragma once

#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/render_pass/mesh_pass.h"
#include <optional>
#include <unordered_map>

namespace render {

struct GpuClusterFrame;
struct GpuClusterGeometry;

struct GpuClusterRasterOptions {
    uint32_t software_edge_limit = 32;
    float lod_pixel_error = 1.0f;
};

class GpuClusterPass {
public:
    bool init(RHIFormat color_format, RHIFormat depth_format);
    bool is_ready() const { return bool(resolve_.pipeline); }
    std::shared_ptr<GpuClusterFrame> build(RDGBuilder& graph, std::span<const DrawBatch> batches,
        const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent,
        GpuClusterRasterOptions options = {},
        std::optional<uint64_t> frame_id = std::nullopt);
    bool prepare(GpuClusterFrame& frame, RDGBuilder& graph, uint32_t frame_slot);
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
    Compute clear_, unpack_depth_, hi_z_, classify_, classify_lod_;
    Compute reset_cluster_cull_work_, build_main_cluster_dispatch_, cull_deferred_clusters_, build_post_raster_dispatch_;
    Compute reset_raster_bins_, count_raster_ranges_, reserve_raster_ranges_, scatter_raster_ranges_, software_range_;
    Graphics hardware_, resolve_;
    std::shared_ptr<GpuClusterGeometry> geometry_;
    std::array<std::array<RHIBufferRef, 4>, FRAMES_IN_FLIGHT> frame_buffers_;
    std::array<RHITextureRef, 2> history_textures_;
    std::optional<uint64_t> history_frame_id_;
    Extent2D history_extent_{};
    uint32_t history_read_index_ = 0;
    Mat4 history_view_projection_;
    std::unordered_map<uint32_t, Mat4> history_models_;
};

}
