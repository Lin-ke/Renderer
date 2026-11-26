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
RWByteAddressBuffer visibility : register(u0);
RWStructuredBuffer<uint> states : register(u1);
RWByteAddressBuffer hardware_draw : register(u4);
RWByteAddressBuffer software_dispatch : register(u14);
RWStructuredBuffer<uint> visible_cluster_work_output : register(u15);
RWStructuredBuffer<uint> deferred_cluster_work_output : register(u16);
RWByteAddressBuffer visible_cluster_dispatch : register(u18);
RWByteAddressBuffer deferred_cluster_dispatch : register(u19);
RWStructuredBuffer<uint> raster_bin_key_output : register(u20);
// Main binds a cursor per bin. Post binds one counter per raster list.
RWStructuredBuffer<uint> raster_bin_cursor : register(u21);
RWStructuredBuffer<uint2> software_range_output : register(u22);
RWStructuredBuffer<uint2> hardware_range_output : register(u23);
RWStructuredBuffer<uint2> masked_range_output : register(u24);

static const uint MAX_GROUPS_X = 65535;
static const uint GROUP_SIZE = 64;
static const uint DEPTH_BUCKETS = 20;
static const uint AREA_BUCKETS = 4;
static const uint SORT_BUCKETS = DEPTH_BUCKETS * AREA_BUCKETS;
static const uint MASKED_BIN = SORT_BUCKETS + 1;
static const uint RASTER_BINS = MASKED_BIN + 1;
static const uint POST_MASKED_COUNTER = 2;
static const uint MASKED_DRAW_OFFSET = 16;
static const uint MAX_CLUSTER_TRIANGLES = 124;
static const float SUBPIXEL_SCALE = 256.0;

[numthreads(8, 8, 1)]
void ClearCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    visibility.Store2(visibility_address(id.xy), uint2(NO_HIT, NO_HIT));
}

[numthreads(1, 1, 1)]
void ResetClusterCullWorkCS() {
    // Slot zero is the length, followed by original candidate IDs.
    visible_cluster_work_output[0] = 0;
    deferred_cluster_work_output[0] = 0;
    raster_bin_cursor[0] = 0;
    raster_bin_cursor[1] = 0;
    raster_bin_cursor[POST_MASKED_COUNTER] = 0;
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
    if (id >= candidate_count) return;
    const uint2 candidate = candidates[id];
    const uint cluster_index = candidate.y & ~CANDIDATE_MASKED_RASTER;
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
    if (area == 0 || (cull_backfaces && area > 0)) return;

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
    const float2 size = saturate(p.hi) - saturate(p.lo);
    // Logarithmic bins preserve depth resolution near the far end of a perspective projection.
    const uint depth = min(DEPTH_BUCKETS - 1, uint(-log2(max(1.0 - saturate(p.nearest), exp2(-float(DEPTH_BUCKETS))))));
    const float area = size.x * size.y;
    const uint coverage = area >= 1.0 / 16.0 ? 0 : area >= 1.0 / 256.0 ? 1 : area >= 1.0 / 4096.0 ? 2 : 3;
    return depth * AREA_BUCKETS + coverage;
}

