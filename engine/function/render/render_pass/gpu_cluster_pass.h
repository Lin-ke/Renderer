#pragma once

#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/render_pass/mesh_pass.h"
#include <unordered_map>

namespace render {

struct GpuClusterFrame;
struct GpuClusterGeometry;

struct GpuClusterRasterOptions {
    uint32_t software_edge_limit = 32;
    bool native_hardware = false;
    bool software_seed_depth = false;
    bool sort_hardware = true;
    bool legacy_seed = false;
    bool compact_software = true;
};

class GpuClusterPass {
public:
    bool init(RHIFormat color_format, RHIFormat depth_format);
    bool is_ready() const { return bool(resolve_.pipeline); }
    bool supports_shared_visibility() const { return bool(resolve_shared_.pipeline); }
    bool supports_native_hardware() const { return clear_shared_.pipeline && resolve_native_.pipeline; }
    bool supports_software_seed_depth() const { return software_seed_depth_.pipeline && software_compact_seed_depth_.pipeline; }
    std::shared_ptr<GpuClusterFrame> build(RDGBuilder& graph, std::span<const DrawBatch> batches,
        const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent, bool use_hi_z,
        bool async_compute = false, bool shared_visibility = false, GpuClusterRasterOptions options = {},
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
    Compute clear_, reset_hardware_, classify_, bin_seed_, bin_remaining_, software_, unpack_depth_, hi_z_;
    Compute clear_shared_, unpack_shared_depth_;
    Compute bin_native_seed_, bin_native_remaining_, compact_native_, unpack_native_depth_, pack_native_, software_seed_depth_;
    Compute classify_temporal_, reset_sorted_, bin_sorted_main_, bin_sorted_post_, prefix_sorted_, scatter_sorted_;
    Compute reset_software_work_, compact_software_work_, build_software_dispatch_, software_compact_, software_compact_seed_depth_;
    Graphics hardware_, resolve_, hardware_shared_, resolve_shared_, hardware_native_, resolve_native_;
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
