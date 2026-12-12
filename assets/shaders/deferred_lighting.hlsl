#include "cubemap_direction.hlsli"
#include "virtual_shadow_layout.hlsli"

// Deferred Lighting Pass Shaders
// Compiled to .cso files at build time

// ============================================================================
// Vertex Shader
// ============================================================================
struct VSOutput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

// Full-screen triangle covering entire viewport
// Using a large triangle (3 vertices) instead of quad (4 vertices) for efficiency
// The triangle extends beyond NDC range (-1 to 1) to ensure full screen coverage
static const float2 positions[3] = {
    float2(-1.0, -1.0),  // Bottom-left
    float2( 3.0, -1.0),  // Bottom-right (extended beyond screen)
    float2(-1.0,  3.0)   // Top-left (extended beyond screen)
};

static const float2 uvs[3] = {
    float2(0.0, 1.0),    // Bottom-left
    float2(2.0, 1.0),    // Bottom-right (UV extends beyond 1.0)
    float2(0.0, -1.0)    // Top-left (UV extends beyond 1.0)
};

VSOutput VSMain(uint vertex_id : SV_VertexID) {
    VSOutput output;
    output.position = float4(positions[vertex_id], 0.0, 1.0);
    output.uv = uvs[vertex_id];
    return output;
}

// ============================================================================
// Pixel Shader
// ============================================================================
struct PSInput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

// G-Buffer textures
Texture2D g_albedo_ao : register(t0);
Texture2D g_normal_roughness : register(t1);
Texture2D g_material : register(t2);
Texture2D<float> g_depth : register(t3);
Texture2D<float4> g_emission : register(t4);
Texture2D<float> g_directional_shadow : register(t5);
TextureCube<float4> g_environment_irradiance : register(t6);
TextureCube<float4> g_environment_specular : register(t7);
Texture2D<float2> g_environment_brdf : register(t8);
Texture2DArray<float> g_area_shadow : register(t9);
Texture2D<float> g_ambient_visibility : register(t10);
Texture2D<float> g_virtual_shadow_atlas : register(t11);
Texture2D<float> g_virtual_shadow_table : register(t12);

SamplerState g_sampler : register(s0);
SamplerComparisonState g_area_shadow_cmp : register(s1);

// Per-frame data
cbuffer PerFrame : register(b0) {
    float3 camera_pos;
    float shadow_enabled;
    
    uint light_count;
    float environment_intensity;
    float environment_max_lod;
    uint linear_output;
    
    float3 main_light_dir;
    float _padding2;
    float3 main_light_color;
    float main_light_intensity;
    
    float4x4 inv_view_proj;
    float4x4 light_view_proj;
    float4x4 virtual_near_view_proj;
    float4x4 view_proj;
    float2 depth_unproject;
    uint use_ambient_visibility;
    float distant_normal_filter;
};

// Light types
#define LIGHT_TYPE_DIRECTIONAL 0
#define LIGHT_TYPE_POINT       1
#define LIGHT_TYPE_SPOT        2
#define LIGHT_TYPE_DISK        3
#define LIGHT_TYPE_SPHERE      4
#define MAX_LIGHTS             32

// Light structure (matches ShaderLightData in C++)
struct Light {
    float3 position;
    float radius;
    
    float3 color;
    float intensity;
    
    float3 direction;
    float range; // For an area light this is the shadow projection near plane.
    
    uint type;
    float inner_angle;
    float outer_angle;
    uint shadow_flags;
};

// Light buffer (cbuffer b1, array of lights)
cbuffer LightBuffer : register(b1) {
    Light lights[MAX_LIGHTS];
};

// PBR Constants
static const float PI = 3.14159265359;
static const float MIN_ROUGHNESS = 0.001;
static const float MAX_ROUGHNESS = 0.999;

// GGX Normal Distribution Function
float D_GGX(float NoH, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NoH2 = NoH * NoH;
    float denom = (1.0 - NoH2) + a2 * NoH2;
    return a2 / (PI * denom * denom);
}

// Smith Geometry Function - Schlick approximation
float G_Schlick(float NoV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NoV / (NoV * (1.0 - k) + k);
}

// Smith Geometry Function
float G_Smith(float NoV, float NoL, float roughness) {
    return G_Schlick(NoV, roughness) * G_Schlick(NoL, roughness);
}

