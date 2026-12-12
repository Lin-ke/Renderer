Texture2D<float4> current_color : register(t0);
Texture2D<float4> history_color : register(t1);
Texture2D<float> opaque_depth : register(t2);
Texture2DArray<float> transmission_depth : register(t3);
SamplerState linear_clamp : register(s0);

cbuffer Frame : register(b0)
{
    float4x4 inverse_current_view_projection;
    float4x4 previous_view_projection;
    float3 camera_position;
    uint reset;
    float2 extent;
    float2 camera_jitter;
    float exposure_scale;
    float3 padding;
};

float4 VSMain(uint vertex : SV_VertexID) : SV_Position
{
    float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 sanitize_hdr(float3 color)
{
    return isfinite(color) ? clamp(color, 0.0, 65504.0) : 0.0;
}

// Exposure-normalized reversible Reinhard compression keeps display midtones around ~0.5
// regardless of scene EV while strongly compressing extreme specular fireflies.
float3 tonemap_hdr(float3 color, float exp_scale)
{
    float3 exposed = min(color * exp_scale, 32.0);
    float peak = max(exposed.r, max(exposed.g, exposed.b));
    return exposed * rcp(1.0 + peak);
}

float3 inverse_tonemap_hdr(float3 color, float inv_exp_scale)
{
    float peak = max(color.r, max(color.g, color.b));
    float3 exposed = color * rcp(max(1.0 - peak, 1e-4));
    return exposed * inv_exp_scale;
}

float3 rgb_to_ycocg(float3 color)
{
    return float3(
         0.25 * color.r + 0.5 * color.g + 0.25 * color.b,
         0.5  * color.r                 - 0.5  * color.b,
        -0.25 * color.r + 0.5 * color.g - 0.25 * color.b);
}

float3 ycocg_to_rgb(float3 ycc)
{
    float tmp = ycc.x - ycc.z;
    return float3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y);
}

float3 clip_aabb(float3 box_min, float3 box_max, float3 history)
{
    float3 box_center = 0.5 * (box_max + box_min);
    float3 half_extent = 0.5 * (box_max - box_min) + 1e-5;
    float3 offset = history - box_center;
    float3 unit = abs(offset / half_extent);
    float max_unit = max(unit.x, max(unit.y, unit.z));
    return max_unit > 1.0 ? box_center + offset / max_unit : history;
}

float2 reproject_motion(float2 pixel_position, float depth, float2 inv_extent)
{
    float2 ndc = pixel_position * inv_extent * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 world = mul(inverse_current_view_projection, float4(ndc, depth, 1.0));
    if (depth >= 1.0)
        world = float4(world.xyz - camera_position * world.w, 0.0);

    float4 previous_clip = mul(previous_view_projection, world);
    float2 previous_pixel = (previous_clip.xy / max(previous_clip.w, 1e-6) * float2(0.5, -0.5) + 0.5) * extent;
    float2 current_pixel = pixel_position + camera_jitter;
    return previous_clip.w > 1e-6 ? clamp(previous_pixel - current_pixel, -extent, extent) : 0.0;
}

// 5-tap optimized Catmull-Rom bicubic filter to preserve sharpness during motion.
// Returns accumulated sample count from the center bilinear fetch in out_sample_count.
float3 sample_history_catmull_rom(float2 uv, float2 tex_size, float2 inv_tex_size, out float out_sample_count)
{
    float2 sample_pos = uv * tex_size;
    float2 tex_pos1 = floor(sample_pos - 0.5) + 0.5;
    float2 f = sample_pos - tex_pos1;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, 1e-5);

    float2 tex_pos0 = (tex_pos1 - 1.0) * inv_tex_size;
    float2 tex_pos3 = (tex_pos1 + 2.0) * inv_tex_size;
    float2 tex_pos12 = (tex_pos1 + offset12) * inv_tex_size;

    float4 center_sample = history_color.SampleLevel(linear_clamp, float2(tex_pos12.x, tex_pos12.y), 0);
    out_sample_count = isfinite(center_sample.a) ? clamp(center_sample.a, 1.0, 16.0) : 1.0;

    float3 sum = 0.0;
    sum += history_color.SampleLevel(linear_clamp, float2(tex_pos12.x, tex_pos0.y), 0).rgb * (w12.x * w0.y);
    sum += history_color.SampleLevel(linear_clamp, float2(tex_pos0.x, tex_pos12.y), 0).rgb * (w0.x * w12.y);
    sum += center_sample.rgb * (w12.x * w12.y);
    sum += history_color.SampleLevel(linear_clamp, float2(tex_pos3.x, tex_pos12.y), 0).rgb * (w3.x * w12.y);
    sum += history_color.SampleLevel(linear_clamp, float2(tex_pos12.x, tex_pos3.y), 0).rgb * (w12.x * w3.y);
    float weight_sum = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) + (w3.x * w12.y) + (w12.x * w3.y);
    return sanitize_hdr(sum * rcp(max(weight_sum, 1e-5)));
}

