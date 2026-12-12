#include "engine/main/runtime_render_capture.h"
#include "engine/core/reflect/remote_inspector.h"
#include "engine/core/reflect/remote_inspector_protocol.h"
#include "engine/function/framework/world.h"
#include "engine/main/engine_context.h"

#include <cereal/archives/json.hpp>
#include <cereal/external/rapidjson/document.h>
#include <cereal/external/rapidjson/stringbuffer.h>
#include <cereal/external/rapidjson/writer.h>
#include <algorithm>
#include <chrono>
#include <numeric>

namespace {

namespace json = CEREAL_RAPIDJSON_NAMESPACE;
using JsonWriter = json::Writer<json::StringBuffer>;
using Clock = std::chrono::steady_clock;

std::string error(const char* message) {
    json::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    writer.Key("error"); writer.String(message);
    writer.EndObject();
    return buffer.GetString();
}

struct Image {
    std::vector<uint8_t> rgba;
    Extent2D extent{};
};

struct Timing {
    double mean;
    double p95;
};

Timing summarize(std::vector<float>& samples) {
    std::sort(samples.begin(), samples.end());
    const auto p95_rank = (95 * samples.size() + 99) / 100;
    return {std::accumulate(samples.begin(), samples.end(), 0.0) / samples.size(), samples[p95_rank - 1]};
}

void write_timing(JsonWriter& writer, const char* name, const Timing& timing) {
    writer.Key(name);
    writer.StartObject();
    writer.Key("mean"); writer.Double(timing.mean);
    writer.Key("p95"); writer.Double(timing.p95);
    writer.EndObject();
}

Timing subtract(const Timing& on, const Timing& off) {
    return {on.mean - off.mean, on.p95 - off.p95};
}

struct Sample {
    Image image;
    uint64_t last_frame = 0;
    double wall_ms = 0;
    Timing device{};
    std::optional<Timing> gpu;
};

void write_sample(JsonWriter& writer, const char* name, const Sample& sample, unsigned count) {
    writer.Key(name);
    writer.StartObject();
    writer.Key("first_frame_id"); writer.Uint64(sample.last_frame - count + 1);
    writer.Key("last_frame_id"); writer.Uint64(sample.last_frame);
    writer.Key("wall_ms_per_frame"); writer.Double(sample.wall_ms / count);
    writer.Key("fps"); writer.Double(count * 1000.0 / sample.wall_ms);
    write_timing(writer, "cpu_device_ms", sample.device);
    if (sample.gpu) write_timing(writer, "gpu_ms", *sample.gpu);
    else { writer.Key("gpu_ms"); writer.Null(); }
    writer.EndObject();
}

std::string image_response(std::string_view header, const Image& first, const Image* second = nullptr) {
    const auto size = remote_inspector::image_prefix.size() + header.size() + 1 + first.rgba.size() +
        (second ? second->rgba.size() : 0);
    if (size > remote_inspector::image_limit) return error("Capture exceeds the inspector image size limit");
    std::string response;
    response.reserve(size);
    response.append(remote_inspector::image_prefix);
    response.append(header);
    response.push_back('\n');
    response.append(reinterpret_cast<const char*>(first.rgba.data()), first.rgba.size());
    if (second) response.append(reinterpret_cast<const char*>(second->rgba.data()), second->rgba.size());
    return response;
}

void write_extent(JsonWriter& writer, Extent2D extent) {
    writer.Key("width"); writer.Uint(extent.width);
    writer.Key("height"); writer.Uint(extent.height);
}

std::string capture(RenderSystem& renderer, uint64_t frame_id) {
    Image image;
    if (!renderer.capture_frame(image.rgba, image.extent) || renderer.get_frame_stats().frame_id != frame_id)
        return error("Could not capture the submitted frame");
    json::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    write_extent(writer, image.extent);
    writer.Key("frame_id"); writer.Uint64(frame_id);
    writer.EndObject();
    return image_response({buffer.GetString(), buffer.GetSize()}, image);
}

class Comparison {
public:
    Comparison(RenderSystem& renderer, World& world, bool& toggle, std::string name, unsigned warmup, unsigned count)
        : renderer_(renderer), world_(world), toggle_(toggle), name_(std::move(name)),
          warmup_(warmup), count_(count), original_toggle_(toggle), original_ui_(renderer.show_ui_),
          original_pause_(world.is_paused()) {
        world_.set_paused(true);
        renderer_.set_show_ui(false);
    }

    ~Comparison() {
        renderer_.end_frame_measurement();
        toggle_ = original_toggle_;
        renderer_.set_show_ui(original_ui_);
        renderer_.reset_temporal_aa_history();
        world_.set_paused(original_pause_);
    }

    void start_side(bool enabled, uint64_t current_frame) {
        measuring_on_ = enabled;
        toggle_ = enabled;
        renderer_.reset_temporal_aa_history();
        warmup_end_ = current_frame + warmup_;
        if (warmup_ == 0) start_measurement(current_frame);
    }