// Schlick Fresnel approximation
float3 F_Schlick(float cosTheta, float3 F0) {
    return F0 + (1.0 - F0) * pow(1.0 - cosTheta, 5.0);
}

// Fresnel with roughness modification (for diffuse)
float3 F_Schlick_Roughness(float cosTheta, float3 F0, float roughness) {
    return F0 + (max(1.0 - roughness, F0) - F0) * pow(1.0 - cosTheta, 5.0);
}

// Lambertian diffuse
float3 Diffuse_Lambert(float3 albedo) {
    return albedo / PI;
}

// PBR BRDF calculation
float3 PBR_BRDF(float3 albedo, float roughness, float metallic, float specular, float clearcoat,
    float3 N, float3 V, float3 L) {
    float3 H = normalize(V + L);
    
    float NoV = saturate(dot(N, V));
    float NoL = saturate(dot(N, L));
    float NoH = saturate(dot(N, H));
    float VoH = saturate(dot(V, H));
    
    // Fresnel reflectance at normal incidence
    // specular controls the F0 for non-metallic surfaces (default 1.0 = 0.04)
    float3 F0 = lerp(0.04 * specular, albedo, metallic);
    
    // Fresnel
    const float3 F = F_Schlick(VoH, F0);
    
    // Normal Distribution
    float D = D_GGX(NoH, roughness);
    
    // Geometry
    float G = G_Smith(NoV, NoL, roughness);
    
    // Specular
    float3 numerator = D * G * F;
    float denominator = 4.0 * NoV * NoL + 0.0001;
    float3 specular_contrib = numerator / denominator;
    
    // Diffuse (energy conservation)
    float3 kD = (1.0 - F) * (1.0 - metallic);
    float3 diffuse = kD * Diffuse_Lambert(albedo);
    
    const float3 base = diffuse + specular_contrib;
    if (clearcoat <= 0.0) return base;
    const float coat_fresnel = F_Schlick(VoH, 0.04.xxx).x;
    const float coat_lobe = D_GGX(NoH, clearcoat) * G_Smith(NoV, NoL, clearcoat) / denominator;
    return lerp(base, coat_lobe.xxx, coat_fresnel);
}

// Directional light calculation
float3 CalcDirectionalLight(float3 albedo, float roughness, float metallic, float specular, float clearcoat,
    float3 N, float3 V, float3 lightDir, float3 lightColor, float lightIntensity) {
    float3 L = normalize(-lightDir);
    float NoL = saturate(dot(N, L));
    
    float3 brdf = PBR_BRDF(albedo, roughness, metallic, specular, clearcoat, N, V, L);
    
    float3 radiance = lightColor * lightIntensity;
    return brdf * radiance * NoL;
}

float punctual_attenuation(float distance_squared, float range) {
    // Inverse-square falloff with a smooth cutoff at the light's finite range.
    float normalized_distance_squared = range > 0.0 ? distance_squared / (range * range) : 0.0;
    float cutoff = saturate(1.0 - normalized_distance_squared * normalized_distance_squared);
    return (cutoff * cutoff) / max(distance_squared, 0.01);
}

// Point light calculation
float3 CalcPointLight(float3 albedo, float roughness, float metallic, float specular, float clearcoat,
    float3 worldPos, float3 N, float3 V, Light light) {
    float3 L = light.position - worldPos;
    float distance_squared = dot(L, L);
    L *= rsqrt(max(distance_squared, 1e-8));
    float attenuation = punctual_attenuation(distance_squared, light.range);
    
    float NoL = saturate(dot(N, L));
    
    float3 brdf = PBR_BRDF(albedo, roughness, metallic, specular, clearcoat, N, V, L);
    
    float3 radiance = light.color * light.intensity * attenuation;
    return brdf * radiance * NoL;
}

// Spot light calculation
float3 CalcSpotLight(float3 albedo, float roughness, float metallic, float specular, float clearcoat,
    float3 worldPos, float3 N, float3 V, Light light) {
    float3 L = light.position - worldPos;
    float distance_squared = dot(L, L);
    L *= rsqrt(max(distance_squared, 1e-8));
    
    // Spot cone attenuation (inner_angle/outer_angle store cosines)
    float cos_angle = dot(normalize(light.direction), -L);
    float spot_atten = saturate((cos_angle - light.outer_angle) / (light.inner_angle - light.outer_angle));
    
    // Distance attenuation
    float dist_atten = punctual_attenuation(distance_squared, light.range);
    
    float NoL = saturate(dot(N, L));
    
    float3 brdf = PBR_BRDF(albedo, roughness, metallic, specular, clearcoat, N, V, L);
    
    float3 radiance = light.color * light.intensity * dist_atten * spot_atten;
    return brdf * radiance * NoL;
}

