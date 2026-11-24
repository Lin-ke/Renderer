Texture2D<float> source_depth : register(t0);
RWTexture2D<float> target_depth : register(u0);

[numthreads(8, 8, 1)]
void ReduceHiZCS(uint3 thread : SV_DispatchThreadID) {
    uint2 input_size;
    uint2 output_size;
    source_depth.GetDimensions(input_size.x, input_size.y);
    target_depth.GetDimensions(output_size.x, output_size.y);
    if (any(thread.xy >= output_size)) return;

    // The pyramid is padded to a power of two. Out-of-viewport pixels are far depth.
    const uint2 first = thread.xy * 2;
    if (any(first >= input_size)) {
        target_depth[thread.xy] = 1.0;
        return;
    }
    float farthest = 0.0;
    [unroll] for (uint y = 0; y < 2; ++y) {
        [unroll] for (uint x = 0; x < 2; ++x) {
            const uint2 pixel = first + uint2(x, y);
            // Clamp the partial edge tile and axes already at size one.
            const uint2 sample_pixel = min(pixel, input_size - 1);
            farthest = max(farthest, source_depth.Load(int3(sample_pixel, 0)));
        }
    }
    target_depth[thread.xy] = farthest;
}
