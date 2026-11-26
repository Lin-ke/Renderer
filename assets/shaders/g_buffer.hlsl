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

#ifdef GPU_DRIVEN_GBUFFER
float4 sample_texture(uint index, float2 uv) {
    Texture2D<float4> texture_view = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
    return texture_view.Sample(default_sampler, uv);
}
#define SAMPLE_TEXTURE(name, index) sample_texture(material.index, uv)
#else
Texture2D albedo_map : register(t0);
Texture2D normal_map : register(t1);
Texture2D arm_map : register(t2);
Texture2D roughness_map : register(t3);
Texture2D metallic_map : register(t4);
Texture2D ao_map : register(t5);
Texture2D emission_map : register(t6);
#define SAMPLE_TEXTURE(name, index) name.Sample(default_sampler, uv)
#endif

#include "g_buffer_material.hlsli"

#ifdef GPU_DRIVEN_GBUFFER
StructuredBuffer<GpuMaterial> materials : register(t5);
#else
cbuffer Material : register(b2) { MaterialParameters direct_material; };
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

PSOutput PSMain(PSInput input) {
#ifdef GPU_DRIVEN_GBUFFER
    const GpuMaterial material = materials[input.material_index];
    return evaluate_material(material.parameters, input.world_normal, input.world_tangent, input.texcoord,
        input.front_face, material);
#else
    return evaluate_material(direct_material, input.world_normal, input.world_tangent, input.texcoord, input.front_face);
#endif
}
