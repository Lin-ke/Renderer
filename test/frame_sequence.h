#pragma once

#include "engine/core/math/math.h"
#include "test/test_utils.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class CameraComponent;
class Scene;

namespace test_utils {

struct CameraPose {
    Vec3 position = Vec3::Zero();
    Vec3 rotation = Vec3::Zero(); // Euler (pitch, yaw, roll) in degrees
    float fov = 60.0f;

    static CameraPose look_at(Vec3 eye, Vec3 target, float fov = 60.0f);
    static std::optional<CameraPose> parse_look_at(std::string_view text);
    static CameraPose from_camera(const CameraComponent& camera);
    static CameraPose lerp(const CameraPose& a, const CameraPose& b, float t);
};

bool apply_camera_pose(CameraComponent& camera, const CameraPose& pose);

struct CameraSample {
    int frame_index = 0;
    std::string phase;
    CameraPose pose;
    bool expect_reset = false;
};

class CameraTrack {
public:
    using PoseGenerator = std::function<CameraPose(int local_frame, int frame_count)>;

    CameraTrack& hold(std::string phase, int frames, const CameraPose& pose, bool expect_reset_first = false);
    CameraTrack& move_linear(std::string phase, int frames, const CameraPose& from, const CameraPose& to);
    CameraTrack& sweep(std::string phase, int frames, const CameraPose& base,
        float yaw_degrees, float lateral_meters, float pitch_degrees = 0.0f);
    CameraTrack& cut_to(std::string phase, int frames, const CameraPose& pose);
    CameraTrack& add_custom(std::string phase, int frames, PoseGenerator generator, bool expect_reset_first = false);

    int total_frames() const { return total_frames_; }
    CameraSample sample(int frame_index) const;
    std::vector<CameraSample> sample_all() const;
    RenderTestApp::FrameUpdateFunc make_frame_callback() const;

private:
    struct Segment {
        std::string phase;
        int start_frame = 0;
        int frame_count = 0;
        bool expect_reset_first = false;
        PoseGenerator generator;
    };

    std::vector<Segment> segments_;
    int total_frames_ = 0;
};

struct FrameDiffStats {
    double mean_abs_error = 0.0; // Mean per-channel RGB absolute diff in [0, 255]
    double rmse = 0.0;           // Root-mean-square per-channel RGB diff in [0, 255]
    int max_channel_diff = 0;    // Max RGB channel diff in [0, 255]
    double diff_pixel_ratio = 0.0; // Fraction of pixels with max RGB diff > 1
};

FrameDiffStats compute_frame_diff(std::span<const uint8_t> a, std::span<const uint8_t> b);

bool save_amplified_diff_png(const std::filesystem::path& filename, uint32_t width, uint32_t height,
    std::span<const uint8_t> a, std::span<const uint8_t> b, int gain = 4);

struct ViewerChannel {
    std::string id;
    std::string label;
    bool is_diff = false;
    std::vector<std::string> relative_paths; // Relative to output_dir, one per frame
};

struct ViewerFrameMetrics {
    double taa_vs_ssaa_mae = -1.0;
    double off_vs_ssaa_mae = -1.0;
    double taa_vs_off_mae = -1.0;
    double taa_temporal_mae = -1.0;
    double off_temporal_mae = -1.0;
    double taa_vs_ssaa_rmse = -1.0;
    double off_vs_ssaa_rmse = -1.0;
};

struct SequenceViewerReport {
    std::string title;
    std::string subtitle;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<CameraSample> samples;
    std::vector<ViewerChannel> channels;
    std::vector<ViewerFrameMetrics> metrics;
};

bool export_sequence_viewer(const std::filesystem::path& output_dir, const SequenceViewerReport& report);

} // namespace test_utils
