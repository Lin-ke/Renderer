#pragma once

#include "engine/core/math/math.h"
#include "engine/function/render/graph/rdg_handle.h"
#include <array>

namespace render {

inline constexpr uint32_t virtual_shadow_page_size = 128;
inline constexpr uint32_t virtual_shadow_pages_per_axis = 16;
inline constexpr uint32_t virtual_shadow_size = virtual_shadow_page_size * virtual_shadow_pages_per_axis;
inline constexpr uint32_t virtual_shadow_level_count = 2;

struct VirtualShadowLevel {
    Mat4 view_projection = Mat4::Identity();
    std::array<int32_t, 2> page_origin{};
};

using VirtualShadowClipmap = std::array<VirtualShadowLevel, virtual_shadow_level_count>;

struct VirtualShadowMap {
    RDGTextureHandle atlas{UINT32_MAX};
    RDGTextureHandle page_table{UINT32_MAX};
};

struct VirtualShadowWork {
    RDGBufferHandle dirty_mask;
    RDGBufferHandle dispatch;
    uint32_t level;
};

} // namespace render
