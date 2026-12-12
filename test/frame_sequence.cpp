#include "test/frame_sequence.h"

#include "engine/core/math/transform.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/scene.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <numbers>
#include <sstream>

namespace test_utils {
namespace {

constexpr float degrees_per_radian = 180.0f / std::numbers::pi_v<float>;

float wrap_angle_delta(float from_deg, float to_deg) {
    return std::remainder(to_deg - from_deg, 360.0f);
}

bool parse_float_token(std::string_view token, float& out) {
    const auto end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end && std::isfinite(out);
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char ch : text) {
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '<': out += "\\u003c"; break;
        case '>': out += "\\u003e"; break;
        case '&': out += "\\u0026"; break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

std::string format_number(double value, int precision = 3) {
    if (!std::isfinite(value)) return "null";
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << value;
    return oss.str();
}

std::string build_report_json(const SequenceViewerReport& report) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"title\": \"" << json_escape(report.title) << "\",\n";
    out << "  \"subtitle\": \"" << json_escape(report.subtitle) << "\",\n";
    out << "  \"width\": " << report.width << ",\n";
    out << "  \"height\": " << report.height << ",\n";

    out << "  \"channels\": [\n";
    for (size_t c = 0; c < report.channels.size(); ++c) {
        const auto& ch = report.channels[c];
        out << "    {\"id\": \"" << json_escape(ch.id)
            << "\", \"label\": \"" << json_escape(ch.label)
            << "\", \"is_diff\": " << (ch.is_diff ? "true" : "false")
            << ", \"paths\": [";
        for (size_t i = 0; i < ch.relative_paths.size(); ++i) {
            if (i > 0) out << ", ";
            out << "\"" << json_escape(ch.relative_paths[i]) << "\"";
        }
        out << "]}" << (c + 1 < report.channels.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"frames\": [\n";
    for (size_t i = 0; i < report.samples.size(); ++i) {
        const auto& s = report.samples[i];
        const auto m = i < report.metrics.size() ? report.metrics[i] : ViewerFrameMetrics{};
        out << "    {\"index\": " << s.frame_index
            << ", \"phase\": \"" << json_escape(s.phase) << "\""
            << ", \"reset\": " << (s.expect_reset ? "true" : "false")
            << ", \"pos\": [" << format_number(s.pose.position.x) << ", "
            << format_number(s.pose.position.y) << ", " << format_number(s.pose.position.z) << "]"
            << ", \"rot\": [" << format_number(s.pose.rotation.x, 2) << ", "
            << format_number(s.pose.rotation.y, 2) << ", " << format_number(s.pose.rotation.z, 2) << "]"
            << ", \"fov\": " << format_number(s.pose.fov, 2)
            << ", \"taa_vs_ssaa_mae\": " << (m.taa_vs_ssaa_mae >= 0.0 ? format_number(m.taa_vs_ssaa_mae, 3) : "null")
            << ", \"off_vs_ssaa_mae\": " << (m.off_vs_ssaa_mae >= 0.0 ? format_number(m.off_vs_ssaa_mae, 3) : "null")
            << ", \"taa_vs_off_mae\": " << (m.taa_vs_off_mae >= 0.0 ? format_number(m.taa_vs_off_mae, 3) : "null")
            << ", \"taa_temporal_mae\": " << (m.taa_temporal_mae >= 0.0 ? format_number(m.taa_temporal_mae, 3) : "null")
            << ", \"off_temporal_mae\": " << (m.off_temporal_mae >= 0.0 ? format_number(m.off_temporal_mae, 3) : "null")
            << ", \"taa_vs_ssaa_rmse\": " << (m.taa_vs_ssaa_rmse >= 0.0 ? format_number(m.taa_vs_ssaa_rmse, 3) : "null")
            << ", \"off_vs_ssaa_rmse\": " << (m.off_vs_ssaa_rmse >= 0.0 ? format_number(m.off_vs_ssaa_rmse, 3) : "null")
            << "}" << (i + 1 < report.samples.size() ? "," : "") << "\n";
    }
    out << "  ]\n";
    out << "}";
    return out.str();
}

} // namespace

CameraPose CameraPose::look_at(Vec3 eye, Vec3 target, float fov) {
    const Vec3 direction = target - eye;
    const float horizontal = std::hypot(direction.x, direction.z);
    const float pitch = -std::atan2(direction.y, std::max(horizontal, 1e-6f));
    const float yaw = std::atan2(direction.x, direction.z);
    return CameraPose{
        eye,
        {pitch * degrees_per_radian, yaw * degrees_per_radian, 0.0f},
        fov,
    };
}

std::optional<CameraPose> CameraPose::parse_look_at(std::string_view text) {
    std::vector<float> values;
    values.reserve(7);
    size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == ',' || text[pos] == ';')) {
            ++pos;
        }
        if (pos >= text.size()) break;
        size_t end = pos;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t' && text[end] != ',' && text[end] != ';') {
            ++end;
        }
        float v = 0.0f;
        if (!parse_float_token(text.substr(pos, end - pos), v)) return std::nullopt;
        values.push_back(v);
        pos = end;
    }
    if (values.size() != 7) return std::nullopt;
    const Vec3 eye{values[0], values[1], values[2]};
    const Vec3 target{values[3], values[4], values[5]};
    const float fov = values[6];
    const Vec3 dir = target - eye;
    if (std::hypot(dir.x, dir.z) < 1e-4f || fov <= 0.0f || fov >= 180.0f) return std::nullopt;
    return look_at(eye, target, fov);
}

