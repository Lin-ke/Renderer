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

}
