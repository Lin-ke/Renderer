#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "engine/core/math/extent.h"

enum RHIFormat : uint32_t;

struct DecodedImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;
    bool hdr = false;
};

// Decode to tightly packed linear RGBA32F for Radiance HDR, or RGBA8 for LDR.
std::optional<DecodedImage> decode_image_rgba(std::span<const uint8_t> bytes);
size_t peek_hdr_rgba_size(std::span<const uint8_t> bytes);

struct BcImage {
    RHIFormat format;
    Extent3D extent;
    uint32_t mip_levels;
    std::vector<uint8_t> blocks; // Tightly packed, largest mip first
};

std::optional<BcImage> decode_dds_bc(std::span<const uint8_t> bytes, RHIFormat requested);
bool valid_bc_layout(RHIFormat format, Extent3D extent, uint32_t mip_levels);
size_t bc_mip_size(RHIFormat format, Extent3D extent, uint32_t mip);
