#include <boost/ut.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <fcntl.h>
#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

namespace {
// the few descriptor calls these captures need, under the names each CRT gives them
#if defined(_WIN32)
constexpr int kStdErrFd = 2;
inline int    duplicateFd(int fd) { return ::_dup(fd); }
inline int    replaceFd(int fd, int with) { return ::_dup2(fd, with); }
inline int    closeFd(int fd) { return ::_close(fd); }
inline int    currentProcessId() { return ::_getpid(); }
inline int    openTruncatedForWrite(const std::filesystem::path& file) { return ::_wopen(file.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IWRITE); }
#else
constexpr int kStdErrFd = STDERR_FILENO;
inline int    duplicateFd(int fd) { return ::dup(fd); }
inline int    replaceFd(int fd, int with) { return ::dup2(fd, with); }
inline int    closeFd(int fd) { return ::close(fd); }
inline int    currentProcessId() { return ::getpid(); }
inline int    openTruncatedForWrite(const std::filesystem::path& file) { return ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600); }
#endif
} // namespace

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

/**
 * @brief The diagnostic for a block that reports success without making progress.
 *
 * A processBulk() that returns OK while consuming and publishing nothing leaves the scheduler with no reason to stop
 * and no reason to wait, so the graph spins at full speed and produces nothing. The framework does not break that
 * cycle - it only names the block once the cycle has lasted about a second.
 * The blocks below are the shapes a work call can take: stuck, out of output space, out of
 * input, and the two Async-input variants of stuck and productive; only the stuck shapes may be reported.
 *
 * The Async pair also pins the performed-work accounting: an Async port moves nothing without an explicit
 * span request, so a block whose only input is Async and which requests nothing has performed no work,
 * however its status reads. Misaccounting that as work both masks this diagnostic and pins the
 * scheduler's idle back-off and park off, which turns an idle graph into a spinning one.
 */

namespace qa_block_diagnostics {

using namespace gr;

inline constexpr auto kReportDeadline = std::chrono::seconds(4);

/// stderr redirected into a file for the duration of a run, so that the run's own diagnostics can be read back
struct StderrCapture {
    std::filesystem::path path = std::filesystem::temp_directory_path() / std::format("qa_BlockDiagnostics.{}.err", currentProcessId());

    int _savedFd = -1;

    StderrCapture() {
        std::fflush(stderr);
        _savedFd            = duplicateFd(kStdErrFd);
        const int captureFd = openTruncatedForWrite(path);
        replaceFd(captureFd, kStdErrFd);
        closeFd(captureFd);
    }

    StderrCapture(const StderrCapture&)            = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    ~StderrCapture() {
        std::fflush(stderr);
        replaceFd(_savedFd, kStdErrFd);
        closeFd(_savedFd);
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

struct EndlessSource : Block<EndlessSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndlessSource, out);

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        const std::size_t n = outSpan.size();
        if (n == 0UZ) {
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < n; ++i) {
            outSpan[i] = 1.f;
        }
        outSpan.publish(n);
        return work::Status::OK;
    }
};

/// the defect under diagnosis: success reported for a work call that touched neither side
struct NeverProgresses : Block<NeverProgresses> {
    PortIn<float>  in;
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(NeverProgresses, in, out);

    std::size_t nWorkCalls = 0UZ;

    work::Status processBulk(InputSpanLike auto& inSpan, OutputSpanLike auto& outSpan) {
        nWorkCalls++;
        std::ignore = inSpan.consume(0UZ);
        outSpan.publish(0UZ);
        return work::Status::OK;
    }
};

struct DiscardingSink : Block<DiscardingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(DiscardingSink, in);

    std::size_t nWorkCalls = 0UZ;

    work::Status processBulk(InputSpanLike auto& inSpan) {
        nWorkCalls++;
        std::ignore = inSpan.consume(inSpan.size());
        return work::Status::OK;
    }
};

struct CountingCopy : Block<CountingCopy> {
    PortIn<float>  in;
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(CountingCopy, in, out);

