#include "gpu_scene.hlsli"
RWByteAddressBuffer arguments : register(u0);
RWStructuredBuffer<uint> visible_ids : register(u1);
RWByteAddressBuffer draw_count : register(u2);
Texture2D<float> hi_z_depth : register(t2);

[numthreads(64,1,1)]
void ResetCS(uint3 id : SV_DispatchThreadID) {
    if (id.x < max(1u,group_count)) draw_count.Store(id.x*4,0);
}

float4 bounds_corner(SceneInstance item, uint corner) {
    return float4((corner & 1) ? item.bounds_max.x : item.bounds_min.x,
                  (corner & 2) ? item.bounds_max.y : item.bounds_min.y,
                  (corner & 4) ? item.bounds_max.z : item.bounds_min.z, 1.0);
}

bool outside_view(SceneInstance item) {
    float4x4 local_to_clip = mul(view_projection,item.model);
    uint outside = 63;
    [unroll] for (uint corner = 0; corner < 8; ++corner) {
        float4 clip = mul(local_to_clip, bounds_corner(item, corner));
        float epsilon = 1e-5 * max(1.0,dot(abs(clip),float4(1,1,1,1)));
        uint mask = (clip.x < -clip.w-epsilon ? 1u : 0u) | (clip.x > clip.w+epsilon ? 2u : 0u) |
            (clip.y < -clip.w-epsilon ? 4u : 0u) | (clip.y > clip.w+epsilon ? 8u : 0u) |
            (clip.z < -epsilon ? 16u : 0u) | (clip.z > clip.w+epsilon ? 32u : 0u);
        outside &= mask;
    }
    return outside != 0;
}

void append_draw(SceneInstance item, uint instance_index) {
    uint output_index;
    draw_count.InterlockedAdd(item.draw_group*4,1,output_index);
    // At most one command is emitted per candidate, so the output fits its capacity.
    output_index += item.first_draw;
    arguments.Store4(output_index*20,uint4(item.index_count,1,item.first_index,0));
    arguments.Store(output_index*20+16,output_index);
    visible_ids[output_index] = instance_index;
}

bool depth_occluded(SceneInstance item) {
    float2 screen_min = float2(1.0, 1.0);
    float2 screen_max = float2(0.0, 0.0);
    float nearest_depth = 1.0;
    bool valid_projection = true;
    [unroll] for (uint corner = 0; corner < 8; ++corner) {
        // Use the same transform sequence as DepthVS and the GBuffer vertex shader.
        const float4 clip = mul(proj, mul(view, mul(item.model, bounds_corner(item, corner))));
        const float epsilon = 1e-5 * max(1.0, max(abs(clip.w), abs(clip.z)));
        valid_projection = valid_projection && all(isfinite(clip)) && clip.w > epsilon && clip.z > epsilon;
        const float3 ndc = clip.xyz / max(clip.w, epsilon);
        const float2 screen = ndc.xy * float2(0.5, -0.5) + 0.5;
        screen_min = min(screen_min, screen);
        screen_max = max(screen_max, screen);
        nearest_depth = min(nearest_depth, ndc.z);
    }
    // Perspective bounds are unsafe when the box crosses the near plane.
    if (!valid_projection) return false;

    // Mip zero represents 2x2 depth pixels. Include pixels touching the bounding rectangle,
    // plus a pixel of slack for projection and rasterization rounding.
    const float2 last_pixel = float2(viewport_size) - 1.0;
    const uint2 first_tile = uint2(clamp(floor(screen_min * viewport_size) - 1.0, 0.0, last_pixel)) >> 1;
    const uint2 last_tile = uint2(clamp(ceil(screen_max * viewport_size) + 1.0, 0.0, last_pixel)) >> 1;
    const uint2 tile_span = last_tile - first_tile;
    const uint span = max(tile_span.x, tile_span.y);
    // At this mip level the conservative rectangle touches at most 2x2 texels.
    uint mip = span <= 1u ? 0u : uint(firstbithigh(span - 1u)) + 1u;
    const uint2 lo = first_tile >> mip;
    const uint2 hi = last_tile >> mip;
    const float farthest = max(max(hi_z_depth.Load(int3(lo, mip)), hi_z_depth.Load(int3(hi.x, lo.y, mip))),
        max(hi_z_depth.Load(int3(lo.x, hi.y, mip)), hi_z_depth.Load(int3(hi, mip))));
    // Keep equal and nearly equal depths, including objects that wrote this prepass depth.
    return nearest_depth > farthest + 1e-4;
}

[numthreads(64,1,1)]
void CullCS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= instance_count) return;
    SceneInstance item = instances[id.x];
    if (item.index_count && !outside_view(item)) append_draw(item, id.x);
}

[numthreads(64,1,1)]
void CullHiZCS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= instance_count) return;
    SceneInstance item = instances[id.x];
    if (item.index_count && !outside_view(item) && !depth_occluded(item)) append_draw(item, id.x);
}

struct RasterInput {
    uint scene_index : INSTANCE_ID0;
    uint vertex_index : SV_VertexID;
};
struct RasterOutput {
    float4 position : SV_Position;
    float4 color : COLOR0;
};
RasterOutput VSMain(RasterInput input) {
    SceneInstance item = instances[input.scene_index];
    RasterOutput output;
    const float3 position = positions[item.vertex_offset + input.vertex_index];
    output.position = mul(view_projection,mul(item.model,float4(position,1)));
    output.color = item.color;
    return output;
}
float4 PSMain(RasterOutput input) : SV_Target0 {
    return input.color;
}
