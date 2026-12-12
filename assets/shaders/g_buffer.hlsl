// G-Buffer Pass Shaders
// Supports both ARM packed texture and individual texture maps
SamplerState default_sampler : register(s0);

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

Texture2D albedo_map : register(t0);
Texture2D normal_map : register(t1);
Texture2D arm_map : register(t2);
Texture2D roughness_map : register(t3);
Texture2D metallic_map : register(t4);
Texture2D ao_map : register(t5);
Texture2D emission_map : register(t6);
#define SAMPLE_TEXTURE(name, index) name.Sample(default_sampler, uv)

#include "g_buffer_material.hlsli"

cbuffer Material : register(b2) { MaterialParameters direct_material; };

// ============================================================================
// Vertex Shader
// ============================================================================
struct VSInput {
    float3 position : POSITION0;
    float3 normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 tangent : TANGENT0;
};

struct VSOutput {
    float4 position : SV_POSITION;
    float3 world_normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 world_tangent : TANGENT0;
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
    return output;
}

VSOutput VSMain(VSInput input) {
    return vertex_attributes(input.position, input.normal, input.texcoord, input.tangent, model, inv_model);
}

// ============================================================================
// Pixel Shader
// ============================================================================
struct PSInput {
    float4 position : SV_POSITION;
    float3 world_normal : NORMAL0;
    float2 texcoord : TEXCOORD0;
    float4 world_tangent : TANGENT0;
    bool front_face : SV_IsFrontFace;
};

PSOutput PSMain(PSInput input) {
    return evaluate_material(direct_material, input.world_normal, input.world_tangent, input.texcoord, input.front_face);
}
