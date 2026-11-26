#include "g_buffer_material_data.hlsli"

struct ClusterMaterialVertex {
    float3 normal;
    float2 uv;
    float4 tangent;
};

struct ClusterMaterialInstance {
    float4x4 inverse_model;
    uint material_index;
    uint3 padding;
};

SamplerState material_sampler : register(s0);
StructuredBuffer<ClusterMaterialVertex> material_vertices : register(t25);
StructuredBuffer<ClusterMaterialInstance> material_instances : register(t26);
StructuredBuffer<GpuMaterial> cluster_materials : register(t27);
