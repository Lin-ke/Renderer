Texture2D<float> scene_depth : register(t0);
RWTexture2D<unorm float> ambient_visibility : register(u0);

cbuffer OcclusionConstants : register(b0) {
    float4x4 pixel_to_view;
    float2 projection_scale;
    float strength;
};

static const float pi = 3.14159265359;
static const float radius = 0.85;
static const uint slice_count = 4;
static const uint step_count = 6;

float4 VSMain(uint vertex : SV_VertexID) : SV_POSITION {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 view_position(int2 pixel, float depth) {
    const float4 position = mul(pixel_to_view, float4(float2(pixel), depth, 1));
    return position.xyz / position.w;
}

float3 position_at(int2 pixel, uint2 extent) {
    pixel = clamp(pixel, int2(0, 0), int2(extent) - 1);
    return view_position(pixel, scene_depth.Load(int3(pixel, 0)));
}

float3 surface_normal(int2 pixel, uint2 extent, float3 center, float3 to_eye) {
    const float3 left = center - position_at(pixel - int2(1, 0), extent);
    const float3 right = position_at(pixel + int2(1, 0), extent) - center;
    const float3 top = center - position_at(pixel - int2(0, 1), extent);
    const float3 bottom = position_at(pixel + int2(0, 1), extent) - center;
    const float3 dx = pixel.x == 0 || (pixel.x < int(extent.x) - 1 && abs(right.z) < abs(left.z)) ? right : left;
    const float3 dy = pixel.y == 0 || (pixel.y < int(extent.y) - 1 && abs(bottom.z) < abs(top.z)) ? bottom : top;
    const float3 plane = cross(dx, dy);
    const float area = length(plane);
    if (area <= 1e-10) return to_eye;
    return plane * (dot(plane, to_eye) < 0.0 ? -1.0 / area : 1.0 / area);
}

float horizon(int2 pixel, uint2 extent, float2 axis, float screen_radius, float phase,
    float3 center, float3 normal, float3 to_eye, float open_horizon) {
    float horizon_cosine = open_horizon;
    int2 last = pixel;
    [unroll] for (uint i = 0; i < step_count; ++i) {
        const float t = (i + phase) / step_count;
        const int2 tap = pixel + int2(round(axis * max(1.0, screen_radius * (0.035 + 0.965 * t * t))));
        if (any(tap != last) && all(tap >= 0) && all(tap < int2(extent))) {
            last = tap;
            const float depth = scene_depth.Load(int3(tap, 0));
            if (depth < 1.0) {
                const float3 delta = view_position(tap, depth) - center;
                // Bias along the geometric normal to keep a continuous plane fully visible.
                const float3 offset = delta - normal * 0.012;
                const float distance = length(offset);
                const float weight = 1.0 - smoothstep(radius * 0.35, radius, distance);
                const float cosine = dot(offset, to_eye) / max(distance, 1e-4);
                horizon_cosine = max(horizon_cosine, lerp(open_horizon, cosine, weight));
            }
        }
    }
    return acos(clamp(horizon_cosine, -1.0, 1.0));
}

// Cosine-weighted visibility in a slice around the eye direction, from GTAO.
float arc(float theta, float normal_angle, float normal_cosine, float normal_sine) {
    return (normal_cosine + 2.0 * theta * normal_sine - cos(2.0 * theta - normal_angle)) * 0.25;
}

float evaluate_occlusion(int2 half_pixel, uint2 extent) {
    const int2 pixel = min(half_pixel * 2 + 1, int2(extent) - 1);
    const float depth = scene_depth.Load(int3(pixel, 0));
    if (depth >= 1.0) return 1.0;

    const float3 center = view_position(pixel, depth);
    const float2 focal_pixels = projection_scale * extent * 0.5;
    const float screen_radius = min(96.0, radius * focal_pixels.y / max(center.z, 0.01));
    if (screen_radius < 2.0) return 1.0;
    const float3 to_eye = normalize(-center);
    const float3 normal = surface_normal(pixel, extent, center, to_eye);
    const float noise = frac(52.9829189 * frac(dot(float2(half_pixel), float2(0.06711056, 0.00583715))));
    const float phase = 0.55 + 0.35 * noise;
    float visibility = 0.0;
    float open_visibility = 0.0;
    [unroll] for (uint i = 0; i < slice_count; ++i) {
        float sine, cosine;
        sincos((i + noise) * (pi / slice_count), sine, cosine);
        const float2 axis = float2(cosine, sine);
        const float3 screen_tangent = float3(axis * float2(focal_pixels.y / focal_pixels.x, -1), 0);
        const float3 side_axis = normalize(cross(screen_tangent, to_eye));
        const float3 tangent = cross(to_eye, side_axis);
        const float2 projected_normal = float2(dot(normal, to_eye), dot(normal, tangent));
        const float projected_length = length(projected_normal);
        if (projected_length < 1e-5) continue;
        const float2 direction = projected_normal / projected_length;
        const float normal_angle = atan2(direction.y, direction.x);
        const float2 open = normal_angle + float2(-pi * 0.5, pi * 0.5);
        const float negative = -horizon(pixel, extent, -axis, screen_radius, phase, center, normal, to_eye, direction.y);
        const float positive = horizon(pixel, extent, axis, screen_radius, phase, center, normal, to_eye, -direction.y);
        visibility += projected_length * (arc(clamp(negative, open.x, open.y), normal_angle, direction.x, direction.y) +
            arc(clamp(positive, open.x, open.y), normal_angle, direction.x, direction.y));
        open_visibility += projected_length * (direction.x + normal_angle * direction.y);
    }
    // Normalize against the same sampled hemisphere without occluders.
    return lerp(1.0, saturate(visibility / max(open_visibility, 1e-4)), strength);
}

float PSMain(float4 position : SV_POSITION) : SV_TARGET {
    uint2 extent;
    scene_depth.GetDimensions(extent.x, extent.y);
    return evaluate_occlusion(int2(position.xy), extent);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 thread : SV_DispatchThreadID) {
    uint2 extent;
    scene_depth.GetDimensions(extent.x, extent.y);
    if (any(thread.xy >= (extent + 1u) / 2u)) return;
    ambient_visibility[thread.xy] = evaluate_occlusion(int2(thread.xy), extent);
}