    std::size_t nWorkCalls = 0UZ;

    work::Status processBulk(std::span<const float> inSpan, std::span<float> outSpan) {
        nWorkCalls++;
        std::ranges::copy(inSpan, outSpan.begin());
        return work::Status::OK;
    }
};

/// the same defect behind an Async port, where no sync port constrains the processed count
struct AsyncStuckSink : Block<AsyncStuckSink> {
    PortIn<float, Async> in;

    GR_MAKE_REFLECTABLE(AsyncStuckSink, in);

    std::size_t nWorkCalls = 0UZ;

    work::Status processBulk(InputSpanLike auto& inSpan) {
        nWorkCalls++;
        std::ignore = inSpan.consume(0UZ);
        return work::Status::OK;
    }
};

/// the productive Async counterpart: explicit consumption is the work record
struct AsyncDiscardingSink : Block<AsyncDiscardingSink> {
    PortIn<float, Async> in;

    GR_MAKE_REFLECTABLE(AsyncDiscardingSink, in);

    std::size_t nWorkCalls = 0UZ;
    std::size_t nConsumed  = 0UZ;

    work::Status processBulk(InputSpanLike auto& inSpan) {
        nWorkCalls++;
        nConsumed += inSpan.size();
        std::ignore = inSpan.consume(inSpan.size());
        return work::Status::OK;
    }
};

} // namespace qa_block_diagnostics