    std::optional<std::string> advance(uint64_t frame_id) {
        if (toggle_ != measuring_on_) return error("Comparison toggle changed outside the inspector");
        if (ProfileSession::instance().generation()) return error("A profile session started during comparison");
        if (frame_id == warmup_end_) {
            if (!EngineContext::wait_for_render()) return error("Render failed during comparison warmup");
            start_measurement(frame_id);
        }
        if (frame_id != warmup_end_ + count_) return std::nullopt;

        if (!EngineContext::wait_for_render()) return error("Render failed during comparison measurement");
        auto& sample = measuring_on_ ? on_ : off_;
        sample.wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - started_).count();
        const auto frames = renderer_.end_frame_measurement();
        if (sample.wall_ms <= 0 || frames.size() != count_ || frames.front().frame_id != warmup_end_ + 1 ||
            frames.back().frame_id != frame_id) return error("Missing completed comparison frames");
        sample.last_frame = frame_id;
        std::vector<float> device, gpu;
        device.reserve(count_);
        gpu.reserve(count_);
        for (const auto& frame : frames) {
            device.push_back(frame.device_ms);
            if (frame.gpu_timing_valid) gpu.push_back(frame.gpu_ms);
        }
        sample.device = summarize(device);
        if (gpu.size() == count_) sample.gpu = summarize(gpu);
        if (!renderer_.capture_frame(sample.image.rgba, sample.image.extent))
            return error("Could not read back a comparison frame");

        if (!measuring_on_) {
            start_side(true, frame_id);
            return std::nullopt;
        }
        if (on_.image.extent.width != off_.image.extent.width || on_.image.extent.height != off_.image.extent.height)
            return error("Comparison frame extents changed");
        json::StringBuffer buffer;
        JsonWriter writer(buffer);
        writer.StartObject();
        write_extent(writer, off_.image.extent);
        writer.Key("toggle"); writer.String(name_.data(), static_cast<json::SizeType>(name_.size()));
        writer.Key("warmup_frames"); writer.Uint(warmup_);
        writer.Key("measured_frames"); writer.Uint(count_);
        write_sample(writer, "off", off_, count_);
        write_sample(writer, "on", on_, count_);
        writer.Key("on_minus_off");
        writer.StartObject();
        writer.Key("wall_ms_per_frame"); writer.Double((on_.wall_ms - off_.wall_ms) / count_);
        writer.Key("fps"); writer.Double(count_ * 1000.0 / on_.wall_ms - count_ * 1000.0 / off_.wall_ms);
        write_timing(writer, "cpu_device_ms", subtract(on_.device, off_.device));
        if (on_.gpu && off_.gpu) write_timing(writer, "gpu_ms", subtract(*on_.gpu, *off_.gpu));
        else { writer.Key("gpu_ms"); writer.Null(); }
        writer.EndObject();
        writer.EndObject();
        return image_response({buffer.GetString(), buffer.GetSize()}, off_.image, &on_.image);
    }

private:
    void start_measurement(uint64_t frame_id) {
        renderer_.begin_frame_measurement(frame_id + 1, count_);
        started_ = Clock::now();
    }

    RenderSystem& renderer_;
    World& world_;
    bool& toggle_;
    std::string name_;
    unsigned warmup_, count_;
    bool original_toggle_, original_ui_, original_pause_;
    bool measuring_on_ = false;
    uint64_t warmup_end_ = 0;
    Clock::time_point started_;
    Sample off_, on_;
};

std::optional<unsigned> frame_count(const json::Value& request, const char* name, unsigned default_count, unsigned min) {
    const auto field = request.FindMember(name);
    if (field == request.MemberEnd()) return default_count;
    if (!field->value.IsUint() || field->value.GetUint() < min || field->value.GetUint() > remote_inspector::max_frames)
        return std::nullopt;
    return field->value.GetUint();
}

class RuntimeRenderCapture {
public:
    explicit RuntimeRenderCapture(RuntimeObjectRegistry& registry) : registry_(registry) {}

    std::optional<std::string> handle(std::string_view payload, std::optional<uint64_t> frame_id, bool cancelled) {
        if (cancelled) {
            comparison_.reset();
            return error("Capture request cancelled");
        }
        if (comparison_) {
            auto response = frame_id ? comparison_->advance(*frame_id) : error("Rendering stopped during comparison");
            if (response) comparison_.reset();
            return response;
        }

        json::Document request;
        request.Parse(payload.data(), payload.size());
        if (request.HasParseError() || !request.IsObject() || !request.HasMember("method") || !request["method"].IsString())
            return registry_.handle(payload, frame_id);
        const std::string_view method(request["method"].GetString(), request["method"].GetStringLength());
        if (method != "capture" && method != "compare") return registry_.handle(payload, frame_id);
        auto* renderer = EngineContext::render_system();
        if (!frame_id || !renderer) return error("The process is not rendering a window");
        if (method == "capture") return capture(*renderer, *frame_id);

        auto* world = EngineContext::world();
        if (!world || !world->get_active_camera()) return error("Comparison requires an active scene camera");
        const auto field = request.FindMember("toggle");
        if (field == request.MemberEnd() || !field->value.IsString()) return error("Comparison requires a toggle name");
        const std::string name(field->value.GetString(), field->value.GetStringLength());
        auto* toggle = renderer->find_comparison_toggle(name);
        if (!toggle) return error("Unknown comparison toggle");
        const auto warmup = frame_count(request, "warmup", remote_inspector::default_warmup, 0);
        const auto count = frame_count(request, "frames", remote_inspector::default_frames, 1);
        if (!warmup || !count) return error("Invalid comparison frame count");
        if (ProfileSession::instance().generation()) return error("Finish the active profile session before comparing");
        if (!EngineContext::wait_for_render()) return error("Could not drain outstanding frames");
        comparison_.emplace(*renderer, *world, *toggle, name, *warmup, *count);
        comparison_->start_side(false, *frame_id);
        return std::nullopt;
    }

private:
    RuntimeObjectRegistry& registry_;
    std::optional<Comparison> comparison_;
};

} // namespace

void install_runtime_render_capture(RemoteInspector& inspector) {
    inspector.set_handler([capture = std::make_shared<RuntimeRenderCapture>(inspector.registry())](
        std::string_view payload, std::optional<uint64_t> frame_id, bool cancelled) {
        return capture->handle(payload, frame_id, cancelled);
    });
}
