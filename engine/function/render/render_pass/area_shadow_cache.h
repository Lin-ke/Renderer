#pragma once

#include "engine/function/render/render_pass/directional_shadow_pass.h"

namespace render {

struct ShaderLightData;
struct AreaShadowFrame;

struct AreaShadowMap {
    RDGTextureHandle depth{UINT32_MAX};
    uint32_t layers = 0;
};

class AreaShadowCache {
public:
    static std::shared_ptr<const AreaShadowFrame> declare(RDGBuilder& graph, std::span<ShaderLightData> lights,
        std::span<const DrawBatch> batches, AreaShadowMap& map);
    bool prepare(const std::shared_ptr<const AreaShadowFrame>& frame, RDGExecution& execution,
        const ShadowMapRasterizer& rasterizer, const RHIQueueRef& queue);
    const RHITextureRef& atlas() const { return atlas_; }

private:
    RHITextureRef atlas_;
    std::shared_ptr<const AreaShadowFrame> cached_frame_;
};

} // namespace render
