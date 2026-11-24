struct SceneInstance {
    float4x4 model;
    float4 bounds_min;
    float4 bounds_max;
    float4 color;
    uint index_count;
    uint first_index;
    uint vertex_offset;
    uint draw_group;
    uint first_draw;
    uint normal_offset;
    uint texcoord_offset;
    uint tangent_offset;
    float4x4 inv_model;
    uint material_index;
    uint3 instance_padding;
};

cbuffer View : register(b0) {
    float4x4 view_projection;
    uint instance_count;
    uint group_count;
    uint2 viewport_size;
    float4x4 view;
    float4x4 proj;
};

StructuredBuffer<SceneInstance> instances : register(t0);
StructuredBuffer<float3> positions : register(t1);
