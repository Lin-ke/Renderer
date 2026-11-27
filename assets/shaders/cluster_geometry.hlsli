#include "cluster_view.hlsli"

struct Cluster {
    float4 bounds_min;
    float4 bounds_max;
    uint vertex_offset;
    uint triangle_offset;
    uint triangle_count;
    uint vertex_count;
};

StructuredBuffer<Cluster> clusters : register(t0);
StructuredBuffer<uint2> candidates : register(t1); // Instance index, cluster index with raster flags.
StructuredBuffer<float4x4> models : register(t2);
StructuredBuffer<float3> positions : register(t3);
StructuredBuffer<uint> vertex_indices : register(t4);
StructuredBuffer<uint> packed_triangles : register(t5);
ByteAddressBuffer visible_pixels : register(t6);

static const uint NO_HIT = 0xffffffff;
static const uint CANDIDATE_MASKED_RASTER = 1u << 31;
static const uint CANDIDATE_CPU_OUTSIDE = 1u << 30;
static const uint CANDIDATE_CLUSTER_MASK = ~(CANDIDATE_MASKED_RASTER | CANDIDATE_CPU_OUTSIDE);

uint2 load_candidate(uint index) {
    const uint2 candidate = candidates[index];
    return uint2(candidate.x, candidate.y & CANDIDATE_CLUSTER_MASK);
}

uint visibility_address(uint2 pixel) {
    return (pixel.y * extent.x + pixel.x) * 8;
}