CameraPose CameraPose::from_camera(const CameraComponent& camera) {
    CameraPose pose;
    pose.fov = camera.get_fov();
    if (auto* owner = camera.get_owner()) {
        if (auto* transform = owner->get_component<TransformComponent>()) {
            pose.position = transform->transform.get_position();
            pose.rotation = transform->transform.get_euler_angle();
        }
    }
    return pose;
}

CameraPose CameraPose::lerp(const CameraPose& a, const CameraPose& b, float t) {
    const float alpha = std::clamp(t, 0.0f, 1.0f);
    return CameraPose{
        a.position + (b.position - a.position) * alpha,
        {
            a.rotation.x + wrap_angle_delta(a.rotation.x, b.rotation.x) * alpha,
            a.rotation.y + wrap_angle_delta(a.rotation.y, b.rotation.y) * alpha,
            a.rotation.z + wrap_angle_delta(a.rotation.z, b.rotation.z) * alpha,
        },
        a.fov + (b.fov - a.fov) * alpha,
    };
}

bool apply_camera_pose(CameraComponent& camera, const CameraPose& pose) {
    auto* owner = camera.get_owner();
    auto* transform = owner ? owner->get_component<TransformComponent>() : nullptr;
    if (!transform) return false;
    camera.set_external_control(true);
    transform->transform.set_position(pose.position);
    transform->transform.set_rotation(pose.rotation);
    camera.set_fov(pose.fov);
    return true;
}

CameraTrack& CameraTrack::hold(std::string phase, int frames, const CameraPose& pose, bool expect_reset_first) {
    return add_custom(std::move(phase), frames, [pose](int, int) { return pose; }, expect_reset_first);
}

CameraTrack& CameraTrack::move_linear(std::string phase, int frames, const CameraPose& from, const CameraPose& to) {
    return add_custom(std::move(phase), frames, [from, to](int local, int count) {
        const float t = count > 0 ? float(local + 1) / float(count) : 1.0f;
        return CameraPose::lerp(from, to, t);
    }, false);
}