float contact_visibility(float3 world_position, float3 normal, float3 to_light, float distance, float radius) {
    const float travel = min(1.25, distance - radius - 0.035);
    if (travel <= 0.04) return 1.0;

    uint2 extent;
    g_depth.GetDimensions(extent.x, extent.y);
    const float4 origin = mul(view_proj, float4(world_position + normal * 0.025, 1));
    const float4 direction = mul(view_proj, float4(to_light, 0));
    float occlusion = 0.0;
    [loop] for (uint i = 0; i < 8; ++i) {
        const float t = (i + 1.0) / 8.0;
        const float along = lerp(0.035, travel, t * t);
        const float4 clip = origin + direction * along;
        if (clip.w <= 0.0 || clip.z <= 0.0) break;
        const float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
        if (any(uv < 0.0) || any(uv >= 1.0)) break;
        const float depth = g_depth.Load(int3(int2(uv * extent), 0));
        if (depth >= 1.0) continue;
        const float gap = clip.w - depth_unproject.y / (depth - depth_unproject.x);
        const float thickness = 0.08 + along * 0.10;
        const float penumbra = radius * along / max(distance - along, radius);
        const float hit = smoothstep(0.008, 0.025, gap) * (1.0 - smoothstep(thickness, thickness * 1.7, gap));
        occlusion = max(occlusion, hit * (1.0 - t * t * 0.45) / (1.0 + 12.0 * penumbra));
    }
    return 1.0 - occlusion;
}

float area_shadow_distance(float3 direction, uint slot, uint size, float near_plane) {
    float radial_to_axial;
    const float3 address = cubemap_address(direction, slot, radial_to_axial);
    const int2 pixel = clamp(int2(address.xy * size), 0, int(size) - 1);
    const float depth = g_area_shadow.Load(int4(pixel, int(address.z), 0));
    const float far_plane = 24.0;
    // Convert the perspective depth to radial distance so taps can cross cube-face seams.
    const float axial_depth = near_plane * far_plane / (far_plane - depth * (far_plane - near_plane));
    return axial_depth / radial_to_axial;
}

float compare_area_shadow(float3 direction, uint slot, float receiver, float near_plane) {
    float radial_to_axial;
    const float3 address = cubemap_address(direction, slot, radial_to_axial);
    const float far_plane = 24.0;
    const float axial_receiver = receiver * radial_to_axial;
    const float compare_depth = far_plane * (1.0 - near_plane / max(near_plane, axial_receiver)) / (far_plane - near_plane);
    return g_area_shadow.SampleCmpLevelZero(g_area_shadow_cmp, address, compare_depth);
}

float2 rotate_shadow_sample(float2 tap, float2 rotation) {
    return float2(dot(tap, float2(rotation.x, -rotation.y)), dot(tap, rotation.yx));
}

static const float2 shadow_disc[12] = {
    float2(0.204, 0.000), float2(-0.261, 0.239), float2(0.040, -0.455), float2(0.329, 0.429),
    float2(-0.603, -0.107), float2(0.571, -0.363), float2(-0.191, 0.711), float2(-0.364, -0.703),
    float2(0.790, 0.289), float2(-0.822, 0.339), float2(0.396, -0.848), float2(0.292, 0.934)
};

