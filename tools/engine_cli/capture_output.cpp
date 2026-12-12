#include "capture_output.h"
#include "engine/core/reflect/remote_inspector_protocol.h"
#include "engine/core/utils/rgba_difference.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>
#include <cereal/archives/json.hpp>
#include <cereal/external/rapidjson/document.h>
#include <cereal/external/rapidjson/prettywriter.h>
#include <cereal/external/rapidjson/stringbuffer.h>
#include <fstream>
#include <iostream>
#include <vector>

namespace json = CEREAL_RAPIDJSON_NAMESPACE;

namespace {

bool png(const std::filesystem::path& path, int width, int height, const void* pixels) {
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;
    const auto write = [](void* context, void* data, int size) {
        static_cast<std::ofstream*>(context)->write(static_cast<const char*>(data), size);
    };
    const bool saved = stbi_write_png_to_func(write, &file, width, height, 4, pixels, width * 4) != 0;
    file.close();
    return saved && file.good();
}

bool fail(const char* message) {
    std::cerr << message << '\n';
    return false;
}

bool dimension(const json::Document& metadata, const char* name, unsigned& value) {
    const auto member = metadata.FindMember(name);
    if (member == metadata.MemberEnd() || !member->value.IsUint()) return false;
    value = member->value.GetUint();
    return value > 0 && value <= remote_inspector::image_limit / 4;
}

} // namespace

bool save_capture_reply(std::string_view response, const std::filesystem::path& output, bool compare, uint8_t tolerance) {
    response.remove_prefix(remote_inspector::image_prefix.size());
    const auto separator = response.find('\n');
    if (separator == std::string_view::npos) return fail("Missing capture metadata");

    json::Document metadata;
    metadata.Parse(response.data(), separator);
    unsigned width, height;
    if (metadata.HasParseError() || !metadata.IsObject() || !dimension(metadata, "width", width) ||
        !dimension(metadata, "height", height)) return fail("Invalid capture dimensions");
    response.remove_prefix(separator + 1);
    const uint64_t image_bytes = uint64_t(width) * height * 4;
    if (response.size() != image_bytes * (compare ? 2 : 1)) return fail("Invalid capture byte count");

    std::error_code error;
    const auto directory = compare ? output : output.parent_path();
    if (!directory.empty()) std::filesystem::create_directories(directory, error);
    if (error) return fail("Could not create the output directory");
    if (!compare) {
        if (!png(output, width, height, response.data())) return fail("Could not write the screenshot");
        std::cout << "Saved " << width << 'x' << height << " screenshot\n";
        return true;
    }

    const auto* pixels = reinterpret_cast<const uint8_t*>(response.data());
    const std::span off(pixels, size_t(image_bytes));
    const std::span on(pixels + image_bytes, size_t(image_bytes));
    std::vector<uint8_t> diff(size_t(image_bytes), 0);
    const auto difference = utils::compare_rgba8(on, off, tolerance, [&](size_t index) {
        diff[index] = 255;
        diff[index + 3] = 255;
    });
    if (!png(output / "off.png", width, height, off.data()) || !png(output / "on.png", width, height, on.data()) ||
        !png(output / "diff.png", width, height, diff.data())) return fail("Could not write the comparison images");

    auto& allocator = metadata.GetAllocator();
    metadata.AddMember("tolerance", unsigned(tolerance), allocator);
    metadata.AddMember("different_pixels", difference.different_pixels, allocator);
    metadata.AddMember("different_pixel_percent", 100.0 * difference.different_pixels / (image_bytes / 4), allocator);
    metadata.AddMember("max_channel_delta", unsigned(difference.max_channel_delta), allocator);
    json::StringBuffer buffer;
    json::PrettyWriter<json::StringBuffer> writer(buffer);
    metadata.Accept(writer);
    std::ofstream report(output / "report.json", std::ios::binary);
    report.write(buffer.GetString(), buffer.GetSize());
    report.put('\n');
    report.close();
    if (!report) return fail("Could not write the comparison report");
    std::cout << buffer.GetString() << '\n';
    return true;
}
