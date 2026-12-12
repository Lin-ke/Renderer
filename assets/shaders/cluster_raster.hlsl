#include "cluster_geometry.hlsli"
#include "cluster_material.hlsli"

struct ClusterLod {
    float4 coarser_sphere;
    float4 refined_sphere;
    float coarser_error;
    float refined_error;
};

Texture2D<float> hi_z : register(t7);
StructuredBuffer<float4x4> previous_models : register(t16);
StructuredBuffer<ClusterLod> cluster_lod : register(t18);
StructuredBuffer<uint> visible_cluster_work : register(t19);
StructuredBuffer<uint> deferred_cluster_work : register(t21);
StructuredBuffer<uint> raster_bin_keys : register(t22);
StructuredBuffer<uint2> raster_ranges : register(t23);
StructuredBuffer<uint> raster_bin_counts : register(t24);
StructuredBuffer<uint> indexed_main_range_count : register(t25);
StructuredBuffer<uint> indexed_main_local_offsets : register(t28);
StructuredBuffer<uint> indexed_main_blocks : register(t29);
StructuredBuffer<uint4> indexed_main_ranges : register(t30);
StructuredBuffer<uint2> indexed_masked_alpha : register(t31);
RWByteAddressBuffer visibility : register(u0);
RWStructuredBuffer<uint> states : register(u1);
RWByteAddressBuffer hardware_draw : register(u4);
RWByteAddressBuffer software_dispatch : register(u14);
RWStructuredBuffer<uint> visible_cluster_work_output : register(u15);
RWStructuredBuffer<uint> deferred_cluster_work_output : register(u16);
RWStructuredBuffer<uint> post_raster_cursor : register(u17);
RWByteAddressBuffer visible_cluster_dispatch : register(u18);
RWByteAddressBuffer deferred_cluster_dispatch : register(u19);
RWStructuredBuffer<uint> raster_bin_key_output : register(u20);
// Main binds a cursor per bin. Post binds one counter per raster list.
RWStructuredBuffer<uint> raster_bin_cursor : register(u21);
RWStructuredBuffer<uint2> software_range_output : register(u22);
RWStructuredBuffer<uint2> hardware_range_output : register(u23);
RWStructuredBuffer<uint2> masked_range_output : register(u24);
RWByteAddressBuffer indexed_main_work : register(u25);
RWByteAddressBuffer indexed_main_indices : register(u26);
RWStructuredBuffer<uint> indexed_main_range_count_output : register(u27);
RWStructuredBuffer<uint> indexed_main_local_offsets_output : register(u28);
RWStructuredBuffer<uint> indexed_main_blocks_output : register(u29);
RWStructuredBuffer<uint4> indexed_main_ranges_output : register(u30);
RWStructuredBuffer<uint2> indexed_masked_alpha_output : register(u31);

static const uint MAX_GROUPS_X = 65535;
static const uint GROUP_SIZE = 64;
static const uint DEPTH_BUCKETS = 128;
static const uint AREA_BUCKETS = 1;
static const uint SORT_BUCKETS = DEPTH_BUCKETS * AREA_BUCKETS;
static const uint MASKED_BIN = SORT_BUCKETS + 1;
static const uint RASTER_BINS = MASKED_BIN + 1;
static const uint POST_MASKED_COUNTER = 2;
static const uint MASKED_DRAW_OFFSET = 16;
static const uint MAX_CLUSTER_TRIANGLES = 124;
// Above this range count, reserve the original draw and skip index generation.
static const uint INDEXED_MAIN_CAPACITY = 8192;
static const uint INDEXED_MASKED_MIN_RANGES = 1024;
static const uint INDEXED_MASKED_CAPACITY = 4096;
static const uint INDEXED_SCAN_STEPS = 7;
static const uint INDEXED_SCAN_BLOCK_SIZE = 1u << INDEXED_SCAN_STEPS;
static const uint INDEXED_SCAN_BLOCK_COUNT = INDEXED_MAIN_CAPACITY / INDEXED_SCAN_BLOCK_SIZE;
static const float SUBPIXEL_SCALE = 256.0;

