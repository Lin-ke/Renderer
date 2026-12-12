#include "pix_profile.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#define USE_PIX
#include <pix3.h>

#include <array>
#include <cstdio>
#include <cwchar>

namespace sun_temple {
namespace {
namespace fs = std::filesystem;

std::wstring environment(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring value(size, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), size);
    if (!length || length >= size) return {};
    value.resize(length);
    return value;
}

fs::path find_pix_tool(const fs::path& tool_override) {
    auto configured = tool_override;
    if (configured.empty()) configured = environment(L"RENDERER_PIX_TOOL");
    std::error_code error;
    if (!configured.empty()) {
        auto path = fs::absolute(configured, error);
        return !error && fs::is_regular_file(path, error) ? path : fs::path{};
    }
    const fs::path program_files = environment(L"ProgramFiles");
    if (program_files.empty()) return {};
    for (const auto folder : {L"Microsoft PIX", L"Microsoft PIX Preview"}) {
        fs::path tool;
        std::array<unsigned long, 3> latest{};
        for (fs::directory_iterator entry(program_files / folder, error), end;
             !error && entry != end; entry.increment(error)) {
            const auto version = entry->path().filename().wstring();
            std::array<unsigned long, 3> parts{};
            if (swscanf_s(version.c_str(), L"%lu.%lu.%lu", &parts[0], &parts[1], &parts[2]) < 2 || parts <= latest)
                continue;
            const auto candidate = entry->path() / L"pixtool.exe";
            std::error_code status_error;
            if (!fs::is_regular_file(candidate, status_error)) continue;
            latest = parts;
            tool = candidate;
        }
        if (!tool.empty()) return tool;
    }
    return {};
}

// Quote a single Windows argument, including runs of backslashes before quotes.
std::wstring quote(std::wstring_view argument) {
    std::wstring result = L"\"";
    size_t backslashes = 0;
    for (const auto character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        result.append(character == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        result.push_back(character);
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

bool run(const fs::path& executable, std::wstring command) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    const auto waited = WaitForSingleObject(process.hProcess, 180000);
    DWORD exit_code = 1;
    const bool success = waited == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &exit_code) && exit_code == 0;
    if (waited != WAIT_OBJECT_0 && TerminateProcess(process.hProcess, 1))
        WaitForSingleObject(process.hProcess, 5000);
    CloseHandle(process.hProcess);
    return success;
}

bool capture_with_worker(const fs::path& tool, const fs::path& capture, uint64_t frame_id) {
    std::wstring module(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), DWORD(module.size()));
    if (!length || length >= module.size()) return false;
    module.resize(length);
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    auto command = quote(module);
    for (int i = 1; i < argc; ++i) command += L" " + quote(argv[i]);
    LocalFree(argv);
    command += L" --profile-pix-capture " + quote(capture.native()) + L" --pix-tool " + quote(tool.native()) +
        L" --frames " + std::to_wstring(frame_id + 1);
    return run(module, std::move(command));
}
}

fs::path pix_command_line_path(int index) {
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return {};
    const auto path = index < argc ? fs::path(argv[index]) : fs::path{};
    LocalFree(argv);
    return path;
}

bool load_pix_gpu_capturer(const fs::path& tool) {
    const auto library = tool.parent_path() / L"WinPixGpuCapturer.dll";
    // The capture worker keeps the module loaded through D3D12 shutdown.
    if (LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
        return true;
    std::fprintf(stderr, "Could not load WinPixGpuCapturer.dll (Win32 error %lu).\n", GetLastError());
    return false;
}

bool begin_pix_gpu_capture(const fs::path& capture) {
    PIXCaptureParameters parameters{};
    parameters.GpuCaptureParameters.FileName = capture.c_str();
    const auto result = PIXBeginCapture(PIX_CAPTURE_GPU, &parameters);
    if (FAILED(result)) std::fprintf(stderr, "PIXBeginCapture failed (0x%08lx).\n", static_cast<unsigned long>(result));
    return SUCCEEDED(result);
}

bool end_pix_gpu_capture() {
    const auto result = PIXEndCapture(FALSE);
    if (FAILED(result)) std::fprintf(stderr, "PIXEndCapture failed (0x%08lx).\n", static_cast<unsigned long>(result));
    return SUCCEEDED(result);
}

ProfilePixCapture collect_pix_counters(const fs::path& tool_override, uint64_t frame_id) {
    const auto tool = find_pix_tool(tool_override);
    if (tool.empty()) return {.status = ProfilePixStatus::ToolNotFound};
    std::error_code error;
    const auto temp = fs::temp_directory_path(error);
    GUID guid{};
    wchar_t id[39]{};
    if (error || FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, id, 39))
        return {.status = ProfilePixStatus::CaptureFailed};
    const auto directory = temp / (std::wstring(L"renderer-pix-") + id);
    if (!fs::create_directory(directory, error)) return {.status = ProfilePixStatus::CaptureFailed};

    const auto capture = directory / L"frame.wpix";
    const auto csv = directory / L"events.csv";
    ProfilePixCapture result{.status = ProfilePixStatus::CaptureFailed};
    if (capture_with_worker(tool, capture, frame_id) && fs::is_regular_file(capture, error)) {
        auto command = quote(tool.native()) + L" --output=quiet --log=off open-capture " + quote(capture.native()) +
            L" save-event-list " + quote(csv.native());
        // pixtool accepts quotes around the pattern value after '='.
        for (const auto name : profile_pix_counters)
            command += L" --counters=" + quote(std::wstring(name.begin(), name.end()));
        result.status = ProfilePixStatus::AnalysisFailed;
        if (run(tool, std::move(command))) result = read_profile_pix_counters(csv, frame_id);
    }
    fs::remove(csv, error);
    fs::remove(capture, error);
    fs::remove(directory, error);
    return result;
}
}
