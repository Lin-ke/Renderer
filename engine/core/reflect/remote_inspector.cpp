#include "engine/core/reflect/remote_inspector.h"
#include "engine/core/reflect/remote_inspector_protocol.h"

#include <windows.h>
#include <chrono>

namespace {

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (valid()) CloseHandle(value); }
    bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
};

constexpr DWORD request_limit = 64 * 1024;
constexpr DWORD pipe_buffer_size = 64 * 1024;

template <typename Io>
bool transfer(HANDLE pipe, HANDLE stop, DWORD timeout, DWORD& count, Io io) {
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.valid()) return false;
    OVERLAPPED operation{};
    operation.hEvent = event.value;
    count = 0;
    if (io(&operation, &count)) return true;
    const auto status = GetLastError();
    if (status == ERROR_PIPE_CONNECTED) return true;
    if (status != ERROR_IO_PENDING) return false;
    const HANDLE handles[] = {stop, event.value};
    if (WaitForMultipleObjects(2, handles, FALSE, timeout) == WAIT_OBJECT_0 + 1)
        return GetOverlappedResult(pipe, &operation, &count, FALSE) != FALSE;
    CancelIoEx(pipe, &operation);
    GetOverlappedResult(pipe, &operation, &count, TRUE);
    return false;
}

} // namespace

RemoteInspector::~RemoteInspector() {
    if (stop_event_) SetEvent(stop_event_);
    if (io_thread_.joinable()) io_thread_.join();
    if (stop_event_) CloseHandle(stop_event_);
}

bool RemoteInspector::start() {
    if (io_thread_.joinable()) return false;
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) return false;
    io_thread_ = std::thread([this] { serve(); });
    return true;
}

void RemoteInspector::pump(std::optional<uint64_t> frame_id) {
    if (!active_request_) {
        std::scoped_lock lock(mutex_);
        if (requests_.empty()) return;
        active_request_ = std::move(requests_.front());
        requests_.pop();
    }
    auto& request = *active_request_;
    const bool cancelled = request.cancelled.load();
    if (cancelled && !request.deferred.load()) {
        active_request_.reset();
        return;
    }
    std::optional<std::string> response;
    try {
        response = handler_ ? handler_(request.payload, frame_id, cancelled) : registry_.handle(request.payload, frame_id);
    } catch (const std::exception&) {
        response = R"({"error":"Reflection evaluation failed"})";
    }
    if (response) {
        request.response.set_value(std::move(*response));
        active_request_.reset();
    } else {
        request.deferred = true;
    }
}

void RemoteInspector::serve() {
    const std::wstring name = L"\\\\.\\pipe\\renderer-inspector-" + std::to_wstring(GetCurrentProcessId());
    const HANDLE stop = stop_event_;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        Handle pipe{CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, pipe_buffer_size, request_limit, 0, nullptr)};
        if (!pipe.valid()) return;
        DWORD count = 0;
        if (!transfer(pipe.value, stop, INFINITE, count,
            [&](OVERLAPPED* op, DWORD*) { return ConnectNamedPipe(pipe.value, op); })) continue;

        std::string payload(request_limit, '\0');
        if (!transfer(pipe.value, stop, 5000, count, [&](OVERLAPPED* op, DWORD* bytes) {
            return ReadFile(pipe.value, payload.data(), request_limit, bytes, op);
        })) continue;
        payload.resize(count);

        auto request = std::make_shared<Request>();
        request->payload = std::move(payload);
        auto future = request->response.get_future();
        {
            std::scoped_lock lock(mutex_);
            // Only one connected client is served at a time. Drop cancelled
            // work left behind by a previous timeout.
            while (!requests_.empty() && requests_.front()->cancelled.load()) requests_.pop();
            requests_.push(request);
        }
        const auto started = std::chrono::steady_clock::now();
        std::string response;
        while (future.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
            if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) {
                request->cancelled = true;
                return;
            }
            const auto timeout = std::chrono::seconds(request->deferred.load() ? 60 : 5);
            if (std::chrono::steady_clock::now() - started >= timeout) {
                request->cancelled = true;
                break;
            }
        }
        if (request->cancelled.load()) response = R"({"error":"Timed out waiting for the engine frame boundary"})";
        else response = future.get();
        const auto limit = response.starts_with(remote_inspector::image_prefix) ?
            remote_inspector::image_limit : remote_inspector::json_limit;
        if (response.size() > limit) response = R"({"error":"Inspector response too large"})";
        if (!transfer(pipe.value, stop, 5000, count, [&](OVERLAPPED* op, DWORD* bytes) {
            return WriteFile(pipe.value, response.data(), static_cast<DWORD>(response.size()), bytes, op);
        })) continue;
        // Keep the pipe alive until the client has consumed the message.
        char ack = 0;
        transfer(pipe.value, stop, 5000, count, [&](OVERLAPPED* op, DWORD* bytes) {
            return ReadFile(pipe.value, &ack, 1, bytes, op);
        });
    }
}
