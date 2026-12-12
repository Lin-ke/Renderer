#pragma once

#include "engine/function/render/render_pass/render_pass.h"

namespace render {

class HDRDisplayPass {
public:
    void init(RHIFormat output_format);
    bool build(RDGBuilder& graph, RDGTextureHandle scene, RDGTextureHandle output,
        Extent2D extent, float exposure_ev, bool supersample = false, float sharpen_strength = 0.0f) const;

private:
    RHIRootSignatureRef root_;
    RHIGraphicsPipelineRef pipeline_;
};

} // namespace render
