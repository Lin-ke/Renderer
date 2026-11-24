#pragma once

#include "engine/core/math/math.h"
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace render {

inline constexpr uint32_t CLUSTER_MAX_VERTICES = 64;
inline constexpr uint32_t CLUSTER_MAX_TRIANGLES = 124;

struct MeshCluster {
    Vec4 bounds_min;
    Vec4 bounds_max;
    uint32_t vertex_offset;
    uint32_t triangle_offset;
    uint32_t triangle_count;
    uint32_t vertex_count;
};
static_assert(sizeof(MeshCluster) == 48);

struct MeshClusterGeometry {
    std::vector<Vec3> positions;
    std::vector<MeshCluster> clusters;
    std::vector<uint32_t> vertex_indices;
    std::vector<uint32_t> packed_triangles;
};

std::shared_ptr<MeshClusterGeometry> build_mesh_clusters(std::span<const Vec3> positions,
    std::span<const uint32_t> indices);

}
