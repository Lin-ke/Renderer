#pragma once

#include "engine/function/render/graph/rdg_builder.h"
#include <array>

struct RenderPacket;

namespace sun_temple {

class RasterProbe {
public:
    bool init();
    bool record(RDGBuilder& graph, const RenderPacket& packet);
    bool prepare_atomic_inputs();

private:
    struct Kernel {
        RHIRootSignatureRef root;
        RHIComputePipelineRef pipeline;
    };

    Kernel full_, count_, seed_depth_count_, checksum_, clear_histogram_, clear_visibility_, atomics_;
    RHIBufferRef readback_;
    std::array<RHIBufferRef, 5> atomic_inputs_;
    uint32_t candidate_count_ = 0;
    uint32_t pixel_count_ = 0;
    uint32_t atomic_count_ = 0;
};

}
