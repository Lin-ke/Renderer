// G-Buffer Pass Shaders
// Supports both ARM packed texture and individual texture maps
SamplerState default_sampler : register(s0);

#ifdef GPU_DRIVEN_GBUFFER
#include "gpu_scene.hlsli"
StructuredBuffer<float3> normals : register(t2);
StructuredBuffer<float2> texcoords : register(t3);
StructuredBuffer<float4> tangents : register(t4);
#else
cbuffer PerFrame : register(b0) {
    float4x4 view;
    float4x4 proj;
    float3 camera_pos;
    float _padding;
};

cbuffer PerObject : register(b1) {
    float4x4 model;
    float4x4 inv_model;
};
#endif

struct MaterialParameters {
    float4 albedo;
    float roughness;
    float metallic;
    float emission;
    float alpha_clip;
    float specular;             // Specular multiplier for F0
    float use_albedo_map;       // t0
    float use_normal_map;       // t1
    float use_arm_map;          // t2 (AO=R, Roughness=G, Metallic=B)
    float use_roughness_map;    // t3
    float use_metallic_map;     // t4
    float use_ao_map;           // t5
    float use_emission_map;     // t6
};

#ifdef GPU_DRIVEN_GBUFFER
struct GpuMaterial {
    MaterialParameters parameters;
    uint4 texture_indices_0;
    uint4 texture_indices_1;
};
StructuredBuffer<GpuMaterial> materials : register(t5);

float4 sample_texture(uint index, float2 uv) {
    Texture2D<float4> texture_view = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
    return texture_view.Sample(default_sampler, uv);
}
#define SAMPLE_TEXTURE(name, index) sample_texture(material.index, input.texcoord)
#else
cbuffer Material : register(b2) { MaterialParameters direct_material; };
Texture2D albedo_map : register(t0);
Texture2D normal_map : register(t1);
Texture2D arm_map : register(t2);
Texture2D roughness_map : register(t3);
Texture2D metallic_map : register(t4);
Texture2D ao_map : register(t5);
Texture2D emission_map : register(t6);
#define SAMPLE_TEXTURE(name, index) name.Sample(default_sampler, input.texcoord)
#endif

// ============================================================================
// Vertex Shader
// ============================================================================
struct VSInput {
#ifdef GPU_DRIVEN_GBUFFER
    uint scene_index : INSTANCE_ID0;
    uint vertex_index : SV_VertexID;
#else
    float3 position : POSITION0;
    float3 normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 tangent : TANGENT0;
#endif
};

struct VSOutput {
    float4 position : SV_POSITION;
    float3 world_normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 world_tangent : TANGENT0;
#ifdef GPU_DRIVEN_GBUFFER
    nointerpolation uint material_index : MATERIAL_INDEX;
#endif
};

float4 clip_position(float3 position, float4x4 object_model) {
    return mul(proj, mul(view, mul(object_model, float4(position, 1.0))));
}

VSOutput vertex_attributes(float3 position, float3 normal, float2 texcoord, float4 tangent,
    float4x4 object_model, float4x4 inverse_model) {
    VSOutput output;
    output.position = clip_position(position, object_model);
    output.world_normal = normalize(mul(transpose((float3x3)inverse_model), normal));
    output.world_tangent = float4(mul((float3x3)object_model, tangent.xyz),
        tangent.w * (determinant((float3x3)object_model) < 0.0 ? -1.0 : 1.0));
    output.texcoord = texcoord;
#ifdef GPU_DRIVEN_GBUFFER
    output.material_index = 0;
#endif
    return output;
}

VSOutput VSMain(VSInput input) {
#ifdef GPU_DRIVEN_GBUFFER
    const SceneInstance item = instances[input.scene_index];
    const uint i = input.vertex_index;
    VSOutput output = vertex_attributes(positions[item.vertex_offset + i], normals[item.normal_offset + i],
        texcoords[item.texcoord_offset + i], tangents[item.tangent_offset + i], item.model, item.inv_model);
    output.material_index = item.material_index;
    return output;
#else
    return vertex_attributes(input.position, input.normal, input.texcoord, input.tangent, model, inv_model);
#endif
}

