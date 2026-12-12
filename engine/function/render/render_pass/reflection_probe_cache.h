#pragma once

#include "engine/function/render/render_pass/mesh_pass.h"

#include <array>
#include <span>

struct RenderLights;

namespace render {

class DeferredLightingPass;
class GBufferPass;
struct ReflectionProbeFrame;

struct ReflectionProbeMap {
    static constexpr uint32_t max_probes = 3;
    RDGTextureHandle color{UINT32_MAX};
    RDGTextureHandle depth{UINT32_MAX};
    std::array<Vec4, max_probes> positions{};
    uint32_t count = 0;
    float near_plane = 0.05f;
    float far_plane = 28.0f;
};

class ReflectionProbeCache {
public:
    static std::shared_ptr<const ReflectionProbeFrame> declare(RDGBuilder& graph, std::span<const Vec3> positions,
        std::span<const DrawBatch> batches, const RenderLights& lights, ReflectionProbeMap& map);
    bool prepare(const std::shared_ptr<const ReflectionProbeFrame>& frame, RDGExecution& execution,
        const RHIQueueRef& queue, const RHITextureRef& area_shadow);

private:
    std::shared_ptr<GBufferPass> geometry_;
    std::shared_ptr<DeferredLightingPass> lighting_;
    std::shared_ptr<const ReflectionProbeFrame> cached_frame_;
    RHITextureRef area_shadow_;
    RHITextureRef color_;
    RHITextureRef depth_;
};

} // namespace render
