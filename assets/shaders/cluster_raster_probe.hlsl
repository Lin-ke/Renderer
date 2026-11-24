#include "cluster_raster.hlsl"

StructuredBuffer<uint> probe_addresses : register(t11);
static const uint ATOMICS_PER_LANE = 8;

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeCountCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_software_group(group, lane, RASTER_COUNT);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeSeedDepthCountCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_software_group(group, lane, RASTER_DEPTH_COUNT);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeChecksumCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    raster_software_group(group, lane, RASTER_CHECKSUM);
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeClearHistogramCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint pixel = (group.x + group.y * MAX_GROUPS_X) * GROUP_SIZE + lane;
    uint count, stride;
    probe_histogram.GetDimensions(count, stride);
    if (pixel < count) probe_histogram[pixel] = 0;
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeClearVisibilityCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint pixel = (group.x + group.y * MAX_GROUPS_X) * GROUP_SIZE + lane;
    uint bytes;
    visibility.GetDimensions(bytes);
    if (pixel < bytes / 8) visibility.Store2(pixel * 8, uint2(NO_HIT, NO_HIT));
}

[numthreads(GROUP_SIZE, 1, 1)]
void RasterProbeAtomicCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint first = (group.x + group.y * MAX_GROUPS_X) * (GROUP_SIZE * ATOMICS_PER_LANE) + lane;
    uint count, stride;
    probe_addresses.GetDimensions(count, stride);
    [unroll] for (uint i = 0; i < ATOMICS_PER_LANE; ++i) {
        const uint index = first + i * GROUP_SIZE;
        if (index < count) {
            const uint address = probe_addresses[index] * 8;
            const uint depth = 0x3f000000u | (index & 0x007fffffu);
            uint64_t previous;
            visibility.InterlockedMin64(address, (uint64_t(depth) << 32) | index, previous);
        }
    }
}
