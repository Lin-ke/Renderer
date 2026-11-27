cbuffer View : register(b0) {
    float4x4 view_projection;
    float4x4 previous_view_projection;
    uint2 extent;
    uint candidate_count;
    uint software_edge_limit;
    uint use_history;
    float lod_pixel_error;
    uint raster_flags;
    uint use_vrs_history;
};