[numthreads(GROUP_SIZE, 1, 1)]
void ClearCS(uint3 thread : SV_DispatchThreadID) {
    const uint pair_index = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    const uint pixel_index = pair_index * 2;
    const uint total_pixels = extent.x * extent.y;
    if (pixel_index >= total_pixels) return;
    if (pixel_index + 1 < total_pixels) {
        visibility.Store4(pixel_index * 8, uint4(NO_HIT, NO_HIT, NO_HIT, NO_HIT));
    } else {
        visibility.Store2(pixel_index * 8, uint2(NO_HIT, NO_HIT));
    }
}

[numthreads(128, 1, 1)]
void ResetClusterCullWorkCS(uint lane : SV_GroupIndex) {
    // Slot zero is the length, followed by original candidate IDs.
    if (lane == 0) {
        visible_cluster_work_output[0] = 0;
        deferred_cluster_work_output[0] = 0;
    }
    if (lane <= POST_MASKED_COUNTER) {
        post_raster_cursor[lane] = 0;
    }
    for (uint bin = lane; bin < RASTER_BINS; bin += 128) raster_bin_cursor[bin] = 0;
}

uint3 cluster_dispatch_shape(uint count) {
    return uint3(min(count, MAX_GROUPS_X), max(1u, (count + MAX_GROUPS_X - 1) / MAX_GROUPS_X), 1);
}

void write_visible_cluster_dispatch() {
    const uint count = visible_cluster_work[0];
    visible_cluster_dispatch.Store3(0, cluster_dispatch_shape((count + GROUP_SIZE - 1) / GROUP_SIZE));
}

[numthreads(1, 1, 1)]
void BuildMainClusterDispatchCS() {
    write_visible_cluster_dispatch();
    deferred_cluster_dispatch.Store3(0, cluster_dispatch_shape((deferred_cluster_work[0] + GROUP_SIZE - 1) / GROUP_SIZE));
}

struct Projection {
    float2 lo;
    float2 hi;
    float nearest;
    float nearest_w;
    bool projectable;
    bool needs_depth_clip;
    bool outside;
};

Projection project_bounds(Cluster cluster, float4x4 transform) {
    Projection result;
    result.lo = 1.0;
    result.hi = 0.0;
    result.nearest = 1.0;
    result.nearest_w = 3.402823466e+38;
    result.projectable = true;
    result.needs_depth_clip = false;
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
        result.needs_depth_clip = result.needs_depth_clip || p.z > p.w;
        result.nearest_w = min(result.nearest_w, p.w);
        const float3 ndc = p.xyz / max(p.w, epsilon);
        const float2 screen = ndc.xy * float2(0.5, -0.5) + 0.5;
        result.lo = min(result.lo, screen);
        result.hi = max(result.hi, screen);
        result.nearest = min(result.nearest, ndc.z);
    }
    result.outside = outside != 0;
    return result;
}

bool lod_error_acceptable(float error, float4 sphere, float4 clip_w, float w_scale, float pixel_scale) {
    if (error == asfloat(0x7f7fffffu)) return false;
    const float nearest_w = dot(clip_w, float4(sphere.xyz, 1)) - sphere.w * w_scale;
    return error == 0.0 || (nearest_w > 0.0 && error * pixel_scale <= lod_pixel_error * nearest_w);
}

bool select_cluster_lod(uint id, float4x4 local_to_clip) {
    const ClusterLod lod = cluster_lod[id];
    const float4 clip_w = local_to_clip[3];
    const float w_scale = length(clip_w.xyz);
    // Use the nearest clip W of each LOD group's sphere. A larger containing sphere
    // therefore does not reduce the projected error for the same instance.
    const float pixel_scale = 0.5 * max(length(local_to_clip[0].xyz) * extent.x, length(local_to_clip[1].xyz) * extent.y);
    return !lod_error_acceptable(lod.coarser_error, lod.coarser_sphere, clip_w, w_scale, pixel_scale) &&
        lod_error_acceptable(lod.refined_error, lod.refined_sphere, clip_w, w_scale, pixel_scale);
}

