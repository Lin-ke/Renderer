#include "engine/function/render/render_pass/environment_lighting.h"
#include "engine/core/log/Log.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"

DEFINE_LOG_TAG(LogEnvironmentLighting, "EnvironmentLighting");

namespace render {
namespace {

constexpr uint32_t irradiance_size = 32;
constexpr uint32_t specular_size = 128;
constexpr uint32_t specular_mips = 6;
constexpr uint32_t brdf_size = 128;
constexpr uint32_t cube_faces = 6;

struct alignas(16) FilterConstants {
    uint32_t resolution;
    float roughness;
    float padding[2]{};
};

} // namespace

bool EnvironmentLighting::init(const RHIBackendRef& backend) {
    if (cube_pipeline_ && brdf_pipeline_ && sampler_) return true;
    const auto create = [&](const char* entry, RHIRootSignatureRef& root) -> RHIComputePipelineRef {
        const auto shader = backend->create_shader({.entry = entry, .frequency = SHADER_FREQUENCY_COMPUTE,
            .code = ShaderUtils::load_builtin_shader("environment_lighting", entry)});
        if (!shader) return nullptr;
        RHIRootSignatureInfo layout;
        layout.add_push_constant({.size = sizeof(FilterConstants), .frequency = SHADER_FREQUENCY_COMPUTE});
        layout.add_entry_from_reflect(shader);
        root = backend->create_root_signature(layout);
        return root ? backend->create_compute_pipeline({shader, root}) : nullptr;
    };
    cube_pipeline_ = create("FilterCubeCS", cube_root_);
    brdf_pipeline_ = create("IntegrateBrdfCS", brdf_root_);
    sampler_ = backend->create_sampler({.address_mode_u = ADDRESS_MODE_CLAMP_TO_EDGE,
        .address_mode_v = ADDRESS_MODE_CLAMP_TO_EDGE, .address_mode_w = ADDRESS_MODE_CLAMP_TO_EDGE});
    return cube_pipeline_ && brdf_pipeline_ && sampler_;
}

std::optional<FilteredEnvironment> EnvironmentLighting::prepare(const RHITextureRef& source, float intensity) {
    if (!source || intensity <= 0.0f) return std::nullopt;
    if (source_.lock() != source) {
        EngineContext::run_device_task([&] { filtered_ = filter(source); });
        if (!filtered_) ERR(LogEnvironmentLighting, "Failed to prefilter the HDR environment map");
        source_ = source;
    }
    if (!filtered_) return std::nullopt;
    auto result = *filtered_;
    result.intensity = intensity;
    return result;
}

std::optional<FilteredEnvironment> EnvironmentLighting::filter(const RHITextureRef& source) {
    const auto backend = EngineContext::rhi();
    if (!backend || !init(backend)) {
        ERR(LogEnvironmentLighting, "Environment filter shaders or pipelines are unavailable");
        return std::nullopt;
    }
    const auto create_cube = [&](uint32_t size, uint32_t mips) {
        RHITextureInfo info{};
        info.format = FORMAT_R16G16B16A16_SFLOAT;
        info.extent = {size, size, 1};
        info.mip_levels = mips;
        info.array_layers = cube_faces;
        info.type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_TEXTURE_CUBE | RESOURCE_TYPE_RW_TEXTURE;
        return backend->create_texture(info);
    };
    auto irradiance = create_cube(irradiance_size, 1);
    auto specular = create_cube(specular_size, specular_mips);
    auto brdf = brdf_;
    if (!brdf) {
        RHITextureInfo info{};
        info.format = FORMAT_R16G16_SFLOAT;
        info.extent = {brdf_size, brdf_size, 1};
        info.type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE;
        brdf = backend->create_texture(info);
    }
    if (!irradiance || !specular || !brdf) {
        ERR(LogEnvironmentLighting, "Failed to allocate irradiance, specular or BRDF textures");
        return std::nullopt;
    }
    const auto input = backend->create_texture_view({.texture = source, .view_type = VIEW_TYPE_CUBE,
        .subresource = {TEXTURE_ASPECT_COLOR, 0, 1, 0, cube_faces}});
    const auto queue = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
    const auto pool = backend->create_command_pool({queue});
    const auto context = pool ? backend->create_command_context(pool) : nullptr;
    const auto fence = backend->create_fence(false);
    if (!input || !context || !fence) {
        ERR(LogEnvironmentLighting, "Failed to create environment source view or compute command resources");
        return std::nullopt;
    }

    context->begin_command();
    const auto dispatch = [&](const RHITextureRef& target, uint32_t mip, float roughness, bool cube) {
        const uint32_t size = target->get_info().extent.width >> mip;
        const uint32_t layers = target->get_info().array_layers;
        const TextureSubresourceRange range{TEXTURE_ASPECT_COLOR, mip, 1, 0, layers};
        const auto view = backend->create_texture_view({.texture = target,
            .view_type = cube ? VIEW_TYPE_2D_ARRAY : VIEW_TYPE_2D, .subresource = range});
        const auto& root = cube ? cube_root_ : brdf_root_;
        const auto descriptors = root->create_descriptor_set(0);
        if (!view || !descriptors) {
            ERR(LogEnvironmentLighting, "Failed to create a writable environment view for mip {}", mip);
            return false;
        }
        if (cube) {
            descriptors->update_descriptor({.binding = 0, .resource_type = RESOURCE_TYPE_TEXTURE, .texture_view = input});
            descriptors->write_sampler(0, sampler_);
        }
        descriptors->update_descriptor({.binding = cube ? 0u : 1u, .resource_type = RESOURCE_TYPE_RW_TEXTURE, .texture_view = view});
        context->texture_barrier({target, RESOURCE_STATE_UNDEFINED, RESOURCE_STATE_UNORDERED_ACCESS, range});
        context->set_compute_pipeline(cube ? cube_pipeline_ : brdf_pipeline_);
        context->bind_descriptor_set(descriptors, 0);
        FilterConstants constants{size, roughness};
        context->push_constants(&constants, sizeof(constants), SHADER_FREQUENCY_COMPUTE);
        context->dispatch((size + 7) / 8, (size + 7) / 8, layers);
        context->texture_barrier({target, RESOURCE_STATE_UNORDERED_ACCESS, RESOURCE_STATE_SHADER_RESOURCE, range});
        return true;
    };
    bool success = dispatch(irradiance, 0, -1.0f, true);
    for (uint32_t mip = 0; success && mip < specular_mips; ++mip)
        success = dispatch(specular, mip, float(mip) / (specular_mips - 1), true);
    if (success && !brdf_) success = dispatch(brdf, 0, 0.0f, false);
    context->end_command();
    if (!success) return std::nullopt;
    context->execute(fence, nullptr, nullptr);
    fence->wait();
    brdf_ = brdf;
    return FilteredEnvironment{irradiance, specular, brdf};
}

} // namespace render
