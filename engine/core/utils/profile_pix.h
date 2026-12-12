#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

enum class ProfilePixStatus {
    Disabled,
    NoFrames,
    ToolNotFound,
    CaptureFailed,
    AnalysisFailed,
    CountersUnavailable,
    Available,
};

struct ProfilePixPass {
    uint32_t pass_id = 0;
    std::string name;
    std::vector<std::optional<double>> values;
};

struct ProfilePixCapture {
    ProfilePixStatus status = ProfilePixStatus::Disabled;
    uint64_t frame_id = 0;
    std::vector<std::string> columns;
    std::vector<ProfilePixPass> passes;
};

inline constexpr std::string_view profile_pix_counters[] = {
    "% Wave Context Occupancy", "% Texture Pipes Busy", "% Shader ALU Capacity Utilized",
    "% Shaders Stalled", "% Texture Fetch Stall", "% Stalled on System Memory",
    "% Texture L1 Miss", "% Texture L2 Miss", "GPU % Bus Busy",
};

std::string make_profile_pix_marker(uint32_t pass_id, std::string_view name);
const char* profile_pix_status_name(ProfilePixStatus status);
ProfilePixCapture read_profile_pix_counters(const std::filesystem::path& path, uint64_t frame_id);
