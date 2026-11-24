struct Cluster {
    float4 bounds_min;
    float4 bounds_max;
    uint vertex_offset;
    uint triangle_offset;
    uint triangle_count;
    uint vertex_count;
};

cbuffer View : register(b0) {
    float4x4 view_projection;
    uint2 extent;
    uint candidate_count;
    uint use_hi_z;
    uint software_edge_limit;
    uint use_history;
    uint use_legacy_seed;
    uint view_padding;
    float4x4 previous_view_projection;
};

StructuredBuffer<Cluster> clusters : register(t0);
StructuredBuffer<uint2> candidates : register(t1); // Instance index, cluster index.
StructuredBuffer<float4x4> models : register(t2);
StructuredBuffer<float3> positions : register(t3);
StructuredBuffer<uint> vertex_indices : register(t4);
StructuredBuffer<uint> packed_triangles : register(t5);
ByteAddressBuffer visible_pixels : register(t6);
Texture2D<float> hi_z : register(t7);
StructuredBuffer<uint> hardware_triangles : register(t8);
StructuredBuffer<uint4> software_triangles : register(t9);
ByteAddressBuffer hardware_pixels : register(t10);
StructuredBuffer<uint> hardware_sort_keys : register(t11);
Texture2D<float> seed_depth_input : register(t12);
StructuredBuffer<uint4> hardware_mask_input : register(t13);
Texture2D<uint> native_primitive : register(t14);
Texture2D<float> native_depth : register(t15);
StructuredBuffer<float4x4> previous_models : register(t16);
StructuredBuffer<uint> software_work : register(t17);
RWByteAddressBuffer visibility : register(u0);
RWStructuredBuffer<uint> states : register(u1);
RWTexture2D<float> seed_depth : register(u2);
RWStructuredBuffer<uint> hardware_output : register(u3);
RWByteAddressBuffer hardware_draw : register(u4);
RWByteAddressBuffer hardware_visibility : register(u5);
RWStructuredBuffer<uint4> software_output : register(u6);
RWStructuredBuffer<uint> probe_histogram : register(u7);
RWStructuredBuffer<uint4> probe_groups : register(u8);
RWStructuredBuffer<uint4> hardware_masks : register(u9);
RWByteAddressBuffer packed_hardware : register(u10);
RWStructuredBuffer<uint> hardware_bucket_counts : register(u11);
RWStructuredBuffer<uint> hardware_sort_output : register(u12);
RWStructuredBuffer<uint> software_work_output : register(u13);
RWByteAddressBuffer software_dispatch : register(u14);

static const uint NO_HIT = 0xffffffff;
static const uint MAX_GROUPS_X = 65535;
static const uint GROUP_SIZE = 64;
static const uint DEPTH_BUCKETS = 20;
static const uint AREA_BUCKETS = 4;
static const uint SORT_BUCKETS = DEPTH_BUCKETS * AREA_BUCKETS;
static const float W_EPSILON = 1e-6;
static const float SUBPIXEL_SCALE = 256.0;
static const uint RASTER_NORMAL = 0;
static const uint RASTER_COUNT = 1;
static const uint RASTER_CHECKSUM = 2;
static const uint RASTER_SEED_DEPTH = 3;
static const uint RASTER_DEPTH_COUNT = 4;

[numthreads(8, 8, 1)]
void ClearCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    const uint address = (id.y * extent.x + id.x) * 8;
    visibility.Store2(address, uint2(NO_HIT, NO_HIT));
    hardware_visibility.Store2(address, uint2(NO_HIT, NO_HIT));
}

[numthreads(8, 8, 1)]
void ClearSharedCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    visibility.Store2((id.y * extent.x + id.x) * 8, uint2(NO_HIT, NO_HIT));
}

[numthreads(1, 1, 1)]
void ResetHardwareDrawCS() {
    hardware_draw.Store4(0, uint4(0, 1, 0, 0));
}

struct Projection {
    float2 lo;
    float2 hi;
    float nearest;
    bool projectable;
    bool outside;
};

