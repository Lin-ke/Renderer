#pragma once

#include "engine/function/render/graph/rdg_builder.h"

namespace render {

RHITextureInfo get_hi_z_texture_info(Extent2D extent);
RDGTextureHandle build_hi_z_pyramid(RDGBuilder& graph, RDGTextureHandle depth, Extent2D extent,
    TextureAspectFlags depth_aspect, const RHIRootSignatureRef& root, const RHIComputePipelineRef& pipeline,
    std::string_view name = "GpuHiZ", std::optional<RDGTextureHandle> output = std::nullopt);

}
