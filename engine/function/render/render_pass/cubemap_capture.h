#pragma once

#include "engine/core/math/math.h"
#include "engine/function/render/rhi/rhi.h"

#include <array>

class RDGBuilder;

namespace render {

inline const std::array<Vec3, 6> cube_directions{{{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}}};
inline const std::array<Vec3, 6> cube_up_axes{{{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}}};

bool execute_cubemap_capture(RDGBuilder& graph, const RHIQueueRef& queue);

} // namespace render
