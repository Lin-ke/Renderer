#pragma once

#include "engine/function/render/rhi/rhi.h"

#include <optional>

namespace render {

struct FilteredEnvironment {
    RHITextureRef irradiance;
    RHITextureRef specular;
    RHITextureRef brdf;
    float intensity = 1.0f;
};

class EnvironmentLighting {
public:
    std::optional<FilteredEnvironment> prepare(const RHITextureRef& source, float intensity);

private:
    bool init(const RHIBackendRef& backend);
    std::optional<FilteredEnvironment> filter(const RHITextureRef& source);

    RHIRootSignatureRef cube_root_, brdf_root_;
    RHIComputePipelineRef cube_pipeline_, brdf_pipeline_;
    RHISamplerRef sampler_;
    RHITextureRef brdf_;
    std::weak_ptr<RHITexture> source_;
    std::optional<FilteredEnvironment> filtered_;
};

} // namespace render
