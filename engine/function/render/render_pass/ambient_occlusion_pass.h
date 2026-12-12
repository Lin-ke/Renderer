#pragma once

#include "engine/function/render/graph/rdg_builder.h"

struct RenderCamera;

namespace render {

enum class AmbientOcclusionMode { Graphics, Compute, AsyncCompute };

class AmbientOcclusionPass {
public:
    void init();
    bool is_ready() const { return pipeline_ != nullptr; }
    RDGTextureHandle build(RDGBuilder& graph, RDGTextureHandle depth, const RenderCamera& camera, float strength,
        AmbientOcclusionMode mode = AmbientOcclusionMode::Graphics) const;

private:
    RHIRootSignatureRef root_;
    RHIGraphicsPipelineRef pipeline_;
    RHIRootSignatureRef compute_root_;
    RHIComputePipelineRef compute_pipeline_;
};

} // namespace render
