RWTexture2D<float> target_depth : register(u0);
RWTexture2D<float> target_mip1 : register(u1);
RWTexture2D<float> target_mip2 : register(u2);
RWTexture2D<float> target_mip3 : register(u3);

groupshared float tile_depths[64];

float reduce_tile(uint index, uint stride) {
    return max(max(tile_depths[index], tile_depths[index + stride]),
        max(tile_depths[index + stride * 8], tile_depths[index + stride * 9]));
}

void write_hi_z_batch2(uint2 pixel, uint2 local, uint index, uint2 output_size, float depth) {
    const bool valid = all(pixel < output_size);
    if (valid) target_depth[pixel] = depth;
    tile_depths[index] = depth;
    GroupMemoryBarrierWithGroupSync();

    if (all((local & 1) == 0) && valid) {
        target_mip1[pixel >> 1] = reduce_tile(index, 1);
    }
}

void write_hi_z_batch3(uint2 pixel, uint2 local, uint index, uint2 output_size, float depth) {
    const bool valid = all(pixel < output_size);
    if (valid) target_depth[pixel] = depth;
    tile_depths[index] = depth;
    GroupMemoryBarrierWithGroupSync();

    if (all((local & 1) == 0)) {
        const float farthest = reduce_tile(index, 1);
        tile_depths[index] = farthest;
        if (valid) target_mip1[pixel >> 1] = farthest;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all((local & 3) == 0) && valid) {
        target_mip2[pixel >> 2] = reduce_tile(index, 2);
    }
}

void write_hi_z_batch(uint2 pixel, uint2 local, uint index, uint2 output_size, float depth) {
    const bool valid = all(pixel < output_size);
    if (valid) target_depth[pixel] = depth;
    tile_depths[index] = depth;
    GroupMemoryBarrierWithGroupSync();

    // Each writer reduces its own square, leaving the result at the square's origin.
    if (all((local & 1) == 0)) {
        const float farthest = reduce_tile(index, 1);
        tile_depths[index] = farthest;
        if (valid) target_mip1[pixel >> 1] = farthest;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all((local & 3) == 0)) {
        const float farthest = reduce_tile(index, 2);
        tile_depths[index] = farthest;
        if (valid) target_mip2[pixel >> 2] = farthest;
    }
    GroupMemoryBarrierWithGroupSync();

    if (index == 0 && valid) target_mip3[pixel >> 3] = reduce_tile(index, 4);
}
