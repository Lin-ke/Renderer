#include "g_buffer_material_data.hlsli"

struct ClusterMaterialVertex {
    float3 normal;
    float2 uv;
    float4 tangent;
};

struct PackedClusterMaterialVertex {
    uint normal;
    uint tangent;
    float2 uv;
};

struct ClusterMaterialInstance {
    float4 inverse_model_x;
    float4 inverse_model_y;
    float4 inverse_model_z;
    uint material_index;
    float tangent_sign;
    uint2 padding;
};

uint instance_material_index(ClusterMaterialInstance item) {
    return item.material_index;
}

float instance_tangent_sign(ClusterMaterialInstance item) {
    return item.tangent_sign;
}

float3 transform_world_normal(ClusterMaterialInstance item, float3 normal) {
    return float3(
        dot(normal, item.inverse_model_x.xyz),
        dot(normal, item.inverse_model_y.xyz),
        dot(normal, item.inverse_model_z.xyz));
}

SamplerState material_sampler : register(s0);
StructuredBuffer<ClusterMaterialVertex> material_vertices : register(t25);
StructuredBuffer<ClusterMaterialInstance> material_instances : register(t26);
StructuredBuffer<GpuMaterial> cluster_materials : register(t27);
StructuredBuffer<PackedClusterMaterialVertex> packed_material_vertices : register(t32);

float3 unpack_snorm10(uint value) {
    const int3 components = asint(uint3(value << 22, value << 12, value << 2)) >> 22;
    return float3(components) * (1.0 / 511.0);
}

ClusterMaterialVertex load_material_vertex(uint vertex, bool packed) {
    if (!packed) return material_vertices[vertex];
    const PackedClusterMaterialVertex source = packed_material_vertices[vertex];
    ClusterMaterialVertex result;
    result.normal = unpack_snorm10(source.normal);
    result.uv = source.uv;
    result.tangent = float4(unpack_snorm10(source.tangent), float(asint(source.tangent) >> 30));
    return result;
}
