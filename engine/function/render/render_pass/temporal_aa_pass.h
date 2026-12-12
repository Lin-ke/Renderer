#pragma once

#include "engine/core/math/math.h"
#include "engine/function/render/graph/rdg_builder.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace render {

struct TemporalAAFrame {
    struct Constants {
        Mat4 inverse_current_view_projection;
        Mat4 previous_view_projection;
        Vec3 camera_position;
        uint32_t reset = 1;
        Vec2 extent;
        Vec2 camera_jitter;
        float exposure_scale = 1.0f;
        float padding[3]{};
    };
    static_assert(sizeof(Constants) == 176);

    RDGTextureHandle previous_history{UINT32_MAX};
    RDGTextureHandle output{UINT32_MAX};
    Extent2D extent{};
    uint64_t frame_id = UINT64_MAX;
    std::shared_ptr<Constants> constants;
};

class TemporalAAPass {
public:
    static std::vector<Vec2> default_jitter_pattern();

    bool init();
    bool is_ready() const;
    std::shared_ptr<TemporalAAFrame> build(RDGBuilder& graph, RDGTextureHandle color, RDGTextureHandle depth,
        std::optional<RDGTextureHandle> transmission_depth, Extent2D extent, const Mat4& inverse_view_projection,
        const Mat4& previous_view_projection, Vec3 camera_position, Vec2 camera_jitter,
        bool reset, uint64_t frame_id, float exposure_ev = 0.0f) const;
    bool prepare(TemporalAAFrame& frame, RDGExecution& execution);
    void publish_history(const TemporalAAFrame& frame);
    void reset_history();

private:
    RHIRootSignatureRef root_;
    RHIGraphicsPipelineRef pipeline_;
    RHIRootSignatureRef opaque_root_;
    RHIGraphicsPipelineRef opaque_pipeline_;
    RHISamplerRef sampler_;
    std::array<RHITextureRef, 2> history_textures_;
    Extent2D history_extent_{};
    uint32_t history_read_index_ = 0;
    std::optional<uint64_t> history_frame_id_;
};

} // namespace render
