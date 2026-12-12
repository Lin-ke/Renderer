#pragma once

#include "engine/function/render/render_pass/g_buffer_pass.h"

struct RenderCamera;

namespace render {

class DiffuseBouncePass {
public:
    void init();
    bool is_ready() const { return gather_pipeline_ && composite_pipeline_; }
    void build(RDGBuilder& graph, RDGTextureHandle direct, RDGTextureHandle output,
        const GBufferOutputHandles& gbuffer, Extent2D extent, const RenderCamera& camera, float strength) const;

private:
    RHIRootSignatureRef gather_root_;
    RHIRootSignatureRef composite_root_;
    RHIGraphicsPipelineRef gather_pipeline_;
    RHIGraphicsPipelineRef composite_pipeline_;
};

} // namespace render
