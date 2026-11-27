#include "cluster_view.hlsli"
#include "hi_z_batch.hlsli"

ByteAddressBuffer visibility : register(t0);
StructuredBuffer<uint> post_raster_counts : register(t1);
Texture2D<float> main_hi_z : register(t2);

uint read_depth_bits(uint2 pixel) {
    return visibility.Load((pixel.y * extent.x + pixel.x) * 8 + 4);
}

uint2 read_depth_bits_pair(uint row, uint col) {
    const uint4 pair = visibility.Load4((row * extent.x + col) * 8);
    return uint2(pair.y, pair.w);
}

float reduce_visibility_depth(uint2 pixel) {
    const uint2 first = pixel * 2;
    if (any(first >= extent)) return 1.0;
    const uint last_y = min(first.y + 1, extent.y - 1);
    uint farthest;
    if (first.x + 1 < extent.x) {
        const uint2 row0 = read_depth_bits_pair(first.y, first.x);
        const uint2 row1 = last_y != first.y ? read_depth_bits_pair(last_y, first.x) : row0;
        farthest = max(max(row0.x, row0.y), max(row1.x, row1.y));
    } else {
        const uint d0 = read_depth_bits(first);
        const uint d1 = last_y != first.y ? read_depth_bits(uint2(first.x, last_y)) : d0;
        farthest = max(d0, d1);
    }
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
void ReduceVisibilityHiZ2CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_visibility_depth(min(thread.xy, output_size - 1));
    write_hi_z_batch2(thread.xy, local.xy, index, output_size, depth);
}

[numthreads(8, 8, 1)]
void ReduceVisibilityHiZ3CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_visibility_depth(min(thread.xy, output_size - 1));
    write_hi_z_batch3(thread.xy, local.xy, index, output_size, depth);
}

[numthreads(8, 8, 1)]
void ReduceVisibilityHiZ4CS(uint3 group : SV_GroupID, uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    if (all(output_size >= 8) && (group.x * 16 >= extent.x || group.y * 16 >= extent.y)) {
        if (all(thread.xy < output_size)) {
            target_depth[thread.xy] = 1.0;
            if (all((local.xy & 1) == 0)) target_mip1[thread.xy >> 1] = 1.0;
            if (all((local.xy & 3) == 0)) target_mip2[thread.xy >> 2] = 1.0;
            if (index == 0) target_mip3[thread.xy >> 3] = 1.0;
        }
        return;
    }
    const float depth = reduce_visibility_depth(min(thread.xy, output_size - 1));
    write_hi_z_batch(thread.xy, local.xy, index, output_size, depth);
}

[numthreads(8, 8, 1)]
void ReduceHistoryHiZ4CS(uint3 group : SV_GroupID, uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 output_size;
    target_depth.GetDimensions(output_size.x, output_size.y);
    if (all(output_size >= 8) && (group.x * 16 >= extent.x || group.y * 16 >= extent.y)) {
        if (all(thread.xy < output_size)) {
            target_depth[thread.xy] = 1.0;
            if (all((local.xy & 1) == 0)) target_mip1[thread.xy >> 1] = 1.0;
            if (all((local.xy & 3) == 0)) target_mip2[thread.xy >> 2] = 1.0;
            if (index == 0) target_mip3[thread.xy >> 3] = 1.0;
        }
        return;
    }
    if ((post_raster_counts[0] | post_raster_counts[1] | post_raster_counts[2]) == 0) {
        if (all(thread.xy < output_size)) {
            target_depth[thread.xy] = main_hi_z.Load(int3(thread.xy, 0));
            if (all((local.xy & 1) == 0)) target_mip1[thread.xy >> 1] = main_hi_z.Load(int3(thread.xy >> 1, 1));
            if (all((local.xy & 3) == 0)) target_mip2[thread.xy >> 2] = main_hi_z.Load(int3(thread.xy >> 2, 2));
            if (index == 0) target_mip3[thread.xy >> 3] = main_hi_z.Load(int3(thread.xy >> 3, 3));
        }
        return;
    }
    const float depth = reduce_visibility_depth(min(thread.xy, output_size - 1));
    write_hi_z_batch(thread.xy, local.xy, index, output_size, depth);
}
