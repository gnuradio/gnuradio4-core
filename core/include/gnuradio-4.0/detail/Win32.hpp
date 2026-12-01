#ifndef GNURADIO_DETAIL_WIN32_HPP
#define GNURADIO_DETAIL_WIN32_HPP

// The Win32 calls that public headers make. gnuradio-shared-state defines them, so that no public header includes
// windows.h, whose macros (near, far, small, ERROR, IN, OUT, min and max without NOMINMAX, ...) would otherwise reach
// every translation unit that includes Block.hpp.
#if defined(_WIN32)

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <gnuradio-4.0/Export.hpp>

namespace gr::detail::win32 {

/// the pseudo handle GetCurrentThread() returns for the calling thread
GNURADIO_EXPORT void* currentThread() noexcept;
GNURADIO_EXPORT int   currentProcessId() noexcept;

/// the thread's description in UTF-8, empty when it has none; nothing when GetThreadDescription fails
GNURADIO_EXPORT std::optional<std::string> threadDescription(void* thread);
/// false when SetThreadDescription fails
GNURADIO_EXPORT bool setThreadDescription(void* thread, std::string_view name);

/// the bare executable name of the process, as /proc/<pid>/comm holds it; empty when unknown
GNURADIO_EXPORT std::string processName(int pid);

/// the processors in the process's affinity mask; nothing when GetProcessAffinityMask fails or covers fewer than
/// `hardwareConcurrency` processors, as on a machine with more than one processor group
GNURADIO_EXPORT std::optional<std::size_t> allowedCpuCount(std::size_t hardwareConcurrency) noexcept;

/// the process's working set in bytes; nothing when GetProcessMemoryInfo fails
GNURADIO_EXPORT std::optional<std::size_t> residentSetSize() noexcept;

GNURADIO_EXPORT void setConsoleOutputUtf8() noexcept;

} // namespace gr::detail::win32

#endif // _WIN32

#endif // GNURADIO_DETAIL_WIN32_HPP
