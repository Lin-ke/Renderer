cbuffer View : register(b0) {
    float4x4 view_projection;
    float4x4 previous_view_projection;
    uint2 extent;
    uint candidate_count;
    uint software_edge_limit;
    uint use_history;
    float lod_pixel_error;
    uint use_vrs_history;
    uint shadow_instance_count;
    uint4 shadow_opaque_bin_starts;
    uint4 shadow_masked_bin_starts;
    uint camera_candidate_count;
};