CameraTrack& CameraTrack::sweep(std::string phase, int frames, const CameraPose& base,
    float yaw_degrees, float lateral_meters, float pitch_degrees) {
    const Transform base_transform(base.position, Vec3::Ones(), base.rotation);
    const Vec3 right = base_transform.right();
    return add_custom(std::move(phase), frames, [base, right, yaw_degrees, lateral_meters, pitch_degrees](int local, int count) {
        const float angle = (2.0f * std::numbers::pi_v<float>) * float(local + 1) / float(std::max(count, 1));
        const float wave = std::sin(angle);
        CameraPose pose = base;
        pose.position = base.position + right * (lateral_meters * wave);
        pose.rotation = base.rotation + Vec3(pitch_degrees * wave, yaw_degrees * wave, 0.0f);
        return pose;
    }, false);
}

CameraTrack& CameraTrack::cut_to(std::string phase, int frames, const CameraPose& pose) {
    return hold(std::move(phase), frames, pose, true);
}

CameraTrack& CameraTrack::add_custom(std::string phase, int frames, PoseGenerator generator, bool expect_reset_first) {
    if (frames <= 0 || !generator) return *this;
    segments_.push_back(Segment{std::move(phase), total_frames_, frames, expect_reset_first, std::move(generator)});
    total_frames_ += frames;
    return *this;
}

CameraSample CameraTrack::sample(int frame_index) const {
    if (segments_.empty()) return CameraSample{frame_index, "default", CameraPose{}, frame_index == 0};
    const int clamped = std::clamp(frame_index, 0, total_frames_ - 1);
    for (const auto& segment : segments_) {
        if (clamped >= segment.start_frame && clamped < segment.start_frame + segment.frame_count) {
            const int local = clamped - segment.start_frame;
            return CameraSample{
                frame_index,
                segment.phase,
                segment.generator(local, segment.frame_count),
                clamped == 0 || (local == 0 && segment.expect_reset_first),
            };
        }
    }
    const auto& last = segments_.back();
    return CameraSample{
        frame_index,
        last.phase,
        last.generator(last.frame_count - 1, last.frame_count),
        false,
    };
}

std::vector<CameraSample> CameraTrack::sample_all() const {
    std::vector<CameraSample> out;
    out.reserve(size_t(std::max(total_frames_, 0)));
    for (int i = 0; i < total_frames_; ++i) {
        out.push_back(sample(i));
    }
    return out;
}

RenderTestApp::FrameUpdateFunc CameraTrack::make_frame_callback() const {
    const auto samples = sample_all();
    return [samples](int frame_index, Scene&, CameraComponent& camera) {
        if (samples.empty()) return;
        const size_t idx = size_t(std::clamp(frame_index, 0, int(samples.size()) - 1));
        apply_camera_pose(camera, samples[idx].pose);
    };
}

FrameDiffStats compute_frame_diff(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    FrameDiffStats stats{};
    if (a.empty() || a.size() != b.size() || (a.size() % 4) != 0) return stats;
    const size_t pixels = a.size() / 4;
    double abs_sum = 0.0;
    double sq_sum = 0.0;
    size_t diff_pixels = 0;
    int max_diff = 0;
    for (size_t i = 0; i < pixels; ++i) {
        const size_t base = i * 4;
        int pixel_max = 0;
        for (size_t ch = 0; ch < 3; ++ch) {
            const int d = std::abs(int(a[base + ch]) - int(b[base + ch]));
            abs_sum += double(d);
            sq_sum += double(d) * double(d);
            if (d > pixel_max) pixel_max = d;
        }
        if (pixel_max > max_diff) max_diff = pixel_max;
        if (pixel_max > 1) ++diff_pixels;
    }
    const double channels = double(pixels) * 3.0;
    stats.mean_abs_error = abs_sum / channels;
    stats.rmse = std::sqrt(sq_sum / channels);
    stats.max_channel_diff = max_diff;
    stats.diff_pixel_ratio = double(diff_pixels) / double(pixels);
    return stats;
}