bool occluded(Projection p);
uint hardware_sort_key(Projection p);

uint select_raster_bin(Cluster cluster, Projection p, float4x4 local_to_clip, bool sort_hardware) {
    if (p.projectable && !p.needs_depth_clip) {
        const float perspective = length(local_to_clip[3].xyz);
        const float2 ndc_extent = max(abs(p.lo * 2.0 - 1.0), abs(p.hi * 2.0 - 1.0));
        const float2 screen_scale = 0.5 * extent * (float2(length(local_to_clip[0].xyz),
            length(local_to_clip[1].xyz)) + ndc_extent * perspective);
        const float edge_pixels = cluster.bounds_max.w * max(screen_scale.x, screen_scale.y) / p.nearest_w;
        if (edge_pixels < software_edge_limit) return 0;
    }
    return sort_hardware ? 1 + hardware_sort_key(p) : 1;
}

void append_cull_wave(RWStructuredBuffer<uint> work, uint id) {
    const uint prefix = WavePrefixCountBits(true);
    const uint count = WaveActiveCountBits(true);
    uint base = 0;
    if (WaveIsFirstLane()) InterlockedAdd(work[0], count, base);
    work[1 + WaveReadLaneFirst(base) + prefix] = id;
}

void classify_cluster(uint3 thread, bool use_lod) {
    const uint id = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (id >= camera_candidate_count) return;
    const uint2 candidate = candidates[id];
    const uint cluster_index = candidate.y & CANDIDATE_CLUSTER_MASK;
    const Cluster cluster = clusters[cluster_index];
    const float4x4 local_to_clip = mul(view_projection, models[candidate.x]);
    if (use_lod && !select_cluster_lod(cluster_index, local_to_clip)) {
        states[id] = 0;
        return;
    }
    const Projection current = project_bounds(cluster, local_to_clip);
    uint state = current.outside ? 0 : 1;
    if (state == 1 && use_history) {
        const Projection previous = project_bounds(cluster, mul(previous_view_projection, previous_models[candidate.x]));
        if (!previous.outside && occluded(previous)) state = 2;
    }
    states[id] = state;
    if (state != 0) {
        const bool masked = (candidate.y & CANDIDATE_MASKED_RASTER) != 0;
        raster_bin_key_output[id] = masked ? MASKED_BIN : select_raster_bin(cluster, current, local_to_clip, state == 1);
    }
    if (state == 1) append_cull_wave(visible_cluster_work_output, id);
    else if (state == 2) append_cull_wave(deferred_cluster_work_output, id);
}

[numthreads(GROUP_SIZE, 1, 1)]
void ClassifyCS(uint3 thread : SV_DispatchThreadID) {
    classify_cluster(thread, false);
}

[numthreads(GROUP_SIZE, 1, 1)]
void ClassifyLodCS(uint3 thread : SV_DispatchThreadID) {
    classify_cluster(thread, true);
}

