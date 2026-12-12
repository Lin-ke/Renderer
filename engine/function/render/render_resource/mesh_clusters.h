#pragma once

#include "engine/core/math/math.h"
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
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

struct MeshClusterLod {
    Vec4 coarser_sphere{0, 0, 0, 0};
    Vec4 refined_sphere{0, 0, 0, 0};
    float coarser_error = (std::numeric_limits<float>::max)();
    float refined_error = 0;
};
static_assert(sizeof(MeshClusterLod) == 40);

struct MeshClusterTable {
    std::vector<MeshCluster> clusters;
    std::vector<uint32_t> vertex_indices;
    std::vector<uint32_t> packed_triangles;
};

struct MeshClusterLodData : MeshClusterTable {
    std::vector<MeshClusterLod> selection;
};

struct ClusterMaterialVertex {
    uint32_t normal, tangent;
    Vec2 uv;
};
static_assert(sizeof(ClusterMaterialVertex) == 16);

struct MeshClusterGeometry : MeshClusterTable {
    std::vector<Vec3> positions;
    // An empty prepared array means the material attributes require the regular GBuffer path.
    std::optional<std::vector<ClusterMaterialVertex>> material_vertices;
    std::optional<MeshClusterLodData> cluster_lod;
};

std::shared_ptr<MeshClusterGeometry> build_mesh_clusters(std::span<const Vec3> positions,
    std::span<const uint32_t> indices);
std::optional<MeshClusterLodData> build_mesh_cluster_lod(const MeshClusterGeometry& source);

}
