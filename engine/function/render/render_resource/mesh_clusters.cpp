#include "mesh_clusters.h"
#include <meshoptimizer.h>
#define CLUSTERLOD_IMPLEMENTATION
#include "third_party/meshoptimizer/clusterlod.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace render {
namespace {

void append_cluster(MeshClusterTable& geometry, std::span<const Vec3> positions,
    std::span<const uint32_t> vertices, std::span<const unsigned char> triangles) {
    Vec3 lo = positions[vertices[0]], hi = lo;
    for (uint32_t vertex : vertices.subspan(1)) {
        const auto& p = positions[vertex];
        lo = Vec3(std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z));
        hi = Vec3(std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z));
    }
    geometry.clusters.push_back({Vec4(lo.x, lo.y, lo.z, 0), Vec4(hi.x, hi.y, hi.z, 0),
        uint32_t(geometry.vertex_indices.size()), uint32_t(geometry.packed_triangles.size()),
        uint32_t(triangles.size() / 3), uint32_t(vertices.size())});
    geometry.vertex_indices.insert(geometry.vertex_indices.end(), vertices.begin(), vertices.end());
    for (size_t i = 0; i < triangles.size(); i += 3) {
        geometry.packed_triangles.push_back(uint32_t(triangles[i]) |
            (uint32_t(triangles[i + 1]) << 8) | (uint32_t(triangles[i + 2]) << 16));
    }
}

Vec4 lod_sphere(const clodBounds& bounds) {
    return {bounds.center[0], bounds.center[1], bounds.center[2], bounds.radius};
}

}

std::shared_ptr<MeshClusterGeometry> build_mesh_clusters(std::span<const Vec3> positions,
    std::span<const uint32_t> indices) {
    static_assert(sizeof(Vec3) == 3 * sizeof(float));
    if (positions.empty() || indices.empty() || indices.size() % 3 || indices.size() > UINT32_MAX ||
        std::ranges::any_of(indices, [&](uint32_t index) { return index >= positions.size(); }) ||
        std::ranges::any_of(positions, [](const Vec3& p) {
            return !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z);
        })) return nullptr;

    const size_t bound = meshopt_buildMeshletsBound(indices.size(), CLUSTER_MAX_VERTICES, CLUSTER_MAX_TRIANGLES);
    std::vector<meshopt_Meshlet> meshlets(bound);
    std::vector<uint32_t> vertices(indices.size());
    std::vector<unsigned char> triangles(bound * CLUSTER_MAX_TRIANGLES * 3u);
    const size_t count = meshopt_buildMeshlets(meshlets.data(), vertices.data(), triangles.data(), indices.data(),
        indices.size(), &positions.front().x, positions.size(), sizeof(Vec3), CLUSTER_MAX_VERTICES, CLUSTER_MAX_TRIANGLES, 0.0f);
    auto result = std::make_shared<MeshClusterGeometry>();
    result->positions.assign(positions.begin(), positions.end());
    result->clusters.reserve(count);
    result->packed_triangles.reserve(indices.size() / 3);
    for (size_t i = 0; i < count; ++i) {
        const auto& meshlet = meshlets[i];
        auto* vertex_refs = vertices.data() + meshlet.vertex_offset;
        auto* local_triangles = triangles.data() + meshlet.triangle_offset;
        meshopt_optimizeMeshlet(vertex_refs, local_triangles, meshlet.triangle_count, meshlet.vertex_count);
        append_cluster(*result, positions, {vertex_refs, meshlet.vertex_count}, {local_triangles, meshlet.triangle_count * 3u});
    }
    return result;
}

std::optional<MeshClusterLodData> build_mesh_cluster_lod(const MeshClusterGeometry& source) {
    if (source.positions.empty() || source.clusters.size() < 2 ||
        source.packed_triangles.size() > UINT32_MAX / 3) return std::nullopt;
    std::vector<uint32_t> indices;
    indices.reserve(source.packed_triangles.size() * 3);
    for (const auto& cluster : source.clusters) {
        if (uint64_t(cluster.vertex_offset) + cluster.vertex_count > source.vertex_indices.size() ||
            uint64_t(cluster.triangle_offset) + cluster.triangle_count > source.packed_triangles.size()) return std::nullopt;
        for (uint32_t triangle : std::span(source.packed_triangles).subspan(cluster.triangle_offset, cluster.triangle_count)) {
            for (uint32_t shift : {0u, 8u, 16u}) {
                const uint32_t corner = (triangle >> shift) & 255u;
                if (corner >= cluster.vertex_count) return std::nullopt;
                const uint32_t vertex = source.vertex_indices[cluster.vertex_offset + corner];
                if (vertex >= source.positions.size()) return std::nullopt;
                indices.push_back(vertex);
            }
        }
    }
    if (indices.empty()) return std::nullopt;

    MeshClusterLodData result;
    std::vector<clodBounds> groups;
    auto config = clodDefaultConfig(CLUSTER_MAX_TRIANGLES);
    config.max_vertices = CLUSTER_MAX_VERTICES;
    const clodMesh mesh{.indices = indices.data(), .index_count = indices.size(), .vertex_count = source.positions.size(),
        .vertex_positions = &source.positions.front().x, .vertex_positions_stride = sizeof(Vec3)};
    bool has_refinement = false;
    clodBuild(config, mesh, [&](clodGroup group, const clodCluster* clusters, size_t count) {
        const int group_id = int(groups.size());
        groups.push_back(group.simplified);
        for (size_t i = 0; i < count; ++i) {
            const auto& cluster = clusters[i];
            std::array<uint32_t, CLUSTER_MAX_VERTICES> vertices;
            std::array<unsigned char, 3 * CLUSTER_MAX_TRIANGLES> triangles;
            const size_t vertex_count = clodLocalIndices(vertices.data(), triangles.data(), cluster.indices, cluster.index_count);
            append_cluster(result, source.positions, {vertices.data(), vertex_count}, {triangles.data(), cluster.index_count});
            MeshClusterLod lod{.coarser_sphere = lod_sphere(group.simplified), .coarser_error = group.simplified.error};
            if (cluster.refined >= 0) {
                const auto& refined = groups[cluster.refined];
                lod.refined_sphere = lod_sphere(refined);
                lod.refined_error = refined.error;
                has_refinement = true;
            }
            result.selection.push_back(lod);
        }
        return group_id;
    });
    if (!has_refinement) return std::nullopt;
    return result;
}

}
