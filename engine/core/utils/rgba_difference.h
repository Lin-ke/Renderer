#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace utils {

struct RgbaDifference {
    uint64_t different_pixels = 0;
    uint8_t max_channel_delta = 0;
};

// Inputs are equally sized, tightly packed RGBA8 images.
template<class MarkPixel>
RgbaDifference compare_rgba8(std::span<const uint8_t> actual, std::span<const uint8_t> expected,
    uint8_t tolerance, MarkPixel mark_pixel) {
    RgbaDifference result;
    for (size_t index = 0; index < actual.size(); index += 4) {
        uint8_t delta = 0;
        for (size_t channel = 0; channel < 4; ++channel) {
            const int difference = int(actual[index + channel]) - int(expected[index + channel]);
            delta = std::max(delta, uint8_t(std::abs(difference)));
        }
        result.max_channel_delta = std::max(result.max_channel_delta, delta);
        if (delta > tolerance) {
            ++result.different_pixels;
            mark_pixel(index);
        }
    }
    return result;
}

} // namespace utils
