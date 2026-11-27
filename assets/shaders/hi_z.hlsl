#include "hi_z_batch.hlsli"

Texture2D<float> source_depth : register(t0);

float reduce_depth(uint2 pixel, uint2 input_size) {
    // The pyramid is padded to a power of two. Out-of-viewport pixels are far depth.
    const uint2 first = pixel * 2;
    if (any(first >= input_size)) return 1.0;
    const uint2 last = min(first + 1, input_size - 1);
    return max(max(source_depth.Load(int3(first, 0)), source_depth.Load(int3(last.x, first.y, 0))),
        max(source_depth.Load(int3(first.x, last.y, 0)), source_depth.Load(int3(last, 0))));
}

[numthreads(8, 8, 1)]
void ReduceHiZCS(uint3 thread : SV_DispatchThreadID) {
    uint2 input_size, output_size;
    source_depth.GetDimensions(input_size.x, input_size.y);
    target_depth.GetDimensions(output_size.x, output_size.y);
    if (all(thread.xy < output_size)) target_depth[thread.xy] = reduce_depth(thread.xy, input_size);
}

[numthreads(8, 8, 1)]
void ReduceHiZ2CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 input_size, output_size;
    source_depth.GetDimensions(input_size.x, input_size.y);
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_depth(min(thread.xy, output_size - 1), input_size);
    write_hi_z_batch2(thread.xy, local.xy, index, output_size, depth);
}

[numthreads(8, 8, 1)]
void ReduceHiZ3CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 input_size, output_size;
    source_depth.GetDimensions(input_size.x, input_size.y);
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_depth(min(thread.xy, output_size - 1), input_size);
    write_hi_z_batch3(thread.xy, local.xy, index, output_size, depth);
}

[numthreads(8, 8, 1)]
void ReduceHiZ4CS(uint3 thread : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 input_size, output_size;
    source_depth.GetDimensions(input_size.x, input_size.y);
    target_depth.GetDimensions(output_size.x, output_size.y);
    const float depth = reduce_depth(min(thread.xy, output_size - 1), input_size);
    write_hi_z_batch(thread.xy, local.xy, index, output_size, depth);
}
