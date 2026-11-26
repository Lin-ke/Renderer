#include "cluster_view.hlsli"
#include "hi_z_batch.hlsli"

ByteAddressBuffer visibility : register(t0);

uint read_depth_bits(uint2 pixel) {
    return visibility.Load((pixel.y * extent.x + pixel.x) * 8 + 4);
}

float reduce_visibility_depth(uint2 pixel) {
    const uint2 first = pixel * 2;
    if (any(first >= extent)) return 1.0;
    const uint2 last = min(first + 1, extent - 1);
    const uint farthest = max(max(read_depth_bits(first), read_depth_bits(uint2(last.x, first.y))),
        max(read_depth_bits(uint2(first.x, last.y)), read_depth_bits(last)));
    // Positive float depths sort as uints. The empty pixel sentinel also maps to far depth.
    return asfloat(min(farthest, asuint(1.0)));
}

[numthreads(8, 8, 1)]
void ReduceVisibilityHiZCS(uint3 thread : SV_DispatchThreadID) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    if (all(thread.xy < output_size)) target_depth[thread.xy] = reduce_visibility_depth(thread.xy);
}

[numthreads(8, 8, 1)]
void ReduceVisibilityHiZ4CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_visibility_depth(min(thread.xy, output_size - 1));
    write_hi_z_batch(thread.xy, local.xy, index, output_size, depth);
}