float area_shadow_visibility(float3 position, float3 normal, float no_l, Light light, float2 rotation, bool soft_filter) {
    const uint slot = (light.shadow_flags >> 1) - 1;
    const float3 offset = position + normal * 0.017 - light.position;
    const float distance = length(offset);
    if (distance <= light.range || distance >= 24.0) return 1.0;
    const float receiver = distance - (0.027 + distance * (0.003 + 0.010 * (1.0 - no_l)));
    const float3 direction = offset / distance;
    const float far_fade = smoothstep(22.0, 24.0, distance);
    if (!soft_filter) return lerp(compare_area_shadow(direction, slot, receiver, light.range), 1.0, far_fade);
    const float3 up = abs(direction.y) < 0.95 ? float3(0, 1, 0) : float3(0, 0, 1);
    const float3 right = normalize(cross(up, direction));
    const float3 vertical = cross(direction, right);
    uint size, height, layers;
    g_area_shadow.GetDimensions(size, height, layers);
    const float texel = 2.0 / size;

    const float search = clamp(1.7 * light.radius / distance, texel * 1.3, 0.13);
    const float center_depth = area_shadow_distance(direction, slot, size, light.range);
    float blockers = center_depth < receiver ? 1.0 : 0.0;
    float blocker_depth = center_depth * blockers;
    [unroll] for (uint i = 4; i < 12; ++i) {
        const float2 disc = rotate_shadow_sample(shadow_disc[i], rotation) * search;
        const float sample_depth = area_shadow_distance(direction + right * disc.x + vertical * disc.y, slot, size, light.range);
        const float occludes = sample_depth < receiver ? 1.0 : 0.0;
        blockers += occludes;
        blocker_depth += sample_depth * occludes;
    }
    if (blockers == 0.0) return 1.0;
    const float blocker = blocker_depth / blockers;
    const float penumbra = light.radius * (receiver - blocker) / max(blocker * receiver, 1e-4);
    const float spread = clamp(penumbra, texel * 1.35, 0.25);
    if (blockers == 9.0 && spread < search * 0.55 && receiver - blocker > 0.06) return far_fade;
    float light_samples = 0.0;
    [unroll] for (uint i = 0; i < 12; ++i) {
        const float2 disc = rotate_shadow_sample(shadow_disc[i], rotation) * spread;
        light_samples += compare_area_shadow(direction + right * disc.x + vertical * disc.y, slot, receiver, light.range);
    }
    return lerp(light_samples / 12.0, 1.0, far_fade);
}

float3 CalcAreaLight(float3 albedo, float roughness, float metallic, float specular, float clearcoat, float3 world_position,
    float3 N, float3 V, Light light, float2 rotation) {
    const float3 offset = light.position - world_position;
    const float distance_squared = dot(offset, offset);
    if (distance_squared < 1e-6) return 0.0;
    const float distance = sqrt(distance_squared);
    const float3 L = offset / distance;
    const float NoL = saturate(dot(N, L));
    const bool disk = light.type == LIGHT_TYPE_DISK;
    const float facing = disk ? saturate(dot(light.direction, -L)) : 1.0;
    const float radius_squared = light.radius * light.radius;
    const float angular_extent = radius_squared / (disk ? distance_squared + radius_squared :
        max(distance_squared, radius_squared));
    const float projected_solid_angle = PI * angular_extent * facing;
    const float3 irradiance = light.color * (light.intensity * projected_solid_angle * NoL);
    const float peak = max(irradiance.r, max(irradiance.g, irradiance.b));
    if (peak <= 1e-4) return 0.0;

    // Spread the GGX lobe by the source's angular footprint to approximate the extended highlight.
    const float alpha = roughness * roughness;
    const float extended_roughness = min(MAX_ROUGHNESS, sqrt(sqrt(alpha * alpha + angular_extent * facing)));
    const float coat_alpha = clearcoat * clearcoat;
    const float extended_coat = clearcoat > 0.0 ? min(MAX_ROUGHNESS,
        sqrt(sqrt(coat_alpha * coat_alpha + angular_extent * facing))) : 0.0;
    const float3 brdf = PBR_BRDF(albedo, extended_roughness, metallic, specular, extended_coat, N, V, L);
    const float contact = (light.shadow_flags & 1) != 0 && peak > 0.08 ?
        contact_visibility(world_position, N, L, distance, light.radius) : 1.0;
    const float visibility = (light.shadow_flags >> 1) != 0 ?
        area_shadow_visibility(world_position, N, NoL, light, rotation, peak > 0.08) : 1.0;
    return brdf * irradiance * min(contact, visibility);
}

