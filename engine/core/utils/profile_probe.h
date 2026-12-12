#pragma once

#include "cpu_profiler.h"

// Writes directly to an active session, independently of the UI profiler's scope buffer.
class ProfileCaptureScope {
public:
    explicit ProfileCaptureScope(const char* name, bool enabled = true)
        : name_(name), generation_(enabled ? ProfileSession::instance().generation() : 0) {
        if (generation_) {
            context_ = ProfileSession::context();
            start_ = CpuProfiler::get_timestamp();
        }
    }
    ~ProfileCaptureScope() {
        if (generation_) ProfileSession::instance().record(name_, start_, CpuProfiler::get_timestamp(), context_, generation_);
    }
    ProfileCaptureScope(const ProfileCaptureScope&) = delete;
    ProfileCaptureScope& operator=(const ProfileCaptureScope&) = delete;
private:
    const char* name_;
    uint64_t generation_;
    uint64_t start_ = 0;
    ProfileContext context_;
};

// Detailed probes are restricted to one selected frame so per-draw diagnostics
// do not fill the session buffer or perturb the steady-state sample window.
// UINT64_MAX selects loading work; per-draw probes require explicit opt-in.
class ProfileProbe {
public:
    static void set_enabled(bool enabled) { enabled_.store(enabled, std::memory_order_relaxed); }
    static bool is_enabled() { return enabled_.load(std::memory_order_relaxed); }
    explicit ProfileProbe(const char* name, uint64_t frame_id = 30)
        : scope_(name, ProfileSession::context().frame_id == frame_id &&
            (frame_id == UINT64_MAX || enabled_.load(std::memory_order_relaxed))) {}
    ProfileProbe(const ProfileProbe&) = delete;
    ProfileProbe& operator=(const ProfileProbe&) = delete;
private:
    inline static std::atomic<bool> enabled_{false};
    ProfileCaptureScope scope_;
};
