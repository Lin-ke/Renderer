Texture2D<float4> direct_radiance : register(t0);
Texture2D<float> scene_depth : register(t1);
Texture2D<float4> scene_normal : register(t2);
Texture2D<float4> scene_albedo : register(t3);
Texture2D<float4> scene_material : register(t4);
Texture2D<float4> bounced_radiance : register(t5);

cbuffer BounceConstants : register(b0) {
    float4x4 view_projection;
    float4x4 inverse_view_projection;
    float depth_scale;
    float depth_offset;
    float strength;
};

static const float ray_limit = 7.5;
static const uint ray_count = 12;

float4 VSMain(uint vertex : SV_VertexID) : SV_POSITION {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 unproject(int2 pixel, uint2 extent, float depth) {
    const float2 uv = (float2(pixel) + 0.5) / extent;
    const float4 world = mul(inverse_view_projection, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    return world.xyz / world.w;
}

float3 load_normal(int2 pixel) {
    return normalize(scene_normal.Load(int3(pixel, 0)).xyz * 2.0 - 1.0);
}

float view_depth(float depth) {
    return depth_offset / (depth - depth_scale);
}

bool depth_gap(float4 clip, uint2 extent, out int2 pixel, out float gap) {
    const float2 uv = (clip.xy / max(clip.w, 1e-5)) * float2(0.5, -0.5) + 0.5;
    pixel = int2(uv * extent);
    gap = -1.0;
    if (clip.w <= 0 || clip.z <= 0 || any(uv < 0) || any(uv >= 1)) return false;
    const float depth = scene_depth.Load(int3(pixel, 0));
    if (depth < 1.0) gap = clip.w - view_depth(depth);
    return true;
}

float3 trace_radiance(float4 clip_origin, float3 direction, uint2 extent) {
    const float4 clip_direction = mul(view_projection, float4(direction, 0));
    float previous_distance = 0;
    float previous_gap = -1.0;
    float distance = 0.045;
    [loop] for (uint step_index = 0; step_index < 14 && distance <= ray_limit; ++step_index) {
        int2 pixel;
        float gap;
        if (!depth_gap(clip_origin + clip_direction * distance, extent, pixel, gap)) break;
        if (previous_gap <= 0.0 && gap > 0.0) {
            float first_inside = distance;
            float last_outside = previous_distance;
            [unroll] for (uint refine = 0; refine < 4; ++refine) {
                const float middle = (last_outside + first_inside) * 0.5;
                int2 middle_pixel;
                float middle_gap;
                if (depth_gap(clip_origin + clip_direction * middle, extent, middle_pixel, middle_gap) &&
                    middle_gap > 0.0) {
                    first_inside = middle;
                    pixel = middle_pixel;
                    gap = middle_gap;
                } else {
                    last_outside = middle;
                }
            }
            // Large jumps past the visible surface usually come from a screen-space silhouette.
            if (gap < 0.035 + 0.045 * first_inside) {
                const float facing = dot(load_normal(pixel), -direction);
                if (facing <= 0.0) return 0.0;
                const float3 incoming = direct_radiance.Load(int3(pixel, 0)).rgb;
                const float peak = max(incoming.r, max(incoming.g, incoming.b));
                // Preserve hue when limiting rare, very bright light hits in the sparse gather.
                const float edge = saturate(float(min(min(pixel.x, pixel.y),
                    min(int(extent.x) - 1 - pixel.x, int(extent.y) - 1 - pixel.y))) / 24.0);
                const float reach = saturate((ray_limit - first_inside) / 1.5);
                return incoming * (min(1.0, 5.0 / max(peak, 1e-4)) * edge * reach * saturate(facing * 8.0));
            }
        }
        previous_distance = distance;
        previous_gap = gap;
        distance = distance * 1.44 + 0.026;
    }
    return 0.0;
}

float4 GatherPSMain(float4 position : SV_POSITION) : SV_TARGET {
    uint2 extent;
    scene_depth.GetDimensions(extent.x, extent.y);
    const int2 pixel = min(int2(position.xy) * 2 + 1, int2(extent) - 1);
    const float depth = scene_depth.Load(int3(pixel, 0));
    if (depth >= 1.0) return 0.0;

    const float3 center = unproject(pixel, extent, depth);
    const float3 normal = load_normal(pixel);
    const float3 axis = abs(normal.y) < 0.98 ? float3(0, 1, 0) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(axis, normal));
    const float3 bitangent = cross(normal, tangent);
    const float4 clip_origin = mul(view_projection, float4(center + normal * 0.025, 1));
    const float rotation = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
    float3 irradiance = 0.0;
    [loop] for (uint i = 0; i < ray_count; ++i) {
        const float radius_squared = (i + 0.5) / ray_count;
        const float angle = 6.2831853 * frac(i * 0.618034 + rotation);
        float sine, cosine;
        sincos(angle, sine, cosine);
        const float3 direction = sqrt(radius_squared) * (tangent * cosine + bitangent * sine) +
            normal * sqrt(1.0 - radius_squared);
        irradiance += trace_radiance(clip_origin, direction, extent);
    }
    // With cosine-weighted directions this mean already includes the Lambertian cosine / pi factor.
    return float4(irradiance / ray_count, 1.0);
}

float4 CompositePSMain(float4 position : SV_POSITION) : SV_TARGET {
    const int2 pixel = int2(position.xy);
    const float4 direct = direct_radiance.Load(int3(pixel, 0));
    const float depth = scene_depth.Load(int3(pixel, 0));
    const float4 albedo = scene_albedo.Load(int3(pixel, 0));
    const float3 material = scene_material.Load(int3(pixel, 0)).rgb;
    const float3 diffuse = albedo.rgb * (1.0 - material.r) * (1.0 - 0.04 * material.b) * albedo.a;
    if (depth >= 1.0 || max(diffuse.r, max(diffuse.g, diffuse.b)) < 1e-4) return direct;

    uint2 extent;
    scene_depth.GetDimensions(extent.x, extent.y);
    const int2 half_limit = (int2(extent) - 1) / 2;
    const int2 half_pixel = pixel / 2;
    const float3 normal = load_normal(pixel);
    const float center_depth = view_depth(depth);
    const float depth_band = 0.075 + center_depth * 0.025;
    float3 irradiance = 0.0;
    float weight_sum = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 tap = clamp(half_pixel + int2(x, y), int2(0, 0), half_limit);
            const int2 full_tap = min(tap * 2 + 1, int2(extent) - 1);
            const float tap_depth = scene_depth.Load(int3(full_tap, 0));
            const float depth_weight = saturate(1.0 - abs(view_depth(tap_depth) - center_depth) / depth_band);
            const float facing = saturate(dot(load_normal(full_tap), normal));
            const float2 offset = float2(full_tap - pixel) * 0.5;
            const float weight = depth_weight * pow(facing, 8) * exp2(-0.65 * dot(offset, offset));
            irradiance += bounced_radiance.Load(int3(tap, 0)).rgb * weight;
            weight_sum += weight;
        }
    }
    return float4(direct.rgb + strength * diffuse * irradiance / max(weight_sum, 1e-4), direct.a);
}
