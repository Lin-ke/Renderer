#include "cluster_geometry.hlsli"
#include "cluster_material.hlsli"

float4 sample_cluster_material(uint index, float2 uv, float2 uv_dx, float2 uv_dy) {
    Texture2D<float4> texture_view = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
    return texture_view.SampleGrad(material_sampler, uv, uv_dx, uv_dy);
}

#define CLUSTER_MATERIAL_RESOLVE
#define SAMPLE_TEXTURE(name, index) sample_cluster_material(material.index, uv, uv_dx, uv_dy)
#include "g_buffer_material.hlsli"

struct MaterialResolveOutput {
    float4 albedo_ao : SV_Target0;
    float4 normal_roughness : SV_Target1;
    float4 material_emission : SV_Target2;
    float depth : SV_Depth;
};

MaterialResolveOutput ResolveMaterialPS(float4 position : SV_Position) {
    const uint2 packed = visible_pixels.Load2(visibility_address(uint2(position.xy)));
    const uint primitive = packed.x;
    if (primitive == NO_HIT) discard;
    const uint2 candidate = load_candidate(primitive >> 7);
    const Cluster cluster = clusters[candidate.y];
    const uint indices = packed_triangles[cluster.triangle_offset + (primitive & 127u)];
    const uint3 ids = uint3(
        vertex_indices[cluster.vertex_offset + (indices & 255u)],
        vertex_indices[cluster.vertex_offset + ((indices >> 8) & 255u)],
        vertex_indices[cluster.vertex_offset + ((indices >> 16) & 255u)]);
    const float4x4 model = models[candidate.x];
    const float4x4 local_to_clip = mul(view_projection, model);
    const float3 p0 = positions[ids.x], p1 = positions[ids.y], p2 = positions[ids.z];
    const float4 clip0 = mul(local_to_clip, float4(p0, 1));
    const float4 clip1 = mul(local_to_clip, float4(p1, 1));
    const float4 clip2 = mul(local_to_clip, float4(p2, 1));

    // Homogeneous edge functions remain valid when a vertex lies behind the near plane.
    const float2 pixel_to_ndc = float2(2.0, -2.0) / float2(extent);
    const float2 ndc = position.xy * pixel_to_ndc + float2(-1.0, 1.0);
    const float2 q0 = clip0.xy - ndc * clip0.w;
    const float2 q1 = clip1.xy - ndc * clip1.w;
    const float2 q2 = clip2.xy - ndc * clip2.w;
    const float3 x = float3(q0.x, q1.x, q2.x);
    const float3 y = float3(q0.y, q1.y, q2.y);
    const float3 w = float3(clip0.w, clip1.w, clip2.w);
    const float3 edges = cross(x, y);
    const float3 ones = float3(1, 1, 1);
    const float sum = dot(edges, ones);
    if (sum == 0.0) discard;
    const float reciprocal = rcp(sum);
    const float3 bary = edges * reciprocal;
    const float3 edges_dx = cross(y, w) * pixel_to_ndc.x;
    const float3 edges_dy = cross(w, x) * pixel_to_ndc.y;
    const float3 bary_dx = (edges_dx - bary * dot(edges_dx, ones)) * reciprocal;
    const float3 bary_dy = (edges_dy - bary * dot(edges_dy, ones)) * reciprocal;

    const ClusterMaterialVertex v0 = material_vertices[ids.x];
    const ClusterMaterialVertex v1 = material_vertices[ids.y];
    const ClusterMaterialVertex v2 = material_vertices[ids.z];
    const float2 uv = v0.uv * bary.x + v1.uv * bary.y + v2.uv * bary.z;
    const float2 uv_dx = v0.uv * bary_dx.x + v1.uv * bary_dx.y + v2.uv * bary_dx.z;
    const float2 uv_dy = v0.uv * bary_dy.x + v1.uv * bary_dy.y + v2.uv * bary_dy.z;
    const ClusterMaterialInstance item = material_instances[candidate.x];
    const float3x3 normal_transform = transpose((float3x3)item.inverse_model);
    float3 normal = v0.normal * bary.x + v1.normal * bary.y + v2.normal * bary.z;
    if (dot(normal, normal) == 0.0) normal = cross(p1 - p0, p2 - p0);
    const float3 world_normal = mul(normal_transform, normal);
    const float4 tangent = v0.tangent * bary.x + v1.tangent * bary.y + v2.tangent * bary.z;
    const float4 world_tangent = float4(mul((float3x3)model, tangent.xyz), tangent.w * (determinant((float3x3)model) < 0.0 ? -1.0 : 1.0));
    const GpuMaterial material = cluster_materials[item.material_index];
    const PSOutput surface = evaluate_material(material.parameters, world_normal, world_tangent, uv, sum > 0.0,
        material, uv_dx, uv_dy);
    MaterialResolveOutput output = {surface.albedo_ao, surface.normal_roughness, surface.material_emission, asfloat(packed.y)};
    return output;
}