const boost::ut::suite<"block diagnostics"> _blockDiagnostics = [] {
    using namespace boost::ut;
    using namespace qa_block_diagnostics;

    "a refused output reservation never reaches processBulk"_test = [] {
        StderrCapture capture;

        PortOut<float> upstream;
        PortIn<float>  downstream;
        CountingCopy   block;

        expect(upstream.connect(block.in).has_value());
        expect(block.out.connect(downstream).has_value());
        block.init(std::make_shared<gr::Sequence>());

        {
            auto input = upstream.reserve<SpanReleasePolicy::ProcessAll>(4UZ);
            std::ranges::fill(input, 1.0f);
        }

        // Deliberately stale the block's private cache, then fill the ring before work() reserves it.
        // This is fault injection for the dispatch boundary, not a scheduler-reachable interleaving
        // for the single-producer stream ring.
        const std::size_t capacity = block.outputStreamCache.maxSyncAvailable();
        {
            auto occupied = block.out.reserve<SpanReleasePolicy::ProcessAll>(capacity);
            std::ranges::fill(occupied, 2.0f);
        }
        const auto result = block.work(4UZ);

        expect(result.status == work::Status::INSUFFICIENT_OUTPUT_ITEMS);
        expect(eq(result.performed_work, 0UZ));
        expect(eq(block.nWorkCalls, 0UZ)) << "user code is not called with a refused span";
        expect(eq(block.in.streamReader().position(), 0UZ)) << "input is retained for the retry";

        const std::string reported = capture.text();
        expect(reported.contains(std::string_view(block.unique_name))) << std::format("the refusal report must name the block, got: {}", reported);
        expect(reported.contains("INSUFFICIENT_OUTPUT_ITEMS")) << std::format("the refusal report must name the returned status, got: {}", reported);

        {
            auto occupied = downstream.get<SpanReleasePolicy::ProcessAll>(capacity);
            expect(eq(occupied.size(), capacity));
        }

        std::ignore = block.outputStreamCache.maxSyncAvailable();
        {
            auto occupied = block.out.reserve<SpanReleasePolicy::ProcessAll>(capacity);
            std::ranges::fill(occupied, 2.0f);
        }
        const auto refusedAgain = block.work(4UZ);
        expect(refusedAgain.status == work::Status::INSUFFICIENT_OUTPUT_ITEMS);
        expect(eq(static_cast<std::size_t>(std::ranges::count(capture.text(), '\n')), 1UZ)) << std::format("one line is reported per affected block, got: {}", capture.text());

        {
            auto occupied = downstream.get<SpanReleasePolicy::ProcessAll>(capacity);
            expect(eq(occupied.size(), capacity));
        }

        const auto retried = block.work(4UZ);
        expect(retried.status == work::Status::OK);
        expect(eq(block.nWorkCalls, 1UZ));
        expect(eq(block.in.streamReader().position(), 4UZ));
        expect(eq(downstream.streamReader().available(), 4UZ));
    };

    "a block that returns OK without progress is named on stderr, once, while the graph keeps spinning"_test = [] {
        StderrCapture capture;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<EndlessSource>();
        auto&     stuck  = flow.emplaceBlock<NeverProgresses>();
        auto&     sink   = flow.emplaceBlock<DiscardingSink>();
        expect(flow.connect<"out", "in">(source, stuck).has_value());
        expect(flow.connect<"out", "in">(stuck, sink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::jthread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });

        const auto  deadline = std::chrono::steady_clock::now() + kReportDeadline;
        std::string reported;
        while (!reported.contains('\n') && std::chrono::steady_clock::now() < deadline) { // stderr may write a line in pieces
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            reported = capture.text();
        }
        const bool keptSpinning = gr::lifecycle::isActive(scheduler.state());

        scheduler.requestStop();
        runner.join();

        expect(!reported.empty()) << "a graph stuck for a second must be reported";
        expect(reported.contains(std::string_view(stuck.unique_name))) << std::format("the report must name the stuck block, got: {}", reported);
        expect(!reported.contains(std::string_view(source.unique_name))) << "INSUFFICIENT_OUTPUT_ITEMS is not a zero-progress OK";
        expect(!reported.contains(std::string_view(sink.unique_name))) << "a block the framework never dispatches is not stuck";
        expect(eq(static_cast<std::size_t>(std::ranges::count(reported, '\n')), 1UZ)) << std::format("one line per stuck episode, not one per work call, got: {}", reported);

        expect(keptSpinning) << "diagnose only: the report must not stop the graph";
        expect(gt(stuck.nWorkCalls, 1UZ)) << "the block must be dispatched throughout, not parked";
        expect(eq(sink.nWorkCalls, 0UZ)) << "a sink without input is never dispatched, so it cannot be reported";
    };

    "a block whose only input is Async is reported when it returns OK requesting nothing"_test = [] {
        StderrCapture capture;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<EndlessSource>();
        auto&     stuck  = flow.emplaceBlock<AsyncStuckSink>();
        expect(flow.connect<"out", "in">(source, stuck).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::jthread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });

        const auto  deadline = std::chrono::steady_clock::now() + kReportDeadline;
        std::string reported;
        while (!reported.contains('\n') && std::chrono::steady_clock::now() < deadline) { // stderr may write a line in pieces
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            reported = capture.text();
        }
        const bool keptSpinning = gr::lifecycle::isActive(scheduler.state());

        scheduler.requestStop();
        runner.join();

        expect(!reported.empty()) << "an Async port constrains nothing, so its zero-request OK must still be seen as zero progress";
        expect(reported.contains(std::string_view(stuck.unique_name))) << std::format("the report must name the stuck Async sink, got: {}", reported);
        expect(keptSpinning) << "diagnose only: the report must not stop the graph";
        expect(gt(stuck.nWorkCalls, 1UZ)) << "the block must be dispatched throughout, not parked";
    };

    "an Async sink that consumes what it is offered is doing work and is never reported"_test = [] {
        StderrCapture capture;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<EndlessSource>();
        auto&     sink   = flow.emplaceBlock<AsyncDiscardingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::jthread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(1600)); // past the one-second reporting threshold
        const std::string reported = capture.text();

        scheduler.requestStop();
        runner.join();

        expect(reported.empty()) << std::format("explicit Async consumption is performed work, not a stuck block, got: {}", reported);
        expect(gt(sink.nConsumed, 0UZ)) << "the sink must actually have consumed samples for this scenario to prove anything";
    };
};
