#include "pixel_comparison.h"
#include "test_utils.h"
#include "engine/function/render/render_resource/image_decode.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <ostream>
#include <vector>

namespace test_utils {
namespace {

bool valid_image(RgbaImageView image) {
    return image.width && image.height && image.pixels.size() % 4 == 0 &&
        image.pixels.size() / 4 == uint64_t(image.width) * image.height;
}

void write_color(std::ostream& stream, const std::array<uint8_t, 4>& color) {
    stream << '(' << int(color[0]) << ", " << int(color[1]) << ", " << int(color[2]) << ", " << int(color[3]) << ')';
}

} // namespace

PixelComparison compare_pixels(RgbaImageView actual, RgbaImageView expected, uint8_t tolerance,
    const std::filesystem::path& diff_path) {
    if (!valid_image(actual)) return {.diagnostic = "Invalid actual RGBA8 image"};
    if (!valid_image(expected)) return {.diagnostic = "Invalid expected RGBA8 image"};
    if (actual.width != expected.width || actual.height != expected.height) {
        return {.diagnostic = "Image extent differs (actual " + std::to_string(actual.width) + 'x' +
            std::to_string(actual.height) + ", expected " + std::to_string(expected.width) + 'x' +
            std::to_string(expected.height) + ')'};
    }

    PixelComparison comparison;
    std::vector<uint8_t> diff;
    for (size_t index = 0; index < actual.pixels.size(); index += 4) {
        uint8_t pixel_delta = 0;
        for (size_t channel = 0; channel < 4; ++channel) {
            const int delta = int(actual.pixels[index + channel]) - int(expected.pixels[index + channel]);
            pixel_delta = std::max(pixel_delta, uint8_t(std::abs(delta)));
        }
        comparison.max_channel_delta = std::max(comparison.max_channel_delta, pixel_delta);
        if (pixel_delta <= tolerance) continue;

        ++comparison.different_pixels;
        if (!comparison.first_mismatch) {
            auto& first = comparison.first_mismatch.emplace();
            first.x = uint32_t((index / 4) % actual.width);
            first.y = uint32_t((index / 4) / actual.width);
            std::copy_n(actual.pixels.data() + index, 4, first.actual.data());
            std::copy_n(expected.pixels.data() + index, 4, first.expected.data());
            if (!diff_path.empty()) diff.resize(actual.pixels.size());
        }
        if (!diff.empty()) {
            diff[index] = 255;
            diff[index + 3] = 255;
        }
    }

    if (!diff.empty()) {
        comparison.diagnostic = save_screenshot_png(diff_path.string(), actual.width, actual.height, diff)
            ? "Pixel diff saved to " + diff_path.string()
            : "Could not write pixel diff " + diff_path.string();
    }
    return comparison;
}

PixelComparison compare_pixels_to_png(RgbaImageView actual, const std::filesystem::path& baseline,
    uint8_t tolerance, const std::filesystem::path& diff_path) {
    std::ifstream input(baseline, std::ios::binary);
    if (!input) return {.diagnostic = "Could not open baseline " + baseline.string()};
    const std::vector<uint8_t> encoded{std::istreambuf_iterator<char>(input), {}};
    const auto image = decode_image_rgba(encoded);
    if (!image) return {.diagnostic = "Could not decode baseline " + baseline.string()};
    return compare_pixels(actual, {image->pixels, image->width, image->height}, tolerance, diff_path);
}

std::ostream& operator<<(std::ostream& stream, const PixelComparison& comparison) {
    if (!comparison.diagnostic.empty()) stream << comparison.diagnostic << '\n';
    stream << comparison.different_pixels << " differing pixels, maximum RGBA delta " << int(comparison.max_channel_delta);
    if (comparison.first_mismatch) {
        const auto& first = *comparison.first_mismatch;
        stream << ", first mismatch at (" << first.x << ", " << first.y << ") actual ";
        write_color(stream, first.actual);
        stream << ", expected ";
        write_color(stream, first.expected);
    }
    return stream;
}

} // namespace test_utils
