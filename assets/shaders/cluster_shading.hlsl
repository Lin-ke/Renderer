#include "cluster_geometry.hlsli"
#include "cluster_material.hlsli"

float4 sample_cluster_material(uint index, float2 uv, float2 uv_dx, float2 uv_dy) {
    Texture2D<float4> texture_view = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
    return texture_view.SampleGrad(material_sampler, uv, uv_dx, uv_dy);
}

float4 sample_cluster_material_trilinear(uint index, float2 uv, float2 uv_dx, float2 uv_dy) {
    Texture2D<float4> texture_view = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
    const float2 g = dot(uv_dx, uv_dx) >= dot(uv_dy, uv_dy) ? uv_dx : uv_dy;
    return texture_view.SampleGrad(material_sampler, uv, g, float2(-g.y, g.x));
}

#define CLUSTER_MATERIAL_RESOLVE
#define SAMPLE_TEXTURE_albedo_map(idx) sample_cluster_material(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_normal_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_arm_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_ao_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_roughness_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_metallic_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE_emission_map(idx) sample_cluster_material_trilinear(material.idx, uv, uv_dx, uv_dy)
#define SAMPLE_TEXTURE(name, index) SAMPLE_TEXTURE_##name(index)
#include "g_buffer_material.hlsli"

bool shade_cluster_pixel(uint primitive, float2 pixel_position, bool packed_vertices, out PSOutput surface) {
    surface = (PSOutput)0;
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
    const float2 ndc = pixel_position * pixel_to_ndc + float2(-1.0, 1.0);
    const float2 q0 = clip0.xy - ndc * clip0.w;
    const float2 q1 = clip1.xy - ndc * clip1.w;
    const float2 q2 = clip2.xy - ndc * clip2.w;
    const float3 x = float3(q0.x, q1.x, q2.x);
    const float3 y = float3(q0.y, q1.y, q2.y);
    const float3 w = float3(clip0.w, clip1.w, clip2.w);
    const float3 edges = cross(x, y);
    const float3 ones = float3(1, 1, 1);
    const float sum = dot(edges, ones);
    if (sum == 0.0) return false;
    const float reciprocal = rcp(sum);
    const float3 bary = edges * reciprocal;
    const float3 edges_dx = cross(y, w) * pixel_to_ndc.x;
    const float3 edges_dy = cross(w, x) * pixel_to_ndc.y;
    const float3 bary_dx = (edges_dx - bary * dot(edges_dx, ones)) * reciprocal;
    const float3 bary_dy = (edges_dy - bary * dot(edges_dy, ones)) * reciprocal;

    const ClusterMaterialVertex v0 = load_material_vertex(ids.x, packed_vertices);
    const ClusterMaterialVertex v1 = load_material_vertex(ids.y, packed_vertices);
    const ClusterMaterialVertex v2 = load_material_vertex(ids.z, packed_vertices);
    const float2 uv = v0.uv * bary.x + v1.uv * bary.y + v2.uv * bary.z;
    const float2 uv_dx = v0.uv * bary_dx.x + v1.uv * bary_dx.y + v2.uv * bary_dx.z;
    const float2 uv_dy = v0.uv * bary_dy.x + v1.uv * bary_dy.y + v2.uv * bary_dy.z;
    const ClusterMaterialInstance item = material_instances[candidate.x];
    const GpuMaterial material = cluster_materials[instance_material_index(item)];
    float3 normal = v0.normal * bary.x + v1.normal * bary.y + v2.normal * bary.z;
    if (dot(normal, normal) == 0.0) normal = cross(p1 - p0, p2 - p0);
    const float3 world_normal = transform_world_normal(item, normal);
    float4 world_tangent = 0;
    if (material.parameters.use_normal_map > 0.5) {
        const float4 tangent = v0.tangent * bary.x + v1.tangent * bary.y + v2.tangent * bary.z;
        world_tangent = float4(mul((float3x3)model, tangent.xyz), tangent.w * instance_tangent_sign(item));
    }
    surface = evaluate_material(material.parameters, world_normal, world_tangent, uv, sum > 0.0,
        material, uv_dx, uv_dy);
    return true;
}

struct MaterialResolveOutput {
    float4 albedo_ao : SV_Target0;
    float4 normal_roughness : SV_Target1;
    float4 material_emission : SV_Target2;
    float depth : SV_Depth;
};

MaterialResolveOutput resolve_material(float4 position, bool packed_vertices) {
    const uint2 visibility = visible_pixels.Load2(visibility_address(uint2(position.xy)));
    if (visibility.x == NO_HIT) discard;
    PSOutput surface;
    if (!shade_cluster_pixel(visibility.x, position.xy, packed_vertices, surface)) discard;
    MaterialResolveOutput output = {surface.albedo_ao, surface.normal_roughness, surface.material_emission, asfloat(visibility.y)};
    return output;
}

MaterialResolveOutput ResolveMaterialPS(float4 position : SV_Position) {
    return resolve_material(position, false);
}

MaterialResolveOutput ResolvePackedMaterialPS(float4 position : SV_Position) {
    return resolve_material(position, true);
}
