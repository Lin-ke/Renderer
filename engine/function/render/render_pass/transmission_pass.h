#pragma once

#include "engine/function/render/render_pass/mesh_pass.h"

#include <optional>
#include <span>

struct RenderCamera;

namespace render {

struct TransmissionFrame;
struct FilteredEnvironment;
struct ReflectionProbeMap;

class TransmissionPass {
public:
    void init();
    std::optional<RDGTextureHandle> build(RDGBuilder& graph, RDGTextureHandle opaque_color,
        RDGTextureHandle opaque_depth, Extent2D extent, const RenderCamera& camera,
        std::span<const DrawBatch> batches, std::shared_ptr<TransmissionFrame>& frame,
        const ReflectionProbeMap* probes = nullptr, const FilteredEnvironment* environment = nullptr,
        std::optional<RDGTextureHandle>* nearest_depth = nullptr) const;
    bool prepare(const TransmissionFrame& frame, RDGExecution& execution) const;

private:
    RHIRootSignatureRef peel_root_;
    RHIRootSignatureRef resolve_root_;
    RHIGraphicsPipelineRef peel_pipeline_;
    RHIGraphicsPipelineRef resolve_pipeline_;
    RHISamplerRef sampler_;
};

} // namespace render