#ifdef GPU_DRIVEN_GBUFFER
float4 DepthVS(VSInput input) : SV_Position {
    const SceneInstance item = instances[input.scene_index];
    return clip_position(positions[item.vertex_offset + input.vertex_index], item.model);
}
#endif

// ============================================================================
// Pixel Shader
// ============================================================================
struct PSInput {
    float4 position : SV_POSITION;
    float3 world_normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 world_tangent : TANGENT0;
#ifdef GPU_DRIVEN_GBUFFER
    nointerpolation uint material_index : MATERIAL_INDEX;
#endif
    bool front_face : SV_IsFrontFace;
};

struct PSOutput {
    float4 albedo_ao : SV_TARGET0;
    float4 normal_roughness : SV_TARGET1;
    float4 material_emission : SV_TARGET2;
};

PSOutput PSMain(PSInput input) {
    PSOutput output;
#ifdef GPU_DRIVEN_GBUFFER
    const GpuMaterial material = materials[input.material_index];
    const MaterialParameters params = material.parameters;
#else
    const MaterialParameters params = direct_material;
#endif
    
    // Sample albedo texture or use constant
    float3 albedo_color = params.albedo.rgb;
    float alpha = 1.0;
    if (params.use_albedo_map > 0.5) {
        float4 sampled = SAMPLE_TEXTURE(albedo_map, texture_indices_0.x);
        albedo_color *= sampled.rgb;
        alpha = sampled.a;
        // Alpha clip
        if (params.alpha_clip > 0.0 && alpha < params.alpha_clip) {
            discard;
        }
    }
    
    // Get material properties - start with material parameters
    float roughness_val = params.roughness;
    float metallic_val = params.metallic;
    float ao = 1.0;
    float emission_val = params.emission;
    
    // ARM map takes priority if available (AO=R, Roughness=G, Metallic=B)
    if (params.use_arm_map > 0.5) {
        float3 arm = SAMPLE_TEXTURE(arm_map, texture_indices_0.z).rgb;
        ao = arm.r;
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
        emission_val *= SAMPLE_TEXTURE(emission_map, texture_indices_1.z).r;
    }
    
    // Calculate normal
    float3 N = normalize(input.world_normal) * (input.front_face ? 1.0 : -1.0);
    if (params.use_normal_map > 0.5) {
        // BC5 stores only XY; reconstruct the positive tangent-space Z.
        float2 xy = SAMPLE_TEXTURE(normal_map, texture_indices_0.y).xy * 2.0 - 1.0;
        float3 tangent_normal = float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
        float3 T = input.world_tangent.xyz - N * dot(N, input.world_tangent.xyz);
        if (dot(T, T) < 1e-8) {
            float3 up = abs(N.y) < 0.999 ? float3(0, 1, 0) : float3(1, 0, 0);
            T = cross(up, N);
        }
        T = normalize(T);
        float3 B = cross(N, T) * input.world_tangent.w;
        N = normalize(tangent_normal.x * T + tangent_normal.y * B + tangent_normal.z * N);
    }
    
    // Pack normal to [0,1] range for storage
    float3 packed_normal = N * 0.5 + 0.5;
    
    // Output to G-Buffer targets
    // RT0: Albedo (RGB) + AO (A)
    output.albedo_ao = float4(albedo_color, ao);
    // RT1: Normal (RGB) + Roughness (A)
    output.normal_roughness = float4(packed_normal, roughness_val);
    // RT2: Metallic (R) + Emission (G) + Specular (B) + _padding (A)
    output.material_emission = float4(metallic_val, emission_val, params.specular, 0.0);
    return output;
}