void write_visibility(uint2 pixel, float depth, uint primitive) {
    const uint64_t packed = (uint64_t(asuint(abs(saturate(depth)))) << 32) | uint64_t(primitive);
    uint64_t previous;
    visibility.InterlockedMin64(visibility_address(pixel), packed, previous);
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

void raster_small_triangle(float3 a, float3 b, float3 c, float2 lo, float2 hi, uint primitive, bool scanline) {
    const int2 begin = max(0, int2(ceil(lo - 0.5)));
    const int2 end = min(int2(extent) - 1, int2(floor(hi - 0.5)));
    if (any(begin > end)) return;

    const int2 p0 = int2(a.xy * SUBPIXEL_SCALE);
    const int2 p1 = int2(b.xy * SUBPIXEL_SCALE);
    const int2 p2 = int2(c.xy * SUBPIXEL_SCALE);
    const int area = edge(p1 - p0, p2 - p0);
    if (area >= 0) return;

    const int2 e0 = p1 - p2;
    const int2 e1 = p2 - p0;
    const int2 e2 = p0 - p1;
    const int3 minimum = int3(edge_minimum(e0), edge_minimum(e1), edge_minimum(e2));
    const int3 step_x = -int3(e0.y, e1.y, e2.y) * int(SUBPIXEL_SCALE);
    const int3 step_y = int3(e0.x, e1.x, e2.x) * int(SUBPIXEL_SCALE);
    const int2 first = begin * int(SUBPIXEL_SCALE) + int(SUBPIXEL_SCALE / 2);
    int3 row = int3(edge(e0, first - p1), edge(e1, first - p2), edge(e2, first - p0));
    precise float3 vertex_depth = float3(a.z, b.z, c.z) / float(-area);
    for (int y = begin.y; y <= end.y; ++y) {
        int left = 0;
        int right = end.x - begin.x;
        if (scanline) {
            [unroll] for (uint i = 0; i < 3; ++i) {
                const int distance = row[i] - minimum[i];
                const int step = step_x[i];
                if (step > 0 && distance < 0) left = max(left, (-distance + step - 1) / step);
                if (step < 0) right = min(right, distance < 0 ? -1 : distance / -step);
                if (step == 0 && distance < 0) right = -1;
            }
        }
        int3 w = row + left * step_x;
        for (int x = begin.x + left; x <= begin.x + right; ++x) {
            if (scanline || all(w >= minimum)) {
                precise float3 depth = float3(w) * vertex_depth;
                precise float pixel_depth = (depth.x + depth.y) + depth.z;
                write_visibility(uint2(x, y), pixel_depth, primitive);
            }
            w += step_x;
        }
        row += step_y;
    }
}

groupshared float4 clip_vertices[64];
void raster_software_triangle(float4 a, float4 b, float4 c, uint primitive) {
    float3 p0 = screen_position(a), p1 = screen_position(b), p2 = screen_position(c);
    p0.xy = round(p0.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    p1.xy = round(p1.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    p2.xy = round(p2.xy * SUBPIXEL_SCALE) / SUBPIXEL_SCALE;
    const float2 lo = min(p0.xy, min(p1.xy, p2.xy)), hi = max(p0.xy, max(p1.xy, p2.xy));
    const bool scanline = WaveActiveAnyTrue(floor(hi.x - 0.5) - ceil(lo.x - 0.5) > 4);
    raster_small_triangle(p0, p1, p2, lo, hi, primitive, scanline);
}

Cluster load_cluster_vertices(uint id, uint lane) {
    const uint2 candidate = load_candidate(id);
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
    // Concentrate logarithmic depth bins across the visible perspective range (0.4m..205m at near=0.1m).
    const float octaves = -log2(max(1.0 - saturate(p.nearest), 1e-6));
    return min(DEPTH_BUCKETS - 1, uint(max(0.0, octaves - 2.0) * 14.0));
}

uint reserve_raster_bin(uint bin, bool scatter) {
    // The executing lanes here are the ones that share the current bin.
    const uint count = WaveActiveCountBits(true);
    uint base = 0;
    if (WaveIsFirstLane()) InterlockedAdd(raster_bin_cursor[bin], count, base);
    return scatter ? WaveReadLaneFirst(base) + WavePrefixCountBits(true) : 0;
}

void bin_raster_ranges(uint3 thread, bool scatter) {
    const uint index = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (index >= visible_cluster_work[0]) return;
    const uint id = visible_cluster_work[1 + index];
    const uint bin = raster_bin_keys[id];
    bool done = false;
    while (WaveActiveAnyTrue(!done)) {
        if (!done) {
            if (WaveReadLaneFirst(bin) == bin) {
                const uint offset = reserve_raster_bin(bin, scatter);
                if (scatter) {
                    const uint2 range = uint2(id, clusters[load_candidate(id).y].triangle_count);
                    if (bin == 0) software_range_output[offset] = range;
                    else if (bin == MASKED_BIN) masked_range_output[offset] = range;
                    else hardware_range_output[offset] = range;
                }
                done = true;
            }
        }
    }
}

[numthreads(GROUP_SIZE, 1, 1)]
void CountRasterRangesCS(uint3 thread : SV_DispatchThreadID) {
    bin_raster_ranges(thread, false);
}

groupshared uint hardware_prefix[SORT_BUCKETS];

void reserve_raster_ranges(uint lane, bool compact) {
    if (lane == 0) {
        software_dispatch.Store3(0, cluster_dispatch_shape(raster_bin_cursor[0]));
        raster_bin_cursor[0] = 0;
        hardware_draw.Store4(MASKED_DRAW_OFFSET, uint4(MAX_CLUSTER_TRIANGLES * 3, raster_bin_cursor[MASKED_BIN], 0, 0));
        raster_bin_cursor[MASKED_BIN] = 0;
    }
    hardware_prefix[lane] = raster_bin_cursor[1 + lane];
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        uint instances = 0;
        for (uint order = 0; order < SORT_BUCKETS; ++order) {
            const uint count = hardware_prefix[order];
            hardware_prefix[order] = instances;
            instances += count;
        }
        uint legacy_instances = instances;
        if (compact) {
            const bool use_indices = instances <= INDEXED_MAIN_CAPACITY;
            indexed_main_range_count_output[0] = use_indices ? instances : 0;
            if (use_indices) legacy_instances = 0;
        }
        hardware_draw.Store4(0, uint4(MAX_CLUSTER_TRIANGLES * 3, legacy_instances, 0, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    raster_bin_cursor[1 + lane] = hardware_prefix[lane];
}

[numthreads(128, 1, 1)]
void ReserveRasterRangesCS(uint lane : SV_GroupIndex) {
    reserve_raster_ranges(lane, false);
}

[numthreads(128, 1, 1)]
void ReserveCompactIndexedMainRasterRangesCS(uint lane : SV_GroupIndex) {
    reserve_raster_ranges(lane, true);
}

[numthreads(1, 1, 1)]
void PrepareCompactIndexedMaskedMainCS() {
    // The two UAVs are views over the Main masked draw and the appended scan args.
    const uint masked_count = hardware_draw.Load(4);
    const bool compact = masked_count >= INDEXED_MASKED_MIN_RANGES && masked_count <= INDEXED_MASKED_CAPACITY;
    const uint compact_count = compact ? masked_count : 0;
    indexed_main_range_count_output[0] = compact_count;
    indexed_main_work.Store3(0, uint3((compact_count + INDEXED_SCAN_BLOCK_SIZE - 1) / INDEXED_SCAN_BLOCK_SIZE, 1, 1));
    if (compact) hardware_draw.Store(4, 0);
}

[numthreads(GROUP_SIZE, 1, 1)]
void ScatterRasterRangesCS(uint3 thread : SV_DispatchThreadID) {
    bin_raster_ranges(thread, true);
}

groupshared uint indexed_scan[2][INDEXED_SCAN_BLOCK_SIZE];

[numthreads(INDEXED_SCAN_BLOCK_SIZE, 1, 1)]
void ScanCompactIndexedMainBlocksCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint range_count = indexed_main_range_count[0];
    const uint block_first = group.x * INDEXED_SCAN_BLOCK_SIZE;
    if (block_first >= range_count) return;
    const uint range_index = block_first + lane;
    const uint count = range_index < range_count ? raster_ranges[range_index].y : 0;
    indexed_scan[0][lane] = count;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint step = 0; step < INDEXED_SCAN_STEPS; ++step) {
        const uint old_buffer = step & 1;
        const uint distance = 1u << step;
        uint total = indexed_scan[old_buffer][lane];
        if (lane >= distance) total += indexed_scan[old_buffer][lane - distance];
        indexed_scan[old_buffer ^ 1][lane] = total;
        GroupMemoryBarrierWithGroupSync();
    }
    const uint inclusive = indexed_scan[INDEXED_SCAN_STEPS & 1][lane];
    if (range_index < range_count) indexed_main_local_offsets_output[range_index] = inclusive - count;
    if (lane == INDEXED_SCAN_BLOCK_SIZE - 1) indexed_main_blocks_output[group.x] = inclusive;
}

[numthreads(1, 1, 1)]
void FinishCompactIndexedMainPrefixCS() {
    const uint range_count = indexed_main_range_count[0];
    const uint block_count = (range_count + INDEXED_SCAN_BLOCK_SIZE - 1) / INDEXED_SCAN_BLOCK_SIZE;
    uint triangle_count = 0;
    for (uint block = 0; block < block_count; ++block) {
        indexed_main_blocks_output[INDEXED_SCAN_BLOCK_COUNT + block] = triangle_count;
        triangle_count += indexed_main_blocks_output[block];
    }
    indexed_main_work.Store4(0, uint4(triangle_count * 3, 1, 0, 0));
    indexed_main_work.Store4(16, uint4(0, range_count, 1, 1));
    indexed_main_work.Store(32, triangle_count != 0 ? 1 : 0);
}

uint build_compact_indexed_indices(uint3 group, uint lane) {
    const uint range_index = group.x;
    const uint2 range = raster_ranges[range_index];
    const uint2 candidate = load_candidate(range.x);
    const Cluster cluster = clusters[candidate.y];
    const uint block_index = range_index / INDEXED_SCAN_BLOCK_SIZE;
    const uint first_triangle = indexed_main_local_offsets[range_index] +
        indexed_main_blocks[INDEXED_SCAN_BLOCK_COUNT + block_index];
    if (lane == 0) indexed_main_ranges_output[range_index] = uint4(range.x, candidate, first_triangle);
    const uint base_vertex = range_index << 6;
    for (uint triangle_index = lane; triangle_index < range.y; triangle_index += GROUP_SIZE) {
        const uint packed = packed_triangles[cluster.triangle_offset + triangle_index];
        const uint3 vertices = base_vertex | (uint3(packed, packed >> 8, packed >> 16) & 63u);
        indexed_main_indices.Store3((first_triangle + triangle_index) * 12, vertices);
    }
    return candidate.x;
}

[numthreads(GROUP_SIZE, 1, 1)]
void BuildCompactIndexedMainIndicesCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    build_compact_indexed_indices(group, lane);
}

[numthreads(GROUP_SIZE, 1, 1)]
void BuildCompactIndexedMaskedMainAlphaCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint instance = build_compact_indexed_indices(group, lane);
    if (lane == 0) {
        const GpuMaterial material = cluster_materials[instance_material_index(material_instances[instance])];
        indexed_masked_alpha_output[group.x] = uint2(material.texture_indices_0.x, asuint(material.parameters.alpha_clip));
    }
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterSoftwareRangeCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint index = group.x + group.y * MAX_GROUPS_X;
    if (index >= raster_bin_counts[0]) return;
    const uint2 range = raster_ranges[index];
    const Cluster cluster = load_cluster_vertices(range.x, lane);
    GroupMemoryBarrierWithGroupSync();
    for (uint triangle_index = lane; triangle_index < range.y; triangle_index += GROUP_SIZE) {
        const uint vertices = packed_triangles[cluster.triangle_offset + triangle_index];
        raster_software_triangle(clip_vertices[vertices & 255u], clip_vertices[(vertices >> 8) & 255u],
            clip_vertices[(vertices >> 16) & 255u], (range.x << 7) | triangle_index);
    }
}

bool occluded(Projection p) {
    if (!p.projectable) return false;
    const float2 limit = float2(extent) - 1.0;
    const uint2 first = uint2(clamp(floor(p.lo * extent) - 1, 0, limit)) >> 1;
    const uint2 last = uint2(clamp(ceil(p.hi * extent) + 1, 0, limit)) >> 1;
    const uint span = max(last.x - first.x, last.y - first.y);
    uint mip = span <= 1 ? 0 : uint(firstbithigh(span - 1)) + 1;
    if (mip > 0 && all((last >> (mip - 1)) - (first >> (mip - 1)) <= 1u)) --mip;
    const uint2 lo = first >> mip, hi = last >> mip;
    const float farthest = max(max(hi_z.Load(int3(lo, mip)), hi_z.Load(int3(hi.x, lo.y, mip))),
        max(hi_z.Load(int3(lo.x, hi.y, mip)), hi_z.Load(int3(hi, mip))));
    return p.nearest > farthest + 1e-4;
}

[numthreads(GROUP_SIZE, 1, 1)]
void CullDeferredClustersCS(uint3 thread : SV_DispatchThreadID) {
    const uint index = thread.x + thread.y * MAX_GROUPS_X * GROUP_SIZE;
    if (index >= deferred_cluster_work[0]) return;
    const uint id = deferred_cluster_work[1 + index];
    const uint2 candidate = load_candidate(id);
    const Cluster cluster = clusters[candidate.y];
    const Projection p = project_bounds(cluster, mul(view_projection, models[candidate.x]));
    if (occluded(p)) {
        states[id] = 3;
        return;
    }

    const uint2 range = uint2(id, cluster.triangle_count);
    const uint bin = raster_bin_keys[id];
    if (bin == 0) {
        software_range_output[reserve_raster_bin(0, true)] = range;
    } else if (bin == MASKED_BIN) {
        masked_range_output[reserve_raster_bin(POST_MASKED_COUNTER, true)] = range;
    } else {
        hardware_range_output[reserve_raster_bin(1, true)] = range;
    }
}

[numthreads(1, 1, 1)]
void BuildPostRasterDispatchCS() {
    software_dispatch.Store3(0, cluster_dispatch_shape(raster_bin_counts[0]));
    hardware_draw.Store4(0, uint4(MAX_CLUSTER_TRIANGLES * 3, raster_bin_counts[1], 0, 0));
    hardware_draw.Store4(MASKED_DRAW_OFFSET, uint4(MAX_CLUSTER_TRIANGLES * 3, raster_bin_counts[POST_MASKED_COUNTER], 0, 0));
    const bool has_post = (raster_bin_counts[0] | raster_bin_counts[1] | raster_bin_counts[POST_MASKED_COUNTER]) != 0;
    [unroll] for (uint batch = 0; batch < 4; ++batch) {
        const uint mip = batch * 4u;
        // Main has already filled padded tiles with far depth. Post can only change viewport pixels.
        const uint2 mip_size = ((extent - 1u) >> (mip + 1u)) + 1u;
        const uint3 groups = has_post ? uint3((mip_size.x + 7u) >> 3, (mip_size.y + 7u) >> 3, 1u) : uint3(0u, 0u, 0u);
        software_dispatch.Store3((batch + 1u) * 12u, groups);
    }
}

struct HardwareVertex {
    float4 position : SV_Position;
    nointerpolation uint primitive : TEXCOORD0;
};

HardwareVertex hardware_vertex(uint vertex, uint2 range, out uint vertex_id) {
    const uint triangle_index = vertex / 3;
    vertex_id = 0;
    HardwareVertex output = {float4(0, 0, -1, 1), NO_HIT};
    if (triangle_index >= range.y) return output;
    output.primitive = (range.x << 7) | triangle_index;
    const uint2 candidate = load_candidate(range.x);
    const Cluster cluster = clusters[candidate.y];
    vertex_id = load_cluster_vertex(cluster.triangle_offset, cluster.vertex_offset, triangle_index, vertex % 3);
    precise float4x4 transform = mul(view_projection, models[candidate.x]);
    precise float4 position = mul(transform, float4(positions[vertex_id], 1.0));
    output.position = position;
    return output;
}

HardwareVertex HardwareRasterVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint vertex_id;
    return hardware_vertex(vertex, raster_ranges[instance], vertex_id);
}

