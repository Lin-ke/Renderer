#include "hi_z_pyramid.h"
#include <algorithm>
#include <bit>

namespace render {

RHITextureInfo get_hi_z_texture_info(Extent2D extent) {
    // Mip zero covers 2x2 pixels. Power-of-two padding keeps every mip's footprint exactly dyadic.
    const Extent3D size{std::bit_ceil((extent.width + 1) / 2), std::bit_ceil((extent.height + 1) / 2), 1};
    return {.format = FORMAT_R32_SFLOAT, .extent = size, .mip_levels = uint32_t(std::bit_width(std::max(size.width, size.height))),
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE};
}

RDGTextureHandle build_hi_z_pyramid(RDGBuilder& graph, RDGTextureHandle depth, Extent2D extent,
    TextureAspectFlags depth_aspect, const RHIRootSignatureRef& root, const RHIComputePipelineRef& pipeline,
    std::string_view name, std::optional<RDGTextureHandle> output) {
    const auto info = get_hi_z_texture_info(extent);
    Extent2D mip_size{info.extent.width, info.extent.height};
    const auto hi_z = output ? *output : graph.create_texture(std::string(name)).extent(info.extent)
        .format(info.format).mip_levels(info.mip_levels).allow_read_write().finish();
    for (uint32_t mip = 0; mip < info.mip_levels; ++mip) {
        const TextureSubresourceRange input{.aspect = mip ? TEXTURE_ASPECT_COLOR : depth_aspect,
            .base_mip_level = mip ? mip - 1 : 0, .level_count = 1, .layer_count = 1};
        const TextureSubresourceRange output{.aspect = TEXTURE_ASPECT_COLOR,
            .base_mip_level = mip, .level_count = 1, .layer_count = 1};
        graph.create_compute_pass(std::string(name) + "_Mip" + std::to_string(mip)).root_signature(root)
            .read(0, 0, 0, mip ? hi_z : depth, VIEW_TYPE_2D, input)
            .read_write(0, 0, 0, hi_z, VIEW_TYPE_2D, output)
            .execute([pipeline, mip_size](RDGPassContext context) {
                context.command->set_compute_pipeline(pipeline);
                context.command->bind_descriptor_set(context.descriptors[0], 0);
                context.command->dispatch((mip_size.width + 7) / 8, (mip_size.height + 7) / 8, 1);
            }).finish();
        mip_size = {std::max(1u, mip_size.width / 2), std::max(1u, mip_size.height / 2)};
    }
    return hi_z;
}

}
