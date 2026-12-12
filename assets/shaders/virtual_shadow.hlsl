#include "virtual_shadow_layout.hlsli"

cbuffer VirtualShadowView : register(b0) {
    float4x4 inverse_view_projection;
    float4x4 near_view_projection;
    float4x4 far_view_projection;
    uint2 receiver_extent;
    uint candidate_count;
    uint invalidate_pages;
    int4 page_origins;
    int4 previous_page_origins;
};

cbuffer VirtualShadowLevel : register(b1) {
    uint clipmap_level;
};

Texture2D<float> receiver_depth : register(t0);
Texture2D<float> virtual_depth : register(t1);
Texture2D<float> page_table : register(t2);
StructuredBuffer<uint> requests : register(t3);
StructuredBuffer<uint> dirty_pages : register(t4);

RWStructuredBuffer<uint> request_output : register(u0);
RWTexture2D<float> page_residency : register(u1);
RWStructuredBuffer<uint> dirty_mask : register(u2);
RWStructuredBuffer<uint> dirty_page_output : register(u3);
RWByteAddressBuffer work : register(u4);
RWTexture2D<float> physical_atlas : register(u5);
RWTexture2D<float> page_table_output : register(u6);

groupshared uint group_requests[VSM_MASK_WORDS * VSM_LEVEL_COUNT];
groupshared uint level_dirty_count;

[numthreads(VSM_MASK_WORDS * VSM_LEVEL_COUNT, 1, 1)]
void ResetVirtualShadowRequestsCS(uint lane : SV_GroupIndex) {
    request_output[lane] = 0;
}

void request_shadow_page(uint2 page, uint level) {
    const uint id = virtual_shadow_page_id(page) + level * VSM_PAGE_COUNT;
    InterlockedOr(group_requests[id / 32], 1u << (id % 32));
}

void request_receiver_pages(float3 projected, uint level) {
    if (!virtual_shadow_contains(projected)) return;
    // Cover all nine taps, including taps that cross a page boundary.
    const int2 pixel = int2(floor(projected.xy * VSM_SIZE));
    const uint2 lo = uint2(max(pixel - 2, 0)) / VSM_PAGE_SIZE;
    const uint2 hi = uint2(min(pixel + 2, int(VSM_SIZE) - 1)) / VSM_PAGE_SIZE;
    request_shadow_page(lo, level);
    if (hi.x != lo.x) request_shadow_page(uint2(hi.x, lo.y), level);
    if (hi.y != lo.y) {
        request_shadow_page(uint2(lo.x, hi.y), level);
        if (hi.x != lo.x) request_shadow_page(hi, level);
    }
}

[numthreads(8, 8, 1)]
void MarkVirtualShadowPagesCS(uint3 thread : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane < VSM_MASK_WORDS * VSM_LEVEL_COUNT) group_requests[lane] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(thread.xy < receiver_extent)) {
        const float depth = receiver_depth.Load(int3(thread.xy, 0));
        if (depth < 1.0) {
            const float2 uv = (float2(thread.xy) + 0.5) / receiver_extent;
            const float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
            const float4 world = mul(inverse_view_projection, float4(ndc, depth, 1.0));
            const float3 position = world.xyz / world.w;
            const float3 near_page = virtual_shadow_project(near_view_projection, position);
            const float near_weight = virtual_shadow_near_weight(near_page);
            if (near_weight > 0) request_receiver_pages(near_page, 0);
            if (near_weight < 1) request_receiver_pages(virtual_shadow_project(far_view_projection, position), 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < VSM_MASK_WORDS * VSM_LEVEL_COUNT && group_requests[lane])
        InterlockedOr(request_output[lane], group_requests[lane]);
}

[numthreads(VSM_MASK_WORDS, 1, 1)]
void AllocateVirtualShadowPagesCS(uint word : SV_GroupIndex) {
    if (word == 0) level_dirty_count = 0;
    GroupMemoryBarrierWithGroupSync();
    const int2 origin = clipmap_level == 0 ? page_origins.xy : page_origins.zw;
    const int2 previous = clipmap_level == 0 ? previous_page_origins.xy : previous_page_origins.zw;
    const bool invalidate = (invalidate_pages & (1u << clipmap_level)) != 0;
    const uint requested = requests[clipmap_level * VSM_MASK_WORDS + word];
    uint dirty = 0;
    for (uint bit = 0; bit < 32; ++bit) {
        const uint page = word * 32 + bit;
        const uint2 local = virtual_shadow_page_xy(page);
        const int2 key = origin + int2(local);
        // Every world page keeps the same physical slot inside an overlapping window.
        const uint2 ring = uint2(key) & (VSM_PAGES_PER_AXIS - 1);
        const uint2 physical_page = virtual_shadow_table_xy(ring, clipmap_level);
        const int2 old_local = key - previous;
        const bool in_previous = all(old_local >= 0) && all(old_local < int(VSM_PAGES_PER_AXIS));
        const bool cached = !invalidate && in_previous && page_residency[physical_page] != 0;
        const bool needed = (requested & (1u << bit)) != 0;
        const bool resident = cached || needed;
        page_residency[physical_page] = resident ? 1.0 : 0.0;
        page_table_output[virtual_shadow_table_xy(local, clipmap_level)] = resident ?
            float(virtual_shadow_page_id(physical_page) + 1) : 0.0;
        if (needed && !cached) {
            uint index;
            InterlockedAdd(level_dirty_count, 1, index);
            dirty_page_output[index] = page;
            dirty |= 1u << bit;
        }
    }
    dirty_mask[word] = dirty;
    GroupMemoryBarrierWithGroupSync();
    if (word == 0) {
        const uint groups = level_dirty_count ? (candidate_count + 63) / 64 : 0;
        work.Store3(0, uint3(min(groups, 65535u), (groups + 65534u) / 65535u, 1));
        work.Store3(12, uint3(VSM_PAGE_SIZE / 8, VSM_PAGE_SIZE / 8, level_dirty_count));
    }
}

[numthreads(8, 8, 1)]
void StoreVirtualShadowPagesCS(uint3 thread : SV_DispatchThreadID) {
    const uint2 page = virtual_shadow_page_xy(dirty_pages[thread.z]);
    const uint slot = uint(page_table.Load(int3(virtual_shadow_table_xy(page, clipmap_level), 0))) - 1;
    const uint2 physical = virtual_shadow_page_xy(slot) * VSM_PAGE_SIZE + thread.xy;
    physical_atlas[physical] = virtual_depth.Load(int3(page * VSM_PAGE_SIZE + thread.xy, 0));
}