[earlydepthstencil]
void HardwareRasterPS(HardwareVertex input) {
    write_visibility(uint2(input.position.xy), input.position.z, input.primitive);
}

struct CompactIndexedMainVertex {
    float4 position : SV_Position;
    nointerpolation uint2 primitive_base : TEXCOORD0;
};

CompactIndexedMainVertex CompactIndexedMainRasterVS(uint vertex : SV_VertexID) {
    const uint4 range = indexed_main_ranges[vertex >> 6];
    const Cluster cluster = clusters[range.z];
    const uint vertex_id = vertex_indices[cluster.vertex_offset + (vertex & 63u)];
    precise float4x4 transform = mul(view_projection, models[range.y]);
    precise float4 position = mul(transform, float4(positions[vertex_id], 1.0));
    CompactIndexedMainVertex output = {position, range.xw};
    return output;
}

[earlydepthstencil]
void CompactIndexedMainRasterPS(CompactIndexedMainVertex input, uint primitive : SV_PrimitiveID) {
    const uint packed = (input.primitive_base.x << 7) | (primitive - input.primitive_base.y);
    write_visibility(uint2(input.position.xy), input.position.z, packed);
}

struct MaskedHardwareVertex {
    float4 position : SV_Position;
    nointerpolation uint primitive : TEXCOORD0;
    float2 uv : TEXCOORD1;
};