Projection project_bounds(Cluster cluster, float4x4 transform) {
    Projection result;
    result.lo = 1.0;
    result.hi = 0.0;
    result.nearest = 1.0;
    result.projectable = true;
    uint outside = 63;
    [unroll] for (uint i = 0; i < 8; ++i) {
        float4 p = mul(transform, float4(
            (i & 1) ? cluster.bounds_max.x : cluster.bounds_min.x,
            (i & 2) ? cluster.bounds_max.y : cluster.bounds_min.y,
            (i & 4) ? cluster.bounds_max.z : cluster.bounds_min.z, 1));
        float epsilon = 1e-5 * max(1.0, max(abs(p.w), abs(p.z)));
        outside &= (p.x < -p.w - epsilon ? 1u : 0u) | (p.x > p.w + epsilon ? 2u : 0u) |
                   (p.y < -p.w - epsilon ? 4u : 0u) | (p.y > p.w + epsilon ? 8u : 0u) |
                   (p.z < -epsilon ? 16u : 0u) | (p.z > p.w + epsilon ? 32u : 0u);
        result.projectable = result.projectable && all(isfinite(p)) && p.w > epsilon && p.z > epsilon;
        const float3 ndc = p.xyz / max(p.w, epsilon);
        const float2 screen = ndc.xy * float2(0.5, -0.5) + 0.5;
        result.lo = min(result.lo, screen);
        result.hi = max(result.hi, screen);
        result.nearest = min(result.nearest, ndc.z);
    }
    result.outside = outside != 0;
    return result;
}

[numthreads(GROUP_SIZE, 1, 1)]
void ClassifyCS(uint3 thread : SV_DispatchThreadID) {
    const uint id = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (id >= candidate_count) return;
    const uint2 candidate = candidates[id];
    const Projection projected = project_bounds(clusters[candidate.y], mul(view_projection, models[candidate.x]));
    const float2 size = saturate(projected.hi) - saturate(projected.lo);
    const bool seed = !use_legacy_seed || !projected.projectable || size.x * size.y >= 1.0 / 64.0;
    states[id] = projected.outside ? 0 : seed ? 1 : 2;
}

bool occluded(Projection p);

[numthreads(GROUP_SIZE, 1, 1)]
void ClassifyTemporalCS(uint3 thread : SV_DispatchThreadID) {
    const uint id = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (id >= candidate_count) return;
    const uint2 candidate = candidates[id];
    const Cluster cluster = clusters[candidate.y];
    const Projection current = project_bounds(cluster, mul(view_projection, models[candidate.x]));
    uint state = current.outside ? 0 : 1;
    if (state == 1 && use_history) {
        const Projection previous = project_bounds(cluster, mul(previous_view_projection, previous_models[candidate.x]));
        if (!previous.outside && occluded(previous)) state = 2;
    }
    states[id] = state;
}

void write_visibility(RWByteAddressBuffer target, uint2 pixel, float depth, uint primitive) {
    const uint64_t packed = (uint64_t(asuint(abs(saturate(depth)))) << 32) | uint64_t(primitive);
    uint64_t previous;
    target.InterlockedMin64((pixel.y * extent.x + pixel.x) * 8, packed, previous);
}

uint2 read_visibility(uint2 pixel, bool shared_visibility) {
    const uint address = (pixel.y * extent.x + pixel.x) * 8;
    const uint2 software = visible_pixels.Load2(address);
    if (shared_visibility) return software;
    const uint2 hardware = hardware_pixels.Load2(address);
    return hardware.y < software.y || (hardware.y == software.y && hardware.x < software.x) ? hardware : software;
}

uint2 closer_visibility(uint2 a, uint2 b) {
    return a.y < b.y || (a.y == b.y && a.x < b.x) ? a : b;
}

uint visibility_address(uint2 pixel) {
    return (pixel.y * extent.x + pixel.x) * 8;
}

uint2 read_native_hardware(uint2 pixel) {
    const uint encoded = native_primitive[pixel];
    return encoded != 0 ? uint2(encoded - 1, asuint(abs(native_depth[pixel]))) : uint2(NO_HIT, NO_HIT);
}

uint2 read_all_native_hardware(uint2 pixel) {
    const uint2 latest = read_native_hardware(pixel);
    return use_hi_z ? closer_visibility(latest, hardware_pixels.Load2(visibility_address(pixel))) : latest;
}

int edge(int2 d, int2 q) {
    return d.x * q.y - d.y * q.x;
}

precise float3 screen_position(float4 p) {
    const float3 ndc = p.xyz / p.w;
    return float3((ndc.xy * float2(0.5, -0.5) + 0.5) * extent, ndc.z);
}

