#pragma once

#include <cstdint>

namespace pvs_plugin {

inline constexpr uint32_t abi_version = 1;
inline constexpr float near_guard = 0.25f;

struct Point {
    float x, y, z, w;
};

struct Bounds {
    Point center;
    Point extent;
};

struct Polygon {
    Point vertices[4]; // vertices[0].w = eye side (0 is two-sided), vertices[1].w = vertex count
    Point plane;       // unit normal and offset
};

struct BakeRequest {
    uint32_t version;
    const uint32_t* spirv;
    uint32_t spirv_words;
    const Bounds* cells;
    uint32_t cell_count;
    const Bounds* targets;
    uint32_t target_count;
    const Polygon* polygons;
    uint32_t polygon_count;
    uint32_t* hidden_words; // cell-major, ceil(target_count / 32) words per cell
};

using Bake = bool (*)(const BakeRequest*, char* message, uint32_t message_size);

} // namespace pvs_plugin