MaskedHardwareVertex HardwareMaskedVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint vertex_id;
    const HardwareVertex base = hardware_vertex(vertex, raster_ranges[instance], vertex_id);
    MaskedHardwareVertex output = {base.position, base.primitive, float2(0, 0)};
    if (base.primitive != NO_HIT) output.uv = packed_material_vertices[vertex_id].uv;
    return output;
}

// The D32 attachment is read-only here. Alpha holes leave visibility and the depth pyramid untouched.
[earlydepthstencil]
void HardwareMaskedPS(MaskedHardwareVertex input) {
    const uint instance = candidates[input.primitive >> 7].x;
    const GpuMaterial material = cluster_materials[instance_material_index(material_instances[instance])];
    Texture2D<float4> albedo = ResourceDescriptorHeap[NonUniformResourceIndex(material.texture_indices_0.x)];
    const float alpha = albedo.Sample(material_sampler, input.uv).a;
    if (alpha >= material.parameters.alpha_clip) {
        write_visibility(uint2(input.position.xy), input.position.z, input.primitive);
    }
}

struct CompactMaskedVertex {
    float4 position : SV_Position;
    nointerpolation uint2 primitive_base : TEXCOORD0;
    float2 uv : TEXCOORD1;
};

CompactMaskedVertex compact_masked_vertex(uint vertex : SV_VertexID) {
    const uint4 range = indexed_main_ranges[vertex >> 6];
    const Cluster cluster = clusters[range.z];
    const uint vertex_id = vertex_indices[cluster.vertex_offset + (vertex & 63u)];
    precise float4x4 transform = mul(view_projection, models[range.y]);
    precise float4 position = mul(transform, float4(positions[vertex_id], 1.0));
    CompactMaskedVertex output = {position, range.xw, packed_material_vertices[vertex_id].uv};
    return output;
}

