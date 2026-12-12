#ifndef G_BUFFER_MATERIAL_EVALUATION
#define G_BUFFER_MATERIAL_EVALUATION

#include "g_buffer_material_data.hlsli"

struct PSOutput {
    float4 albedo_ao : SV_TARGET0;
    float4 normal_roughness : SV_TARGET1;
    float4 material : SV_TARGET2;
    float4 emission : SV_TARGET3;
};

PSOutput evaluate_material(MaterialParameters params, float3 world_normal, float4 world_tangent,
    float2 uv, bool front_face
#ifdef CLUSTER_MATERIAL_RESOLVE
    , GpuMaterial material, float2 uv_dx, float2 uv_dy
#endif
) {
    PSOutput output;
    // Sample albedo texture or use constant
    float3 albedo_color = params.albedo.rgb;
    if (params.use_albedo_map > 0.5) {
        float4 sampled = SAMPLE_TEXTURE(albedo_map, texture_indices_0.x);
        albedo_color *= sampled.rgb;
#ifndef CLUSTER_MATERIAL_RESOLVE
        if (params.alpha_clip > 0.0 && sampled.a < params.alpha_clip) discard;
#endif
    }

    // Get material properties - start with material parameters
    float roughness_val = params.roughness;
    float metallic_val = params.metallic;
    float ao = 1.0;
    float3 emission = params.emission;

    // ARM map takes priority if available (AO=R, Roughness=G, Metallic=B)
    if (params.use_arm_map > 0.5) {
        float3 arm = SAMPLE_TEXTURE(arm_map, texture_indices_0.z).rgb;
        ao = lerp(1.0, arm.r, params.use_packed_occlusion);
        roughness_val *= arm.g;
        metallic_val *= arm.b;
    } else {
        // Fall back to individual maps
        if (params.use_ao_map > 0.5) {
            ao = SAMPLE_TEXTURE(ao_map, texture_indices_1.y).r;
        }
        if (params.use_roughness_map > 0.5) {
            roughness_val *= SAMPLE_TEXTURE(roughness_map, texture_indices_0.w).r;
        }
        if (params.use_metallic_map > 0.5) {
            metallic_val *= SAMPLE_TEXTURE(metallic_map, texture_indices_1.x).r;
        }
    }

    // Emission map
    if (params.use_emission_map > 0.5) {
        emission *= SAMPLE_TEXTURE(emission_map, texture_indices_1.z).rgb;
    }

    // Calculate normal
    float3 N = normalize(world_normal) * (front_face ? 1.0 : -1.0);
    if (params.use_normal_map > 0.5) {
        // BC5 stores only XY; reconstruct the positive tangent-space Z.
        float2 xy = SAMPLE_TEXTURE(normal_map, texture_indices_0.y).xy * 2.0 - 1.0;
        float3 tangent_normal = float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
        float3 T = world_tangent.xyz - N * dot(N, world_tangent.xyz);
        if (dot(T, T) < 1e-8) {
            float3 up = abs(N.y) < 0.999 ? float3(0, 1, 0) : float3(1, 0, 0);
            T = cross(up, N);
        }
        T = normalize(T);
        float3 B = cross(N, T) * world_tangent.w;
        N = normalize(tangent_normal.x * T + tangent_normal.y * B + tangent_normal.z * N);
    }

    // Pack normal to [0,1] range for storage
    float3 packed_normal = N * 0.5 + 0.5;

    // Output to G-Buffer targets
    // RT0: Albedo (RGB) + AO (A)
    output.albedo_ao = float4(albedo_color, ao);
    // RT1: Normal (RGB) + Roughness (A)
    output.normal_roughness = float4(packed_normal, roughness_val);
    float coat = params.clearcoat_roughness > 0.0 ? max(params.clearcoat_roughness, 1.0 / 255.0) : 0.0;
    output.material = float4(metallic_val, coat, params.specular, 0.0);
    output.emission = float4(clamp(emission, 0.0, 65504.0), 0.0);
    // Material alpha carries the validity of this pixel's emission sample.
    output.material.a = any(output.emission.rgb != 0.0) ? 1.0 : 0.0;
    return output;
}

#endif
