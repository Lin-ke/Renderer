#pragma once

#include <cstddef>
#include <string_view>

namespace remote_inspector {

// Image replies contain a JSON metadata line followed by tightly packed RGBA8 images.
inline constexpr std::string_view image_prefix = "RGBA8\n";
inline constexpr size_t image_limit = 128 * 1024 * 1024;
inline constexpr size_t json_limit = 1024 * 1024;
inline constexpr unsigned max_frames = 300;
inline constexpr unsigned default_frames = 60;
inline constexpr unsigned default_warmup = 16;

} // namespace remote_inspector
