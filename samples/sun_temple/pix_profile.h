#pragma once

#include "engine/core/utils/profile_pix.h"

namespace sun_temple {
std::filesystem::path pix_command_line_path(int index);
bool load_pix_gpu_capturer(const std::filesystem::path& tool);
bool begin_pix_gpu_capture(const std::filesystem::path& capture);
bool end_pix_gpu_capture();
ProfilePixCapture collect_pix_counters(const std::filesystem::path& tool_override, uint64_t frame_id);
}
