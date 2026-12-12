#include "profile_pix.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>

namespace {
constexpr std::string_view marker_prefix = "RDG ";

std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

std::vector<std::string> parse_csv_row(std::string_view line) {
    std::vector<std::string> fields;
    for (;;) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (!line.empty() && line.front() == '"') {
            line.remove_prefix(1);
            std::string field;
            for (;;) {
                const auto end = line.find('"');
                if (end == std::string_view::npos) return {};
                field.append(line.substr(0, end));
                line.remove_prefix(end + 1);
                if (line.empty() || line.front() != '"') break;
                field.push_back('"');
                line.remove_prefix(1);
            }
            fields.push_back(std::move(field));
            const auto next = line.find_first_not_of(" \t\r");
            if (next == std::string_view::npos) return fields;
            if (line[next] != ',') return {};
            line.remove_prefix(next + 1);
        } else {
            const auto end = line.find(',');
            fields.emplace_back(trim(line.substr(0, end)));
            if (end == std::string_view::npos) return fields;
            line.remove_prefix(end + 1);
        }
    }
}

std::optional<double> parse_value(std::string_view field) {
    field = trim(field);
    if (field.ends_with('%')) field = trim(field.substr(0, field.size() - 1));
    if (field.empty()) return std::nullopt;
    double value;
    const auto end = field.data() + field.size();
    const auto parsed = std::from_chars(field.data(), end, value);
    if (parsed.ec != std::errc() || parsed.ptr != end || !std::isfinite(value)) return std::nullopt;
    return value;
}
}

std::string make_profile_pix_marker(uint32_t pass_id, std::string_view name) {
    auto label = std::string(marker_prefix) + std::to_string(pass_id) + ": ";
    label.append(name);
    return label;
}

const char* profile_pix_status_name(ProfilePixStatus status) {
    switch (status) {
    case ProfilePixStatus::Disabled: return "disabled";
    case ProfilePixStatus::NoFrames: return "no_frames";
    case ProfilePixStatus::ToolNotFound: return "tool_not_found";
    case ProfilePixStatus::CaptureFailed: return "capture_failed";
    case ProfilePixStatus::AnalysisFailed: return "analysis_failed";
    case ProfilePixStatus::CountersUnavailable: return "counters_unavailable";
    case ProfilePixStatus::Available: return "available";
    }
    return "unknown";
}

ProfilePixCapture read_profile_pix_counters(const std::filesystem::path& path, uint64_t frame_id) {
    ProfilePixCapture capture{.status = ProfilePixStatus::AnalysisFailed, .frame_id = frame_id};
    std::ifstream file(path, std::ios::binary);
    std::string line;
    if (!std::getline(file, line)) return capture;
    std::string_view header = line;
    if (header.starts_with("\xef\xbb\xbf")) header.remove_prefix(3);
    const auto fields = parse_csv_row(header);
    const auto name_column = std::ranges::find(fields, std::string_view("Name"));
    if (name_column == fields.end()) return capture;
    std::vector<size_t> indices;
    for (const auto name : profile_pix_counters) {
        const auto column = std::ranges::find(fields, name);
        if (column == fields.end()) continue;
        capture.columns.emplace_back(name);
        indices.push_back(size_t(column - fields.begin()));
    }
    capture.status = ProfilePixStatus::CountersUnavailable;
    if (indices.empty()) return capture;
    const auto name_index = size_t(name_column - fields.begin());
    while (std::getline(file, line)) {
        const auto row = parse_csv_row(line);
        if (row.size() != fields.size()) continue;
        std::string_view label = row[name_index];
        if (!label.starts_with(marker_prefix)) continue;
        label.remove_prefix(marker_prefix.size());
        const auto split = label.find(": ");
        if (split == std::string_view::npos) continue;
        ProfilePixPass pass;
        const auto id_end = label.data() + split;
        const auto parsed = std::from_chars(label.data(), id_end, pass.pass_id);
        if (parsed.ec != std::errc() || parsed.ptr != id_end) continue;
        pass.name = label.substr(split + 2);
        for (const auto index : indices) pass.values.push_back(parse_value(row[index]));
        if (std::ranges::any_of(pass.values, [](const auto& value) { return value.has_value(); }))
            capture.passes.push_back(std::move(pass));
    }
    if (file.bad()) return {.status = ProfilePixStatus::AnalysisFailed, .frame_id = frame_id};
    if (!capture.passes.empty()) capture.status = ProfilePixStatus::Available;
    return capture;
}
