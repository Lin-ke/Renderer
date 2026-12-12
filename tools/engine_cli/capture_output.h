#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

bool save_capture_reply(std::string_view response, const std::filesystem::path& output, bool compare, uint8_t tolerance);