float4 resolve_taa(float4 position, bool use_transmission)
{
    const int2 max_pixel = max(int2(extent) - 1, int2(0, 0));
    const int2 pixel = clamp(int2(position.xy), int2(0, 0), max_pixel);
    const float4 center_raw = current_color.Load(int3(pixel, 0));
    const float3 center_hdr = sanitize_hdr(center_raw.rgb);
    if ((reset & 1u) != 0u)
        return float4(center_hdr, 1.0);

    const float exp_scale = max(exposure_scale, 1e-4);
    const float inv_exp_scale = rcp(exp_scale);
    const float2 inv_extent = rcp(max(extent, float2(1.0, 1.0)));

    float3 m1 = 0.0;
    float3 m2 = 0.0;
    float3 box_min = float3(1e9, 1e9, 1e9);
    float3 box_max = float3(-1e9, -1e9, -1e9);
    float3 center_ycc = 0.0;
    float3 filtered_ycc = 0.0;
    float filtered_w = 0.0;

    float closest_depth = 1.0;
    int2 closest_pixel = pixel;
    float reactive = 0.0;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 sample_px = clamp(pixel + int2(dx, dy), int2(0, 0), max_pixel);
            const float3 sample_hdr = (dx == 0 && dy == 0) ? center_hdr : sanitize_hdr(current_color.Load(int3(sample_px, 0)).rgb);
            const float3 sample_ycc = rgb_to_ycocg(tonemap_hdr(sample_hdr, exp_scale));
            m1 += sample_ycc;
            m2 += sample_ycc * sample_ycc;
            box_min = min(box_min, sample_ycc);
            box_max = max(box_max, sample_ycc);
            if (dx == 0 && dy == 0)
                center_ycc = sample_ycc;

            // Jitter-centered tight Gaussian filter in exposure-normalized Reinhard YCoCg space
            // cancels subpixel centroid wobble from Halton jitter without extra texture fetches.
            const float2 sample_offset = float2(dx, dy) + camera_jitter;
            const float spatial_w = exp(-3.0 * dot(sample_offset, sample_offset));
            filtered_ycc += sample_ycc * spatial_w;
            filtered_w += spatial_w;

            float d = min(opaque_depth.Load(int3(sample_px, 0)), 1.0);
            if (use_transmission)
            {
                const float glass_d = min(transmission_depth.Load(int4(sample_px, 0, 0)), 1.0);
                if (dx == 0 && dy == 0 && glass_d < d)
                    reactive = 0.8;
                d = min(d, glass_d);
            }
            if (d < closest_depth)
            {
                closest_depth = d;
                closest_pixel = sample_px;
            }
        }
    }
    filtered_ycc *= rcp(max(filtered_w, 1e-5));

    const bool camera_static = (reset & 2u) != 0u;
    float2 motion_px = camera_static ? float2(0.0, 0.0) : reproject_motion(float2(closest_pixel) + 0.5, closest_depth, inv_extent);
    float motion_sq = dot(motion_px, motion_px);
    if (motion_sq < 1e-4)
    {
        motion_px = 0.0;
        motion_sq = 0.0;
    }
    const float motion_len = sqrt(motion_sq);
    const float2 raw_history_uv = (position.xy + motion_px) * inv_extent;
    if (any(raw_history_uv < -0.25 * inv_extent) || any(raw_history_uv > 1.0 + 0.25 * inv_extent))
        return float4(center_hdr, 1.0);
    const float2 history_uv = clamp(raw_history_uv, 0.5 * inv_extent, 1.0 - 0.5 * inv_extent);

    float prev_count = 1.0;
    const float3 history_hdr = sample_history_catmull_rom(history_uv, extent, inv_extent, prev_count);
    const float3 history_ycc = rgb_to_ycocg(tonemap_hdr(history_hdr, exp_scale));

    const float motion_factor = saturate(motion_len * 0.25);
    const float is_static = 1.0 - saturate(motion_len * 4.0);
    const float static_accumulated = is_static * saturate(prev_count - 1.0);
    // Apply glass reactivity only under motion so static specular reflections on glass stabilize cleanly.
    const float reactive_motion = reactive * saturate(motion_len * 0.5);

    const float3 mu = m1 * (1.0 / 9.0);
    const float3 sigma = sqrt(max(m2 * (1.0 / 9.0) - mu * mu, 0.0));
    float gamma = lerp(1.75, 0.85, motion_factor);
    gamma = lerp(gamma, 0.75, reactive_motion);

    const float3 aabb_min = max(box_min, mu - gamma * sigma);
    const float3 aabb_max = min(box_max, mu + gamma * sigma);
    const float3 clipped_history = clip_aabb(aabb_min, aabb_max, history_ycc);

    // Once static accumulation has established >= 2 samples, avoid snapping history to a single
    // jittered 3x3 neighborhood so subpixel bars and bright specular highlights do not strobe.
    // Under motion or right after reset, apply full strict clipping and boost weight on disocclusions.
    const float clamp_strength = 1.0 - static_accumulated;
    const float3 effective_history = lerp(history_ycc, clipped_history, clamp_strength);

    const float3 aabb_extent = max(aabb_max - aabb_min, float3(0.02, 0.02, 0.02));
    const float clip_dist = length((history_ycc - clipped_history) / aabb_extent);
    const float disocclusion = saturate((clip_dist - 0.5) * 0.5) * motion_factor;

    // Playdead INSIDE-style normalized luminance difference suppresses bright specular fireflies
    // both when stationary and during smooth camera motion (bypassed on genuine disocclusions).
    const float luma_hist = effective_history.x;
    const float luma_curr = filtered_ycc.x;
    const float specular_flicker = saturate(abs(luma_hist - luma_curr) / max(max(luma_hist, luma_curr), 0.15));

    float static_blend = lerp(0.14, 0.03, saturate((prev_count - 1.0) / 8.0));
    static_blend *= lerp(1.0, 0.25, static_accumulated * specular_flicker);

    float moving_blend = lerp(0.22, 0.10, specular_flicker * (1.0 - disocclusion));
    float blend = lerp(static_blend, moving_blend, motion_factor);
    blend = max(blend, reactive_motion * 0.65);
    blend = max(blend, disocclusion * 0.65);

    const float3 current_ycc = lerp(filtered_ycc, center_ycc, max(disocclusion, reactive_motion));
    const float3 resolved_ycc = lerp(effective_history, current_ycc, blend);
    const float3 resolved_rgb = inverse_tonemap_hdr(max(ycocg_to_rgb(resolved_ycc), 0.0), inv_exp_scale);

    float next_count = lerp(min(prev_count + 1.0, 16.0), 2.0, saturate(motion_factor + disocclusion + reactive_motion));
    if (disocclusion > 0.5)
        next_count = 1.0;
    // Sample count >= 1.0 stays opaque (1.0) when HDRDisplay outputs UNORM alpha.
    return float4(sanitize_hdr(resolved_rgb), clamp(next_count, 1.0, 16.0));
}

float4 PSMain(float4 position : SV_Position) : SV_Target0
{
    return resolve_taa(position, true);
}

float4 PSOpaqueMain(float4 position : SV_Position) : SV_Target0
{
    return resolve_taa(position, false);
}
