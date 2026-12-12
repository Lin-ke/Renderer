#include "cubemap_direction.hlsli"

Texture2D<float4> opaque_color : register(t0);
Texture2D<float> opaque_depth : register(t1);
Texture2DArray<float> layer_depth : register(t2);
Texture2DArray<uint2> layer_surface : register(t3);
SamplerState linear_clamp : register(s0);

struct Medium {
    float3 absorption;
    float ior;
    float roughness;
    uint priority;
    uint thin;
    uint padding;
};
StructuredBuffer<Medium> media : register(t4);
Texture2DArray<float4> probe_radiance : register(t5);
Texture2DArray<float> probe_depth : register(t6);
Texture2DArray<float4> sky_radiance : register(t7);

cbuffer TransmissionView : register(b0) {
    float4x4 view_projection;
    float4x4 inverse_view_projection;
    float3 eye;
    uint layers;
    float4 probe_positions[3];
    uint probe_count;
    float probe_near;
    float probe_far;
    float sky_intensity;
};

static const uint max_layers = 6;

float4 VSMain(uint vertex : SV_VertexID) : SV_POSITION {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 unpack_normal(uint value) {
    const float2 oct = float2(value & 65535, value >> 16) * (2.0 / 65535.0) - 1.0;
    float3 normal = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    if (normal.z < 0.0) normal.xy = (1.0 - abs(oct.yx)) * lerp(-1.0, 1.0, step(0.0, oct));
    return normalize(normal);
}

float3 unproject(float2 uv, float depth) {
    const float4 world = mul(inverse_view_projection, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    return world.xyz / world.w;
}

bool project_position(float3 world_point, out float2 uv, out float depth) {
    const float4 clip = mul(view_projection, float4(world_point, 1));
    const float inverse_w = rcp(max(clip.w, 1e-5));
    uv = clip.xy * inverse_w * float2(0.5, -0.5) + 0.5;
    depth = clip.z * inverse_w;
    return clip.w > 0.0 && depth > 0.0 && depth < 1.0 && all(uv >= 0.0) && all(uv < 1.0);
}

bool trace_opaque(float3 origin, float3 direction, uint2 extent, out float2 hit_uv) {
    hit_uv = 0;
    float distance = 0.015;
    float previous = 0;
    [loop] for (uint i = 0; i < 13; ++i) {
        float2 uv;
        float z;
        if (!project_position(origin + direction * distance, uv, z)) return false;
        const float behind = opaque_depth.Load(int3(int2(uv * extent), 0));
        if (z >= behind) {
            if (i == 0) return false;
            [unroll] for (uint refine = 0; refine < 3; ++refine) {
                const float mid = (previous + distance) * 0.5;
                float2 mid_uv;
                float mid_z;
                if (project_position(origin + direction * mid, mid_uv, mid_z) &&
                    mid_z >= opaque_depth.Load(int3(int2(mid_uv * extent), 0))) {
                    distance = mid;
                    uv = mid_uv;
                } else {
                    previous = mid;
                }
            }
            hit_uv = uv;
            return true;
        }
        previous = distance;
        distance = distance * 1.6 + 0.02;
    }
    return false;
}

float3 scene_radiance(float2 uv, float roughness, uint2 extent) {
    if (roughness <= 0.001) return opaque_color.SampleLevel(linear_clamp, uv, 0).rgb;
    const float2 spread = (roughness * roughness * 60.0) / extent;
    return 0.25 * (
        opaque_color.SampleLevel(linear_clamp, uv + float2(spread.x, 0), 0).rgb +
        opaque_color.SampleLevel(linear_clamp, uv - float2(spread.x, 0), 0).rgb +
        opaque_color.SampleLevel(linear_clamp, uv + float2(0, spread.y), 0).rgb +
        opaque_color.SampleLevel(linear_clamp, uv - float2(0, spread.y), 0).rgb);
}

uint nearest_probe(float3 position) {
    uint closest = 0;
    float best_distance = 1e20;
    [loop] for (uint i = 0; i < probe_count; ++i) {
        const float3 delta = position - probe_positions[i].xyz;
        const float distance_squared = dot(delta, delta);
        if (distance_squared < best_distance) {
            best_distance = distance_squared;
            closest = i;
        }
    }
    return closest;
}

float probe_depth_gap(float3 from_probe, uint probe, int2 size) {
    float radial_to_axial;
    const float3 address = cubemap_address(from_probe, probe, radial_to_axial);
    if (radial_to_axial < 1e-5) return -1.0;
    const int2 pixel = clamp(int2(address.xy * size), int2(0, 0), size - 1);
    const float depth = probe_depth.Load(int4(pixel, int(address.z), 0));
    if (depth >= 1.0) return -1.0;
    const float axial_depth = probe_near * probe_far / (probe_far - depth * (probe_far - probe_near));
    return length(from_probe) - axial_depth / radial_to_axial;
}

bool trace_probe(float3 world_point, float3 direction, uint probe, out float3 sample_direction) {
    const float3 origin = world_point - probe_positions[probe].xyz;
    uint width, height, slices;
    probe_depth.GetDimensions(width, height, slices);
    const int2 size = int2(width, height);
    float last = 0.035;
    float previous_gap = probe_depth_gap(origin + direction * last, probe, size);
    float distance = 0.08;
    sample_direction = direction;
    [loop] for (uint i = 0; i < 13 && distance < probe_far; ++i) {
        const float sampled_gap = probe_depth_gap(origin + direction * distance, probe, size);
        float gap = sampled_gap;
        if (previous_gap <= 0.0 && gap > 0.0) {
            float front = last;
            float behind = distance;
            [unroll] for (uint refine = 0; refine < 4; ++refine) {
                const float mid = (front + behind) * 0.5;
                const float mid_gap = probe_depth_gap(origin + direction * mid, probe, size);
                if (mid_gap > 0.0) {
                    behind = mid;
                    gap = mid_gap;
                } else {
                    front = mid;
                }
            }
            // Reject apparent hits that jump across a silhouette in the probe's depth image.
            if (gap < 0.065 + behind * 0.019) {
                sample_direction = normalize(origin + direction * behind);
                return true;
            }
        }
        previous_gap = sampled_gap;
        last = distance;
        distance = distance * 1.55 + 0.045;
    }
    return false;
}

float3 sample_probe(float3 direction, uint probe) {
    float radial_to_axial;
    const float3 address = cubemap_address(direction, probe, radial_to_axial);
    return probe_radiance.SampleLevel(linear_clamp, address, 0).rgb;
}

float3 filtered_probe(float3 direction, uint probe, float roughness) {
    const float3 center = sample_probe(direction, probe);
    if (roughness <= 0.02) return center;
    const float3 up = abs(direction.y) < 0.96 ? float3(0, 1, 0) : float3(0, 0, 1);
    const float3 right = normalize(cross(up, direction));
    const float spread = roughness * roughness * 0.35;
    const float3 tangent = right * spread;
    const float3 bitangent = cross(direction, right) * spread;
    return (2.0 * center + sample_probe(direction + tangent, probe) + sample_probe(direction - tangent, probe) +
        sample_probe(direction + bitangent, probe) + sample_probe(direction - bitangent, probe)) / 6.0;
}

float3 reflection_radiance(float3 position, float3 direction, float roughness, uint2 extent) {
    float2 hit_uv;
    const bool screen_hit = trace_opaque(position, direction, extent, hit_uv);
    float screen_weight = 0.0;
    float3 screen = 0.0;
    if (screen_hit) {
        screen = scene_radiance(hit_uv, roughness, extent);
        if (probe_count == 0 && sky_intensity <= 0.0) return screen;
        const float2 border = min(hit_uv, 1.0 - hit_uv) * extent;
        screen_weight = smoothstep(0.0, 28.0, min(border.x, border.y));
        if (screen_weight >= 1.0) return screen;
    }
    float3 fallback = 0.0;
    if (probe_count > 0) {
        const uint probe = nearest_probe(position);
        float3 sample_direction;
        const bool found = trace_probe(position, direction, probe, sample_direction);
        fallback = filtered_probe(sample_direction, probe, found ? roughness : max(roughness, 0.10));
    } else if (sky_intensity > 0.0) {
        float radial_to_axial;
        const float3 address = cubemap_address(direction, 0, radial_to_axial);
        uint width, height, slices, mips;
        sky_radiance.GetDimensions(0, width, height, slices, mips);
        fallback = sky_radiance.SampleLevel(linear_clamp, address, roughness * (mips - 1)).rgb * sky_intensity;
    }
    return lerp(fallback, screen, screen_weight);
}

uint current_medium(uint active[max_layers], uint count) {
    uint result = 0;
    uint priority = 0xffffffffu;
    [loop] for (uint i = 0; i < count; ++i) {
        if (active[i] != 0 && media[active[i]].priority <= priority) {
            result = active[i];
            priority = media[result].priority;
        }
    }
    return result;
}

float4 PSMain(float4 position : SV_POSITION) : SV_TARGET {
    const int2 pixel = int2(position.xy);
    const float4 background = opaque_color.Load(int3(pixel, 0));
    if (layer_depth.Load(int4(pixel, 0, 0)) >= 1.0) return background;
    uint2 extent;
    opaque_color.GetDimensions(extent.x, extent.y);
    const float2 uv = position.xy / extent;
    uint active[max_layers] = {0, 0, 0, 0, 0, 0};
    uint visited[max_layers] = {0, 0, 0, 0, 0, 0};
    uint active_count = 0;
    // A volume already containing the camera has an exit as its first visible boundary.
    [loop] for (uint i = 0; i < layers; ++i) {
        if (layer_depth.Load(int4(pixel, i, 0)) >= 1.0) break;
        const uint packed = layer_surface.Load(int4(pixel, i, 0)).y;
        const uint index = packed & 0x7fffffffu;
        bool seen = false;
        [loop] for (uint j = 0; j < i; ++j) seen = seen || visited[j] == index;
        visited[i] = index;
        if (!seen && media[index].thin == 0 && (packed >> 31) != 0) active[active_count++] = index;
    }
    uint medium_before = current_medium(active, active_count);
    float3 last_point = eye;
    float3 ray = normalize(unproject(uv, 0) - eye);
    float3 radiance = 0;
    float3 throughput = 1;
    float roughness = 0;
    bool ray_bent = false;
    [loop] for (uint layer = 0; layer < layers; ++layer) {
        const float z = layer_depth.Load(int4(pixel, layer, 0));
        if (z >= 1.0) break;
        const uint2 surface = layer_surface.Load(int4(pixel, layer, 0));
        const uint index = surface.y & 0x7fffffffu;
        const Medium boundary = media[index];
        const float3 world_point = unproject(uv, z);
        throughput *= exp(-media[medium_before].absorption * length(world_point - last_point));
        last_point = world_point;

        uint medium_after = medium_before;
        if (boundary.thin == 0) {
            uint slot = 0;
            [loop] for (; slot < active_count && active[slot] != index; ++slot) {}
            if (slot < active_count) {
                [loop] for (uint j = slot + 1; j < active_count; ++j) active[j - 1] = active[j];
                --active_count;
            } else if (active_count < max_layers) {
                active[active_count++] = index;
            }
            medium_after = current_medium(active, active_count);
            if (medium_before == medium_after) continue;
        }

        float3 normal = unpack_normal(surface.x);
        if (dot(normal, ray) > 0.0) normal = -normal;
        const float from_ior = media[medium_before].ior;
        const float to_ior = boundary.thin != 0 ? boundary.ior : media[medium_after].ior;
        if (abs(from_ior - to_ior) > 1e-4) {
            const float f0 = (from_ior - to_ior) / (from_ior + to_ior);
            const float no_v = saturate(-dot(normal, ray));
            float fresnel = f0 * f0 + (1.0 - f0 * f0) * pow(1.0 - no_v, 5.0);
            const float3 refracted = refract(ray, normal, from_ior / to_ior);
            const bool internal_reflection = dot(refracted, refracted) < 1e-5;
            if (boundary.thin != 0) fresnel = 2.0 * fresnel / (1.0 + fresnel);
            if (internal_reflection) fresnel = 1.0;
            radiance += throughput * fresnel * reflection_radiance(world_point, reflect(ray, normal), boundary.roughness, extent);
            throughput *= 1.0 - fresnel;
            if (internal_reflection) break;
            if (boundary.thin == 0) {
                ray = refracted;
                ray_bent = true;
            }
        }
        roughness = max(roughness, boundary.roughness);
        medium_before = medium_after;
    }
    const float opaque_z = opaque_depth.Load(int3(pixel, 0));
    if (opaque_z < 1) throughput *= exp(-media[medium_before].absorption * length(unproject(uv, opaque_z) - last_point));
    float3 transmitted = scene_radiance(uv, roughness, extent);
    if (ray_bent && any(throughput > 0.0)) {
        float2 hit;
        if (trace_opaque(last_point, ray, extent, hit)) {
            transmitted = scene_radiance(hit, roughness, extent);
        } else if (probe_count > 0) {
            const uint probe = nearest_probe(last_point);
            float3 direction;
            if (trace_probe(last_point, ray, probe, direction)) transmitted = filtered_probe(direction, probe, roughness);
        }
    }
    radiance += throughput * transmitted;
    return float4(radiance, background.a);
}
