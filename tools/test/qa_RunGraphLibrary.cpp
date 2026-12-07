#include <boost/ut.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/tools/RunGraph.hpp>

#include "TestEnvironment.hpp"
#include "good_base_plugin.hpp"

/**
 * @brief gr::tools::runGraph called in process, with core's test blocks linked into the test.
 *
 * The first case runs an endless graph until SIGINT stops it, then a graph that ends on its own, pinning that the
 * first call puts back the handlers it replaced and its signal does not stop the second. The second case checks that
 * --set refuses a value holding a second key after a newline, which qa_RunGraph's popen() launcher cannot pass through
 * cmd.exe on Windows.
 */

namespace {

using SignalHandler = decltype(std::signal(SIGINT, SIG_DFL));

extern "C" {
// sets itself again, because a raised signal resets its handler to the default on Windows
static void onHostSignal(int signal) { std::signal(signal, onHostSignal); }
}

constexpr int kStderrFd = 2;

// the descriptor calls StderrCapture makes, under the names each platform gives them
#ifdef _WIN32
[[nodiscard]] int processId() { return ::_getpid(); }
[[nodiscard]] int duplicateDescriptor(int descriptor) { return ::_dup(descriptor); }
void              redirectDescriptor(int from, int to) { ::_dup2(from, to); }
void              closeDescriptor(int descriptor) { ::_close(descriptor); }
[[nodiscard]] int openForWriting(const std::filesystem::path& path) {
    int descriptor = -1;
    ::_wsopen_s(&descriptor, path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC, _SH_DENYNO, _S_IREAD | _S_IWRITE);
    return descriptor;
}
#else
[[nodiscard]] int processId() { return ::getpid(); }
[[nodiscard]] int duplicateDescriptor(int descriptor) { return ::dup(descriptor); }
void              redirectDescriptor(int from, int to) { ::dup2(from, to); }
void              closeDescriptor(int descriptor) { ::close(descriptor); }
[[nodiscard]] int openForWriting(const std::filesystem::path& path) { return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600); }
#endif

/// standard error redirected into a file for the duration of one call
struct StderrCapture {
    std::filesystem::path path = std::filesystem::temp_directory_path() / std::format("qa_RunGraphLibrary.{}.err", processId());

    int _savedFd = -1;

    StderrCapture() {
        std::fflush(stderr);
        _savedFd            = duplicateDescriptor(kStderrFd);
        const int captureFd = openForWriting(path);
        redirectDescriptor(captureFd, kStderrFd);
        closeDescriptor(captureFd);
    }

    StderrCapture(const StderrCapture&)            = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    ~StderrCapture() {
        std::fflush(stderr);
        redirectDescriptor(_savedFd, kStderrFd);
        closeDescriptor(_savedFd);
        std::filesystem::remove(path);
    }

    [[nodiscard]] std::string text() const {
        std::fflush(stderr);
        std::ifstream     file(path);
        std::stringstream captured;
        captured << file.rdbuf();
        return captured.str();
    }
};

struct Call {
    int         exitCode = -1;
    std::string output;
};

[[nodiscard]] Call callRunGraph(const std::vector<std::string>& arguments) {
    std::vector<const char*> argv{"rungraph"};
    for (const std::string& argument : arguments) {
        argv.push_back(argument.c_str());
    }
    const StderrCapture capture;
    const int           exitCode = gr::tools::runGraph(static_cast<int>(argv.size()), argv.data());
    return {.exitCode = exitCode, .output = capture.text()};
}

} // namespace

const boost::ut::suite<"rungraph library"> runGraphLibraryTests = [] {
    using namespace boost::ut;

    "a second call is unaffected by the signal that stopped the first, and finds the handlers it replaced"_test = [] {
        gr::BlockRegistry& registry = gr::globalBlockRegistry();
        expect(registry.insert<good::fixed_source<float>>());
        expect(registry.insert<good::cout_sink<float>>());
        std::signal(SIGINT, onHostSignal);
        std::signal(SIGTERM, onHostSignal);

        // SIGINT is raised until the call returns. A signal that comes before the call sets its own handler reaches
        // onHostSignal.
        std::atomic<bool> firstReturned{false};
        std::thread       interrupter([&firstReturned] {
            while (!firstReturned.load()) {
                std::raise(SIGINT);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
        const Call        first = callRunGraph({"--graph", assetPath("source_to_sink.yaml")});
        firstReturned.store(true);
        interrupter.join();
        expect(eq(first.exitCode, 0)) << first.output;
        expect(first.output.contains("rungraph: the graph was stopped before it ended")) << "SIGINT stopped the endless graph" << first.output;

        const SignalHandler interruptAfter = std::signal(SIGINT, onHostSignal);
        const SignalHandler terminateAfter = std::signal(SIGTERM, onHostSignal);
        expect(interruptAfter == onHostSignal) << "the SIGINT handler the call replaced is back";
        expect(terminateAfter == onHostSignal) << "the SIGTERM handler the call replaced is back";

        const Call second = callRunGraph({"--graph", assetPath("source_to_sink.yaml"), "--set", "source.event_count=100"});
        expect(eq(second.exitCode, 0)) << second.output;
        expect(second.output.contains("rungraph: the graph ended on its own")) << "the signal to the first call does not stop the second" << second.output;
    };

    // Tested in process rather than through qa_RunGraph's popen() launcher, because cmd.exe on Windows ends the
    // command line at the newline: gnuradio/gnuradio4-core#257
    "a --set whose value holds a second key is refused"_test = [] {
        const Call schedulerSetting = callRunGraph({"--graph", "unread.yaml", "--set", "timeout_ms=10\nno_such_setting: 1"});
        expect(eq(schedulerSetting.exitCode, 2)) << schedulerSetting.output;
        expect(schedulerSetting.output.contains("the value of --set timeout_ms holds more than one key")) << schedulerSetting.output;
        expect(!schedulerSetting.output.contains("no_such_setting")) << "the second key never reaches the scheduler" << schedulerSetting.output;
        expect(!schedulerSetting.output.contains("unread.yaml")) << "the refusal comes before the graph is read" << schedulerSetting.output;

        const Call blockSetting = callRunGraph({"--graph", "unread.yaml", "--set", "src.count=1\nother: 2"});
        expect(eq(blockSetting.exitCode, 2)) << blockSetting.output;
        expect(blockSetting.output.contains("the value of --set count holds more than one key")) << blockSetting.output;
        expect(!blockSetting.output.contains("unread.yaml")) << blockSetting.output;
    };
};