void write_compact_masked_visibility(float4 position, float2 uv, uint key, uint albedo_index, float alpha_clip) {
    Texture2D<float4> albedo = ResourceDescriptorHeap[NonUniformResourceIndex(albedo_index)];
    const float alpha = albedo.Sample(material_sampler, uv).a;
    if (alpha >= alpha_clip) write_visibility(uint2(position.xy), position.z, key);
}

struct CompactMaskedAlphaVertex {
    float4 position : SV_Position;
    nointerpolation uint2 primitive_base : TEXCOORD0;
    float2 uv : TEXCOORD1;
    nointerpolation uint2 alpha : TEXCOORD2;
};

CompactMaskedAlphaVertex CompactIndexedMaskedMainAlphaVS(uint vertex : SV_VertexID) {
    const CompactMaskedVertex base = compact_masked_vertex(vertex);
    CompactMaskedAlphaVertex output = {base.position, base.primitive_base, base.uv, indexed_masked_alpha[vertex >> 6]};
    return output;
}

[earlydepthstencil]
void CompactIndexedMaskedMainAlphaPS(CompactMaskedAlphaVertex input, uint primitive : SV_PrimitiveID) {
    const uint key = (input.primitive_base.x << 7) | (primitive - input.primitive_base.y);
    write_compact_masked_visibility(input.position, input.uv, key, input.alpha.x, asfloat(input.alpha.y));
}