float sample_directional_shadow(float3 projected, float3 dx, float3 dy, float2 coarse_uv, bool use_pages, uint level) {
    uint2 size;
    g_directional_shadow.GetDimensions(size.x, size.y);
    const float2 texel = projected.xy * size - 0.5;
    const int2 pixel = int2(floor(texel + 0.5));
    const float determinant = dx.x * dy.y - dx.y * dy.x;
    float2 depth_per_texel = 0.0;
    if (abs(determinant) > 1e-12) {
        // Fit the receiver plane in light space so the PCF taps compare against the same surface.
        depth_per_texel = float2(dx.z * dy.y - dx.y * dy.z, dx.x * dy.z - dx.z * dy.x) / (determinant * size);
        // Screen derivatives can span different objects at a silhouette.
        depth_per_texel = clamp(depth_per_texel, -0.001, 0.001);
    }
    float visible = 0.0;
    const uint2 center_page = uint2(pixel) / VSM_PAGE_SIZE;
    uint center_slot = 0;
    [branch] if (use_pages) {
        center_slot = uint(g_virtual_shadow_table.Load(int3(virtual_shadow_table_xy(center_page, level), 0)));
    }
    // All clipmap levels use the same depth range, including the conventional fallback.
    const float bias = use_pages ? 0.0000664 : 0.00015;
    const uint2 page_pixel = uint2(pixel) % VSM_PAGE_SIZE;
    [branch] if (use_pages && all(size == uint2(VSM_SIZE, VSM_SIZE)) &&
        all(page_pixel > 0) && all(page_pixel < VSM_PAGE_SIZE - 1)) {
        int2 fallback_lo = 0;
        int2 fallback_mid = 0;
        int2 fallback_hi = 0;
        bool same_footprint = true;
        [branch] if (level == 0) {
            // The original mapping is separable, so calculate each axis only three times.
            const int2 limit = int2(size) - 1;
            fallback_lo = clamp(int2(floor(coarse_uv * size + ((pixel - 1) - texel) * 0.5)), int2(0, 0), limit);
            fallback_mid = clamp(int2(floor(coarse_uv * size + (pixel - texel) * 0.5)), int2(0, 0), limit);
            fallback_hi = clamp(int2(floor(coarse_uv * size + ((pixel + 1) - texel) * 0.5)), int2(0, 0), limit);
            same_footprint = (fallback_mid.x == fallback_lo.x || fallback_mid.x == fallback_hi.x) &&
                (fallback_mid.y == fallback_lo.y || fallback_mid.y == fallback_hi.y);
        }
        // Keep the general tap loop if either axis maps to three distinct fallback texels.
        [branch] if (same_footprint) {
            const int3 fallback_x = int3(fallback_lo.x, fallback_mid.x, fallback_hi.x);
            const int3 fallback_y = int3(fallback_lo.y, fallback_mid.y, fallback_hi.y);
            float4 fallback_samples = 0.0;
            [branch] if (level == 0) {
                fallback_samples.x = g_directional_shadow.Load(int3(fallback_lo, 0));
                fallback_samples.y = g_directional_shadow.Load(int3(fallback_hi.x, fallback_lo.y, 0));
                fallback_samples.z = g_directional_shadow.Load(int3(fallback_lo.x, fallback_hi.y, 0));
                fallback_samples.w = g_directional_shadow.Load(int3(fallback_hi, 0));
            }
            int2 physical_center = 0;
            if (center_slot) {
                physical_center = int2(virtual_shadow_page_xy(center_slot - 1) * VSM_PAGE_SIZE + page_pixel);
            }
            float shared_visible = 0.0;
            [unroll] for (int y = -1; y <= 1; ++y) {
                [unroll] for (int x = -1; x <= 1; ++x) {
                    const int2 offset = int2(x, y);
                    const int2 tap = pixel + offset;
                    const float comparison_depth = projected.z + dot(tap - texel, depth_per_texel) - bias;
                    float stored_depth;
                    if (level == 0) {
                        const bool right = fallback_x[x + 1] != fallback_lo.x;
                        const bool bottom = fallback_y[y + 1] != fallback_lo.y;
                        const float top_sample = right ? fallback_samples.y : fallback_samples.x;
                        const float bottom_sample = right ? fallback_samples.w : fallback_samples.z;
                        stored_depth = bottom ? bottom_sample : top_sample;
                    } else {
                        stored_depth = g_directional_shadow.Load(int3(tap, 0));
                    }
                    [branch] if (center_slot) {
                        stored_depth = min(stored_depth, g_virtual_shadow_atlas.Load(int3(physical_center + offset, 0)));
                    }
                    shared_visible += comparison_depth <= stored_depth ? 1.0 : 0.0;
                }
            }
            return shared_visible / 9.0;
        }
    }
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 tap = clamp(pixel + int2(x, y), int2(0, 0), int2(size) - 1);
            const float comparison_depth = projected.z + dot(tap - texel, depth_per_texel) - bias;
            const int2 fallback_tap = use_pages && level == 0 ?
                clamp(int2(floor(coarse_uv * size + (tap - texel) * 0.5)), int2(0, 0), int2(size) - 1) : tap;
            float stored_depth = g_directional_shadow.Load(int3(fallback_tap, 0));
            [branch] if (use_pages) {
                const uint2 page = uint2(tap) / VSM_PAGE_SIZE;
                uint slot = center_slot;
                if (any(page != center_page)) {
                    slot = uint(g_virtual_shadow_table.Load(int3(virtual_shadow_table_xy(page, level), 0)));
                }
                if (slot) {
                    const uint2 physical = virtual_shadow_page_xy(slot - 1) * VSM_PAGE_SIZE + uint2(tap) % VSM_PAGE_SIZE;
                    stored_depth = min(stored_depth, g_virtual_shadow_atlas.Load(int3(physical, 0)));
                }
            }
            visible += comparison_depth <= stored_depth ? 1.0 : 0.0;
        }
    }
    return visible / 9.0;
}