int edge_minimum(int2 direction) {
    // Include top and left edges so adjacent hardware and software triangles share the same fill rule.
    return (direction.y < 0 || (direction.y == 0 && direction.x > 0)) ? 0 : 1;
}

void raster_small_triangle(float3 a, float3 b, float3 c, float2 lo, float2 hi, uint primitive, uint mode, inout uint4 probe) {
    const int2 begin = max(0, int2(ceil(lo - 0.5)));
    const int2 end = min(int2(extent) - 1, int2(floor(hi - 0.5)));
    if (any(begin > end)) return;

    const int2 p0 = int2(a.xy * SUBPIXEL_SCALE);
    const int2 p1 = int2(b.xy * SUBPIXEL_SCALE);
    const int2 p2 = int2(c.xy * SUBPIXEL_SCALE);
    const int area = edge(p1 - p0, p2 - p0);
    if (area == 0) return;
    if (mode == RASTER_COUNT) {
        ++probe.y;
        probe.z += uint((end.x - begin.x + 1) * (end.y - begin.y + 1));
    }

    const int winding = area < 0 ? -1 : 1;
    const int2 e0 = (p2 - p1) * winding;
    const int2 e1 = (p0 - p2) * winding;
    const int2 e2 = (p1 - p0) * winding;
    const int3 minimum = int3(edge_minimum(e0), edge_minimum(e1), edge_minimum(e2));
    const int3 step_x = -int3(e0.y, e1.y, e2.y) * int(SUBPIXEL_SCALE);
    const int3 step_y = int3(e0.x, e1.x, e2.x) * int(SUBPIXEL_SCALE);
    const int2 first = begin * int(SUBPIXEL_SCALE) + int(SUBPIXEL_SCALE / 2);
    int3 row = int3(edge(e0, first - p1), edge(e1, first - p2), edge(e2, first - p0));
    precise float3 vertex_depth = float3(a.z, b.z, c.z) / float(abs(area));
    for (int y = begin.y; y <= end.y; ++y) {
        int3 w = row;
        for (int x = begin.x; x <= end.x; ++x) {
            if (all(w >= minimum)) {
                precise float3 depth = float3(w) * vertex_depth;
                precise float pixel_depth = (depth.x + depth.y) + depth.z;
                if ((mode == RASTER_SEED_DEPTH || mode == RASTER_DEPTH_COUNT) &&
                    saturate(pixel_depth) > seed_depth_input[uint2(x, y)]) {
                    if (mode == RASTER_DEPTH_COUNT) ++probe.w;
                } else if (mode == RASTER_COUNT) {
                    ++probe.w;
                    InterlockedAdd(probe_histogram[uint(y) * extent.x + uint(x)], 1);
                } else if (mode == RASTER_CHECKSUM) {
                    probe.w ^= asuint(abs(saturate(pixel_depth))) + primitive + uint(y) * extent.x + uint(x);
                } else if (mode != RASTER_DEPTH_COUNT) {
                    write_visibility(visibility, uint2(x, y), pixel_depth, primitive);
                }
            }
            w += step_x;
        }
        row += step_y;
    }
}

groupshared float4 clip_vertices[64];
groupshared uint raster_enabled;
groupshared uint hardware_count;
groupshared uint hardware_first;
groupshared uint hardware_ids[124];
groupshared uint software_mask[4];
groupshared uint hardware_mask[4];

void request_hardware_triangle(uint primitive, uint triangle_index, bool ordered) {
    if (ordered) {
        InterlockedOr(hardware_mask[triangle_index / 32], 1u << (triangle_index % 32));
        return;
    }
    uint slot;
    InterlockedAdd(hardware_count, 1, slot);
    hardware_ids[slot] = primitive;
}

void bin_triangle(float4 a, float4 b, float4 c, uint primitive, uint triangle_index, bool ordered) {
    const float3 w = float3(a.w, b.w, c.w);
    const float3 z = float3(a.z, b.z, c.z);
    if (all(w <= 0) || all(z < 0) || all(z > w)) return;
    if (any(w <= W_EPSILON) || any(z < 0) || any(z > w)) {
        request_hardware_triangle(primitive, triangle_index, ordered);
        return;
    }
    float3 p0 = screen_position(a), p1 = screen_position(b), p2 = screen_position(c);
    const float2 lo = min(p0.xy, min(p1.xy, p2.xy)), hi = max(p0.xy, max(p1.xy, p2.xy));
    if (any(hi < 0) || any(lo >= extent)) return;
    if (any(hi - lo >= software_edge_limit)) {
        request_hardware_triangle(primitive, triangle_index, ordered);
        return;
    }
    InterlockedOr(software_mask[triangle_index / 32], 1u << (triangle_index % 32));
}

