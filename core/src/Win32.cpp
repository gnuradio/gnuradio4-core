#include <gnuradio-4.0/detail/Win32.hpp>

#include <bit>
#include <filesystem>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format off
#include <psapi.h>
// clang-format on

namespace gr::detail::win32 {
namespace {

std::string toUtf8(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == wchar_t{}) {
        return {};
    }
    const int required = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) { // 'required' counts the terminating NUL
        return {};
    }
    std::string narrow(static_cast<std::size_t>(required - 1), char{});
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, narrow.data(), required, nullptr, nullptr);
    return narrow;
}

std::wstring toWide(std::string_view narrow) {
    if (narrow.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(CP_UTF8, 0, narrow.data(), static_cast<int>(narrow.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), wchar_t{});
    MultiByteToWideChar(CP_UTF8, 0, narrow.data(), static_cast<int>(narrow.size()), wide.data(), required);
    return wide;
}

} // namespace

void* currentThread() noexcept { return GetCurrentThread(); }

int currentProcessId() noexcept { return static_cast<int>(GetCurrentProcessId()); }

std::optional<std::string> threadDescription(void* thread) {
    PWSTR description = nullptr;
    if (FAILED(GetThreadDescription(static_cast<HANDLE>(thread), &description))) {
        return std::nullopt;
    }
    std::string name = toUtf8(description);
    LocalFree(description);
    return name;
}

bool setThreadDescription(void* thread, std::string_view name) { return SUCCEEDED(SetThreadDescription(static_cast<HANDLE>(thread), toWide(name).c_str())); }

std::string processName(int pid) {
    std::wstring buffer(MAX_PATH, wchar_t{});
    DWORD        length = 0UL;
    if (pid == currentProcessId()) {
        length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    } else if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)); process != nullptr) {
        DWORD size = static_cast<DWORD>(buffer.size());
        if (QueryFullProcessImageNameW(process, 0UL, buffer.data(), &size)) {
            length = size;
        }
        CloseHandle(process);
    }
    if (length == 0UL) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer).stem().string();
}

std::optional<std::size_t> allowedCpuCount(std::size_t hardwareConcurrency) noexcept {
    DWORD_PTR processMask = 0;
    DWORD_PTR systemMask  = 0;
    // both masks cover one processor group; on a machine with more groups they do not describe the whole process
    if (!GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) || static_cast<std::size_t>(std::popcount(systemMask)) != hardwareConcurrency) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(std::popcount(processMask));
}

std::optional<std::size_t> residentSetSize() noexcept {
    PROCESS_MEMORY_COUNTERS pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return std::nullopt;
    }
    return pmc.WorkingSetSize;
}

void setConsoleOutputUtf8() noexcept { SetConsoleOutputCP(CP_UTF8); }

} // namespace gr::detail::win32
