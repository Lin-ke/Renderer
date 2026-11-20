#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>

namespace test_utils {

struct RgbaImageView {
    std::span<const uint8_t> pixels;
    uint32_t width;
    uint32_t height;
};

struct PixelMismatch {
    uint32_t x;
    uint32_t y;
    std::array<uint8_t, 4> actual;
    std::array<uint8_t, 4> expected;
};

struct PixelComparison {
    uint64_t different_pixels = 0;
    uint8_t max_channel_delta = 0;
    std::optional<PixelMismatch> first_mismatch;
    std::string diagnostic;

    bool matches() const { return diagnostic.empty() && different_pixels == 0; }
};

// Every RGBA channel is compared. A diff PNG is written only when pixels differ.
PixelComparison compare_pixels(RgbaImageView actual, RgbaImageView expected, uint8_t tolerance = 0,
    const std::filesystem::path& diff_path = {});
PixelComparison compare_pixels_to_png(RgbaImageView actual, const std::filesystem::path& baseline,
    uint8_t tolerance = 0, const std::filesystem::path& diff_path = {});
std::ostream& operator<<(std::ostream& stream, const PixelComparison& comparison);

} // namespace test_utils
