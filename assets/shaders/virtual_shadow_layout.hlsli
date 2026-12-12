static const uint VSM_PAGE_SIZE = 128;
static const uint VSM_PAGES_PER_AXIS = 16;
static const uint VSM_PAGE_COUNT = VSM_PAGES_PER_AXIS * VSM_PAGES_PER_AXIS;
static const uint VSM_MASK_WORDS = VSM_PAGE_COUNT / 32;
static const uint VSM_LEVEL_COUNT = 2;
static const uint VSM_SIZE = VSM_PAGE_SIZE * VSM_PAGES_PER_AXIS;

uint virtual_shadow_page_id(uint2 page) {
    return page.y * VSM_PAGES_PER_AXIS + page.x;
}

uint2 virtual_shadow_page_xy(uint page) {
    return uint2(page % VSM_PAGES_PER_AXIS, page / VSM_PAGES_PER_AXIS);
}

uint2 virtual_shadow_table_xy(uint2 page, uint level) {
    return page + uint2(0, level * VSM_PAGES_PER_AXIS);
}

float3 virtual_shadow_project(float4x4 view_projection, float3 world_position) {
    const float3 clip = mul(view_projection, float4(world_position, 1)).xyz;
    return float3(clip.xy * float2(0.5, -0.5) + 0.5, clip.z);
}

bool virtual_shadow_contains(float3 p) {
    return all(p.xy >= 0) && all(p.xy < 1) && p.z > 0 && p.z < 1;
}

float virtual_shadow_near_weight(float3 p) {
    const float2 edge = min(p.xy, 1.0 - p.xy);
    return virtual_shadow_contains(p) ? smoothstep(2.0 / VSM_SIZE,
        0.5 / VSM_PAGES_PER_AXIS, min(edge.x, edge.y)) : 0.0;
}
