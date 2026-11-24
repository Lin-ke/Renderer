#include "mesh_clusters.h"
#include <meshoptimizer.h>
#include <algorithm>
#include <cmath>

namespace render {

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
        Vec3 lo = positions[vertex_refs[0]], hi = lo;
        for (uint32_t v = 1; v < meshlet.vertex_count; ++v) {
            const auto& p = positions[vertex_refs[v]];
            lo = Vec3(std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z));
            hi = Vec3(std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z));
        }
        result->clusters.push_back({Vec4(lo.x, lo.y, lo.z, 0), Vec4(hi.x, hi.y, hi.z, 0),
            uint32_t(result->vertex_indices.size()), uint32_t(result->packed_triangles.size()),
            meshlet.triangle_count, meshlet.vertex_count});
        result->vertex_indices.insert(result->vertex_indices.end(), vertex_refs, vertex_refs + meshlet.vertex_count);
        for (uint32_t tri = 0; tri < meshlet.triangle_count; ++tri) {
            const auto* v = local_triangles + 3u * tri;
            result->packed_triangles.push_back(uint32_t(v[0]) | (uint32_t(v[1]) << 8) | (uint32_t(v[2]) << 16));
        }
    }
    return result;
}

}