float directional_visibility(float3 world_position, float scene_depth) {
    if (shadow_enabled == 0.0) return 1.0;
    const float3 coarse = virtual_shadow_project(light_view_proj, world_position);
    const float3 coarse_dx = ddx_fine(coarse);
    const float3 coarse_dy = ddy_fine(coarse);
    const bool use_pages = shadow_enabled > 1.0;
    float visible;
    [branch] if (use_pages) {
        const float3 fine = virtual_shadow_project(virtual_near_view_proj, world_position);
        const float3 fine_dx = ddx_fine(fine);
        const float3 fine_dy = ddy_fine(fine);
        if (scene_depth >= 1.0 || !virtual_shadow_contains(coarse)) return 1.0;
        const float weight = virtual_shadow_near_weight(fine);
        [branch] if (weight <= 0.0) {
            visible = sample_directional_shadow(coarse, coarse_dx, coarse_dy, coarse.xy, true, 1);
        } else {
            visible = sample_directional_shadow(fine, fine_dx, fine_dy, coarse.xy, true, 0);
            [branch] if (weight < 1.0) {
                const float far_visible = sample_directional_shadow(coarse, coarse_dx, coarse_dy, coarse.xy, true, 1);
                visible = lerp(far_visible, visible, weight);
            }
        }
    } else {
        if (scene_depth >= 1.0 || !virtual_shadow_contains(coarse)) return 1.0;
        visible = sample_directional_shadow(coarse, coarse_dx, coarse_dy, coarse.xy, false, 0);
    }
    const float2 edge = min(coarse.xy, 1.0 - coarse.xy);
    return lerp(1.0, visible, saturate(min(edge.x, edge.y) * 32.0));
}

float sample_ambient_visibility(int2 pixel, float depth, float3 normal) {
    if (use_ambient_visibility == 0) return 1.0;
    uint2 extent;
    g_depth.GetDimensions(extent.x, extent.y);
    const int2 half_extent = (int2(extent) + 1) / 2;
    const float center_depth = depth_unproject.y / (depth - depth_unproject.x);
    const float depth_band = min(0.15, 0.025 + center_depth * 0.0125);
    float total = 0.0;
    float total_weight = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 tap = pixel / 2 + int2(x, y);
            if (any(tap < 0) || any(tap >= half_extent)) continue;
            const int2 full_tap = min(tap * 2 + 1, int2(extent) - 1);
            const float tap_depth = g_depth.Load(int3(full_tap, 0));
            if (tap_depth >= 1.0) continue;
            const float sample_depth = depth_unproject.y / (tap_depth - depth_unproject.x);
            const float depth_weight = saturate(1.0 - abs(sample_depth - center_depth) / depth_band);
            const float3 tap_normal = normalize(g_normal_roughness.Load(int3(full_tap, 0)).rgb * 2.0 - 1.0);
            const float normal_weight = smoothstep(0.55, 0.9, dot(normal, tap_normal));
            const float2 offset = (float2(full_tap) - pixel) * 0.5;
            const float weight = depth_weight * normal_weight * exp2(-0.8 * dot(offset, offset));
            total += g_ambient_visibility.Load(int3(tap, 0)) * weight;
            total_weight += weight;
        }
    }
    return total_weight > 1e-4 ? total / total_weight : 1.0;
}