[numthreads(128, 1, 1)]
void ResetRasterBinsCS(uint lane : SV_GroupIndex) {
    if (lane < RASTER_BINS) raster_bin_cursor[lane] = 0;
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

[numthreads(1, 1, 1)]
void ReserveRasterRangesCS() {
    software_dispatch.Store3(0, cluster_dispatch_shape(raster_bin_cursor[0]));
    raster_bin_cursor[0] = 0;
    uint hw_count = 0;
    for (uint bin = 1; bin < MASKED_BIN; ++bin) {
        const uint count = raster_bin_cursor[bin];
        raster_bin_cursor[bin] = hw_count;
        hw_count += count;
    }
    hardware_draw.Store4(0, uint4(MAX_CLUSTER_TRIANGLES * 3, hw_count, 0, 0));
    hardware_draw.Store4(MASKED_DRAW_OFFSET, uint4(MAX_CLUSTER_TRIANGLES * 3, raster_bin_cursor[MASKED_BIN], 0, 0));
    raster_bin_cursor[MASKED_BIN] = 0;
}

[numthreads(GROUP_SIZE, 1, 1)]
void ScatterRasterRangesCS(uint3 thread : SV_DispatchThreadID) {
    bin_raster_ranges(thread, true);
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
    const uint mip = span <= 1 ? 0 : uint(firstbithigh(span - 1)) + 1;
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
}

struct HardwareVertex {
    float4 position : SV_Position;
    nointerpolation uint primitive : TEXCOORD0;
};

HardwareVertex hardware_vertex(uint vertex, uint instance, out uint vertex_id) {
    const uint2 range = raster_ranges[instance];
    const uint triangle_index = vertex / 3;
    vertex_id = 0;
    HardwareVertex output = {float4(0, 0, -1, 1), NO_HIT};
    if (triangle_index >= range.y) return output;
    output.primitive = (range.x << 7) | triangle_index;
    const uint2 candidate = load_candidate(range.x);
    const Cluster cluster = clusters[candidate.y];
    const uint packed_indices = packed_triangles[cluster.triangle_offset + triangle_index];
    const uint index = (packed_indices >> ((vertex % 3) * 8)) & 255u;
    vertex_id = vertex_indices[cluster.vertex_offset + index];
    precise float4x4 transform = mul(view_projection, models[candidate.x]);
    precise float4 position = mul(transform, float4(positions[vertex_id], 1.0));
    output.position = position;
    return output;
}

HardwareVertex HardwareRasterVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint vertex_id;
    return hardware_vertex(vertex, instance, vertex_id);
}

[earlydepthstencil]
void HardwareRasterPS(HardwareVertex input) {
    write_visibility(uint2(input.position.xy), input.position.z, input.primitive);
}

struct MaskedHardwareVertex {
    float4 position : SV_Position;
    nointerpolation uint primitive : TEXCOORD0;
    float2 uv : TEXCOORD1;
};

MaskedHardwareVertex HardwareMaskedVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint vertex_id;
    const HardwareVertex base = hardware_vertex(vertex, instance, vertex_id);
    MaskedHardwareVertex output = {base.position, base.primitive, float2(0, 0)};
    if (base.primitive != NO_HIT) output.uv = material_vertices[vertex_id].uv;
    return output;
}

// The D32 attachment is read-only here. Alpha holes leave visibility and the depth pyramid untouched.
[earlydepthstencil]
void HardwareMaskedPS(MaskedHardwareVertex input) {
    const uint instance = candidates[input.primitive >> 7].x;
    const GpuMaterial material = cluster_materials[material_instances[instance].material_index];
    Texture2D<float4> albedo = ResourceDescriptorHeap[NonUniformResourceIndex(material.texture_indices_0.x)];
    const float alpha = albedo.Sample(material_sampler, input.uv).a;
    if (alpha >= material.parameters.alpha_clip) {
        write_visibility(uint2(input.position.xy), input.position.z, input.primitive);
    }
}

float4 ResolveVS(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

struct ResolveOutput { float4 color : SV_Target0; float depth : SV_Depth; };

ResolveOutput ResolvePS(float4 position : SV_Position) {
    const uint2 packed = visible_pixels.Load2(visibility_address(uint2(position.xy)));
    ResolveOutput output;
    output.color = float4(0, 0, 0, 1);
    output.depth = 1.0;
    if (packed.x != NO_HIT) {
        const uint cluster_id = load_candidate(packed.x >> 7).y;
        const uint color = (cluster_id + 1) * 0x9e3779b9u;
        output.color = float4(float3(color & 255u, (color >> 8) & 255u, (color >> 16) & 255u) / 255.0, 1.0);
        output.depth = asfloat(packed.y);
    }
    return output;
}
