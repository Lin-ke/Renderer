#include "cluster_geometry.hlsli"
#include "cluster_material.hlsli"
#include "virtual_shadow_layout.hlsli"

static const uint SHADOW_THREADS = 64;
static const uint SHADOW_MASKED = 2;
static const uint BINS_PER_PIPELINE = 4;
static const uint DRAW_STRIDE = 16;
static const uint TRIANGLES_PER_BIN[BINS_PER_PIPELINE] = {16, 32, 64, 124};

struct ShadowCluster {
    uint instance;
    uint vertex_offset;
    uint triangle_offset;
    uint triangle_count;
};

RWByteAddressBuffer shadow_draws : register(u0);
RWStructuredBuffer<ShadowCluster> visible_shadow_output : register(u1);
RWStructuredBuffer<float4x4> shadow_transforms_output : register(u2);
StructuredBuffer<ShadowCluster> visible_shadow_clusters : register(t23);
StructuredBuffer<float4x4> shadow_transforms : register(t33);
StructuredBuffer<uint> dirty_shadow_mask : register(t34);

cbuffer ShadowBin : register(b1) {
    uint first_shadow_cluster;
};

cbuffer ShadowProjection : register(b2) {
    float4x4 shadow_view_projection;
};

uint shadow_bin_start(uint bin) {
    return bin < BINS_PER_PIPELINE ? shadow_opaque_bin_starts[bin] : shadow_masked_bin_starts[bin - BINS_PER_PIPELINE];
}

[numthreads(SHADOW_THREADS, 1, 1)]
void PrepareShadowDrawsCS(uint3 thread : SV_DispatchThreadID) {
    const uint id = thread.x + thread.y * 65535 * SHADOW_THREADS;
    if (id < 2 * BINS_PER_PIPELINE) {
        const uint vertex_count = 3 * TRIANGLES_PER_BIN[id % BINS_PER_PIPELINE];
        shadow_draws.Store4(id * DRAW_STRIDE, uint4(vertex_count, 0, 0, 0));
    }
    if (id < shadow_instance_count) {
        precise float4x4 transform = mul(shadow_view_projection, models[id]);
        shadow_transforms_output[id] = transform;
    }
}

bool project_shadow_bounds(Cluster cluster, float4x4 transform, out float2 uv_center, out float2 uv_radius) {
    const float3 center = (cluster.bounds_min.xyz + cluster.bounds_max.xyz) * 0.5;
    const float3 radius = (cluster.bounds_max.xyz - cluster.bounds_min.xyz) * 0.5;
    const float4 p = mul(transform, float4(center, 1.0));
    const float3 extent_clip = float3(dot(abs(transform[0].xyz), radius),
        dot(abs(transform[1].xyz), radius), dot(abs(transform[2].xyz), radius));
    // The directional projection is orthographic. Keep touching bounds conservatively.
    const float3 epsilon = 1e-5 * max(1.0, abs(p.xyz) + extent_clip);
    uv_center = p.xy * float2(0.5, -0.5) + 0.5;
    uv_radius = (extent_clip.xy + epsilon.xy) * 0.5;
    return !any(abs(p.xy) - extent_clip.xy > p.w + epsilon.xy) &&
        !(p.z + extent_clip.z < -epsilon.z || p.z - extent_clip.z > p.w + epsilon.z);
}

bool overlaps_dirty_page(float2 center, float2 radius) {
    const uint2 lo = min(uint2(saturate(center - radius) * VSM_PAGES_PER_AXIS), VSM_PAGES_PER_AXIS - 1);
    const uint2 hi = min(uint2(saturate(center + radius) * VSM_PAGES_PER_AXIS), VSM_PAGES_PER_AXIS - 1);
    const uint columns = (1u << (hi.x - lo.x + 1)) - 1;
    for (uint row = lo.y; row <= hi.y; ++row) {
        const uint first = virtual_shadow_page_id(uint2(lo.x, row));
        if (dirty_shadow_mask[first / 32] & (columns << (first % 32))) return true;
    }
    return false;
}

void cull_shadow_clusters(uint3 thread, bool paged) {
    const uint id = thread.x + thread.y * 65535 * SHADOW_THREADS;
    if (id >= candidate_count) return;
    const uint2 candidate = load_candidate(id);
    const uint flags = material_instances[candidate.x].shadow_flags;
    if (!flags) return;
    const Cluster cluster = clusters[candidate.y];
    float2 uv_center, uv_radius;
    if (!project_shadow_bounds(cluster, shadow_transforms[candidate.x], uv_center, uv_radius)) return;
    if (paged && !overlaps_dirty_page(uv_center, uv_radius)) return;

    const uint count = cluster.triangle_count;
    const uint size_bin = count <= 16 ? 0 : count <= 32 ? 1 : count <= 64 ? 2 : 3;
    const uint bin = (flags == SHADOW_MASKED ? BINS_PER_PIPELINE : 0) + size_bin;
    uint index;
    shadow_draws.InterlockedAdd(bin * DRAW_STRIDE + 4, 1, index);
    const ShadowCluster draw = {candidate.x, cluster.vertex_offset, cluster.triangle_offset, cluster.triangle_count};
    visible_shadow_output[shadow_bin_start(bin) + index] = draw;
}

[numthreads(SHADOW_THREADS, 1, 1)]
void CullShadowClustersCS(uint3 thread : SV_DispatchThreadID) {
    cull_shadow_clusters(thread, false);
}

[numthreads(SHADOW_THREADS, 1, 1)]
void CullVirtualShadowClustersCS(uint3 thread : SV_DispatchThreadID) {
    cull_shadow_clusters(thread, true);
}

float4 shadow_position(uint vertex, uint instance, out uint vertex_id, out uint mesh_instance) {
    const ShadowCluster cluster = visible_shadow_clusters[first_shadow_cluster + instance];
    const uint triangle_index = vertex / 3;
    mesh_instance = cluster.instance;
    vertex_id = NO_HIT;
    if (triangle_index >= cluster.triangle_count) return float4(0, 0, -1, 1);
    vertex_id = load_cluster_vertex(cluster.triangle_offset, cluster.vertex_offset, triangle_index, vertex % 3);
    precise float4 position = mul(shadow_transforms[mesh_instance], float4(positions[vertex_id], 1.0));
    return position;
}

float4 ShadowVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) : SV_Position {
    uint vertex_id, mesh_instance;
    return shadow_position(vertex, instance, vertex_id, mesh_instance);
}

struct MaskedShadowVertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint mesh_instance : TEXCOORD1;
};

MaskedShadowVertex MaskedShadowVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    MaskedShadowVertex output;
    uint vertex_id;
    output.position = shadow_position(vertex, instance, vertex_id, output.mesh_instance);
    output.uv = 0;
    if (vertex_id != NO_HIT) output.uv = packed_material_vertices[vertex_id].uv;
    return output;
}

void MaskedShadowPS(MaskedShadowVertex input) {
    const GpuMaterial material = cluster_materials[material_instances[input.mesh_instance].material_index];
    Texture2D<float4> albedo = ResourceDescriptorHeap[NonUniformResourceIndex(material.texture_indices_0.x)];
    clip(albedo.Sample(material_sampler, input.uv).a - material.parameters.alpha_clip);
}