float specular_visibility(float no_v, float visibility, float roughness) {
    return saturate(pow(no_v + visibility, exp2(-16.0 * roughness - 1.0)) - 1.0 + visibility);
}

float3 filter_distant_normal(int2 pixel, float device_depth, float3 albedo, float3 normal, float metallic) {
    float distance = depth_unproject.y / (device_depth - depth_unproject.x);
    float strength = distant_normal_filter * smoothstep(27.0, 43.0, distance) * (1.0 - smoothstep(0.07, 0.2, metallic));
    if (strength <= 0.0) return normal;

    uint2 size;
    g_depth.GetDimensions(size.x, size.y);
    static const int2 offsets[8] = {
        int2(0, -1), int2(0, 1), int2(-1, 0), int2(1, 0),
        int2(0, -2), int2(0, 2), int2(-2, 0), int2(2, 0)
    };
    float3 sum = normal;
    // Adjacent samples on the same material soften subpixel bevel shading.
    // Reject background, depth breaks, and high-contrast material boundaries.
    [unroll] for (int i = 0; i < 8; ++i) {
        int2 tap = clamp(pixel + offsets[i], int2(0, 0), int2(size) - 1);
        float tap_depth = g_depth.Load(int3(tap, 0));
        float tap_distance = depth_unproject.y / (tap_depth - depth_unproject.x);
        float depth_weight = 1.0 - smoothstep(0.20, max(0.65, distance * 0.020), abs(tap_distance - distance));
        float3 tap_color = g_albedo_ao.Load(int3(tap, 0)).rgb;
        float color_weight = 1.0 - smoothstep(0.03, 0.115, length(tap_color - albedo));
        float3 tap_normal = normalize(g_normal_roughness.Load(int3(tap, 0)).rgb * 2.0 - 1.0);
        float normal_weight = smoothstep(-0.70, -0.25, dot(normal, tap_normal));
        float tap_weight = tap_depth < 1.0 ? depth_weight * color_weight * normal_weight : 0.0;
        sum += tap_normal * (tap_weight * (i < 4 ? 0.86 : 0.50));
    }
    return dot(sum, sum) > 1e-6 ? normalize(lerp(normal, normalize(sum), strength * 0.9)) : normal;
}

