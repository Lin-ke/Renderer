struct DrawBounds {
    float4x4 model;
    float3 bounds_min;
    uint index_count;
    float3 bounds_max;
    uint first_index;
};

cbuffer CullFrame : register(b0) {
    float4x4 view;
    float4x4 proj;
    uint2 extent;
    uint draw_count;
    uint padding;
};

StructuredBuffer<DrawBounds> draw_bounds : register(t0);
Texture2D<float> cluster_hi_z : register(t1);
RWByteAddressBuffer draw_arguments : register(u0);

bool occluded(DrawBounds item) {
    if (!all(isfinite(item.bounds_min)) || !all(isfinite(item.bounds_max)) ||
        any(item.bounds_min > item.bounds_max) || all(item.bounds_min == item.bounds_max)) return false;

    // Bound rounding in the same three transforms as the GBuffer vertex shader.
    // Positive magnitudes also cover cancellation in the original dot products.
    const float4 input_magnitude = float4(max(abs(item.bounds_min), abs(item.bounds_max)), 1.0);
    const float4 clip_magnitude = mul(abs(proj), mul(abs(view), mul(abs(item.model), input_magnitude)));
    if (!all(isfinite(clip_magnitude))) return false;
    const float4 clip_error = clip_magnitude * 1e-4 + 1e-6;

    float3 ndc_min = 3.402823466e+38;
    float3 ndc_max = -3.402823466e+38;
    bool projectable = true;
    [unroll] for (uint corner = 0; corner < 8; ++corner) {
        const float3 local = float3((corner & 1u) ? item.bounds_max.x : item.bounds_min.x,
            (corner & 2u) ? item.bounds_max.y : item.bounds_min.y,
            (corner & 4u) ? item.bounds_max.z : item.bounds_min.z);
        const float4 clip = mul(proj, mul(view, mul(item.model, float4(local, 1.0))));
        const float lower_w = clip.w - clip_error.w;
        projectable = projectable && all(isfinite(clip)) && lower_w >= 1e-5 && clip.z > clip_error.z;
        const float w_min = max(lower_w, 1e-5);
        const float w_max = max(clip.w + clip_error.w, w_min);
        const float3 low = clip.xyz - clip_error.xyz;
        const float3 high = clip.xyz + clip_error.xyz;
        ndc_min = min(ndc_min, min(low / w_min, low / w_max));
        ndc_max = max(ndc_max, max(high / w_min, high / w_max));
    }
    if (!projectable || !all(isfinite(ndc_min)) || !all(isfinite(ndc_max))) return false;

    // Mip zero covers 2x2 pixels. Round outward and cover the rasterization edge.
    const float2 screen_min = float2(ndc_min.x, -ndc_max.y) * 0.5 + 0.5;
    const float2 screen_max = float2(ndc_max.x, -ndc_min.y) * 0.5 + 0.5;
    const float2 limit = float2(extent) - 1.0;
    const uint2 first = uint2(clamp(floor(screen_min * extent) - 1.0, 0.0, limit)) >> 1;
    const uint2 last = uint2(clamp(ceil(screen_max * extent) + 1.0, 0.0, limit)) >> 1;
    const uint span = max(last.x - first.x, last.y - first.y);
    uint mip = span <= 1 ? 0 : uint(firstbithigh(span - 1)) + 1;
    if (mip > 0 && all((last >> (mip - 1)) - (first >> (mip - 1)) <= 1u)) --mip;
    const uint2 lo = first >> mip;
    const uint2 hi = last >> mip;
    const float4 depths = float4(cluster_hi_z.Load(int3(lo, mip)), cluster_hi_z.Load(int3(hi.x, lo.y, mip)),
        cluster_hi_z.Load(int3(lo.x, hi.y, mip)), cluster_hi_z.Load(int3(hi, mip)));
    const float farthest = max(max(depths.x, depths.y), max(depths.z, depths.w));
    // LEQUAL can replace an equal-depth fragment. Preserve every tie.
    return all(isfinite(depths)) && farthest < 1.0 && ndc_min.z > farthest + 1e-4;
}

[numthreads(64, 1, 1)]
void CullGBufferDrawsCS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= draw_count) return;
    const DrawBounds item = draw_bounds[id.x];
    const uint offset = id.x * 24;
    const uint command_count = item.index_count != 0 && !occluded(item) ? 1u : 0u;
    draw_arguments.Store4(offset, uint4(item.index_count, 1, item.first_index, 0));
    draw_arguments.Store2(offset + 16, uint2(0, command_count));
}
