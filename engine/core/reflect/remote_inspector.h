#pragma once

#include "engine/core/reflect/runtime_registry.h"
#include <atomic>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <thread>

class RemoteInspector {
public:
    using Handler = std::function<std::optional<std::string>(std::string_view, std::optional<uint64_t>, bool)>;

    RemoteInspector() = default;
    ~RemoteInspector();

    RuntimeObjectRegistry& registry() { return registry_; }
    void set_handler(Handler handler) { handler_ = std::move(handler); }
    bool start();
    void pump(std::optional<uint64_t> frame_id);

private:
    struct Request {
        std::string payload;
        std::promise<std::string> response;
        std::atomic<bool> cancelled = false;
        std::atomic<bool> deferred = false;
    };

    void serve();
    RuntimeObjectRegistry registry_;
    Handler handler_;
    std::shared_ptr<Request> active_request_;
    std::mutex mutex_;
    std::queue<std::shared_ptr<Request>> requests_;
    void* stop_event_ = nullptr;
    std::thread io_thread_;
};
