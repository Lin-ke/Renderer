#include <windows.h>
#include "capture_output.h"
#include "engine/core/reflect/remote_inspector_protocol.h"
#include <cereal/archives/json.hpp>
#include <cereal/external/rapidjson/document.h>
#include <cereal/external/rapidjson/stringbuffer.h>
#include <cereal/external/rapidjson/writer.h>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace json = CEREAL_RAPIDJSON_NAMESPACE;

namespace {

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

int usage() {
    std::cerr << "Usage: engine_cli <pid> list | inspect <path> | get <path...> | query [path] [--tag Metric|Toggle] [--category name]\n"
        "       engine_cli <pid> capture <output.png>\n"
        "       engine_cli <pid> compare <toggle> <output-directory> [--warmup N] [--frames N] [--tolerance 0-255]\n";
    return 2;
}

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::optional<unsigned> parse_count(std::wstring_view arg, unsigned limit) {
    if (arg.empty()) return std::nullopt;
    unsigned count = 0;
    for (auto digit : arg) {
        if (digit < L'0' || digit > L'9') return std::nullopt;
        count = count * 10 + unsigned(digit - L'0');
        if (count > limit) return std::nullopt;
    }
    return count;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return usage();
    const std::wstring_view pid = argv[1];
    if (pid.empty() || pid.find_first_not_of(L"0123456789") != std::wstring_view::npos) return usage();
    const std::wstring_view method = argv[2];
    std::filesystem::path output;
    uint8_t tolerance = 0;
    const bool compare = method == L"compare";
    json::StringBuffer buffer;
    json::Writer<json::StringBuffer> writer(buffer);
    const auto text = [&](std::wstring_view value) {
        const auto string = utf8(value);
        writer.String(string.data(), static_cast<json::SizeType>(string.size()));
    };
    writer.StartObject();
    writer.Key("method"); text(method);
    if (method == L"capture") {
        if (argc != 4 || !*argv[3]) return usage();
        output = argv[3];
    } else if (compare) {
        if (argc < 5 || !*argv[3] || !*argv[4]) return usage();
        writer.Key("toggle"); text(argv[3]);
        output = argv[4];
        bool has_warmup = false, has_frames = false, has_tolerance = false;
        for (int i = 5; i < argc; i += 2) {
            if (i + 1 == argc) return usage();
            const std::wstring_view option = argv[i];
            const auto count = parse_count(argv[i + 1], option == L"--tolerance" ? 255 : remote_inspector::max_frames);
            if (!count) return usage();
            if (option == L"--warmup" && !has_warmup) {
                has_warmup = true;
                writer.Key("warmup"); writer.Uint(*count);
            } else if (option == L"--frames" && !has_frames && *count) {
                has_frames = true;
                writer.Key("frames"); writer.Uint(*count);
            } else if (option == L"--tolerance" && !has_tolerance) {
                has_tolerance = true;
                tolerance = static_cast<uint8_t>(*count);
            } else return usage();
        }
    } else if (method == L"list") {
        if (argc != 3) return usage();
    } else if (method == L"get") {
        if (argc < 4) return usage();
        writer.Key("paths"); writer.StartArray();
        for (int i = 3; i < argc; ++i) text(argv[i]);
        writer.EndArray();
    } else if (method == L"inspect") {
        if (argc != 4) return usage();
        writer.Key("path"); text(argv[3]);
    } else if (method == L"query") {
        int i = 3;
        if (i < argc && !std::wstring_view(argv[i]).starts_with(L"--")) {
            writer.Key("path"); text(argv[i++]);
        }
        for (; i < argc; i += 2) {
            if (i + 1 == argc) return usage();
            const std::wstring_view option = argv[i];
            if (option == L"--tag") writer.Key("tag");
            else if (option == L"--category") writer.Key("category");
            else return usage();
            text(argv[i + 1]);
        }
    } else return usage();
    writer.EndObject();

    const auto pipe_name = L"\\\\.\\pipe\\renderer-inspector-" + std::wstring(pid);
    Handle pipe;
    for (int retry = 0; retry < 40; ++retry) {
        pipe.value = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe.value != INVALID_HANDLE_VALUE) break;
        Sleep(50);
    }
    if (pipe.value == INVALID_HANDLE_VALUE) {
        std::cerr << "Could not connect; start the renderer with RENDERER_REMOTE_INSPECTOR=1 and check its PID.\n";
        return 1;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.value, &mode, nullptr, nullptr)) return 1;
    DWORD count = 0;
    if (!WriteFile(pipe.value, buffer.GetString(), static_cast<DWORD>(buffer.GetSize()), &count, nullptr)) return 1;
    std::string response;
    const auto response_limit = output.empty() ? remote_inspector::json_limit : remote_inspector::image_limit;
    char chunk[64 * 1024];
    for (;;) {
        count = 0;
        const bool complete = ReadFile(pipe.value, chunk, sizeof(chunk), &count, nullptr) != FALSE;
        const auto status = complete ? ERROR_SUCCESS : GetLastError();
        if (count > response_limit - response.size()) return 1;
        response.append(chunk, count);
        if (complete) break;
        if (status != ERROR_MORE_DATA) return 1;
    }
    const char ack = '1';
    WriteFile(pipe.value, &ack, 1, &count, nullptr);
    if (!output.empty() && response.starts_with(remote_inspector::image_prefix))
        return save_capture_reply(response, output, compare, tolerance) ? 0 : 1;
    std::cout << response << '\n';
    json::Document result;
    result.Parse(response.data(), response.size());
    return !output.empty() || result.HasParseError() || !result.IsObject() || result.HasMember("error") ? 1 : 0;
}