void raster_software_triangle(float4 a, float4 b, float4 c, uint primitive, uint mode, inout uint4 probe) {
    float3 p0 = screen_position(a), p1 = screen_position(b), p2 = screen_position(c);
    p0.xy = round(p0.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    p1.xy = round(p1.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    p2.xy = round(p2.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    const float2 lo = min(p0.xy, min(p1.xy, p2.xy)), hi = max(p0.xy, max(p1.xy, p2.xy));
    raster_small_triangle(p0, p1, p2, lo, hi, primitive, mode, probe);
}

Cluster load_cluster_vertices(uint id, uint lane) {
    const uint2 candidate = candidates[id];
    const Cluster cluster = clusters[candidate.y];
    precise float4x4 transform = mul(view_projection, models[candidate.x]);
    if (lane < cluster.vertex_count) {
        precise float4 clip_position = mul(transform, float4(positions[vertex_indices[cluster.vertex_offset + lane]], 1.0));
        clip_vertices[lane] = clip_position;
    }
    return cluster;
}

uint hardware_sort_key(Projection p) {
    if (!p.projectable) return 0;
    const float2 size = saturate(p.hi) - saturate(p.lo);
    // Logarithmic bins preserve depth resolution near the far end of a perspective projection.
    const uint depth = min(DEPTH_BUCKETS - 1, uint(-log2(max(1.0 - saturate(p.nearest), exp2(-float(DEPTH_BUCKETS))))));
    const float area = size.x * size.y;
    const uint coverage = area >= 1.0 / 16.0 ? 0 : area >= 1.0 / 256.0 ? 1 : area >= 1.0 / 4096.0 ? 2 : 3;
    return depth * AREA_BUCKETS + coverage;
}

uint mask_triangle_count(uint4 mask) {
    const uint4 counts = countbits(mask);
    return counts.x + counts.y + counts.z + counts.w;
}

void bin_cluster(uint id, uint lane, bool ordered, bool sorted) {
    const Cluster cluster = load_cluster_vertices(id, lane);
    if (lane == 0) hardware_count = 0;
    if (lane < 4) {
        software_mask[lane] = 0;
        if (ordered) hardware_mask[lane] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint triangle_index = lane; triangle_index < cluster.triangle_count; triangle_index += GROUP_SIZE) {
        const uint vertices = packed_triangles[cluster.triangle_offset + triangle_index];
        bin_triangle(clip_vertices[vertices & 255u], clip_vertices[(vertices >> 8) & 255u],
            clip_vertices[(vertices >> 16) & 255u], (id << 7) | triangle_index, triangle_index, ordered);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) software_output[id] = uint4(software_mask[0], software_mask[1], software_mask[2], software_mask[3]);
    if (ordered) {
        if (lane == 0) {
            const uint4 mask = uint4(hardware_mask[0], hardware_mask[1], hardware_mask[2], hardware_mask[3]);
            hardware_masks[id] = mask;
            if (sorted && any(mask)) {
                const uint instance = candidates[id].x;
                const Projection projected = project_bounds(cluster, mul(view_projection, models[instance]));
                const uint key = hardware_sort_key(projected);
                hardware_sort_output[id] = key;
                InterlockedAdd(hardware_bucket_counts[key], mask_triangle_count(mask));
            }
        }
        return;
    }
    if (hardware_count == 0) return;
    if (lane == 0) {
        uint first_vertex;
        hardware_draw.InterlockedAdd(0, hardware_count * 3, first_vertex);
        hardware_first = first_vertex / 3;
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint i = lane; i < hardware_count; i += GROUP_SIZE) hardware_output[hardware_first + i] = hardware_ids[i];
}

void bin_main(uint3 group, uint lane, bool ordered, bool sorted) {
    const uint id = group.x + group.y * MAX_GROUPS_X;
    if (id >= candidate_count) return;
    if (lane == 0) raster_enabled = states[id] == 1;
    GroupMemoryBarrierWithGroupSync();
    if (raster_enabled) bin_cluster(id, lane, ordered, sorted);
    else if (lane == 0) {
        software_output[id] = 0;
        if (ordered) hardware_masks[id] = 0;
    }
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinSeedCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_main(group, lane, false, false);
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinNativeSeedCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_main(group, lane, true, false);
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinSortedMainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_main(group, lane, true, true);
}

[numthreads(128, 1, 1)]
void ResetSortedHardwareCS(uint3 thread : SV_DispatchThreadID) {
    if (thread.x < SORT_BUCKETS) hardware_bucket_counts[thread.x] = 0;
}

[numthreads(1, 1, 1)]
void PrefixSortedHardwareCS() {
    uint first_triangle = 0;
    for (uint bucket = 0; bucket < SORT_BUCKETS; ++bucket) {
        const uint count = hardware_bucket_counts[bucket];
        hardware_bucket_counts[bucket] = first_triangle;
        first_triangle += count;
    }
    hardware_draw.Store4(0, uint4(first_triangle * 3, 1, 0, 0));
}

[numthreads(GROUP_SIZE, 1, 1)]
void ScatterSortedHardwareCS(uint3 thread : SV_DispatchThreadID) {
    const uint id = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (id >= candidate_count) return;
    const uint4 mask = hardware_mask_input[id];
    if (!any(mask)) return;
    const uint key = hardware_sort_keys[id];
    uint output_index;
    InterlockedAdd(hardware_bucket_counts[key], mask_triangle_count(mask), output_index);
    [unroll] for (uint word = 0; word < 4; ++word) {
        uint bits = mask[word];
        while (bits != 0) {
            const uint bit = firstbitlow(bits);
            hardware_output[output_index++] = (id << 7) | (word * 32 + bit);
            bits &= bits - 1;
        }
    }
}

groupshared uint hardware_offsets[GROUP_SIZE];

[numthreads(GROUP_SIZE, 1, 1)]
void CompactNativeHardwareCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint block = group.x + group.y * MAX_GROUPS_X;
    const uint first = block * GROUP_SIZE;
    if (first >= candidate_count) return;
    const uint index = first + lane;
    const uint id = candidate_count - 1 - index;
    const uint4 mask = index < candidate_count ? hardware_mask_input[id] : uint4(0, 0, 0, 0);
    hardware_offsets[lane] = mask_triangle_count(mask);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        uint total = 0;
        for (uint i = 0; i < GROUP_SIZE; ++i) {
            const uint count = hardware_offsets[i];
            hardware_offsets[i] = total;
            total += count;
        }
        uint first_vertex = 0;
        if (total != 0) hardware_draw.InterlockedAdd(0, total * 3, first_vertex);
        hardware_first = first_vertex / 3;
        // Draw records stay in descending candidate order, independent of list allocation order.
        hardware_draw.Store4((block + 1) * 16, uint4(total * 3, 1, first_vertex, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    uint output_vertex = (hardware_first + hardware_offsets[lane]) * 3;
    [unroll] for (int word = 3; word >= 0; --word) {
        uint bits = mask[word];
        while (bits != 0) {
            const uint bit = firstbithigh(bits);
            const uint primitive = (id << 7) | (uint(word) * 32 + bit);
            hardware_output[output_vertex++] = primitive;
            hardware_output[output_vertex++] = primitive;
            hardware_output[output_vertex++] = primitive;
            bits ^= 1u << bit;
        }
    }
}

groupshared uint4 probe_lanes[GROUP_SIZE];

void raster_software_cluster(uint id, uint lane, uint mode) {
    const uint4 mask = software_triangles[id];
    if (!any(mask)) {
        if ((mode == RASTER_COUNT || mode == RASTER_DEPTH_COUNT) && lane == 0) probe_groups[id] = 0;
        return;
    }
    const Cluster cluster = load_cluster_vertices(id, lane);
    GroupMemoryBarrierWithGroupSync();
    uint4 probe = 0;
    for (uint triangle_index = lane; triangle_index < cluster.triangle_count; triangle_index += GROUP_SIZE) {
        if (!(mask[triangle_index / 32] & (1u << (triangle_index % 32)))) continue;
        if (mode == RASTER_COUNT) ++probe.x;
        const uint vertices = packed_triangles[cluster.triangle_offset + triangle_index];
        raster_software_triangle(clip_vertices[vertices & 255u], clip_vertices[(vertices >> 8) & 255u],
            clip_vertices[(vertices >> 16) & 255u], (id << 7) | triangle_index, mode, probe);
    }
    if (mode == RASTER_COUNT || mode == RASTER_CHECKSUM || mode == RASTER_DEPTH_COUNT) {
        probe_lanes[lane] = probe;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint stride = GROUP_SIZE / 2; stride > 0; stride /= 2) {
            if (lane < stride) {
                if (mode != RASTER_CHECKSUM) probe_lanes[lane] += probe_lanes[lane + stride];
                else probe_lanes[lane].w ^= probe_lanes[lane + stride].w;
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (lane == 0) probe_groups[id] = probe_lanes[0];
    }
}

void raster_software_group(uint3 group, uint lane, uint mode) {
    const uint id = group.x + group.y * MAX_GROUPS_X;
    if (id < candidate_count) raster_software_cluster(id, lane, mode);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterSoftwareCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_software_group(group, lane, RASTER_NORMAL);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterSoftwareSeedDepthCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_software_group(group, lane, RASTER_SEED_DEPTH);
}

[numthreads(1, 1, 1)]
void ResetSoftwareWorkCS() {
    // Slot zero is the list length, followed by the active candidate IDs.
    software_work_output[0] = 0;
}

[numthreads(GROUP_SIZE, 1, 1)]
void CompactSoftwareWorkCS(uint3 thread : SV_DispatchThreadID) {
    const uint id = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (id >= candidate_count) return;
    if (!any(software_triangles[id])) return;
    uint index;
    InterlockedAdd(software_work_output[0], 1, index);
    software_work_output[1 + index] = id;
}

[numthreads(1, 1, 1)]
void BuildSoftwareDispatchCS() {
    const uint count = software_work[0];
    const uint groups_y = max(1u, (count + MAX_GROUPS_X - 1) / MAX_GROUPS_X);
    software_dispatch.Store3(0, uint3(min(count, MAX_GROUPS_X), groups_y, 1));
}

void raster_compact_software_group(uint3 group, uint lane, uint mode) {
    const uint index = group.x + group.y * MAX_GROUPS_X;
    if (index < software_work[0]) raster_software_cluster(software_work[1 + index], lane, mode);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterCompactSoftwareCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_compact_software_group(group, lane, RASTER_NORMAL);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterCompactSoftwareSeedDepthCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_compact_software_group(group, lane, RASTER_SEED_DEPTH);
}

void unpack_depth(uint2 pixel, bool shared_visibility) {
    if (any(pixel >= extent)) return;
    const uint packed_depth = read_visibility(pixel, shared_visibility).y;
    seed_depth[pixel] = packed_depth == NO_HIT ? 1.0 : asfloat(packed_depth);
}

[numthreads(8, 8, 1)]
void UnpackDepthCS(uint3 id : SV_DispatchThreadID) {
    unpack_depth(id.xy, false);
}

[numthreads(8, 8, 1)]
void UnpackSharedDepthCS(uint3 id : SV_DispatchThreadID) {
    unpack_depth(id.xy, true);
}

[numthreads(8, 8, 1)]
void UnpackNativeDepthCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    const uint address = visibility_address(id.xy);
    const uint2 hardware = read_native_hardware(id.xy);
    // Preserve the Seed winner for exact ID ties between the two hardware phases.
    packed_hardware.Store2(address, hardware);
    const uint packed_depth = closer_visibility(hardware, visible_pixels.Load2(address)).y;
    seed_depth[id.xy] = packed_depth == NO_HIT ? 1.0 : asfloat(packed_depth);
}

[numthreads(8, 8, 1)]
void PackNativeHardwareCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    packed_hardware.Store2(visibility_address(id.xy), read_all_native_hardware(id.xy));
}

bool occluded(Projection p) {
    if (!p.projectable) return false;
    const float2 limit = float2(extent) - 1.0;
    const uint2 first = uint2(clamp(floor(p.lo * extent) - 1, 0, limit)) >> 1;
    const uint2 last = uint2(clamp(ceil(p.hi * extent) + 1, 0, limit)) >> 1;
    const uint span = max(last.x - first.x, last.y - first.y);
    const uint mip = span <= 1 ? 0 : uint(firstbithigh(span - 1)) + 1;
    const uint2 lo = first >> mip, hi = last >> mip;
    const float farthest = max(max(hi_z.Load(int3(lo, mip)), hi_z.Load(int3(hi.x, lo.y, mip))),
        max(hi_z.Load(int3(lo.x, hi.y, mip)), hi_z.Load(int3(hi, mip))));
    return p.nearest > farthest + 1e-4;
}

void bin_remaining(uint3 group, uint lane, bool ordered, bool sorted) {
    const uint id = group.x + group.y * MAX_GROUPS_X;
    if (id >= candidate_count) return;
    if (lane == 0) {
        raster_enabled = 0;
        if (states[id] == 2) {
            const uint2 candidate = candidates[id];
            const Projection p = project_bounds(clusters[candidate.y], mul(view_projection, models[candidate.x]));
            raster_enabled = !occluded(p);
            if (!raster_enabled) states[id] = 3;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (raster_enabled) bin_cluster(id, lane, ordered, sorted);
    else if (lane == 0) {
        software_output[id] = 0;
        if (ordered) hardware_masks[id] = 0;
    }
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinRemainingCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_remaining(group, lane, false, false);
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinNativeRemainingCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_remaining(group, lane, true, false);
}

[numthreads(GROUP_SIZE, 1, 1)]
void BinSortedPostCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bin_remaining(group, lane, true, true);
}

struct HardwareVertex {
    float4 position : SV_Position;
    nointerpolation uint primitive : TEXCOORD0;
};

HardwareVertex hardware_vertex(uint corner, uint primitive) {
    HardwareVertex output;
    output.primitive = primitive;
    const uint2 candidate = candidates[primitive >> 7];
    const Cluster cluster = clusters[candidate.y];
    const uint packed_indices = packed_triangles[cluster.triangle_offset + (primitive & 127u)];
    const uint index = (packed_indices >> (corner * 8)) & 255u;
    precise float4x4 transform = mul(view_projection, models[candidate.x]);
    precise float4 position = mul(transform, float4(positions[vertex_indices[cluster.vertex_offset + index]], 1.0));
    output.position = position;
    return output;
}

HardwareVertex HardwareRasterVS(uint vertex : SV_VertexID) {
    return hardware_vertex(vertex % 3, hardware_triangles[vertex / 3]);
}

HardwareVertex HardwareRasterNativeVS(uint vertex : SV_VertexID, uint primitive : PRIMITIVEID) {
    return hardware_vertex(vertex % 3, primitive);
}

[earlydepthstencil]
void HardwareRasterPS(HardwareVertex input) {
    write_visibility(hardware_visibility, uint2(input.position.xy), input.position.z, input.primitive);
}

void HardwareRasterSharedPS(HardwareVertex input) {
    write_visibility(visibility, uint2(input.position.xy), input.position.z, input.primitive);
}

uint HardwareRasterNativePS(HardwareVertex input) : SV_Target0 {
    return input.primitive + 1;
}

float4 ResolveVS(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

struct ResolveOutput { float4 color : SV_Target0; float depth : SV_Depth; };

ResolveOutput resolve_visibility(uint2 packed) {
    ResolveOutput output;
    output.color = float4(0, 0, 0, 1);
    output.depth = 1.0;
    if (packed.x != NO_HIT) {
        const uint cluster_id = candidates[packed.x >> 7].y;
        const uint color = (cluster_id + 1) * 0x9e3779b9u;
        output.color = float4(float3(color & 255u, (color >> 8) & 255u, (color >> 16) & 255u) / 255.0, 1.0);
        output.depth = asfloat(packed.y);
    }
    return output;
}

ResolveOutput ResolvePS(float4 position : SV_Position) {
    return resolve_visibility(read_visibility(uint2(position.xy), false));
}

ResolveOutput ResolveSharedPS(float4 position : SV_Position) {
    return resolve_visibility(read_visibility(uint2(position.xy), true));
}

ResolveOutput ResolveNativePS(float4 position : SV_Position) {
    const uint2 pixel = uint2(position.xy);
    return resolve_visibility(closer_visibility(read_all_native_hardware(pixel), visible_pixels.Load2(visibility_address(pixel))));
}