bool save_amplified_diff_png(const std::filesystem::path& filename, uint32_t width, uint32_t height,
    std::span<const uint8_t> a, std::span<const uint8_t> b, int gain) {
    const size_t expected = size_t(width) * height * 4;
    if (!width || !height || a.size() != expected || b.size() != expected) return false;
    std::vector<uint8_t> diff(expected);
    const int scale = std::max(gain, 1);
    for (size_t i = 0; i < expected; i += 4) {
        for (size_t ch = 0; ch < 3; ++ch) {
            const int d = std::abs(int(a[i + ch]) - int(b[i + ch])) * scale;
            diff[i + ch] = static_cast<uint8_t>(std::min(255, d));
        }
        diff[i + 3] = 255;
    }
    return save_screenshot_png(filename.string(), width, height, diff);
}

bool export_sequence_viewer(const std::filesystem::path& output_dir, const SequenceViewerReport& report) {
    if (output_dir.empty() || report.samples.empty() || report.channels.empty()) return false;
    std::error_code error;
    std::filesystem::create_directories(output_dir, error);
    if (error) return false;

    const auto html_path = output_dir / "viewer.html";
    std::ofstream ofs(html_path, std::ios::binary);
    if (!ofs.is_open()) return false;

    const std::string data_json = build_report_json(report);

    ofs << R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>TAA Multi-Frame Inspector</title>
<style>
  :root {
    --bg: #111318;
    --panel: #1a1e26;
    --border: #2c3342;
    --text: #e6ebf5;
    --muted: #8f9bb3;
    --accent: #4c9aff;
    --warn: #ffab00;
    --good: #36b37e;
  }
  * { box-sizing: border-box; user-select: none; }
  body {
    margin: 0;
    background: var(--bg);
    color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    display: flex;
    flex-direction: column;
    height: 100vh;
    overflow: hidden;
  }
  header {
    padding: 8px 14px;
    background: var(--panel);
    border-bottom: 1px solid var(--border);
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 10px 16px;
  }
  .title-block { display: flex; flex-direction: column; margin-right: auto; }
  .title-block h1 { margin: 0; font-size: 15px; font-weight: 600; }
  .title-block span { font-size: 11px; color: var(--muted); }
  .toolbar {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 6px;
  }
  button, select {
    background: #232936;
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 5px;
    padding: 4px 9px;
    font-size: 12px;
    cursor: pointer;
  }
  button:hover, select:hover { border-color: var(--accent); }
  button.active {
    background: var(--accent);
    color: #0b1019;
    border-color: var(--accent);
    font-weight: 600;
  }
  .sep { width: 1px; height: 20px; background: var(--border); margin: 0 2px; }
  .viewport {
    position: relative;
    flex: 1;
    overflow: hidden;
    background: #08090c;
    cursor: grab;
  }
  .viewport.dragging { cursor: grabbing; }
  .stage {
    position: absolute;
    left: 50%;
    top: 50%;
    transform-origin: center center;
  }
  .stage img {
    display: block;
    image-rendering: pixelated;
    pointer-events: none;
    max-width: none;
  }
  #imgB {
    position: absolute;
    left: 0;
    top: 0;
  }
  #splitLine {
    position: absolute;
    top: 0;
    bottom: 0;
    width: 2px;
    background: var(--accent);
    box-shadow: 0 0 8px rgba(76, 154, 255, 0.85);
    cursor: ew-resize;
    display: none;
    z-index: 5;
  }
  #splitHandle {
    position: absolute;
    top: 50%;
    left: -13px;
    width: 28px;
    height: 28px;
    margin-top: -14px;
    border-radius: 14px;
    background: var(--accent);
    color: #0b1019;
    font-size: 11px;
    font-weight: 700;
    display: flex;
    align-items: center;
    justify-content: center;
    box-shadow: 0 2px 8px rgba(0,0,0,0.5);
  }
  .hud-badge {
    position: absolute;
    top: 10px;
    padding: 4px 10px;
    border-radius: 5px;
    background: rgba(17, 19, 24, 0.82);
    border: 1px solid var(--border);
    font-size: 12px;
    font-weight: 600;
    z-index: 4;
    pointer-events: none;
  }
  #badgeLeft { left: 12px; }
  #badgeRight { right: 12px; display: none; }
  .hint-bar {
    position: absolute;
    bottom: 8px;
    left: 50%;
    transform: translateX(-50%);
    padding: 3px 10px;
    border-radius: 5px;
    background: rgba(17, 19, 24, 0.78);
    border: 1px solid var(--border);
    color: var(--muted);
    font-size: 11px;
    pointer-events: none;
    z-index: 4;
    white-space: nowrap;
  }
  footer {
    background: var(--panel);
    border-top: 1px solid var(--border);
    padding: 8px 14px 10px;
    display: flex;
    flex-direction: column;
    gap: 8px;
  }
  .telemetry {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 8px 16px;
    font-size: 12px;
    font-family: ui-monospace, SFMono-Regular, Consolas, monospace;
  }
  .pill {
    padding: 2px 7px;
    border-radius: 4px;
    font-size: 11px;
    font-weight: 600;
    background: #232936;
    border: 1px solid var(--border);
  }
  .pill.reset { background: rgba(255, 171, 0, 0.18); border-color: var(--warn); color: var(--warn); }
  .pill.better { color: var(--good); }
  .timeline {
    display: flex;
    gap: 3px;
    overflow-x: auto;
    padding-bottom: 2px;
  }
  .frame-btn {
    min-width: 34px;
    padding: 4px 5px;
    font-size: 11px;
    font-family: ui-monospace, Consolas, monospace;
    border-bottom: 3px solid transparent;
    text-align: center;
    position: relative;
  }
  .frame-btn.current {
    background: var(--accent);
    color: #0b1019;
    font-weight: 700;
  }
  .frame-btn.cut::after {
    content: "R";
    position: absolute;
    top: 1px;
    right: 2px;
    font-size: 8px;
    color: var(--warn);
  }
  .frame-btn.current.cut::after { color: #0b1019; }
</style>
</head>
<body>
<header>
  <div class="title-block">
    <h1 id="pageTitle">TAA Inspector</h1>
    <span id="pageSubtitle"></span>
  </div>
  <div class="toolbar">
    <button id="btnPrev" title="上一帧 (← / A)">◀</button>
    <button id="btnPlay" title="播放/暂停 (Space)">▶ 播放</button>
    <button id="btnNext" title="下一帧 (→ / D)">▶</button>
    <select id="selFps" title="播放帧率">
      <option value="1">1 FPS</option>
      <option value="2">2 FPS</option>
      <option value="4" selected>4 FPS</option>
      <option value="8">8 FPS</option>
      <option value="15">15 FPS</option>
      <option value="30">30 FPS</option>
    </select>
    <div class="sep"></div>
    <label style="font-size:12px;color:var(--muted)">A:</label>
    <select id="selA"></select>
    <label style="font-size:12px;color:var(--muted)">B:</label>
    <select id="selB"></select>
    <button id="btnSplit" title="分屏对比 (S)">分屏 A|B</button>
    <button id="btnFlicker" title="切换显示 B / 按住 Tab 瞬切 (F)">切到 B</button>
    <div class="sep"></div>
    <button class="zoom-btn" data-zoom="1">1×</button>
    <button class="zoom-btn" data-zoom="2">2×</button>
    <button class="zoom-btn" data-zoom="4">4×</button>
    <button class="zoom-btn" data-zoom="8">8×</button>
    <button id="btnFit" title="重置缩放和平移 (0)">重置视图</button>
  </div>
</header>

<div class="viewport" id="viewport">
  <div class="hud-badge" id="badgeLeft"></div>
  <div class="hud-badge" id="badgeRight"></div>
  <div class="stage" id="stage">
    <img id="imgA" alt="Channel A">
    <img id="imgB" alt="Channel B">
  </div>
  <div id="splitLine"><div id="splitHandle">↔</div></div>
  <div class="hint-bar">←/→ 切帧 · Space 播放 · 1-6 切通道 · S 分屏 · 按住 Tab 瞬切 A/B · 滚轮缩放 · 拖拽平移 · 0 重置</div>
</div>

<footer>
  <div class="telemetry" id="telemetry"></div>
  <div class="timeline" id="timeline"></div>
</footer>

<script>
const REPORT = )HTML" << data_json << R"HTML(;

const PHASE_COLORS = ["#4c9aff", "#36b37e", "#ffab00", "#ff5630", "#998dd9", "#00b8d9"];
const phaseColorMap = new Map();
REPORT.frames.forEach(f => {
  if (!phaseColorMap.has(f.phase)) {
    phaseColorMap.set(f.phase, PHASE_COLORS[phaseColorMap.size % PHASE_COLORS.length]);
  }
});

let frameIdx = 0;
let channelA = 0;
let channelB = REPORT.channels.length > 1 ? 1 : 0;
let splitMode = false;
let splitRatio = 0.5;
let showB = false;
let tabHeld = false;
let zoom = 1;
let panX = 0;
let panY = 0;
let playing = false;
let playTimer = null;

const el = id => document.getElementById(id);
const viewport = el("viewport");
const stage = el("stage");
const imgA = el("imgA");
const imgB = el("imgB");
const splitLine = el("splitLine");
const badgeLeft = el("badgeLeft");
const badgeRight = el("badgeRight");
const selA = el("selA");
const selB = el("selB");
const selFps = el("selFps");
const telemetry = el("telemetry");
const timeline = el("timeline");

el("pageTitle").textContent = REPORT.title;
el("pageSubtitle").textContent = `${REPORT.subtitle} · ${REPORT.width}×${REPORT.height} · ${REPORT.frames.length} frames`;
document.title = REPORT.title;

REPORT.channels.forEach((ch, idx) => {
  const optA = document.createElement("option");
  optA.value = idx;
  optA.textContent = `[${idx + 1}] ${ch.label}`;
  selA.appendChild(optA);

  const optB = document.createElement("option");
  optB.value = idx;
  optB.textContent = ch.label;
  selB.appendChild(optB);
});
selA.value = channelA;
selB.value = channelB;

const frameButtons = REPORT.frames.map((f, idx) => {
  const b = document.createElement("button");
  b.className = "frame-btn" + (f.reset ? " cut" : "");
  b.textContent = String(f.index).padStart(2, "0");
  b.title = `Frame ${f.index} [${f.phase}]${f.reset ? " (RESET)" : ""}`;
  b.style.borderBottomColor = phaseColorMap.get(f.phase);
  b.addEventListener("click", () => { stopPlay(); setFrame(idx); });
  timeline.appendChild(b);
  return b;
});

function updateTransform() {
  stage.style.transform = `translate(calc(-50% + ${panX}px), calc(-50% + ${panY}px)) scale(${zoom})`;
  document.querySelectorAll(".zoom-btn").forEach(b => {
    b.classList.toggle("active", Number(b.dataset.zoom) === zoom);
  });
  updateSplitClip();
}

function updateSplitClip() {
  if (!splitMode) {
    splitLine.style.display = "none";
    imgB.style.display = (showB || tabHeld) ? "block" : "none";
    imgB.style.clipPath = "none";
    badgeRight.style.display = "none";
    const activeCh = (showB || tabHeld) ? REPORT.channels[channelB] : REPORT.channels[channelA];
    badgeLeft.textContent = `${(showB || tabHeld) ? "B" : "A"}: ${activeCh.label}`;
    return;
  }
  splitLine.style.display = "block";
  const vpRect = viewport.getBoundingClientRect();
  const splitX = vpRect.width * splitRatio;
  splitLine.style.left = `${splitX}px`;
  imgB.style.display = "block";

  const imgRect = imgA.getBoundingClientRect();
  const rel = imgRect.width > 0 ? Math.max(0, Math.min(1, (vpRect.left + splitX - imgRect.left) / imgRect.width)) : 0.5;
  imgB.style.clipPath = `inset(0 0 0 ${(rel * 100).toFixed(3)}%)`;
  badgeLeft.textContent = `左 A: ${REPORT.channels[channelA].label}`;
  badgeRight.style.display = "block";
  badgeRight.textContent = `右 B: ${REPORT.channels[channelB].label}`;
}

function fmt(v) { return v === null || v === undefined ? "-" : v.toFixed(3); }

function renderFrame() {
  const f = REPORT.frames[frameIdx];
  imgA.src = REPORT.channels[channelA].paths[frameIdx];
  imgB.src = REPORT.channels[channelB].paths[frameIdx];
  frameButtons.forEach((b, i) => b.classList.toggle("current", i === frameIdx));

  const betterVsSsaa = (f.taa_vs_ssaa_mae !== null && f.off_vs_ssaa_mae !== null && f.taa_vs_ssaa_mae < f.off_vs_ssaa_mae);
  telemetry.innerHTML = [
    `<span class="pill" style="border-color:${phaseColorMap.get(f.phase)}">Frame ${String(f.index).padStart(2, "0")} / ${REPORT.frames.length - 1} · ${f.phase}</span>`,
    f.reset ? `<span class="pill reset">HISTORY RESET</span>` : "",
    `<span>Pos(${f.pos.join(", ")}) Rot(${f.rot.join(", ")}) FOV ${f.fov}°</span>`,
    f.taa_vs_ssaa_mae !== null ? `<span class="pill ${betterVsSsaa ? "better" : ""}">MAE vs SSAA: TAA=${fmt(f.taa_vs_ssaa_mae)} / Off=${fmt(f.off_vs_ssaa_mae)}</span>` : "",
    f.taa_vs_off_mae !== null ? `<span class="pill">TAA vs Off MAE=${fmt(f.taa_vs_off_mae)}</span>` : "",
    f.taa_temporal_mae !== null ? `<span class="pill">Temporal Δ: TAA=${fmt(f.taa_temporal_mae)} / Off=${fmt(f.off_temporal_mae)}</span>` : ""
  ].filter(Boolean).join("");

  el("btnSplit").classList.toggle("active", splitMode);
  el("btnFlicker").classList.toggle("active", !splitMode && (showB || tabHeld));
  updateSplitClip();
}

function setFrame(idx) {
  frameIdx = (idx + REPORT.frames.length) % REPORT.frames.length;
  renderFrame();
}

function fitView() {
  const vp = viewport.getBoundingClientRect();
  const fit = Math.min(vp.width / Math.max(REPORT.width, 1), vp.height / Math.max(REPORT.height, 1), 1);
  zoom = Math.max(0.25, Math.round(fit * 100) / 100);
  panX = 0;
  panY = 0;
  updateTransform();
}

function stopPlay() {
  playing = false;
  if (playTimer) { clearInterval(playTimer); playTimer = null; }
  el("btnPlay").textContent = "▶ 播放";
  el("btnPlay").classList.remove("active");
}

function startPlay() {
  stopPlay();
  playing = true;
  el("btnPlay").textContent = "⏸ 暂停";
  el("btnPlay").classList.add("active");
  const fps = Math.max(1, Number(selFps.value) || 4);
  playTimer = setInterval(() => setFrame(frameIdx + 1), Math.round(1000 / fps));
}

el("btnPrev").addEventListener("click", () => { stopPlay(); setFrame(frameIdx - 1); });
el("btnNext").addEventListener("click", () => { stopPlay(); setFrame(frameIdx + 1); });
el("btnPlay").addEventListener("click", () => playing ? stopPlay() : startPlay());
selFps.addEventListener("change", () => { if (playing) startPlay(); });
selA.addEventListener("change", () => { channelA = Number(selA.value); showB = false; renderFrame(); });
selB.addEventListener("change", () => { channelB = Number(selB.value); renderFrame(); });
el("btnSplit").addEventListener("click", () => { splitMode = !splitMode; renderFrame(); });
el("btnFlicker").addEventListener("click", () => { splitMode = false; showB = !showB; renderFrame(); });
el("btnFit").addEventListener("click", fitView);

document.querySelectorAll(".zoom-btn").forEach(btn => {
  btn.addEventListener("click", () => {
    zoom = Number(btn.dataset.zoom);
    updateTransform();
  });
});

let draggingPan = false;
let draggingSplit = false;
let lastX = 0, lastY = 0;

splitLine.addEventListener("mousedown", e => {
  e.stopPropagation();
  draggingSplit = true;
});

viewport.addEventListener("mousedown", e => {
  if (e.button !== 0) return;
  draggingPan = true;
  lastX = e.clientX;
  lastY = e.clientY;
  viewport.classList.add("dragging");
});

window.addEventListener("mousemove", e => {
  if (draggingSplit) {
    const r = viewport.getBoundingClientRect();
    splitRatio = Math.max(0.02, Math.min(0.98, (e.clientX - r.left) / r.width));
    updateSplitClip();
  } else if (draggingPan) {
    panX += e.clientX - lastX;
    panY += e.clientY - lastY;
    lastX = e.clientX;
    lastY = e.clientY;
    updateTransform();
  }
});

window.addEventListener("mouseup", () => {
  draggingPan = false;
  draggingSplit = false;
  viewport.classList.remove("dragging");
});

viewport.addEventListener("wheel", e => {
  e.preventDefault();
  const r = viewport.getBoundingClientRect();
  const cx = e.clientX - (r.left + r.width / 2);
  const cy = e.clientY - (r.top + r.height / 2);
  const factor = e.deltaY < 0 ? 1.25 : 0.8;
  const nextZoom = Math.max(0.25, Math.min(16, zoom * factor));
  const scale = nextZoom / zoom;
  panX = cx - (cx - panX) * scale;
  panY = cy - (cy - panY) * scale;
  zoom = nextZoom;
  updateTransform();
}, { passive: false });

window.addEventListener("keydown", e => {
  if (e.target && (e.target.tagName === "SELECT" || e.target.tagName === "INPUT")) return;
  if (e.key === "ArrowLeft" || e.key === "a" || e.key === "A") { stopPlay(); setFrame(frameIdx - 1); }
  else if (e.key === "ArrowRight" || e.key === "d" || e.key === "D") { stopPlay(); setFrame(frameIdx + 1); }
  else if (e.key === "Home") { stopPlay(); setFrame(0); }
  else if (e.key === "End") { stopPlay(); setFrame(REPORT.frames.length - 1); }
  else if (e.key === " ") { e.preventDefault(); playing ? stopPlay() : startPlay(); }
  else if (e.key === "s" || e.key === "S") { splitMode = !splitMode; renderFrame(); }
  else if (e.key === "f" || e.key === "F") { splitMode = false; showB = !showB; renderFrame(); }
  else if (e.key === "Tab") { e.preventDefault(); if (!tabHeld) { tabHeld = true; renderFrame(); } }
  else if (e.key === "0") { fitView(); }
  else if (e.key >= "1" && e.key <= "9") {
    const idx = Number(e.key) - 1;
    if (idx < REPORT.channels.length) {
      channelA = idx;
      selA.value = idx;
      showB = false;
      renderFrame();
    }
  }
});

window.addEventListener("keyup", e => {
  if (e.key === "Tab") { tabHeld = false; renderFrame(); }
});

window.addEventListener("resize", updateSplitClip);
imgA.addEventListener("load", updateSplitClip);

// Preload all sequence frames so stepping and playback stay glitch-free.
const preloadCache = [];
REPORT.channels.forEach(ch => {
  ch.paths.forEach(src => {
    const im = new Image();
    im.src = src;
    preloadCache.push(im);
  });
});

renderFrame();
fitView();
</script>
</body>
</html>
)HTML";

    return ofs.good();
}

} // namespace test_utils