float4 shade(PSInput input, bool use_environment, bool use_additional_lights) {
    // Sample G-Buffer
    float4 albedo_ao = g_albedo_ao.Sample(g_sampler, input.uv);
    float4 normal_roughness = g_normal_roughness.Sample(g_sampler, input.uv);
    const float4 material = g_material.Load(int3(int2(input.position.xy), 0));
    
    // Unpack G-Buffer data
    // RT0: Albedo (RGB) + AO (A)
    float3 albedo = albedo_ao.rgb;
    float ao = albedo_ao.a;
    
    // RT1: Normal (RGB) + Roughness (A)
    float3 N = normalize(normal_roughness.rgb * 2.0 - 1.0);
    float roughness = clamp(normal_roughness.a, MIN_ROUGHNESS, MAX_ROUGHNESS);
    
    // RT2: Metallic (R), clearcoat roughness (G), specular (B)
    float metallic = material.r;
    const float clearcoat = material.g;
    float specular = material.b;
    
    // The fullscreen triangle uses D3D texture coordinates, with the origin at the top left.
    float2 ndc = input.uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float depth = g_depth.Load(int3(int2(input.position.xy), 0));
    float4 world = mul(inv_view_proj, float4(ndc, depth, 1.0));
    float3 worldPos = world.xyz / world.w;
    const float main_light_visibility = main_light_intensity > 0.0 ? directional_visibility(worldPos, depth) : 1.0;
    if (depth >= 1.0) return float4(0, 0, 0, 1);
    if (distant_normal_filter > 0.0)
        N = filter_distant_normal(int2(input.position.xy), depth, albedo, N, metallic);
    
    // View direction
    float3 V = normalize(camera_pos - worldPos);
    
    // PBR Lighting
    float3 Lo = float3(0.0, 0.0, 0.0);
    
    // Main directional light (from cbuffer PerFrame)
    if (main_light_intensity > 0.0) {
        Lo += CalcDirectionalLight(albedo, roughness, metallic, specular, clearcoat, N, V,
                                    main_light_dir, main_light_color, main_light_intensity) *
            main_light_visibility;
    }
    
    if (use_additional_lights) {
        // Rotate the soft-shadow taps once per pixel to break up coherent filter bands.
        const float shadow_angle = 2.399963 * frac(52.9829189 * frac(dot(input.position.xy, float2(0.06711056, 0.00583715))));
        float2 shadow_rotation;
        sincos(shadow_angle, shadow_rotation.y, shadow_rotation.x);
        for (uint i = 0; i < min(light_count, MAX_LIGHTS); i++) {
            Light light = lights[i];
            if (light.intensity <= 0.0) continue;

            if (light.type == LIGHT_TYPE_DIRECTIONAL) {
                Lo += CalcDirectionalLight(albedo, roughness, metallic, specular, clearcoat, N, V,
                                            light.direction, light.color, light.intensity);
            } else if (light.type == LIGHT_TYPE_POINT) {
                Lo += CalcPointLight(albedo, roughness, metallic, specular, clearcoat, worldPos, N, V, light);
            } else if (light.type == LIGHT_TYPE_SPOT) {
                Lo += CalcSpotLight(albedo, roughness, metallic, specular, clearcoat, worldPos, N, V, light);
            } else if (light.type == LIGHT_TYPE_DISK || light.type == LIGHT_TYPE_SPHERE) {
                Lo += CalcAreaLight(albedo, roughness, metallic, specular, clearcoat, worldPos, N, V, light, shadow_rotation);
            }
        }
    }
    
    float3 F0 = lerp(0.04 * specular, albedo, metallic);
    float no_v = saturate(dot(N, V));
    float3 F = F_Schlick_Roughness(no_v, F0, roughness);
    float3 kD = (1.0 - F) * (1.0 - metallic);
    const float near_visibility = sample_ambient_visibility(int2(input.position.xy), depth, N);
    // Asset AO and the depth estimate can cover the same geometry, so use their minimum.
    const float diffuse_visibility = min(ao, near_visibility);
    float3 ambient = kD * albedo * (0.03 * near_visibility);
    if (use_environment) {
        const float3 diffuse_environment = g_environment_irradiance.SampleLevel(g_sampler, N, 0).rgb;
        const float3 reflection = reflect(-V, N);
        const float3 specular_environment = g_environment_specular.SampleLevel(
            g_sampler, reflection, roughness * environment_max_lod).rgb;
        const float2 brdf = g_environment_brdf.SampleLevel(g_sampler, float2(no_v, roughness), 0);
        // Base-color AO describes diffuse occlusion. The specular term also accounts for view angle and roughness.
        const float specular_ao = specular_visibility(no_v, diffuse_visibility, roughness);
        ambient = diffuse_environment * albedo * kD * diffuse_visibility +
            specular_environment * (F0 * brdf.x + brdf.y) * specular_ao;
        if (clearcoat > 0.0) {
            const float3 coat_environment = g_environment_specular.SampleLevel(
                g_sampler, reflection, clearcoat * environment_max_lod).rgb;
            const float2 coat_brdf = g_environment_brdf.SampleLevel(g_sampler, float2(no_v, clearcoat), 0);
            const float coat_fresnel = saturate(0.04 * coat_brdf.x + coat_brdf.y);
            const float coat_ao = specular_visibility(no_v, diffuse_visibility, clearcoat);
            ambient = lerp(ambient, coat_environment * coat_ao, coat_fresnel);
        }
        ambient *= environment_intensity;
    }

    float3 emission = 0.0;
    [branch] if (material.a > 0.5) {
        emission = g_emission.Load(int3(int2(input.position.xy), 0)).rgb;
    }
    float3 color = ambient + Lo + emission;
    if (linear_output != 0) return float4(clamp(color, 0.0, 65504.0), 1.0);
    
    // HDR tone mapping (Reinhard)
    color = color / (color + 1.0);
    
    // Gamma correction
    color = pow(color, 1.0 / 2.2);
    
    return float4(color, 1.0);
}

float4 PSMain(PSInput input) : SV_TARGET {
    return shade(input, false, true);
}

float4 EnvironmentPSMain(PSInput input) : SV_TARGET {
    return shade(input, true, true);
}

float4 DirectionalPSMain(PSInput input) : SV_TARGET {
    return shade(input, false, false);
}

float4 DirectionalEnvironmentPSMain(PSInput input) : SV_TARGET {
    return shade(input, true, false);
}
