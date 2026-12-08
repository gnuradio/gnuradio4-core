#include <boost/ut.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/BlockingSync.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/LifeCycle.hpp>
#include <gnuradio-4.0/Message.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include "build_configure.hpp"
#include "plugins/cross_object_scheduler.hpp"

namespace qa_sched {

// isBlocking() keeps the scheduler from moving this block to PAUSED itself, so it settles in
// REQUESTED_PAUSE and must be able to leave it
struct BlockingSource : gr::Block<BlockingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(BlockingSource, out);

    [[nodiscard]] constexpr bool isBlocking() const noexcept { return true; }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct CountingSink : gr::Block<CountingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    std::size_t _nReceived  = 0UZ;
    int         _nStopCalls = 0;

    void stop() { _nStopCalls++; }

    void processOne(float) { _nReceived++; }
};

// takes int16 samples. An edge recorded by port names from a float output reaches this input and cannot connect.
struct Int16Sink : gr::Block<Int16Sink> {
    gr::PortIn<std::int16_t> in;

    GR_MAKE_REFLECTABLE(Int16Sink, in);

    std::size_t _nReceived = 0UZ;

    void processOne(std::int16_t) { _nReceived++; }
};

constexpr std::size_t kSamplesBeforeTerminal = 32UZ;

// returns DONE without an external stop request, so finaliseIO() must route the DONE path through REQUESTED_STOP
struct DoneSource : gr::Block<DoneSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(DoneSource, out);

    int         _nStopCalls = 0;
    std::size_t _nEmitted   = 0UZ;

    void stop() { _nStopCalls++; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_nEmitted >= kSamplesBeforeTerminal) {
            outSpan.publish(0UZ);
            return gr::work::Status::DONE;
        }
        const std::size_t nPublish = std::min(outSpan.size(), 8UZ);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

struct FailingSource : gr::Block<FailingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(FailingSource, out);

    int         _nStopCalls = 0;
    std::size_t _nEmitted   = 0UZ;

    void stop() { _nStopCalls++; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_nEmitted >= kSamplesBeforeTerminal) {
            outSpan.publish(0UZ);
            return gr::work::Status::ERROR;
        }
        const std::size_t nPublish = std::min(outSpan.size(), 8UZ);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

// a source whose device is absent: start() throws, so the block lands in ERROR before one sample moves
struct ThrowingStartSource : gr::Block<ThrowingStartSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(ThrowingStartSource, out);

    std::size_t _nEmitted = 0UZ;

    void start() { throw gr::exception("the device refused to open"); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        _nEmitted += outSpan.size();
        outSpan.publish(outSpan.size());
        return gr::work::Status::OK;
    }
};

// a source whose device opens only once it is plugged in. start() throws until then. An open device delivers a
// bounded stream.
struct PluggableSource : gr::Block<PluggableSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(PluggableSource, out);

    bool        _pluggedIn = false;
    std::size_t _nEmitted  = 0UZ;

    void start() {
        if (!_pluggedIn) {
            throw gr::exception("the device is not plugged in");
        }
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_nEmitted >= kSamplesBeforeTerminal) {
            outSpan.publish(0UZ);
            return gr::work::Status::DONE;
        }
        const std::size_t nPublish = std::min(outSpan.size(), 8UZ);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

// a sink whose device is slow to open. start() returns once gSlowStartReleased is set
inline std::atomic<bool> gSlowStartEntered{false};
inline std::atomic<bool> gSlowStartReleased{false};

struct SlowStartSink : gr::Block<SlowStartSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(SlowStartSink, in);

    std::atomic<std::size_t> _nReceived{0UZ};

    void start() {
        gSlowStartEntered.store(true, std::memory_order_release);
        gSlowStartReleased.wait(false, std::memory_order_acquire);
    }

    void processOne(float) { _nReceived.fetch_add(1UZ, std::memory_order_relaxed); }
};

// a source whose device delivers a bounded stream from the first work() call on. The device keeps no sample: those it
// delivers before the graph's slow device is open are lost.
struct LiveSource : gr::Block<LiveSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(LiveSource, out);

    std::size_t              _nDelivered = 0UZ;
    std::atomic<std::size_t> _nLost{0UZ};

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t nDelivered = std::min(outSpan.size(), kSamplesBeforeTerminal - _nDelivered);
        const bool        taken      = gSlowStartReleased.load(std::memory_order_acquire);
        _nDelivered += nDelivered;
        outSpan.publish(taken ? nDelivered : 0UZ);
        if (!taken) {
            _nLost.fetch_add(nDelivered, std::memory_order_release);
        }
        return gr::work::Status::OK;
    }
};

// a source whose device is named by a setting it cannot resolve: applySettings() throws while the graph
// is built, which is the user code Block::init() runs
struct ThrowingInitSource : gr::Block<ThrowingInitSource> {
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<std::string> device_name = "";

        GR_MAKE_REFLECTABLE(Settings, device_name);
    } settings;

    GR_MAKE_REFLECTABLE(ThrowingInitSource, out, settings);

    void applySettings([[maybe_unused]] const Settings& s) { throw gr::exception("the device is not registered"); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return gr::work::Status::DONE;
    }
};

// the start() hooks of RaceSource blocks, observed from the thread that starts the run
inline std::atomic<int> gStartHooks{0};

struct RaceSource : gr::Block<RaceSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(RaceSource, out);

    void start() {
        gStartHooks.fetch_add(1, std::memory_order_release);
        gStartHooks.notify_all();
    }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct SelfStoppingSource : gr::Block<SelfStoppingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SelfStoppingSource, out);

    int         _nStopCalls = 0;
    std::size_t _nEmitted   = 0UZ;

    void stop() { _nStopCalls++; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_nEmitted >= kSamplesBeforeTerminal) {
            outSpan.publish(0UZ);
            this->requestStop();
            return gr::work::Status::OK;
        }
        const std::size_t nPublish = std::min(outSpan.size(), 8UZ);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

// produces nothing until gSourceGate opens, then a bounded stream. The gate is read before the call is
// counted, so a test that flips the gate after seeing a call knows that call ran gated
inline std::atomic<bool>        gSourceGate{false};
inline std::atomic<std::size_t> gGatedSourceCalls{0UZ};

struct GatedSource : gr::Block<GatedSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(GatedSource, out);

    std::size_t _nEmitted = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const bool open = gSourceGate.load(std::memory_order_acquire);
        gGatedSourceCalls.fetch_add(1UZ, std::memory_order_release);
        gGatedSourceCalls.notify_all();
        if (!open) {
            outSpan.publish(0UZ);
            return gr::work::Status::OK;
        }
        if (_nEmitted >= kSamplesBeforeTerminal) {
            outSpan.publish(0UZ);
            return gr::work::Status::DONE;
        }
        const std::size_t nPublish = std::min(outSpan.size(), 8UZ);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

constexpr std::size_t kEndingSamples = 16UZ;

// Publishes kEndingSamples on its first call and nothing on its second. Its third call publishes kEndingSamples more
// and returns DONE.
struct EndingSource : gr::Block<EndingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndingSource, out);

    std::size_t _nCalls = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        ++_nCalls;
        if (_nCalls == 2UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        const std::size_t nPublish = std::min(outSpan.size(), kEndingSamples);
        for (std::size_t i = 0UZ; i < nPublish; ++i) {
            outSpan[i] = 1.0f;
        }
        outSpan.publish(nPublish);
        return _nCalls == 1UZ ? gr::work::Status::OK : gr::work::Status::DONE;
    }
};

struct EndlessSource : gr::Block<EndlessSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndlessSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

// publishes one sample for each release and nothing in between. Its graph makes no progress until the test releases a sample.
struct ReleasedSource : gr::Block<ReleasedSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(ReleasedSource, out);

    std::atomic<std::size_t>* _nReleased = nullptr;
    std::atomic<std::size_t>  _nWorkCalls{0UZ};

    // counts every call, the calls that publish nothing included
    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max()) noexcept {
        _nWorkCalls.fetch_add(1UZ, std::memory_order_relaxed);
        return gr::Block<ReleasedSource>::work(requestedWork);
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (outSpan.size() == 0UZ || _nReleased == nullptr || _nReleased->load(std::memory_order_acquire) == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        _nReleased->fetch_sub(1UZ, std::memory_order_acq_rel);
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        return gr::work::Status::OK;
    }
};

// only this block ends the stream, so a job list that never gets a thread hangs the graph
struct StoppingSink : gr::Block<StoppingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(StoppingSink, in);

    std::size_t _nReceived = 0UZ;

    void processOne(float) {
        if (++_nReceived >= kSamplesBeforeTerminal) {
            this->requestStop();
        }
    }
};

// holds one thread of a two-thread pool for as long as it is alive
struct PoolOccupier {
    std::atomic<bool> _running{false};
    std::atomic<bool> _release{false};
    std::atomic<bool> _returned{false};

    explicit PoolOccupier(gr::thread_pool::TaskExecutor& pool) {
        pool.execute([this] {
            _running.store(true, std::memory_order_release);
            _running.notify_all();
            _release.wait(false, std::memory_order_acquire);
            _returned.store(true, std::memory_order_release);
            _returned.notify_all();
        });
        _running.wait(false, std::memory_order_acquire);
    }

    ~PoolOccupier() {
        _release.store(true, std::memory_order_release);
        _release.notify_all();
        _returned.wait(false, std::memory_order_acquire);
    }

    PoolOccupier(const PoolOccupier&)            = delete;
    PoolOccupier& operator=(const PoolOccupier&) = delete;
};

using TestScheduler     = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>;
using SerialScheduler   = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded>;
using BlockingScheduler = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded_blocking>;

// samples the adopted sub-scheduler's graph has moved, observed from outside its thread
inline std::atomic<std::size_t> gSubSchedulerSamples{0UZ};

struct SharedCountingSink : gr::Block<SharedCountingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(SharedCountingSink, in);

    void processOne(float) { gSubSchedulerSamples.fetch_add(1UZ, std::memory_order_relaxed); }
};

// samples a graph has moved, read by the test while the run goes on
inline std::atomic<std::size_t> gObservedSamples{0UZ};

struct ObservedSink : gr::Block<ObservedSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(ObservedSink, in);

    void processOne(float) { gObservedSamples.fetch_add(1UZ, std::memory_order_relaxed); }
};

// runs a test-supplied action in its stop() hook, on the thread that requested the stop
struct StopActionSink : gr::Block<StopActionSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(StopActionSink, in);

    std::function<void()> _onStop;
    int                   _nStopCalls = 0;

    void stop() {
        if (_onStop) {
            _onStop();
        }
        _nStopCalls++;
    }

    void processOne(float) { gObservedSamples.fetch_add(1UZ, std::memory_order_relaxed); }
};

// adoptBlock is the scheduler's entry point for a block added to an already running graph. A message handler calls it
// on a worker inside processScheduledMessages(), which also forwards the children's messages to msgOut. The test calls
// it from its own thread and reports a refused adoption on msgOut under "adoptBlock", as a reply carries it. The
// wrapper holds the same flag as processScheduledMessages(). That report and a worker's forwarding then never use
// msgOut's single writer at once
struct AdoptingScheduler : TestScheduler {
    using TestScheduler::TestScheduler;

    void adoptBlock(const std::shared_ptr<gr::BlockModel>& newBlock) {
        while (std::atomic_flag_test_and_set_explicit(&this->_processingScheduledMessages, std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        if (auto adopted = TestScheduler::adoptBlock(newBlock); !adopted) {
            this->emitErrorMessage("adoptBlock", adopted.error());
        }
        std::atomic_flag_clear_explicit(&this->_processingScheduledMessages, std::memory_order_release);
    }

    [[nodiscard]] std::size_t nWorkersStarted() { return gr::atomic_ref(this->_nWorkersStarted).load_acquire(); }
};

template<typename TScheduler>
[[nodiscard]] std::shared_ptr<gr::SchedulerWrapper<TScheduler>> makeSubScheduler(std::string_view poolName) {
    using namespace boost::ut;

    gr::Graph innerFlow;
    auto&     innerSource = innerFlow.emplaceBlock<EndlessSource>();
    auto&     innerSink   = innerFlow.emplaceBlock<SharedCountingSink>();
    expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());

    auto inner = std::make_shared<gr::SchedulerWrapper<TScheduler>>(gr::property_map{{"poolName", std::string(poolName)}});
    inner->setGraph(std::move(innerFlow));
    return inner;
}

// an error message carries no property map, so a failed endpoint is told apart from a reply by its data alone
[[nodiscard]] std::string awaitErrorMessage(gr::MsgPortIn& port, std::string_view endpoint, std::size_t nAttempts = 2000UZ) {
    for (std::size_t i = 0UZ; i < nAttempts; ++i) {
        auto messages = port.streamReader().get();
        for (const gr::Message& message : messages) {
            if (message.endpoint == endpoint && !message.data.has_value()) {
                std::string text = message.data.error().message;
                std::ignore      = messages.consume(messages.size());
                return text;
            }
        }
        std::ignore = messages.consume(messages.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {};
}

// reads the scheduler's wake count. With no message sent and no lifecycle change, only the watchdog advances it: once
// per period in which the graph makes no progress
template<typename TScheduler>
struct WakeProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] std::size_t nWakes() const { return this->_wake->value(); }
};

// reads the pool the scheduler dispatches its workers on
template<typename TScheduler>
struct PoolProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] std::string poolInUse() const { return std::string(this->_pool->name()); }
};

// takes every message waiting on a port and counts the watchdog's stall reports among them
struct StallReports {
    std::size_t count       = 0UZ;
    std::size_t lastPeriods = 0UZ; // stalled periods the latest report names
    std::string serviceName{};     // when set, only the reports of the scheduler of this name count

    void take(gr::MsgPortIn& port) {
        auto messages = port.streamReader().get();
        for (const gr::Message& message : messages) {
            if (message.endpoint == "watchdog" && message.cmd == gr::message::Command::Notify && message.data.has_value() && (serviceName.empty() || message.serviceName == serviceName)) {
                ++count;
                lastPeriods = message.data->at("stalled_periods").value_or<gr::Size_t>(0U);
            }
        }
        std::ignore = messages.consume(messages.size());
    }
};

[[nodiscard]] gr::Graph makeGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<BlockingSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

[[nodiscard]] gr::Graph makeEndlessGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<EndlessSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

[[nodiscard]] bool awaitState(const TestScheduler& scheduler, gr::lifecycle::State expected) {
    for (std::size_t i = 0UZ; i < 2000UZ; ++i) {
        if (scheduler.state() == expected) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

constexpr gr::Size_t kShortStartLimitMs = 1000U; // a watchdog_timeout that a slow start outlasts

constexpr auto kEventBound = std::chrono::seconds(5);

template<typename TPredicate>
[[nodiscard]] bool awaitCondition(TPredicate satisfied, std::chrono::milliseconds bound = kEventBound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (!satisfied()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

[[nodiscard]] bool awaitObservedSamplesAbove(std::size_t nSamples) {
    return awaitCondition([nSamples] { return gObservedSamples.load(std::memory_order_relaxed) > nSamples; });
}

// runAndWait() on its own thread with a deadline, so a stop that fails to take fails the assertion
// instead of hanging ctest; `duringStartup` runs on the caller's thread the moment the runner exists. A given
// `result` receives what runAndWait() returned
template<typename TScheduler, typename TDuringStartup>
[[nodiscard]] bool runAndWaitWithin(TScheduler& scheduler, std::chrono::milliseconds bound, TDuringStartup duringStartup, std::expected<void, gr::Error>* result = nullptr) {
    std::mutex              mutex;
    std::condition_variable finished;
    bool                    returned = false;

    std::thread runner([&scheduler, &mutex, &finished, &returned, result] {
        std::expected<void, gr::Error> outcome = scheduler.runAndWait();
        if (result != nullptr) {
            *result = std::move(outcome);
        }
        {
            std::lock_guard lock(mutex);
            returned = true;
        }
        finished.notify_one();
    });
    duringStartup();

    bool inTime = false;
    {
        std::unique_lock lock(mutex);
        inTime = finished.wait_for(lock, bound, [&returned] { return returned; });
    }
    if (!inTime) {
        scheduler.requestStop(); // release the run loop that the lost stop left behind
    }
    runner.join();
    return inTime;
}

template<typename TScheduler>
[[nodiscard]] bool runAndWaitWithin(TScheduler& scheduler, std::chrono::milliseconds bound) {
    return runAndWaitWithin(scheduler, bound, [] {});
}

// stops the scheduler of a finite graph through `stopBeforeEntry` and then calls runAndWait(). A stop completed before
// runAndWait() is entered belongs to no run, and runAndWait() runs the graph to its end.
template<typename TStop>
void expectRunAfterStopBeforeEntry(TStop stopBeforeEntry) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<DoneSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    BlockingScheduler scheduler;
    expect(scheduler.exchange(std::move(flow)).has_value());
    stopBeforeEntry(scheduler);

    std::expected<void, gr::Error> result;
    expect(runAndWaitWithin(scheduler, kEventBound, [] {}, &result)) << "runAndWait() did not finish the finite graph";
    expect(result.has_value()) << "the run after the stop must succeed";
    expect(eq(sink._nReceived, kSamplesBeforeTerminal)) << "a stop completed before runAndWait() was entered must not cancel its run";
    expect(scheduler.state() == STOPPED) << "the run must end STOPPED";
}

constexpr std::string_view kOccupiedPoolName = "qa_occupied_cpu";
constexpr std::string_view kAdoptionPoolName = "qa_adoption_cpu";

// a pool that the manager holds under its name while the case runs. At the end of the case the name resolves to the
// default CPU pool, and the pool's threads end once no scheduler holds the pool. A WebAssembly build runs a fixed number
// of threads in the whole program. A case therefore keeps its threads only while it runs.
template<typename TPool>
struct NamedPool {
    std::string            name;
    std::shared_ptr<TPool> pool;

    NamedPool(std::string_view poolName, std::shared_ptr<TPool> namedPool) : name(poolName), pool(std::move(namedPool)) { gr::thread_pool::Manager::instance().replacePool(name, pool); }
    NamedPool(const NamedPool&)            = delete;
    NamedPool& operator=(const NamedPool&) = delete;
    ~NamedPool() { gr::thread_pool::Manager::instance().replacePool(name, gr::thread_pool::Manager::defaultCpuPool()); }

    TPool& operator*() const { return *pool; }
    TPool* operator->() const { return pool.get(); }
};

// a pool of fixed size, held under its name while the case runs
[[nodiscard]] NamedPool<gr::thread_pool::TaskExecutor> fixedPool(std::string_view name, std::uint32_t nThreads) { return {name, std::make_shared<gr::thread_pool::ThreadPoolWrapper>(std::make_unique<gr::thread_pool::BasicThreadPool>(name, gr::thread_pool::TaskType::CPU_BOUND, nThreads, nThreads), "CPU")}; }

[[nodiscard]] NamedPool<gr::thread_pool::TaskExecutor> twoThreadPool() { return fixedPool(kOccupiedPoolName, 2U); }

void startAndPause(TestScheduler& scheduler) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    expect(scheduler.exchange(makeGraph()).has_value());
    expect(scheduler.changeStateTo(INITIALISED).has_value());
    expect(scheduler.changeStateTo(RUNNING).has_value());
    expect(awaitState(scheduler, RUNNING)) << "scheduler did not reach RUNNING";

    expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
    expect(awaitState(scheduler, PAUSED)) << "scheduler did not reach PAUSED";
}

// set by a failing block when its work() call starts. The test requests the stop once it reads true
inline std::atomic<bool> gInsideWork{false};
// the lifecycle state a failing block read when it failed. IDLE means the block has not failed
inline std::atomic<gr::lifecycle::State> gStateAtFailure{gr::lifecycle::State::IDLE};

constexpr std::string_view kFlushFailure = "the device could not flush its last buffer";
constexpr std::string_view kRunFailure   = "the device stopped delivering samples";

// the run generation of the scheduler under test, which a stop advances before it reaches any block
inline std::function<std::size_t()> gRunGeneration;

template<typename TScheduler>
struct GenerationProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] std::size_t generation() { return gr::atomic_ref(this->_run.generation).load_acquire(); }
};

// waits inside work() until the stop begins and records the block's state. The block does not block: it sees the stop
// begin as a new run generation, and its stop() hook runs once the call has returned. A stop that never arrives leaves
// the recorded state at IDLE, and the case fails on it
inline void awaitStopInsideWork(const auto& block) {
    gInsideWork.store(true, std::memory_order_release);
    const std::size_t run = gRunGeneration();
    if (awaitCondition([run] { return gRunGeneration() != run; })) {
        gStateAtFailure.store(block.state(), std::memory_order_release);
    }
}

// a device that cannot flush on its way down. The processBulk() call during which the stop begins reports the failure
// and returns ERROR
struct FlushFailingSource : gr::Block<FlushFailingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(FlushFailingSource, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        awaitStopInsideWork(*this);
        this->emitErrorMessage("processBulk", kFlushFailure);
        return gr::work::Status::ERROR;
    }
};

// a device that fails while the graph runs. The first processBulk() call reports the failure and returns ERROR
struct RunningFailingSource : gr::Block<RunningFailingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(RunningFailingSource, out);

    int _nStopCalls = 0;

    void stop() { _nStopCalls++; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        gStateAtFailure.store(this->state(), std::memory_order_release);
        this->emitErrorMessage("processBulk", kRunFailure);
        return gr::work::Status::ERROR;
    }
};

struct StopInsideWorkResult {
    bool                           entered = false; // a block entered its work() call before the stop
    std::expected<void, gr::Error> outcome;
};

// runs the graph on its own thread and requests the stop once a block is inside its work() call
template<typename TScheduler>
[[nodiscard]] StopInsideWorkResult runAndStopInsideWork(GenerationProbe<TScheduler>& scheduler) {
    gRunGeneration = [&scheduler] { return scheduler.generation(); };
    gInsideWork.store(false, std::memory_order_release);
    gStateAtFailure.store(gr::lifecycle::State::IDLE, std::memory_order_release);
    std::expected<void, gr::Error> outcome;
    std::thread                    runner([&scheduler, &outcome] { outcome = scheduler.runAndWait(); });
    const bool                     entered = awaitCondition([] { return gInsideWork.load(std::memory_order_acquire); });
    std::ignore                            = scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP);
    runner.join();
    return {entered, outcome};
}

// the error messages taken from a port, as pairs of sender and text
struct ErrorReports {
    std::vector<std::pair<std::string, std::string>> errors;

    void take(gr::MsgPortIn& port) {
        auto messages = port.streamReader().get();
        for (const gr::Message& message : messages) {
            if (!message.data.has_value()) {
                errors.emplace_back(message.serviceName, message.data.error().message);
            }
        }
        std::ignore = messages.consume(messages.size());
    }

    [[nodiscard]] bool has(std::string_view sender, std::string_view text) const {
        return std::ranges::any_of(errors, [sender, text](const auto& error) { return error.first == sender && error.second.find(text) != std::string::npos; });
    }
};

// a FlushFailingSource feeding a counting sink, stopped during its work() call under scheduler TScheduler
template<typename TScheduler>
void expectErrorAfterStopFailsRun() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<FlushFailingSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    GenerationProbe<TScheduler> scheduler;
    gr::MsgPortIn               fromScheduler;
    expect(scheduler.msgOut.connect(fromScheduler).has_value());
    expect(scheduler.exchange(std::move(flow)).has_value());

    const auto [entered, outcome] = runAndStopInsideWork<TScheduler>(scheduler);
    expect(entered) << "the source never entered its work() call";
    expect(gStateAtFailure.load(std::memory_order_acquire) == RUNNING) << "the stop had not reached the source when it failed";
    expect(!outcome.has_value()) << "a run whose block failed while stopping is reported as a clean stop";
    if (!outcome.has_value()) {
        expect(outcome.error().message.find(kFlushFailure) != std::string::npos) << "the run's error carries what the block reported";
    }
    expect(scheduler.state() == STOPPED) << "the stop's STOPPED stays the scheduler's state";
    ErrorReports reports;
    reports.take(fromScheduler);
    expect(reports.has(source.unique_name, kFlushFailure)) << "the scheduler's message port carries the block's error";
    expect(reports.has(scheduler.unique_name, source.unique_name)) << "the scheduler reports the block that failed after the stop";
    expect(source.state() == STOPPED) << "the failing block completes the stop it was asked for";
}

// a source that fails before any stop, feeding a counting sink, under scheduler TScheduler
template<typename TScheduler>
void expectErrorWhileRunningEndsRun() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<RunningFailingSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    TScheduler    scheduler;
    gr::MsgPortIn fromScheduler;
    expect(scheduler.msgOut.connect(fromScheduler).has_value());
    expect(scheduler.exchange(std::move(flow)).has_value());

    gStateAtFailure.store(IDLE, std::memory_order_release);
    std::expected<void, gr::Error> outcome;
    expect(runAndWaitWithin(scheduler, kEventBound, [] {}, &outcome)) << "the failed run did not end";
    expect(gStateAtFailure.load(std::memory_order_acquire) == RUNNING) << "the source failed in another state";
    expect(!outcome.has_value()) << "a run whose block failed is reported as a success";
    if (!outcome.has_value()) {
        expect(outcome.error().message.find(kRunFailure) != std::string::npos) << "the run's error carries what the block reported";
    }
    expect(scheduler.state() == ERROR) << "the scheduler finishes in ERROR";
    ErrorReports reports;
    reports.take(fromScheduler);
    expect(reports.has(source.unique_name, kRunFailure)) << "the scheduler's message port carries the block's error";
    expect(source.state() == STOPPED) << "the failing block ends STOPPED";
    expect(eq(source._nStopCalls, 1)) << "the failing block's stop hook runs once";
    expect(eq(sink._nStopCalls, 1)) << "the scheduler stops the blocks torn down alongside the failing one";
}

// sends 64 notifications on its message port for every call that receives samples, which fills an undrained msgOut fast
struct NotifyingSink : gr::Block<NotifyingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(NotifyingSink, in);

    std::atomic<std::size_t> _nReceived{0UZ};

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        _nReceived.fetch_add(inSpan.size(), std::memory_order_relaxed);
        for (std::size_t i = 0UZ; i < 64UZ; ++i) {
            this->emitMessage("tick", {});
        }
        return gr::work::Status::OK;
    }
};

#ifdef GR_TEST_WITH_BLOCK_LIBRARY
constexpr std::string_view kLibrarySource    = "test::library_silent_source";
constexpr std::string_view kLibrarySink      = "test::library_quiet_sink";
constexpr std::string_view kLibraryScheduler = "test::cross_object_scheduler";

// loads the test's shared object of blocks and a scheduler once. The loader keeps an object that registered entries
// mapped after the loader is gone
[[nodiscard]] inline bool loadCrossObjectLibrary() {
    static const bool loaded = [] {
        const std::vector<std::string> directories{std::string(TESTS_BINARY_PATH) + "/cross_object_library"};
        gr::PluginLoader               loader(gr::globalBlockRegistry(), gr::globalSchedulerRegistry(), directories);
        return gr::globalBlockRegistry().contains(kLibrarySource) && gr::globalBlockRegistry().contains(kLibrarySink) && gr::globalSchedulerRegistry().contains(kLibraryScheduler);
    }();
    return loaded;
}

// work() calls and start() calls of ThreadMarkProbe, and the answers it got
inline std::atomic<std::size_t> gMarkWorkCalls{0UZ};
inline std::atomic<std::size_t> gMarkOwnWorkerCalls{0UZ};
inline std::atomic<std::size_t> gMarkStarts{0UZ};
inline std::atomic<bool>        gMarkFirstStartAdmitted{false};
inline std::atomic<bool>        gMarkRestartAdmitted{false};

// asks the scheduler that runs it, with this program's code, whether the calling thread is the scheduler's worker,
// and whether the scheduler admits a graph swap from the thread that starts the blocks
struct ThreadMarkProbe : gr::Block<ThreadMarkProbe> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(ThreadMarkProbe, out);

    gr::testing::CrossObjectScheduler* _scheduler = nullptr;

    void start() {
        const bool admitted = _scheduler->swapAllowedFromThisThread().has_value();
        (gMarkStarts.fetch_add(1UZ) == 0UZ ? gMarkFirstStartAdmitted : gMarkRestartAdmitted).store(admitted);
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_scheduler->isOnOwnWorkerThread()) {
            gMarkOwnWorkerCalls.fetch_add(1UZ);
        }
        gMarkWorkCalls.fetch_add(1UZ);
        outSpan.publish(0UZ);
        return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }
};
#endif

constexpr std::string_view kOverlapPoolName = "qa_overlap_cpu";

// the calls of an interpolator and of the sink it feeds, each on a thread of its own
struct OverlapProbe {
    std::atomic<bool>        sinkInCall{false};   // the sink holds a call
    std::atomic<bool>        writerInCall{false}; // the interpolator wrote during such a call
    std::atomic<std::size_t> nRead{0UZ};          // the samples of the sink's finished calls
};

struct OverlapSource : gr::Block<OverlapSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OverlapSource, out);

    std::size_t _nLeft = 1UZ << 17U;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t nPublish = std::min(outSpan.size(), _nLeft);
        std::ranges::fill_n(outSpan.begin(), static_cast<std::ptrdiff_t>(nPublish), 1.0f);
        outSpan.publish(nPublish);
        _nLeft -= nPublish;
        return _nLeft == 0UZ ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

// repeats each sample four times. It writes when the sink has read everything or holds a call.
struct OverlapInterpolator : gr::Block<OverlapInterpolator, gr::Resampling<1U, 4U, true>> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OverlapInterpolator, in, out);

    OverlapProbe* _probe    = nullptr;
    std::size_t   _nWritten = 0UZ;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        const bool sinkInCall = _probe->sinkInCall.load(std::memory_order_acquire);
        if (!sinkInCall && _nWritten > _probe->nRead.load(std::memory_order_acquire)) {
            std::ignore = inSpan.consume(0UZ);
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < outSpan.size(); ++i) {
            outSpan[i] = inSpan[i / 4UZ];
        }
        std::ignore = inSpan.consume(inSpan.size());
        outSpan.publish(outSpan.size());
        _nWritten += outSpan.size();
        if (sinkInCall) {
            _probe->writerInCall.store(true, std::memory_order_release);
        }
        return gr::work::Status::OK;
    }
};

// Holds a call until the interpolator writes. The bound ends the call when the interpolator has no room. The scheduler
// can call a block that waited without a limit, and one such write fills the ring. The sink therefore holds up to three
// calls.
struct OverlapSink : gr::Block<OverlapSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(OverlapSink, in);

    OverlapProbe* _probe      = nullptr;
    std::size_t   _nHeld      = 0UZ;
    bool          _overlapped = false;

    gr::work::Status processBulk(std::span<const float> inSpan) {
        if (!_overlapped && _nHeld < 3UZ) {
            ++_nHeld;
            _probe->sinkInCall.store(true, std::memory_order_release);
            _overlapped = awaitCondition([this] { return _probe->writerInCall.load(std::memory_order_acquire); });
            _probe->sinkInCall.store(false, std::memory_order_release);
        }
        _probe->nRead.fetch_add(inSpan.size(), std::memory_order_acq_rel);
        return gr::work::Status::OK;
    }
};

// takes 20000 samples a call and waits for them. Neither its ports nor its chunk size state that need.
struct BatchSink : gr::Block<BatchSink> {
    static constexpr std::size_t kBatch = 20000UZ;

    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(BatchSink, in);

    std::size_t _nReceived = 0UZ;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        if (inSpan.size() < kBatch) {
            std::ignore = inSpan.consume(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        std::ignore = inSpan.consume(kBatch);
        _nReceived += kBatch;
        return gr::work::Status::OK;
    }
};

// passes its samples on in the batches that it gets
struct BatchCopy : gr::Block<BatchCopy> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(BatchCopy, in, out);

    [[nodiscard]] constexpr float processOne(float sample) const noexcept { return sample; }
};

struct MinimumSink : gr::Block<MinimumSink> {
    gr::PortIn<float, gr::RequiredSamples<4096UZ>> in;

    GR_MAKE_REFLECTABLE(MinimumSink, in);

    std::size_t _nReceived = 0UZ;

    void processOne(float) { ++_nReceived; }
};

// a decimator by two whose output states a minimum
struct MinimumDecimator : gr::Block<MinimumDecimator, gr::Resampling<2U, 1U, true>> {
    gr::PortIn<float>                                in;
    gr::PortOut<float, gr::RequiredSamples<20000UZ>> out;

    GR_MAKE_REFLECTABLE(MinimumDecimator, in, out);

    std::size_t _largestCall = 0UZ;

    gr::work::Status processBulk(std::span<const float> inSpan, std::span<float> outSpan) {
        _largestCall = std::max(_largestCall, inSpan.size());
        std::ranges::fill(outSpan, 1.0f);
        return gr::work::Status::OK;
    }
};

} // namespace qa_sched

const boost::ut::suite<"scheduler pause lifecycle"> schedulerLifecycleTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a paused scheduler can be stopped and then destroyed"_test = [] {
        qa_sched::TestScheduler scheduler;
        qa_sched::startAndPause(scheduler);

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "scheduler did not reach STOPPED after a pause";
    };

    "a paused scheduler is destructible without a prior stop"_test = [] {
        qa_sched::TestScheduler scheduler;
        qa_sched::startAndPause(scheduler);
        // ~SchedulerBase() must request the stop itself; the workers are parked, not gone
    };

    "a paused scheduler resumes"_test = [] {
        qa_sched::TestScheduler scheduler;
        qa_sched::startAndPause(scheduler);

        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_sched::awaitState(scheduler, RUNNING)) << "scheduler did not resume";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "scheduler did not stop after resuming";
    };
};

const boost::ut::suite<"block stop hook on terminal paths"> stopHookTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a source that returns DONE runs its stop hook once"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::DoneSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(source._nStopCalls, 1)) << "stop() must run for a block that ends the stream itself";
        expect(source.state() == STOPPED);
        expect(eq(sink._nStopCalls, 1)) << "the downstream block stops via the end-of-stream tag";
        expect(gt(sink._nReceived, 0UZ));
    };

    "an init() that throws keeps the block out of the graph"_test = [] {
        gr::Graph   flow;
        std::string refusal;
        try {
            std::ignore = flow.emplaceBlock<qa_sched::ThrowingInitSource>(gr::property_map{{"name", std::string("device_source")}, {"device_name", std::string("absent")}});
        } catch (const gr::exception& e) {
            refusal = e.message;
        }
        expect(refusal.contains("block 'device_source'")) << "the refusal must name the block that failed to initialize: " << refusal;
        expect(refusal.contains("the device is not registered")) << "the refusal must carry what the settings hook threw: " << refusal;
        expect(flow.blocks().empty()) << "a block whose settings hook threw at its initialization joins the graph";
    };

    "an ordinary requestStop runs the stop hook once"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::SelfStoppingSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(source._nStopCalls, 1)) << "the REQUESTED_STOP path must not fire stop() a second time on the way to STOPPED";
        expect(eq(sink._nStopCalls, 1));
    };
};

const boost::ut::suite<"a block error while the scheduler stops"> errorWhileStoppingTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a processBulk() ERROR of a non-blocking block in the call the stop waits for fails the run"_test = [] {
        qa_sched::expectErrorAfterStopFailsRun<qa_sched::SerialScheduler>();
        qa_sched::expectErrorAfterStopFailsRun<qa_sched::BlockingScheduler>();
    };

    "a processBulk() ERROR before any stop ends the run in ERROR"_test = [] {
        qa_sched::expectErrorWhileRunningEndsRun<qa_sched::SerialScheduler>();
        qa_sched::expectErrorWhileRunningEndsRun<qa_sched::BlockingScheduler>();
    };
};

namespace qa_sched {

constexpr auto             kStageWait         = std::chrono::milliseconds(2000);
constexpr std::string_view kHookOrderPoolName = "qa_hook_order_cpu";

// shared by the eight blocks of a chain whose fourth block blocks in work(). The blocking stage waits in processOne()
// until its stop() or pause() hook runs, at most kStageWait. The source holds one work() call that it makes while the
// stage waits, until the stage's hook has run. Each block that does not block counts the stop() and pause() hooks that
// ran while it was inside processOne() or processBulk().
struct HookOrderProbe {
    std::mutex                         mutex;
    std::condition_variable            changed;
    bool                               stageWaits    = false;
    bool                               stageHookRan  = false;
    bool                               stageTimedOut = false; // the stage's wait ended at kStageWait
    bool                               sourceHeld    = false;
    std::array<std::atomic<bool>, 8UZ> inWork{};
    std::atomic<std::size_t>           nHooksDuringWork{0UZ};

    void hookRan(std::size_t index) {
        if (inWork[index].load(std::memory_order_acquire)) {
            nHooksDuringWork.fetch_add(1UZ, std::memory_order_relaxed);
        }
    }

    void endStageWait() {
        {
            std::lock_guard lock(mutex);
            stageHookRan = true;
        }
        changed.notify_all();
    }

    void stageWait() {
        std::unique_lock lock(mutex);
        if (stageHookRan || stageTimedOut) {
            return;
        }
        stageWaits    = true;
        stageTimedOut = !changed.wait_for(lock, kStageWait, [this] { return stageHookRan; });
    }

    void holdSourceWhileStageWaits() {
        std::unique_lock lock(mutex);
        if (!stageWaits || stageHookRan || sourceHeld) {
            return;
        }
        sourceHeld  = true;
        std::ignore = changed.wait_for(lock, kStageWait, [this] { return stageHookRan; });
    }

    [[nodiscard]] bool stageWaiting(bool withSourceHeld) {
        std::lock_guard lock(mutex);
        return stageWaits && !stageHookRan && (sourceHeld || !withSourceHeld);
    }
};

// one sample per work() call
struct HookOrderSource : gr::Block<HookOrderSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HookOrderSource, out);

    HookOrderProbe* _probe = nullptr;

    void stop() { _probe->hookRan(0UZ); }
    void pause() { _probe->hookRan(0UZ); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (outSpan.size() == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        _probe->inWork[0UZ].store(true, std::memory_order_release);
        _probe->holdSourceWhileStageWaits();
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        _probe->inWork[0UZ].store(false, std::memory_order_release);
        return gr::work::Status::OK;
    }
};

template<bool kBlocking>
struct HookOrderStage : gr::Block<HookOrderStage<kBlocking>> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HookOrderStage, in, out);

    HookOrderProbe* _probe = nullptr;
    std::size_t     _index = 0UZ;

    [[nodiscard]] constexpr bool isBlocking() const noexcept { return kBlocking; }

    void stop() { onHook(); }
    void pause() { onHook(); }

    [[nodiscard]] float processOne(float sample) const {
        if constexpr (kBlocking) {
            _probe->stageWait();
        } else {
            _probe->inWork[_index].store(true, std::memory_order_release);
            _probe->inWork[_index].store(false, std::memory_order_release);
        }
        return sample;
    }

    void onHook() const {
        if constexpr (kBlocking) {
            _probe->endStageWait();
        } else {
            _probe->hookRan(_index);
        }
    }
};

struct HookOrderSink : gr::Block<HookOrderSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(HookOrderSink, in);

    HookOrderProbe* _probe = nullptr;

    void stop() { _probe->hookRan(7UZ); }
    void pause() { _probe->hookRan(7UZ); }

    void processOne(float) const {
        _probe->inWork[7UZ].store(true, std::memory_order_release);
        _probe->inWork[7UZ].store(false, std::memory_order_release);
    }
};

// runs the chain source, two stages, the blocking stage, three stages and the sink under TScheduler, and sends
// `request` while the blocking stage waits. Under multi_threaded every block has a worker of its own, and the source is
// inside a held work() call when the request arrives. A pause is followed by a stop that ends the run.
template<typename TScheduler>
void expectBlockingHooksFirst(gr::lifecycle::State request) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;
    static constexpr bool kWorkerPerBlock = TScheduler::executionPolicy() == gr::scheduler::ExecutionPolicy::multi_threaded;

    auto           pool = fixedPool(kHookOrderPoolName, 8U);
    HookOrderProbe probe;
    gr::Graph      flow;
    auto&          source   = flow.emplaceBlock<HookOrderSource>();
    auto&          first    = flow.emplaceBlock<HookOrderStage<false>>();
    auto&          second   = flow.emplaceBlock<HookOrderStage<false>>();
    auto&          blocking = flow.emplaceBlock<HookOrderStage<true>>();
    auto&          fourth   = flow.emplaceBlock<HookOrderStage<false>>();
    auto&          fifth    = flow.emplaceBlock<HookOrderStage<false>>();
    auto&          sixth    = flow.emplaceBlock<HookOrderStage<false>>();
    auto&          sink     = flow.emplaceBlock<HookOrderSink>();
    source._probe           = &probe;
    sink._probe             = &probe;
    blocking._probe         = &probe;
    blocking._index         = 3UZ;
    for (auto [stage, index] : {std::pair{&first, 1UZ}, std::pair{&second, 2UZ}, std::pair{&fourth, 4UZ}, std::pair{&fifth, 5UZ}, std::pair{&sixth, 6UZ}}) {
        stage->_probe = &probe;
        stage->_index = index;
    }
    expect(flow.connect<"out", "in">(source, first).has_value());
    expect(flow.connect<"out", "in">(first, second).has_value());
    expect(flow.connect<"out", "in">(second, blocking).has_value());
    expect(flow.connect<"out", "in">(blocking, fourth).has_value());
    expect(flow.connect<"out", "in">(fourth, fifth).has_value());
    expect(flow.connect<"out", "in">(fifth, sixth).has_value());
    expect(flow.connect<"out", "in">(sixth, sink).has_value());

    TScheduler scheduler({{"poolName", std::string(kHookOrderPoolName)}});
    expect(scheduler.exchange(std::move(flow)).has_value());

    std::expected<void, gr::Error> result;
    const bool                     ended = runAndWaitWithin(
        scheduler, kEventBound,
        [&] {
            expect(awaitCondition([&probe] { return probe.stageWaiting(kWorkerPerBlock); })) << "the blocking stage did not wait, or the source made no work() call during the wait";
            expect(scheduler.changeStateTo(request).has_value());
            if (request == REQUESTED_PAUSE) {
                expect(awaitCondition([&scheduler] { return scheduler.state() == PAUSED; })) << "the scheduler did not pause";
                expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
            }
        },
        &result);
    expect(ended) << "the run did not end on the stop";
    expect(result.has_value()) << std::format("a stopped run must succeed, and the run under {} failed: {}", gr::meta::enumName(TScheduler::executionPolicy()).value_or(""), result.has_value() ? std::string() : result.error().message);
    expect(!probe.stageTimedOut) << "the blocking stage's hook must end its wait";
    expect(eq(probe.nHooksDuringWork.load(), 0UZ)) << "a hook of a block that does not block ran during its own work() call";
}

} // namespace qa_sched

const boost::ut::suite<"the order of a stop or a pause"> hookOrderTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop ends a blocking block's wait first and stops the other blocks between their work() calls"_test = [] {
        qa_sched::expectBlockingHooksFirst<qa_sched::TestScheduler>(REQUESTED_STOP);
        qa_sched::expectBlockingHooksFirst<qa_sched::SerialScheduler>(REQUESTED_STOP);
        qa_sched::expectBlockingHooksFirst<qa_sched::BlockingScheduler>(REQUESTED_STOP);
    };

    "a pause ends a blocking block's wait first and pauses the other blocks between their work() calls"_test = [] {
        qa_sched::expectBlockingHooksFirst<qa_sched::TestScheduler>(REQUESTED_PAUSE);
        qa_sched::expectBlockingHooksFirst<qa_sched::SerialScheduler>(REQUESTED_PAUSE);
        qa_sched::expectBlockingHooksFirst<qa_sched::BlockingScheduler>(REQUESTED_PAUSE);
    };
};

// a start that cannot complete spawns no worker, so the start itself ends the scheduler in ERROR and keeps the reason,
// whichever call started it
const boost::ut::suite<"a start that cannot complete"> failedStartTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a failed start ends in ERROR for a caller that starts the scheduler itself"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::ThrowingStartSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        std::ignore = scheduler.changeStateTo(RUNNING); // the start's outcome is read from the state

        expect(qa_sched::awaitCondition([&scheduler] { return !gr::lifecycle::isActive(scheduler.state()); })) << "a scheduler whose start could not complete still reads active";
        expect(scheduler.state() == ERROR) << "a start that could not complete must end the scheduler in ERROR";

        const std::optional<gr::Error> reason = scheduler.startError();
        expect(reason.has_value()) << "the scheduler must keep the reason its start could not complete";
        if (reason.has_value()) {
            expect(reason->message.find(std::string(source.unique_name)) != std::string::npos) << "the reason must name the block that failed to start";
            expect(reason->message.find("the device refused to open") != std::string::npos) << "the reason must carry what the start() hook threw";
        }
        expect(eq(source._nEmitted, 0UZ)) << "no sample moves through a block that refused to start";
        expect(eq(sink._nReceived, 0UZ));
    };

    "a sub-scheduler whose start fails inside its parent's start ends the parent in ERROR with the reason"_test = [] {
        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::ThrowingStartSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::CountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());

        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::TestScheduler>>();
        inner->setGraph(std::move(innerFlow));

        gr::Graph                             flow       = qa_sched::makeEndlessGraph();
        const std::shared_ptr<gr::BlockModel> innerBlock = flow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        const std::string                     innerName(innerBlock->uniqueName());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        std::ignore = scheduler.changeStateTo(RUNNING); // the start's outcome is read from the state

        expect(qa_sched::awaitCondition([&scheduler] { return !gr::lifecycle::isActive(scheduler.state()); })) << "a parent whose sub-scheduler could not start still reads active";
        expect(scheduler.state() == ERROR) << "a sub-scheduler's failed start must end its parent in ERROR";
        expect(innerBlock->state() == ERROR) << "the sub-scheduler's own start must have failed";

        const std::optional<gr::Error> reason = scheduler.startError();
        expect(reason.has_value()) << "the parent must keep the reason its start could not complete";
        if (reason.has_value()) {
            expect(reason->message.find(innerName) != std::string::npos) << "the reason must name the sub-scheduler: " << reason->message;
            expect(reason->message.find(std::string(innerSource.unique_name)) != std::string::npos) << "the reason must name the block that failed to start: " << reason->message;
            expect(reason->message.find("the device refused to open") != std::string::npos) << "the reason must carry what the start() hook threw: " << reason->message;
        }
        expect(eq(innerSource._nEmitted, 0UZ));
        if (gr::lifecycle::isActive(scheduler.state())) {
            scheduler.requestStop();
        }
    };

    // the sub-scheduler's device opens after watchdog_timeout has passed and the parent has reported its wait. The
    // parent's source runs once the device is open
    "a parent's source loses no sample while a sub-scheduler's start outlasts watchdog_timeout"_test = [] {
        qa_sched::gSlowStartEntered.store(false, std::memory_order_release);
        qa_sched::gSlowStartReleased.store(false, std::memory_order_release);

        gr::Graph innerFlow;
        auto&     sink  = innerFlow.emplaceBlock<qa_sched::SlowStartSink>();
        auto      inner = std::make_shared<gr::SchedulerWrapper<qa_sched::TestScheduler>>();
        inner->setGraph(std::move(innerFlow));
        expect(inner->exportPort(true, std::string(sink.unique_name), gr::PortDirection::INPUT, "in", "in").has_value());

        gr::Graph                             flow;
        auto&                                 source     = flow.emplaceBlock<qa_sched::LiveSource>();
        const std::shared_ptr<gr::BlockModel> innerBlock = flow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        expect(flow.connect(flow.blocks()[0], gr::PortDefinition{"out"}, innerBlock, gr::PortDefinition{"in"}).has_value());

        qa_sched::TestScheduler parent({{"watchdog_timeout", qa_sched::kShortStartLimitMs}});
        expect(parent.exchange(std::move(flow)).has_value());
        gr::MsgPortIn fromParent;
        expect(parent.msgOut.connect(fromParent).has_value());

        std::thread runner([&parent] { std::ignore = parent.runAndWait(); });
        expect(qa_sched::awaitCondition([] { return qa_sched::gSlowStartEntered.load(std::memory_order_acquire); })) << "the sub-scheduler's start never reached its sink";
        // the report comes after watchdog_timeout. A parent that gives up on the start runs its source instead
        expect(qa_sched::awaitCondition([&fromParent, &innerBlock] {
            auto       messages = fromParent.streamReader().get();
            const bool reported = std::ranges::any_of(messages, [&innerBlock](const gr::Message& message) { //
                return message.endpoint == gr::scheduler::property::kSubSchedulerStarting && message.data.has_value() && message.data->at("uniqueName").value_or(std::string_view{}) == innerBlock->uniqueName();
            });
            std::ignore         = messages.consume(messages.size());
            return reported;
        })) << "the parent did not report the start it waits for";
        qa_sched::gSlowStartReleased.store(true, std::memory_order_release);
        qa_sched::gSlowStartReleased.notify_all();

        expect(qa_sched::awaitCondition([&sink] { return sink._nReceived.load(std::memory_order_relaxed) >= qa_sched::kSamplesBeforeTerminal; })) << "the sub-scheduler did not receive every sample";
        expect(eq(source._nLost.load(std::memory_order_acquire), 0UZ)) << "the parent's source ran before the sub-scheduler's device was open";
        parent.requestStop();
        runner.join();
    };

    "runAndWait returns the reason a start could not complete and leaves the scheduler in ERROR"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::ThrowingStartSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        const std::expected<void, gr::Error> result = scheduler.runAndWait();
        expect(!result.has_value()) << "a graph whose source never started must not report a successful run";
        expect(scheduler.state() == ERROR) << "a start that could not complete must end the scheduler in ERROR under runAndWait() as well";

        const std::optional<gr::Error> reason = scheduler.startError();
        expect(reason.has_value()) << "the reason must stay readable after runAndWait() returned it";
        if (!result.has_value()) {
            expect(result.error().message.find(std::string(source.unique_name)) != std::string::npos) << "the error must name the block that failed to start";
            expect(result.error().message.find("the device refused to open") != std::string::npos) << "the error must carry what the start() hook threw";
            if (reason.has_value()) {
                expect(eq(result.error().message, reason->message)) << "runAndWait() must return the reason the scheduler keeps";
            }
        }
        expect(eq(sink._nReceived, 0UZ));
    };

    "a scheduler whose start failed runs again with runAndWait once its block can start"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::PluggableSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(!scheduler.runAndWait().has_value());
        expect(scheduler.state() == ERROR) << "the first run's start could not complete";

        source._pluggedIn = true;
        expect(scheduler.runAndWait().has_value()) << "runAndWait() must reset a scheduler in ERROR and run it";
        expect(!scheduler.startError().has_value()) << "a start that completed must not report an earlier failure";
        expect(ge(sink._nReceived, qa_sched::kSamplesBeforeTerminal)) << "the stream must pass once the source can start";
        expect(scheduler.state() == STOPPED);
    };

    "a graph whose edge cannot connect fails runAndWait with the edge's reason"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndingSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::Int16Sink>();
        expect(flow.connect(source, gr::PortDefinition{"out"}, sink, gr::PortDefinition{"in"}).has_value()) << "an edge given by port names is recorded before its types are compared";

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::expected<void, gr::Error> result;
        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [] {}, &result)) << "a run whose edge did not connect never ended";
        expect(!result.has_value()) << "a run whose edge did not connect must not report success";
        expect(scheduler.state() == ERROR) << "a start whose edge did not connect must end the scheduler in ERROR";
        if (!result.has_value()) {
            const std::string& reason = result.error().message;
            expect(reason.find(std::string(source.unique_name)) != std::string::npos) << "the error must name the edge's source: " << reason;
            expect(reason.find(std::string(sink.unique_name)) != std::string::npos) << "the error must name the edge's destination: " << reason;
            expect(reason.find("IncompatiblePorts") != std::string::npos) << "the error must say why the edge did not connect: " << reason;
        }
        expect(eq(sink._nReceived, 0UZ));
    };

    "a start that one block refuses reaches a runAndWait caller as one error"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::ThrowingStartSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        gr::MsgPortIn             fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(!scheduler.runAndWait().has_value());

        std::vector<std::string> errors;
        auto                     messages = fromScheduler.streamReader().get();
        for (const gr::Message& message : messages) {
            if (!message.data.has_value()) {
                errors.push_back(std::format("{}: {}", message.endpoint, message.data.error().message));
            }
        }
        std::ignore = messages.consume(messages.size());
        expect(eq(errors.size(), 1UZ)) << std::format("the caller received {} errors: {}", errors.size(), errors);
        expect(!errors.empty() && errors.front().find("the device refused to open") != std::string::npos) << "the one error must carry the start's reason";
    };

    // the test records the edge while the run is paused. The resume tries to connect it.
    "a resume whose new edge cannot connect ends the run in ERROR with the edge's reason"_test = [] {
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);
        gr::Graph flow;
        auto&     source    = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink      = flow.emplaceBlock<qa_sched::ObservedSink>();
        auto&     int16Sink = flow.emplaceBlock<qa_sched::Int16Sink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::expected<void, gr::Error> result;
        const bool                     ended = qa_sched::runAndWaitWithin(
            scheduler, qa_sched::kEventBound,
            [&] {
                expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the run moved no samples";
                expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
                expect(qa_sched::awaitState(scheduler, PAUSED)) << "the scheduler did not pause";
                expect(scheduler.graph().connect(source, gr::PortDefinition{"out"}, int16Sink, gr::PortDefinition{"in"}).has_value()) << "an edge given by port names is recorded before its types are compared";
                std::ignore = scheduler.changeStateTo(RUNNING);
            },
            &result);
        expect(ended) << "a run whose new edge did not connect at the resume never ended";
        expect(!result.has_value()) << "a run whose new edge did not connect must not report success";
        expect(scheduler.state() == ERROR) << "a resume whose edge did not connect must end the scheduler in ERROR";
        const std::optional<gr::Error> reason = scheduler.startError();
        expect(reason.has_value()) << "startError() must keep why the resume failed";
        if (reason.has_value()) {
            expect(reason->message.find(std::string(source.unique_name)) != std::string::npos) << "the error must name the edge's source: " << reason->message;
            expect(reason->message.find(std::string(int16Sink.unique_name)) != std::string::npos) << "the error must name the edge's destination: " << reason->message;
            expect(reason->message.find("IncompatiblePorts") != std::string::npos) << "the error must say why the edge did not connect: " << reason->message;
        }
        expect(eq(int16Sink._nReceived, 0UZ));
    };
};

const boost::ut::suite<"a scheduler started on its own thread"> ownThreadStartTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stopped scheduler started on its own thread runs again"_test = [] {
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        gr::SchedulerWrapper<qa_sched::TestScheduler> wrapper;
        wrapper.setGraph(std::move(flow));

        expect(wrapper.start().has_value());
        expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the first start did not run the graph";
        wrapper.stop();
        wrapper.blockRef().waitDone(); // the count holds still once the first run's workers have left
        expect(wrapper.blockRef().state() == STOPPED);

        const std::size_t nFirstRun = qa_sched::gObservedSamples.load(std::memory_order_relaxed);
        expect(wrapper.start().has_value()) << "a stopped scheduler must accept a start";
        expect(qa_sched::awaitObservedSamplesAbove(nFirstRun)) << "the second start did not run the graph";
        expect(wrapper.blockRef().state() == RUNNING);
        wrapper.stop();
    };

    "a scheduler whose start failed on its own thread starts again once its block can start"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::PluggableSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        gr::SchedulerWrapper<qa_sched::TestScheduler> wrapper;
        wrapper.setGraph(std::move(flow));

        expect(wrapper.start().has_value()) << "the start fails on the scheduler's thread, after it was accepted";
        if (wrapper._schedulerThread.joinable()) {
            wrapper._schedulerThread.join(); // the start runs on this thread and has ended with it
        }
        expect(wrapper.blockRef().state() == ERROR) << "the first start could not complete";

        source._pluggedIn = true;
        expect(wrapper.start().has_value()) << "a scheduler in ERROR must accept a start";
        if (wrapper._schedulerThread.joinable()) {
            wrapper._schedulerThread.join(); // under multi_threaded the start returns once the workers are counted
        }
        wrapper.blockRef().waitDone(); // the workers end once the bounded stream has passed
        expect(ge(sink._nReceived, qa_sched::kSamplesBeforeTerminal)) << "the stream must pass once the source can start";
        wrapper.stop();
    };

    "a start of a running scheduler succeeds, reports nothing and leaves the run going"_test = [] {
        gr::SchedulerWrapper<qa_sched::TestScheduler> wrapper;
        wrapper.setGraph(qa_sched::makeEndlessGraph());
        gr::MsgPortIn fromScheduler;
        expect(wrapper.blockRef().msgOut.connect(fromScheduler).has_value());

        expect(wrapper.start().has_value());
        expect(qa_sched::awaitCondition([&wrapper] { return wrapper.blockRef().workerStarted(); })) << "the first start did not run the graph";
        expect(wrapper.start().has_value()) << "a start of a running scheduler must succeed";
        expect(wrapper.blockRef().state() == RUNNING) << "the second start must leave the run going";

        std::vector<std::string> errors;
        auto                     messages = fromScheduler.streamReader().get();
        for (const gr::Message& message : messages) {
            if (!message.data.has_value()) {
                errors.push_back(std::format("{}: {}", message.endpoint, message.data.error().message));
            }
        }
        std::ignore = messages.consume(messages.size());
        expect(errors.empty()) << std::format("a start of a running scheduler must report nothing: {}", errors);
        wrapper.stop();
    };

    // a single-threaded sub-scheduler runs its graph on its own thread, and a block that fails ends that run in ERROR.
    // A subscriber reads the parent's message port. A parent with a reader does not turn a child's error message into
    // its own.
    "a sub-scheduler whose run fails on its own thread fails its parent's run with the reason"_test = [] {
        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::FailingSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::CountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
        const std::string failingName(innerSource.unique_name);

        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::SerialScheduler>>();
        inner->setGraph(std::move(innerFlow));

        gr::Graph                             flow       = qa_sched::makeEndlessGraph();
        const std::shared_ptr<gr::BlockModel> innerBlock = flow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        const std::string                     innerName(innerBlock->uniqueName());

        qa_sched::TestScheduler scheduler;
        gr::MsgPortIn           fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::expected<void, gr::Error> result;
        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [] {}, &result)) << "the parent ran on after its sub-scheduler failed";
        expect(!result.has_value()) << "a sub-scheduler that failed while it ran must fail its parent's run";
        if (!result.has_value()) {
            expect(result.error().message.find(innerName) != std::string::npos) << "the error must name the sub-scheduler: " << result.error().message;
            expect(result.error().message.find(failingName) != std::string::npos) << "the error must carry the sub-scheduler's reason: " << result.error().message;
        }
        expect(scheduler.state() == ERROR) << "the parent's run must end in ERROR";
        expect(inner->blockRef().state() == ERROR) << "the sub-scheduler's run must end in ERROR";
        inner->stop();
    };

    "a parent that holds only a sub-scheduler ends its run when the sub-scheduler's graph ends"_test = [] {
        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::DoneSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::CountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::SerialScheduler>>();
        inner->setGraph(std::move(innerFlow));

        gr::Graph flow;
        std::ignore = flow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::expected<void, gr::Error> result;
        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [] {}, &result)) << "the parent's run must end once the sub-scheduler's graph ends";
        expect(result.has_value()) << "the parent's run must succeed";
        expect(eq(innerSink._nReceived, qa_sched::kSamplesBeforeTerminal)) << "the parent's run must last until the sub-scheduler's graph ends";
        inner->stop();
    };
};

const boost::ut::suite<"the pool of a scheduler started on its own thread"> ownThreadPoolTests = [] {
    using namespace boost::ut;

    // a scheduler started on its own thread holds pool threads for as long as it runs. One that names no pool runs on
    // the default IO pool.
    "a scheduler started on its own thread and named no pool runs its workers on the IO pool"_test = [] {
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        gr::SchedulerWrapper<qa_sched::PoolProbe<qa_sched::TestScheduler>> wrapper;
        wrapper.setGraph(std::move(flow));
        expect(eq(std::string(wrapper.blockRef().settings.poolName.value), std::string())) << "the default leaves the choice to the scheduler";

        expect(wrapper.start().has_value());
        expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the scheduler did not run its graph";
        expect(eq(std::string(wrapper.blockRef().settings.poolName.value), std::string())) << "the scheduler's choice writes no pool name";
        expect(eq(wrapper.blockRef().poolInUse(), std::string(gr::thread_pool::kDefaultIoPoolId))) << "the workers must run on the IO pool";
        wrapper.stop();
    };

    "a scheduler started on its own thread runs its workers on the pool staged for it"_test = [] {
        static constexpr std::string_view kStagedPoolName = "qa_own_thread_staged_cpu";
        auto                              pool            = qa_sched::fixedPool(kStagedPoolName, 2U);
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        gr::SchedulerWrapper<qa_sched::PoolProbe<qa_sched::TestScheduler>> wrapper;
        wrapper.setGraph(std::move(flow));
        expect(wrapper.blockRef().set({{"poolName", std::string(kStagedPoolName)}}, gr::settings::noWait).has_value()) << "the scheduler must stage poolName";

        expect(wrapper.start().has_value());
        expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the scheduler did not run its graph";
        expect(eq(std::string(wrapper.blockRef().settings.poolName.value), std::string(kStagedPoolName))) << "the setting must name the staged pool";
        expect(eq(wrapper.blockRef().poolInUse(), std::string(kStagedPoolName))) << "the workers must run on the staged pool";
        wrapper.stop();
    };
};

const boost::ut::suite<"settings staged on a scheduler"> stagedSchedulerSettingsTests = [] {
    using namespace boost::ut;

    // under single_threaded_blocking the worker parks after every pass without progress. The timeout_ms given to the
    // constructor outlasts the run bound, and the timeout_ms staged after the construction does not. Opening the gate
    // moves no sequence. The run ends in time only if its parks last the staged timeout_ms.
    "a timeout_ms staged after the construction rules the next run"_test = [] {
        qa_sched::gSourceGate.store(false, std::memory_order_release);
        qa_sched::gGatedSourceCalls.store(0UZ, std::memory_order_release);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::GatedSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::BlockingScheduler scheduler({{"timeout_ms", gr::Size_t(60'000)}, {"timeout_inactivity_count", gr::Size_t(0)}, {"watchdog_timeout", gr::Size_t(60'000)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.set({{"timeout_ms", gr::Size_t(25)}}, gr::settings::noWait).has_value()) << "the scheduler must stage timeout_ms";

        const bool completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [] {
            for (std::size_t seen = qa_sched::gGatedSourceCalls.load(std::memory_order_acquire); seen == 0UZ; seen = qa_sched::gGatedSourceCalls.load(std::memory_order_acquire)) {
                qa_sched::gGatedSourceCalls.wait(seen);
            }
            qa_sched::gSourceGate.store(true, std::memory_order_release);
        });
        expect(completed) << "the run parked for the timeout_ms given to the constructor";
        expect(eq(scheduler.settings.timeout_ms.value, gr::Size_t(25))) << "the staged timeout_ms must be in force";
        expect(eq(sink._nReceived, qa_sched::kSamplesBeforeTerminal));
    };

    // the scheduler sizes its job lists on its pool when it initializes. A pool staged after that sizes the lists of the
    // run that the next start begins
    "a pool staged on an initialized scheduler sizes the next run's job lists"_test = [] {
        static constexpr std::string_view kInitialPoolName = "qa_initial_cpu";
        static constexpr std::string_view kStagedPoolName  = "qa_staged_cpu";
        auto                              initialPool      = qa_sched::fixedPool(kInitialPoolName, 2U);
        auto                              stagedPool       = qa_sched::fixedPool(kStagedPoolName, 1U);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::DoneSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(kInitialPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value());
        expect(eq(scheduler.jobs()->size(), 2UZ)) << "the pool of two threads must size a job list for each of the two blocks";
        expect(scheduler.set({{"poolName", std::string(kStagedPoolName)}}, gr::settings::noWait).has_value()) << "the scheduler must stage poolName";

        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound)) << "the run on the staged pool did not end";
        expect(eq(std::string(scheduler.settings.poolName.value), std::string(kStagedPoolName))) << "the staged poolName must be in force";
        expect(eq(scheduler.jobs()->size(), 1UZ)) << "the job lists must be sized on the staged pool's one thread";
        expect(eq(sink._nReceived, qa_sched::kSamplesBeforeTerminal));
    };
};

const boost::ut::suite<"the calling thread's name"> callerThreadNameTests = [] {
    using namespace boost::ut;

    "a single-threaded run leaves the calling thread's name as it found it"_test = [] {
        const std::string originalName = gr::thread_pool::thread::getThreadName();
        gr::thread_pool::thread::setThreadName("qa-caller");
        const std::string nameBeforeRun = gr::thread_pool::thread::getThreadName();

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::DoneSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        const std::string nameAfterRun = gr::thread_pool::thread::getThreadName();
        gr::thread_pool::thread::setThreadName(originalName);
        expect(eq(nameAfterRun, nameBeforeRun)) << "the run on the calling thread must leave its name as it found it";
    };
};

const boost::ut::suite<"stop requested before RUNNING"> preRunningStopTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop that arrives while a block starts ends the run with every block stopped"_test = [] {
        qa_sched::gSlowStartEntered.store(false, std::memory_order_release);
        qa_sched::gSlowStartReleased.store(false, std::memory_order_release);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::RaceSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::SlowStartSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        std::thread stopper;
        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&scheduler, &stopper] {
            expect(qa_sched::awaitCondition([] { return qa_sched::gSlowStartEntered.load(std::memory_order_acquire); })) << "the sink's start() was not called";
            stopper = std::thread([&scheduler] { scheduler.requestStop(); }); // returns once the start has let it through
            expect(qa_sched::awaitState(scheduler, REQUESTED_STOP)) << "the stop did not arrive during the start";
            qa_sched::gSlowStartReleased.store(true, std::memory_order_release);
            qa_sched::gSlowStartReleased.notify_all();
        })) << "the stop did not end the run";
        stopper.join();
        expect(scheduler.state() == STOPPED) << "the scheduler did not stop";
        expect(source.state() == STOPPED && sink.state() == STOPPED) << "a block was left running";
    };

    "a stop requested while IDLE leaves the next runAndWait free to run"_test = [] { qa_sched::expectRunAfterStopBeforeEntry([](qa_sched::BlockingScheduler& scheduler) { scheduler.requestStop(); }); };

    "a stop of a run started through changeStateTo() leaves the next runAndWait free to run"_test = [] {
        qa_sched::gSourceGate.store(false, std::memory_order_release);
        qa_sched::gGatedSourceCalls.store(0UZ, std::memory_order_release);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::GatedSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());

        // the closed gate keeps the first run going until the stop below ends it
        for (std::size_t seen = qa_sched::gGatedSourceCalls.load(std::memory_order_acquire); seen == 0UZ; seen = qa_sched::gGatedSourceCalls.load(std::memory_order_acquire)) {
            qa_sched::gGatedSourceCalls.wait(seen);
        }
        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the first run did not stop";
        scheduler.waitDone();

        qa_sched::gSourceGate.store(true, std::memory_order_release);
        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound)) << "runAndWait() did not finish the finite graph";
        expect(eq(source._nEmitted, qa_sched::kSamplesBeforeTerminal)) << "runAndWait() returned without running the graph";
        expect(eq(sink._nReceived, qa_sched::kSamplesBeforeTerminal)) << "the sink did not receive the second run's samples";
        qa_sched::gSourceGate.store(false, std::memory_order_release);
    };
};

const boost::ut::suite<"blocks on different threads"> overlapTests = [] {
    using namespace boost::ut;

    // the interpolator's part of its output ring counts in output samples: a quarter of the ring is a sixteenth of it
    // in input samples
    "an interpolator writes while the block that reads it on another thread is in a call"_test = [] {
        auto                   pool = qa_sched::fixedPool(qa_sched::kOverlapPoolName, 3U);
        qa_sched::OverlapProbe probe;

        gr::Graph flow;
        auto&     source       = flow.emplaceBlock<qa_sched::OverlapSource>();
        auto&     interpolator = flow.emplaceBlock<qa_sched::OverlapInterpolator>();
        auto&     sink         = flow.emplaceBlock<qa_sched::OverlapSink>();
        interpolator._probe    = &probe;
        sink._probe            = &probe;
        expect(flow.connect<"out", "in">(source, interpolator).has_value());
        expect(flow.connect<"out", "in">(interpolator, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOverlapPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());
        expect(sink._overlapped) << "the interpolator found no room while the sink was in its call";
    };

    "a block that waits for more samples than its limit receives every sample"_test = [] {
        constexpr std::size_t kSamples = 2UZ * qa_sched::BatchSink::kBatch;
        auto                  pool     = qa_sched::fixedPool(qa_sched::kOverlapPoolName, 2U);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::OverlapSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::BatchSink>();
        source._nLeft    = kSamples;
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOverlapPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());
        expect(eq(sink._nReceived, kSamples));
    };

    // the ring holds the whole stream, and a quarter of the ring would leave a rest of 2616 samples
    "a block that feeds a stated minimum passes a last batch on whole"_test = [] {
        constexpr std::size_t kSamples = 19000UZ;
        auto                  pool     = qa_sched::fixedPool(qa_sched::kOverlapPoolName, 2U);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::OverlapSource>();
        auto&     copy   = flow.emplaceBlock<qa_sched::BatchCopy>();
        auto&     sink   = flow.emplaceBlock<qa_sched::MinimumSink>();
        source._nLeft    = kSamples;
        expect(flow.connect<"out", "in">(source, copy).has_value());
        expect(flow.connect<"out", "in">(copy, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOverlapPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());
        expect(eq(sink._nReceived, kSamples));
    };

    "a block that states a minimum keeps to max_work_items"_test = [] {
        constexpr std::size_t kMaxWork = 45000UZ; // 20000 outputs need 40000 inputs
        auto                  pool     = qa_sched::fixedPool(qa_sched::kOverlapPoolName, 3U);

        gr::Graph flow;
        auto&     source    = flow.emplaceBlock<qa_sched::OverlapSource>();
        auto&     decimator = flow.emplaceBlock<qa_sched::MinimumDecimator>();
        auto&     sink      = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nLeft       = 1UZ << 20U;
        expect(flow.connect<"out", "in">(source, decimator).has_value());
        expect(flow.connect<"out", "in">(decimator, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOverlapPoolName)}, {"max_work_items", std::uint64_t{kMaxWork}}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());
        expect(gt(decimator._largestCall, 0UZ));
        expect(le(decimator._largestCall, kMaxWork));
    };
};

const boost::ut::suite<"job lists sized to the free pool threads"> jobListSizingTests = [] {
    using namespace boost::ut;

    "a graph runs on a pool whose threads are not all free"_test = [] {
        auto                   pool = qa_sched::twoThreadPool();
        qa_sched::PoolOccupier occupier(*pool);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::StoppingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOccupiedPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());

        expect(qa_sched::runAndWaitWithin(scheduler, std::chrono::seconds(5))) << "a job list that got no pool thread stranded its blocks";
        expect(ge(sink._nReceived, qa_sched::kSamplesBeforeTerminal)) << "the sink must run for the stream to end";
    };

    // an empty graph gets one job list, as under a single-threaded policy. Its worker finds no block to run and ends the run
    "a multi-threaded scheduler runs an empty graph to its end"_test = [] {
        using enum gr::lifecycle::State;
        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(gr::Graph{}).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(eq(scheduler.jobs()->size(), 1UZ)) << "an empty graph must get one job list";

        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound)) << "the run of an empty graph did not end";
        expect(scheduler.state() == STOPPED) << "the run of an empty graph must end STOPPED";
    };
};

namespace qa_sched {

// sends a stop, a reset and a start in one span to the scheduler's message port. One worker handles all three
void sendRestartBatch(gr::MsgPortOut& toScheduler, std::string_view schedulerName) {
    using enum gr::lifecycle::State;
    constexpr std::array kCommands{REQUESTED_STOP, INITIALISED, RUNNING};

    auto span = toScheduler.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(kCommands.size());
    for (std::size_t i = 0UZ; i < kCommands.size(); ++i) {
        span[i].cmd         = gr::message::Command::Set;
        span[i].serviceName = schedulerName;
        span[i].endpoint    = gr::block::property::kLifeCycleState;
        span[i].data        = gr::property_map{{"state", std::string(gr::meta::enumName(kCommands[i]).value_or(""))}};
    }
    span.publish(kCommands.size());
}

} // namespace qa_sched

const boost::ut::suite<"lifecycle commands on the scheduler's message port"> messageLifecycleTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop, a reset and a start in one message batch restart the run"_test = [] {
        qa_sched::gStartHooks.store(0, std::memory_order_release);
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::RaceSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        auto scheduler = std::make_unique<qa_sched::TestScheduler>();
        expect(scheduler->exchange(std::move(flow)).has_value());
        gr::MsgPortOut toScheduler;
        expect(toScheduler.connect(scheduler->msgIn).has_value());
        expect(scheduler->changeStateTo(INITIALISED).has_value());
        expect(scheduler->changeStateTo(RUNNING).has_value());
        expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the first run moved no samples";

        qa_sched::sendRestartBatch(toScheduler, scheduler->unique_name);

        const bool restarted = qa_sched::awaitCondition([] { return qa_sched::gStartHooks.load(std::memory_order_acquire) >= 2; });
        expect(restarted) << "the start in the batch never started the blocks";
        if (!restarted) {
            std::ignore = scheduler.release(); // its worker waits on itself, so destroying the scheduler would hang the suite
            return;
        }
        const std::size_t afterRestart = qa_sched::gObservedSamples.load(std::memory_order_relaxed);
        expect(qa_sched::awaitObservedSamplesAbove(afterRestart)) << "the restarted run moved no samples";
        expect(scheduler->state() == RUNNING) << "the restarted run left RUNNING";

        expect(scheduler->changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(*scheduler, STOPPED)) << "the restarted run did not stop";
    };
};

const boost::ut::suite<"adopting a sub-scheduler"> subSchedulerAdoptionTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "an adopted sub-scheduler runs on its own thread"_test = [] {
        qa_sched::gSubSchedulerSamples.store(0UZ, std::memory_order_relaxed);

        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::SharedCountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());

        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::SerialScheduler>>();
        inner->setGraph(std::move(innerFlow));
        const std::shared_ptr<gr::BlockModel> innerBlock = gr::SchedulerModel::asBlockModelPtr(inner);

        qa_sched::AdoptingScheduler outer;
        expect(outer.exchange(qa_sched::makeEndlessGraph()).has_value());
        std::thread runner([&outer] { std::ignore = outer.runAndWait(); });
        expect(qa_sched::awaitState(outer, RUNNING)) << "the adopting scheduler did not reach RUNNING";

        std::atomic<bool> returned{false};
        std::atomic<bool> innerRunningOnReturn{false};
        std::thread       adopter([&outer, &innerBlock, &returned, &innerRunningOnReturn] {
            outer.adoptBlock(innerBlock);
            innerRunningOnReturn.store(innerBlock->state() == RUNNING, std::memory_order_relaxed);
            returned.store(true, std::memory_order_release);
        });

        // the sub-scheduler's own start() has run to completion once its graph moves samples, whichever
        // thread that start() ran on, so the stop below cannot race it
        expect(qa_sched::awaitCondition([] { return qa_sched::gSubSchedulerSamples.load(std::memory_order_relaxed) > 0UZ; })) << "the sub-scheduler's graph never ran";
        const bool adoptReturned = qa_sched::awaitCondition([&returned] { return returned.load(std::memory_order_acquire); });

        inner->stop(); // releases a sub-scheduler loop that is running on the adopting thread
        adopter.join();
        outer.requestStop();
        runner.join();

        expect(adoptReturned) << "adoptBlock ran the sub-scheduler's whole loop on the adopting thread";
        expect(innerRunningOnReturn.load(std::memory_order_relaxed)) << "the sub-scheduler must be running when adoptBlock returns";
    };

    "adoption into a pool with no free thread is refused"_test = [] {
        qa_sched::gSubSchedulerSamples.store(0UZ, std::memory_order_relaxed);
        auto pool = qa_sched::fixedPool(qa_sched::kAdoptionPoolName, 2U);

        auto                                  inner      = qa_sched::makeSubScheduler<qa_sched::TestScheduler>(qa_sched::kAdoptionPoolName);
        const std::shared_ptr<gr::BlockModel> innerBlock = gr::SchedulerModel::asBlockModelPtr(inner);

        qa_sched::AdoptingScheduler outer({{"poolName", std::string(qa_sched::kAdoptionPoolName)}});
        expect(outer.exchange(qa_sched::makeEndlessGraph()).has_value());

        gr::MsgPortIn fromOuter;
        expect(outer.msgOut.connect(fromOuter).has_value());

        std::thread runner([&outer] { std::ignore = outer.runAndWait(); });
        expect(qa_sched::awaitState(outer, RUNNING)) << "the adopting scheduler did not reach RUNNING";
        expect(qa_sched::awaitCondition([&outer] { return outer.nWorkersStarted() >= 2UZ; })) << "the adopting scheduler did not fill the pool";

        outer.adoptBlock(innerBlock);

        const std::string reported = qa_sched::awaitErrorMessage(fromOuter, "adoptBlock");
        expect(!reported.empty()) << "adoption into a full pool must report an error";
        expect(reported.find(std::string(qa_sched::kAdoptionPoolName)) != std::string::npos) << std::format("the error must name the pool: '{}'", reported);
        expect(innerBlock->state() != RUNNING) << "a sub-scheduler whose worker cannot be run must not publish RUNNING";
        expect(eq(qa_sched::gSubSchedulerSamples.load(std::memory_order_relaxed), 0UZ)) << "a refused sub-scheduler must not have run";

        inner->stop();
        outer.requestStop();
        runner.join();
    };

    // the adoption waits for a worker of the sub-scheduler. A start that failed has none to wait for.
    // The report and the sub-scheduler's own start errors reach msgOut together, from the test's thread and a worker
    "an adopted sub-scheduler whose start fails is reported with its reason"_test = [] {
        auto pool = qa_sched::fixedPool(qa_sched::kAdoptionPoolName, 3U);

        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::ThrowingStartSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::CountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());

        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::TestScheduler>>(gr::property_map{{"poolName", std::string(qa_sched::kAdoptionPoolName)}});
        inner->setGraph(std::move(innerFlow));
        const std::shared_ptr<gr::BlockModel> innerBlock = gr::SchedulerModel::asBlockModelPtr(inner);

        qa_sched::AdoptingScheduler outer({{"poolName", std::string(qa_sched::kAdoptionPoolName)}, {"watchdog_timeout", static_cast<gr::Size_t>(std::chrono::milliseconds(qa_sched::kEventBound).count())}});
        expect(outer.exchange(qa_sched::makeEndlessGraph()).has_value());

        gr::MsgPortIn fromOuter;
        expect(outer.msgOut.connect(fromOuter).has_value());

        std::thread runner([&outer] { std::ignore = outer.runAndWait(); });
        expect(qa_sched::awaitState(outer, RUNNING)) << "the adopting scheduler did not reach RUNNING";
        expect(qa_sched::awaitCondition([&outer] { return outer.nWorkersStarted() >= 2UZ; })) << "the adopting scheduler did not claim its own threads";

        outer.adoptBlock(innerBlock);

        expect(innerBlock->state() == ERROR) << "the sub-scheduler's start must have failed";

        const std::string reported = qa_sched::awaitErrorMessage(fromOuter, "adoptBlock");
        expect(reported.find(std::string(innerSource.unique_name)) != std::string::npos) << std::format("the report must name the block that failed to start: '{}'", reported);
        expect(reported.find("the device refused to open") != std::string::npos) << std::format("the report must carry what the start() hook threw: '{}'", reported);
        expect(eq(innerSource._nEmitted, 0UZ));

        inner->stop();
        outer.requestStop();
        runner.join();
    };
};

namespace qa_sched {

// a parent graph of a finite chain and a single-threaded sub-scheduler. The sub-scheduler's source moves one sample for
// each release
struct ParentOfReleasedSubScheduler {
    gr::Graph                                              flow;
    CountingSink*                                          finiteSink = nullptr;
    std::shared_ptr<gr::SchedulerWrapper<SerialScheduler>> inner      = std::make_shared<gr::SchedulerWrapper<SerialScheduler>>();
};

[[nodiscard]] ParentOfReleasedSubScheduler makeParentOfReleasedSubScheduler(std::atomic<std::size_t>& nReleased) {
    using namespace boost::ut;

    gr::Graph innerFlow;
    auto&     innerSource = innerFlow.emplaceBlock<ReleasedSource>();
    auto&     innerSink   = innerFlow.emplaceBlock<CountingSink>();
    expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
    innerSource._nReleased = &nReleased;

    ParentOfReleasedSubScheduler parent;
    parent.inner->setGraph(std::move(innerFlow));
    auto& finiteSource = parent.flow.emplaceBlock<DoneSource>();
    auto& finiteSink   = parent.flow.emplaceBlock<CountingSink>();
    expect(parent.flow.connect<"out", "in">(finiteSource, finiteSink).has_value());
    parent.finiteSink = &finiteSink;
    std::ignore       = parent.flow.addBlock(gr::SchedulerModel::asBlockModelPtr(parent.inner));
    return parent;
}

} // namespace qa_sched

const boost::ut::suite<"watchdog stall report"> watchdogStallTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stalled graph is reported once per stall on the scheduler's message port"_test = [] {
        static constexpr std::size_t kStalledPeriods = 2UZ;

        std::atomic<std::size_t> nReleased{0UZ};
        gr::Graph                flow;
        auto&                    source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                    sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        source._nReleased = &nReleased; // the wrapper holding the block lives on the heap. The pointer stays valid after the move.

        qa_sched::WakeProbe<qa_sched::TestScheduler> scheduler({{"watchdog_timeout", gr::Size_t(10)}, {"timeout_inactivity_count", gr::Size_t(kStalledPeriods)}});
        gr::MsgPortIn                                fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());

        // while the graph stalls, each watchdog period advances the wake count by exactly one
        qa_sched::StallReports reports;
        auto                   awaitReports     = [&](std::size_t expected) { return qa_sched::awaitCondition([&] { return (reports.take(fromScheduler), reports.count >= expected); }); };
        auto                   awaitMorePeriods = [&scheduler] {
            const std::size_t from = scheduler.nWakes();
            return qa_sched::awaitCondition([&scheduler, from] { return scheduler.nWakes() >= from + 4UZ * kStalledPeriods; });
        };

        expect(awaitReports(1UZ)) << "the stall produced no report";
        expect(eq(reports.lastPeriods, kStalledPeriods)) << "the report names the stalled periods";
        expect(awaitMorePeriods()) << "the watchdog stopped observing the stall";
        reports.take(fromScheduler);
        expect(eq(reports.count, 1UZ)) << "a stall that continues is reported once";

        nReleased.store(1UZ, std::memory_order_release); // one sample moves, which ends the first stall and starts the second
        expect(awaitReports(2UZ)) << "the stall after progress produced no second report";
        expect(awaitMorePeriods()) << "the watchdog stopped observing the second stall";
        reports.take(fromScheduler);
        expect(eq(reports.count, 2UZ)) << "each stall is reported once";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the stalled graph did not stop";
    };

    "a paused graph is not reported as stalled"_test = [] {
        static constexpr std::size_t kStalledPeriods = 2UZ;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

        qa_sched::WakeProbe<qa_sched::TestScheduler> scheduler({{"watchdog_timeout", gr::Size_t(10)}, {"timeout_inactivity_count", gr::Size_t(kStalledPeriods)}});
        gr::MsgPortIn                                fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());

        // a run that makes no progress in its first two periods is reported as stalled while it is RUNNING. The case
        // pauses a graph that has moved samples, and it ignores reports from before the pause.
        expect(qa_sched::awaitObservedSamplesAbove(0UZ)) << "the graph moved no sample before the pause";
        expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
        expect(qa_sched::awaitState(scheduler, PAUSED)) << "scheduler did not reach PAUSED";
        qa_sched::StallReports reports;
        reports.take(fromScheduler);
        const std::size_t nBeforePause = reports.count;

        // nothing moves while paused: each watchdog period advances the wake count by exactly one
        const std::size_t from = scheduler.nWakes();
        expect(qa_sched::awaitCondition([&scheduler, from] { return scheduler.nWakes() >= from + 4UZ * kStalledPeriods; })) << "the watchdog stopped observing the paused graph";
        reports.take(fromScheduler);
        expect(eq(reports.count, nBeforePause)) << "a paused graph was reported as stalled";

        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the resumed graph did not stop";
    };

    "a parent whose own blocks have ended reports the stall of its sub-scheduler's graph"_test = [] {
        static constexpr std::size_t kStalledPeriods = 2UZ;

        std::atomic<std::size_t>                     nReleased{0UZ}; // never released: the sub-scheduler's graph stalls
        qa_sched::ParentOfReleasedSubScheduler       parent = qa_sched::makeParentOfReleasedSubScheduler(nReleased);
        qa_sched::WakeProbe<qa_sched::TestScheduler> scheduler({{"watchdog_timeout", gr::Size_t(10)}, {"timeout_inactivity_count", gr::Size_t(kStalledPeriods)}});
        gr::MsgPortIn                                fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(parent.flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_sched::awaitCondition([&parent] { return parent.finiteSink->state() == STOPPED; })) << "the parent's own chain must end";

        qa_sched::StallReports reports{.serviceName = std::string(scheduler.unique_name)};
        expect(qa_sched::awaitCondition([&reports, &fromScheduler] { return (reports.take(fromScheduler), reports.count >= 1UZ); })) << "the stall of the sub-scheduler's graph produced no report";
        expect(eq(reports.lastPeriods, kStalledPeriods)) << "the report names the stalled periods";
        expect(scheduler.state() == RUNNING) << "the sub-scheduler must keep the parent's run going";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the parent did not stop";
        parent.inner->stop();
    };
};

const boost::ut::suite<"a transparent subgraph in the execution order"> subgraphTerminationTests = [] {
    using namespace boost::ut;

    // graph::flatten puts the group's own block next to the children it contains, and Block::work reports
    // OK for every non-NormalBlock category without consulting anything, so the all-DONE condition was
    // unreachable and runAndWait() never returned
    "a transparent subgraph does not keep the scheduler running"_test = [] {
        gr::Graph flow;
        std::ignore = flow.emplaceBlock<qa_sched::DoneSource>();

        auto  wrapper = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto& sink    = wrapper->graph()->emplaceBlock<qa_sched::CountingSink>();

        const std::shared_ptr<gr::BlockModel>& subgraph = flow.addBlock(wrapper);
        expect(fatal(subgraph->setName("inner").has_value()));
        expect(wrapper->exportPort(true, std::string(sink.unique_name), gr::PortDirection::INPUT, "in", "in").has_value());
        expect(flow.connect(flow.blocks()[0], gr::PortDefinition{"out"}, subgraph, gr::PortDefinition{"in"}).has_value());

        qa_sched::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::atomic<bool> running{true};
        std::thread       worker([&scheduler, &running] {
            std::ignore = scheduler.runAndWait();
            running.store(false);
        });

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (running.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(!running.load()) << "a finished chain inside a subgraph must still reach DONE";
        worker.join(); // the failure above is already reported; the suite timeout covers a true hang

        expect(eq(sink._nReceived, qa_sched::kSamplesBeforeTerminal));
    };
};

const boost::ut::suite<"a subgraph's progress sequence"> subgraphProgressTests = [] {
    using namespace boost::ut;

    // A subgraph's blocks were initialized with the subgraph's own progress sequence while the scheduler
    // waits on the top-level one. Under single_threaded_blocking the worker then parks on a sequence the work
    // inside the subgraph cannot move, and the stop that follows never releases it. Neither half triggers
    // it alone: the same graph stops in a millisecond under single_threaded, and so does a flat chain under
    // single_threaded_blocking.
    "a subgraph's blocks publish progress where the scheduler waits"_test = [] {
        gr::Graph flow;
        std::ignore = flow.emplaceBlock<qa_sched::BlockingSource>();

        auto  wrapper  = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto& interior = *wrapper->graph();
        auto& sink     = interior.emplaceBlock<qa_sched::CountingSink>();

        const std::shared_ptr<gr::BlockModel>& subgraph = flow.addBlock(wrapper);
        expect(fatal(subgraph->setName("inner").has_value()));
        expect(wrapper->exportPort(true, std::string(sink.unique_name), gr::PortDirection::INPUT, "in", "in").has_value());
        expect(flow.connect(flow.blocks()[0], gr::PortDefinition{"out"}, subgraph, gr::PortDefinition{"in"}).has_value());

        expect(std::addressof(interior.progress()) == std::addressof(flow.progress())) //
            << "a subgraph's blocks must publish to the sequence its parent's scheduler waits on";

        qa_sched::BlockingScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::atomic<bool> running{true};
        std::thread       worker([&scheduler, &running] {
            std::ignore = scheduler.runAndWait();
            running.store(false);
        });

        const auto started = std::chrono::steady_clock::now();
        while (sink._nReceived < qa_sched::kSamplesBeforeTerminal && std::chrono::steady_clock::now() - started < std::chrono::seconds(5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(sink._nReceived > 0UZ) << "the chain must run at all";

        expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value());

        const auto stopRequested = std::chrono::steady_clock::now();
        while (running.load() && std::chrono::steady_clock::now() - stopRequested < std::chrono::seconds(10)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(!running.load()) << "the worker did not leave the progress wait after a stop";
        worker.join(); // the failure above is already reported; the suite timeout covers a true hang
    };
};

const boost::ut::suite<"the zero-progress park"> zeroProgressParkTests = [] {
    using namespace boost::ut;

    // The sink comes first in the worker's block list, so the source's last call is the only work of its pass. That
    // call publishes the last samples and returns DONE. With timeout_inactivity_count 0, a pass that leaves the
    // progress sequence unchanged parks the worker, and the park outlasts the run bound. The run ends in time only if
    // the DONE call advances the sequence.
    "a work call that returns DONE moves the progress sequence"_test = [] {
        gr::Graph flow;
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        auto&     source = flow.emplaceBlock<qa_sched::EndingSource>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::BlockingScheduler scheduler({{"timeout_ms", gr::Size_t(60'000)}, {"timeout_inactivity_count", gr::Size_t(0)}, {"watchdog_timeout", gr::Size_t(60'000)}});
        expect(scheduler.exchange(std::move(flow)).has_value());

        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound)) << "the worker parked after the source's DONE call";
        expect(eq(source._nCalls, 3UZ)) << "the source ended on its third call";
        expect(eq(sink._nReceived, 2UZ * qa_sched::kEndingSamples)) << "every sample at the sink";
    };
};

const boost::ut::suite<"a job list that finishes before the others"> upstreamReleaseTests = [] {
    using namespace boost::ut;

    // A worker leaves as soon as every block of its job list reports DONE, and under multi_threaded a job
    // list may hold a single block, so the block that ends the stream gets no further work() call. An
    // upstream source learns that its last consumer is gone only from the reader counts of its output
    // ports, which the finished block lowers by releasing its input.
    "the finished consumer releases its upstream source"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::StoppingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        expect(qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound)) << "the source kept running after its only consumer finished";
        expect(ge(sink._nReceived, qa_sched::kSamplesBeforeTerminal));
    };
};

namespace qa_sched {

// the longest park of the polled run's worker. A request ends the park well before it times out
constexpr gr::Size_t kParkTimeoutMs = 200U;

// runs a graph that never moves under single_threaded_blocking with a 10 ms watchdog. A client sends an echo request
// to the scheduler about once a millisecond, well inside the watchdog period. Each request ends the worker's park. It
// returns whether the watchdog reported the stall, and the requests sent
[[nodiscard]] inline std::pair<bool, std::size_t> stallReportedWhilePolling() {
    using namespace boost::ut;
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<ReleasedSource>(); // never released
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    BlockingScheduler scheduler({{"timeout_ms", kParkTimeoutMs}, {"timeout_inactivity_count", gr::Size_t(2)}, {"watchdog_timeout", gr::Size_t(10)}});
    gr::MsgPortOut    toScheduler;
    gr::MsgPortIn     fromScheduler;
    expect(toScheduler.connect(scheduler.msgIn).has_value());
    expect(scheduler.msgOut.connect(fromScheduler).has_value());
    expect(scheduler.exchange(std::move(flow)).has_value());
    const std::string target(scheduler.unique_name);

    std::thread  runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
    StallReports reports;
    std::size_t  nPolls   = 0UZ;
    const bool   reported = awaitCondition([&] {
        gr::sendMessage<gr::message::Command::Set>(toScheduler, target, gr::block::property::kEcho, gr::property_map{}, "poll");
        ++nPolls;
        reports.take(fromScheduler);
        return reports.count > 0UZ;
    });
    scheduler.requestStop();
    runner.join();
    return {reported, nPolls};
}

} // namespace qa_sched

const boost::ut::suite<"a message to a parked run"> parkedMessageTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // the graph stalls. A request ends the worker's park and leaves the graph's progress unchanged
    "a client polling a stalled parked run leaves the stall visible to the watchdog"_test = [] {
        const auto [reported, nPolls] = qa_sched::stallReportedWhilePolling();
        expect(reported) << std::format("{} requests hid the stalled graph from the watchdog", nPolls);
    };
};

namespace qa_sched {

constexpr std::size_t kSamplesPerRun = 64UZ;

// publishes kSamplesPerRun samples after each start and then idles without ending the run
struct CountedSource : gr::Block<CountedSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(CountedSource, out);

    std::size_t _nEmitted = 0UZ;

    void start() { _nEmitted = 0UZ; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t nPublish = std::min(outSpan.size(), kSamplesPerRun - _nEmitted);
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return nPublish == 0UZ ? gr::work::Status::INSUFFICIENT_INPUT_ITEMS : gr::work::Status::OK;
    }
};

struct Forwarder : gr::Block<Forwarder> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(Forwarder, in, out);

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

} // namespace qa_sched

const boost::ut::suite<"a sub-scheduler's exported stream ports"> exportedPortTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // The parent connects the edges into and out of the sub-scheduler's exported ports before it starts the
    // sub-scheduler on its own thread. The sub-scheduler's start reconnects its own graph and must leave those
    // two connections in place.
    "a sub-scheduler's exported ports carry every sample of the parent's edges, run after run"_test = [] {
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

        gr::Graph innerFlow;
        auto&     first  = innerFlow.emplaceBlock<qa_sched::Forwarder>();
        auto&     second = innerFlow.emplaceBlock<qa_sched::Forwarder>();
        expect(innerFlow.connect<"out", "in">(first, second).has_value());
        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::TestScheduler>>();
        inner->setGraph(std::move(innerFlow));
        expect(inner->exportPort(true, std::string(first.unique_name), gr::PortDirection::INPUT, "in", "in").has_value());
        expect(inner->exportPort(true, std::string(second.unique_name), gr::PortDirection::OUTPUT, "out", "out").has_value());

        gr::Graph                             outerFlow;
        auto&                                 source  = outerFlow.emplaceBlock<qa_sched::CountedSource>();
        auto&                                 sink    = outerFlow.emplaceBlock<qa_sched::ObservedSink>();
        const std::shared_ptr<gr::BlockModel> managed = outerFlow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        expect(outerFlow.connect(outerFlow.blocks()[0], gr::PortDefinition{"out"}, managed, gr::PortDefinition{"in"}).has_value());
        expect(outerFlow.connect(managed, gr::PortDefinition{"out"}, outerFlow.blocks()[1], gr::PortDefinition{"in"}).has_value());

        qa_sched::TestScheduler parent;
        expect(parent.exchange(std::move(outerFlow)).has_value());

        for (std::size_t run = 1UZ; run <= 2UZ; ++run) {
            expect(parent.changeStateTo(INITIALISED).has_value()) << std::format("run {} did not initialize", run);
            expect(parent.changeStateTo(RUNNING).has_value()) << std::format("run {} did not start", run);

            const std::size_t nExpected = run * qa_sched::kSamplesPerRun;
            expect(qa_sched::awaitCondition([nExpected] { return qa_sched::gObservedSamples.load(std::memory_order_relaxed) >= nExpected; })) << std::format("run {} did not deliver its samples", run);
            expect(eq(qa_sched::gObservedSamples.load(std::memory_order_relaxed), nExpected)) << std::format("run {}: the sink count differs from the source count", run);
            expect(eq(source.out.nReaders(), 1UZ)) << std::format("run {}: the edge into the exported input has no reader", run);
            expect(eq(second.out.nReaders(), 1UZ)) << std::format("run {}: the edge out of the exported output has no reader", run);
            expect(sink.in.isConnected()) << std::format("run {}: the sink lost its input", run);

            expect(parent.changeStateTo(REQUESTED_STOP).has_value());
            expect(qa_sched::awaitState(parent, STOPPED)) << std::format("run {} did not stop", run);
        }
    };
};

namespace qa_sched {

using BreadthFirstScheduler = gr::scheduler::BreadthFirst<gr::scheduler::ExecutionPolicy::multi_threaded>;
using DepthFirstScheduler   = gr::scheduler::DepthFirst<gr::scheduler::ExecutionPolicy::multi_threaded>;

// the threads that ran each block's processOne(), keyed by the block
inline std::mutex                                       gProcessingThreadsMutex;
inline std::map<const void*, std::set<std::thread::id>> gProcessingThreads;

struct ThreadRecordingForwarder : gr::Block<ThreadRecordingForwarder> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(ThreadRecordingForwarder, in, out);

    float processOne(float value) {
        std::lock_guard lock(gProcessingThreadsMutex);
        gProcessingThreads[this].insert(std::this_thread::get_id());
        return value;
    }
};

[[nodiscard]] std::size_t nProcessingThreads(const void* block) {
    std::lock_guard lock(gProcessingThreadsMutex);
    const auto      found = gProcessingThreads.find(block);
    return found == gProcessingThreads.end() ? 0UZ : found->second.size();
}

// The parent's source feeds a sub-scheduler whose graph is a chain of three blocks, and the chain feeds the parent's
// sink. The sub-scheduler runs the chain on its own thread. The parent's job lists hold the sub-scheduler once and none
// of the chain's blocks, in every order.
template<typename TParent>
void checkSubSchedulerChainStaysInside() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    {
        std::lock_guard lock(gProcessingThreadsMutex);
        gProcessingThreads.clear();
    }

    gr::Graph innerFlow;
    auto&     first  = innerFlow.emplaceBlock<ThreadRecordingForwarder>();
    auto&     middle = innerFlow.emplaceBlock<ThreadRecordingForwarder>();
    auto&     last   = innerFlow.emplaceBlock<ThreadRecordingForwarder>();
    expect(innerFlow.connect<"out", "in">(first, middle).has_value());
    expect(innerFlow.connect<"out", "in">(middle, last).has_value());
    auto inner = std::make_shared<gr::SchedulerWrapper<SerialScheduler>>();
    inner->setGraph(std::move(innerFlow));
    expect(inner->exportPort(true, std::string(first.unique_name), gr::PortDirection::INPUT, "in", "in").has_value());
    expect(inner->exportPort(true, std::string(last.unique_name), gr::PortDirection::OUTPUT, "out", "out").has_value());

    gr::Graph outerFlow;
    std::ignore                                 = outerFlow.emplaceBlock<DoneSource>();
    auto&                                 sink  = outerFlow.emplaceBlock<CountingSink>();
    const std::shared_ptr<gr::BlockModel> child = outerFlow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
    expect(outerFlow.connect(outerFlow.blocks()[0], gr::PortDefinition{"out"}, child, gr::PortDefinition{"in"}).has_value());
    expect(outerFlow.connect(child, gr::PortDefinition{"out"}, outerFlow.blocks()[1], gr::PortDefinition{"in"}).has_value());

    TParent parent;
    expect(parent.exchange(std::move(outerFlow)).has_value());
    expect(parent.changeStateTo(INITIALISED).has_value());

    const std::array<std::string, 3UZ> chainNames{std::string(first.unique_name), std::string(middle.unique_name), std::string(last.unique_name)};
    std::size_t                        nChainBlocksListed = 0UZ;
    std::size_t                        nChildListed       = 0UZ;
    for (const auto& jobList : *parent.jobs()) {
        for (const auto& block : jobList) {
            nChainBlocksListed += static_cast<std::size_t>(std::ranges::count(chainNames, block->uniqueName()));
            nChildListed += block == child ? 1UZ : 0UZ;
        }
    }
    expect(eq(nChainBlocksListed, 0UZ)) << "the parent's job lists hold blocks of the sub-scheduler's chain";
    expect(eq(nChildListed, 1UZ)) << "the parent's job lists must hold the sub-scheduler once";
    if (nChainBlocksListed != 0UZ) {
        return; // the run would call work() on the chain's blocks from two threads at once
    }

    expect(runAndWaitWithin(parent, kEventBound)) << "the run did not complete";
    expect(eq(sink._nReceived, kSamplesBeforeTerminal)) << "the sink count differs from the source count";
    for (const ThreadRecordingForwarder* block : {&first, &middle, &last}) {
        expect(eq(nProcessingThreads(block), 1UZ)) << std::format("{} must run on the sub-scheduler's thread alone", block->unique_name);
    }
}

// The parent's graph is one sub-scheduler and holds no edge. The sub-scheduler's graph is a finite source and a sink.
// The parent's job lists hold the sub-scheduler once and no block of its graph. The sub-scheduler runs its stream to
// the end.
template<typename TParent>
void checkUnconnectedSubSchedulerRuns() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    gSubSchedulerSamples.store(0UZ, std::memory_order_relaxed);

    gr::Graph innerFlow;
    auto&     innerSource = innerFlow.emplaceBlock<DoneSource>();
    auto&     innerSink   = innerFlow.emplaceBlock<SharedCountingSink>();
    expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
    auto inner = std::make_shared<gr::SchedulerWrapper<SerialScheduler>>();
    inner->setGraph(std::move(innerFlow));

    gr::Graph                             outerFlow;
    const std::shared_ptr<gr::BlockModel> child = outerFlow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));

    TParent parent;
    expect(parent.exchange(std::move(outerFlow)).has_value());
    expect(parent.changeStateTo(INITIALISED).has_value());

    const std::array<std::string, 2UZ> innerNames{std::string(innerSource.unique_name), std::string(innerSink.unique_name)};
    std::size_t                        nInnerBlocksListed = 0UZ;
    std::size_t                        nChildListed       = 0UZ;
    for (const auto& jobList : *parent.jobs()) {
        for (const auto& block : jobList) {
            nInnerBlocksListed += static_cast<std::size_t>(std::ranges::count(innerNames, block->uniqueName()));
            nChildListed += block == child ? 1UZ : 0UZ;
        }
    }
    expect(gt(parent.jobs()->size(), 0UZ)) << "the parent holds no job list";
    expect(eq(nInnerBlocksListed, 0UZ)) << "the parent's job lists hold blocks of the sub-scheduler's graph";
    expect(eq(nChildListed, 1UZ)) << "the parent's job lists must hold the sub-scheduler once";
    if (parent.jobs()->empty()) {
        return; // the start requires at least one job list
    }

    expect(parent.changeStateTo(RUNNING).has_value());
    expect(awaitCondition([] { return gSubSchedulerSamples.load(std::memory_order_relaxed) >= kSamplesBeforeTerminal; })) << "the sub-scheduler's stream did not reach its end";
    expect(parent.changeStateTo(REQUESTED_STOP).has_value());
    expect(awaitCondition([&parent] { return parent.state() == STOPPED; })) << "the parent did not stop";
    expect(eq(gSubSchedulerSamples.load(std::memory_order_relaxed), kSamplesBeforeTerminal)) << "the sink count differs from the source count";
}

} // namespace qa_sched

const boost::ut::suite<"a sub-scheduler in its parent's execution order"> subSchedulerOrderTests = [] {
    using namespace boost::ut;

    "a simple parent leaves the sub-scheduler's chain to the sub-scheduler"_test = [] { qa_sched::checkSubSchedulerChainStaysInside<qa_sched::TestScheduler>(); };

    "a breadth-first parent leaves the sub-scheduler's chain to the sub-scheduler"_test = [] { qa_sched::checkSubSchedulerChainStaysInside<qa_sched::BreadthFirstScheduler>(); };

    "a depth-first parent leaves the sub-scheduler's chain to the sub-scheduler"_test = [] { qa_sched::checkSubSchedulerChainStaysInside<qa_sched::DepthFirstScheduler>(); };

    "a simple parent runs a sub-scheduler that has no edge in the parent's graph"_test = [] { qa_sched::checkUnconnectedSubSchedulerRuns<qa_sched::TestScheduler>(); };

    "a breadth-first parent runs a sub-scheduler that has no edge in the parent's graph"_test = [] { qa_sched::checkUnconnectedSubSchedulerRuns<qa_sched::BreadthFirstScheduler>(); };

    "a depth-first parent runs a sub-scheduler that has no edge in the parent's graph"_test = [] { qa_sched::checkUnconnectedSubSchedulerRuns<qa_sched::DepthFirstScheduler>(); };
};

namespace qa_sched {

using PoolParkingScheduler    = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;
using PoolParkingBreadthFirst = gr::scheduler::BreadthFirst<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;
using PoolParkingDepthFirst   = gr::scheduler::DepthFirst<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;

constexpr std::string_view kParkingPoolName = "qa_parking_cpu";

// runs a finite chain of four blocks under TScheduler on a pool of four threads. The run is too short for a worker to
// park; qa_SchedulerLifecycle_analysis times the park and its wake
template<typename TScheduler>
void expectFiniteChainRunsToEnd() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    auto      pool = fixedPool(kParkingPoolName, 4U);
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<DoneSource>();
    auto&     first  = flow.emplaceBlock<Forwarder>();
    auto&     second = flow.emplaceBlock<Forwarder>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, first).has_value());
    expect(flow.connect<"out", "in">(first, second).has_value());
    expect(flow.connect<"out", "in">(second, sink).has_value());

    TScheduler scheduler({{"poolName", std::string(kParkingPoolName)}});
    expect(scheduler.exchange(std::move(flow)).has_value());

    std::expected<void, gr::Error> result;
    expect(runAndWaitWithin(scheduler, kEventBound, [] {}, &result)) << "the finite graph did not end";
    expect(result.has_value()) << "a finite graph's run must succeed";
    expect(eq(sink._nReceived, kSamplesBeforeTerminal)) << "every sample of the stream reaches the sink";
    expect(scheduler.state() == STOPPED) << "the run must end STOPPED";
}

} // namespace qa_sched

const boost::ut::suite<"a finite graph under multi_threaded_blocking"> poolParkingRunTests = [] {
    using namespace boost::ut;

    "a simple scheduler runs a finite graph to its end under multi_threaded_blocking"_test = [] { qa_sched::expectFiniteChainRunsToEnd<qa_sched::PoolParkingScheduler>(); };

    "a breadth-first scheduler runs a finite graph to its end under multi_threaded_blocking"_test = [] { qa_sched::expectFiniteChainRunsToEnd<qa_sched::PoolParkingBreadthFirst>(); };

    "a depth-first scheduler runs a finite graph to its end under multi_threaded_blocking"_test = [] { qa_sched::expectFiniteChainRunsToEnd<qa_sched::PoolParkingDepthFirst>(); };
};

namespace qa_sched {

// the number of samples the loop's blocks found at their inputs. Each block consumes what it finds and publishes nothing.
// The count therefore holds the samples primed on the loop's edges.
inline std::atomic<std::size_t> gLoopSamples{0UZ};

struct LoopAbsorber : gr::Block<LoopAbsorber> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(LoopAbsorber, in, out);

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        gLoopSamples.fetch_add(inSpan.size(), std::memory_order_relaxed);
        std::ignore = inSpan.consume(inSpan.size());
        outSpan.publish(0UZ);
        return gr::work::Status::OK;
    }
};

struct Loop {
    LoopAbsorber* front;
    LoopAbsorber* back;
};

[[nodiscard]] Loop addLoop(gr::Graph& flow) {
    using namespace boost::ut;

    auto& front = flow.emplaceBlock<LoopAbsorber>();
    auto& back  = flow.emplaceBlock<LoopAbsorber>();
    expect(flow.connect<"out", "in">(front, back).has_value());
    expect(flow.connect<"out", "in">(back, front).has_value());
    return {&front, &back};
}

struct LoopStart {
    std::size_t nPrimedSamples     = 0UZ;
    std::size_t nPrimingErrors     = 0UZ;
    std::size_t nPrimedAfterResume = 0UZ;
};

// the start primes before the first work() call on the loop. The count is final once a sample has arrived and both
// inputs are empty.
[[nodiscard]] LoopStart startLoop(gr::Graph flow, Loop loop) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    gLoopSamples.store(0UZ, std::memory_order_relaxed);
    TestScheduler scheduler;
    gr::MsgPortIn fromScheduler;
    expect(scheduler.msgOut.connect(fromScheduler).has_value());
    expect(scheduler.exchange(std::move(flow)).has_value());
    expect(scheduler.changeStateTo(INITIALISED).has_value());
    expect(scheduler.changeStateTo(RUNNING).has_value());
    expect(awaitCondition([&loop] { return gLoopSamples.load(std::memory_order_relaxed) > 0UZ && loop.front->in.available() == 0UZ && loop.back->in.available() == 0UZ; })) << "the primed samples did not drain";

    LoopStart result{.nPrimedSamples = gLoopSamples.load(std::memory_order_relaxed)};
    auto      messages    = fromScheduler.streamReader().get();
    result.nPrimingErrors = static_cast<std::size_t>(std::ranges::count_if(messages, [](const gr::Message& message) { return message.endpoint == "connectPendingEdges()" && !message.data.has_value(); }));
    std::ignore           = messages.consume(messages.size());

    // the resume primes before it returns. Both inputs empty after it means the loop consumed what the resume primed.
    expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
    expect(awaitState(scheduler, PAUSED)) << "the loop's scheduler did not pause";
    expect(scheduler.changeStateTo(RUNNING).has_value());
    expect(awaitCondition([&loop] { return loop.front->in.available() == 0UZ && loop.back->in.available() == 0UZ; })) << "the samples primed at the resume did not drain";
    result.nPrimedAfterResume = gLoopSamples.load(std::memory_order_relaxed);

    expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
    expect(awaitState(scheduler, STOPPED)) << "the loop's scheduler did not stop";
    return result;
}

} // namespace qa_sched

const boost::ut::suite<"a feedback loop inside a group"> nestedLoopPrimingTests = [] {
    using namespace boost::ut;

    "a loop inside a transparent subgraph or a sub-scheduler is primed as often as one at the top level"_test = [] {
        gr::Graph                 topFlow;
        const qa_sched::Loop      topLoop = qa_sched::addLoop(topFlow);
        const qa_sched::LoopStart top     = qa_sched::startLoop(std::move(topFlow), topLoop);
        expect(gt(top.nPrimedSamples, 0UZ)) << "a loop at the top level must be primed";

        auto                 wrapper   = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        const qa_sched::Loop groupLoop = qa_sched::addLoop(*wrapper->graph());
        gr::Graph            groupFlow;
        std::ignore                     = groupFlow.addBlock(wrapper);
        const qa_sched::LoopStart group = qa_sched::startLoop(std::move(groupFlow), groupLoop);
        expect(eq(group.nPrimedSamples, top.nPrimedSamples)) << "a loop inside a transparent subgraph";
        expect(eq(group.nPrimingErrors, top.nPrimingErrors)) << "priming errors for a loop inside a transparent subgraph";
        expect(eq(group.nPrimedAfterResume, top.nPrimedAfterResume)) << "a loop inside a transparent subgraph after a pause and resume";

        gr::Graph            innerFlow;
        const qa_sched::Loop childLoop = qa_sched::addLoop(innerFlow);
        auto                 inner     = std::make_shared<gr::SchedulerWrapper<qa_sched::SerialScheduler>>();
        inner->setGraph(std::move(innerFlow));
        gr::Graph childFlow;
        std::ignore                     = childFlow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        const qa_sched::LoopStart child = qa_sched::startLoop(std::move(childFlow), childLoop);
        expect(eq(child.nPrimedSamples, top.nPrimedSamples)) << "a loop inside a sub-scheduler";
        expect(eq(child.nPrimingErrors, top.nPrimingErrors)) << "priming errors for a loop inside a sub-scheduler";
        expect(eq(child.nPrimedAfterResume, top.nPrimedAfterResume)) << "a loop inside a sub-scheduler after a pause and resume";
    };
};

namespace qa_sched {

// publishes samples. Its stop() hook reports that it has begun and returns only once the test releases it, which holds
// the scheduler's stop() inside its sweep while the scheduler reads REQUESTED_STOP
struct HeldStopSource : gr::Block<HeldStopSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HeldStopSource, out);

    std::atomic<bool>* _entered  = nullptr;
    std::atomic<bool>* _released = nullptr;

    void stop() {
        _entered->store(true);
        _entered->notify_all();
        _released->wait(false);
    }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

} // namespace qa_sched

const boost::ut::suite<"a stop requested while exchange() stops a running graph"> plainSwapStopTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // exchange() from a thread outside the scheduler stops the running graph and then restores RUNNING with the new
    // graph. The old graph's stop() hook holds that stop while the scheduler reads REQUESTED_STOP. A stop requested
    // then changes no state. The exchange must still install the new graph and leave the scheduler STOPPED.
    "a stop requested while exchange() stops a running multi_threaded graph is kept"_test = [] {
        std::atomic<bool> stopEntered{false};
        std::atomic<bool> stopReleased{false};

        gr::Graph oldFlow;
        auto&     held    = oldFlow.emplaceBlock<qa_sched::HeldStopSource>();
        auto&     oldSink = oldFlow.emplaceBlock<qa_sched::ObservedSink>();
        expect(oldFlow.connect<"out", "in">(held, oldSink).has_value());
        held._entered  = &stopEntered; // the wrapper holding the block lives on the heap. The pointers stay valid after the move.
        held._released = &stopReleased;

        gr::Graph         newFlow;
        auto&             newSource     = newFlow.emplaceBlock<qa_sched::RaceSource>();
        auto&             newSink       = newFlow.emplaceBlock<qa_sched::CountingSink>();
        const std::string newSourceName = std::string(newSource.unique_name);
        expect(newFlow.connect<"out", "in">(newSource, newSink).has_value());

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(oldFlow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        const std::size_t observedBefore = qa_sched::gObservedSamples.load(std::memory_order_relaxed);
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_sched::awaitObservedSamplesAbove(observedBefore)) << "the first graph moved no samples";

        std::atomic<bool> swapSucceeded{false};
        std::thread       swapper([&scheduler, &newFlow, &swapSucceeded] { swapSucceeded.store(scheduler.exchange(std::move(newFlow)).has_value()); });
        stopEntered.wait(false);
        expect(scheduler.state() == REQUESTED_STOP) << "the exchange's stop did not hold the scheduler in REQUESTED_STOP";
        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value()) << "the stop request was refused";
        stopReleased.store(true);
        stopReleased.notify_all();
        swapper.join();

        expect(swapSucceeded.load()) << "the exchange failed";
        expect(std::ranges::any_of(scheduler.graph().blocks(), [&newSourceName](const auto& block) { return block->uniqueName() == newSourceName; })) << "the new graph is not installed";
        expect(scheduler.state() == STOPPED) << std::format("the stop requested during the exchange was lost: the scheduler reads {}", gr::meta::enumName(scheduler.state()).value_or(""));
        if (gr::lifecycle::isActive(scheduler.state())) {
            expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        }
        expect(qa_sched::awaitState(scheduler, STOPPED));
    };
};

namespace qa_sched {

void sendLifecycleRequest(gr::MsgPortOut& toScheduler, std::string_view schedulerName, gr::lifecycle::State state) {
    auto span           = toScheduler.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(1UZ);
    span[0].cmd         = gr::message::Command::Set;
    span[0].serviceName = schedulerName;
    span[0].endpoint    = gr::block::property::kLifeCycleState;
    span[0].data        = gr::property_map{{"state", std::string(gr::meta::enumName(state).value_or(""))}};
    span.publish(1UZ);
}

// runs runAndWait() on its own thread. With restartFirst it sends a stop, a reset and a start in one batch and waits for
// the restarted run to move samples. It then sends a stop by message and reports whether the runner's call returned. On
// a miss it stops the scheduler from the test thread. A scheduler whose runner still does not return is leaked, so the
// case fails instead of hanging.
template<typename TScheduler>
[[nodiscard]] bool stopByMessageEndsRun(bool restartFirst) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;
    gStartHooks.store(0, std::memory_order_release);
    gObservedSamples.store(0UZ, std::memory_order_relaxed);

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<RaceSource>();
    auto&     sink   = flow.emplaceBlock<ObservedSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    auto scheduler = std::make_unique<TScheduler>();
    expect(scheduler->exchange(std::move(flow)).has_value());
    gr::MsgPortOut toScheduler;
    expect(toScheduler.connect(scheduler->msgIn).has_value());

    auto        runnerDone = std::make_shared<std::atomic<bool>>(false);
    TScheduler* raw        = scheduler.get();
    std::thread runner([raw, runnerDone] {
        std::ignore = raw->runAndWait();
        runnerDone->store(true, std::memory_order_release);
    });
    expect(awaitObservedSamplesAbove(0UZ)) << "the first run moved no samples";
    if (restartFirst) {
        sendRestartBatch(toScheduler, scheduler->unique_name);
        expect(awaitCondition([] { return gStartHooks.load(std::memory_order_acquire) >= 2; })) << "the start in the batch never started the blocks";
        expect(awaitObservedSamplesAbove(gObservedSamples.load(std::memory_order_relaxed))) << "the restarted run moved no samples";
    }

    sendLifecycleRequest(toScheduler, scheduler->unique_name, REQUESTED_STOP);
    const bool ended = awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); });
    if (!ended) {
        std::ignore = scheduler->changeStateTo(REQUESTED_STOP);
    }
    if (!awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); })) {
        runner.detach();
        std::ignore = scheduler.release();
        return false;
    }
    runner.join();
    return ended;
}

} // namespace qa_sched

const boost::ut::suite<"a restart applied once the workers have left"> deferredRestartTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // the control: without a restart, a stop by message ends a single-threaded run
    "a stop by message ends a single-threaded run"_test = []<typename TPolicy>() { expect(qa_sched::stopByMessageEndsRun<typename TPolicy::type>(false)) << "the stop by message did not end the run"; } | std::tuple<std::type_identity<qa_sched::SerialScheduler>, std::type_identity<qa_sched::BlockingScheduler>>{};

    // the restarted run must answer the scheduler's messages as the first run did
    "a stop by message ends a single-threaded run that a message restarted"_test = []<typename TPolicy>() { expect(qa_sched::stopByMessageEndsRun<typename TPolicy::type>(true)) << "the restarted run ignored the stop by message"; } | std::tuple<std::type_identity<qa_sched::SerialScheduler>, std::type_identity<qa_sched::BlockingScheduler>>{};

#ifdef GR_TEST_WITH_BLOCK_LIBRARY
    // The scheduler comes from the shared object, which runs its workers and applies its restarts with code of its own.
    // The probe block asks the scheduler with this program's code. The first start runs on the caller's thread, and the
    // scheduler refuses that thread a swap while the run starts. A restart by message starts the blocks on the thread
    // that applies it, and the scheduler admits a swap from that thread
    "a scheduler from a shared object reads its own worker and its restarting thread from a program's code"_test = [] {
        expect(fatal(qa_sched::loadCrossObjectLibrary())) << "the shared object did not load";
        qa_sched::gMarkWorkCalls.store(0UZ);
        qa_sched::gMarkOwnWorkerCalls.store(0UZ);
        qa_sched::gMarkStarts.store(0UZ);
        qa_sched::gMarkFirstStartAdmitted.store(false);
        qa_sched::gMarkRestartAdmitted.store(false);

        std::unique_ptr<gr::SchedulerModel> model = gr::globalSchedulerRegistry().create(qa_sched::kLibraryScheduler, gr::property_map{});
        expect(fatal(model != nullptr));
        auto* scheduler = static_cast<gr::testing::CrossObjectScheduler*>(model->asBlockModel()->raw());

        gr::Graph flow;
        auto&     probe  = flow.emplaceBlock<qa_sched::ThreadMarkProbe>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        probe._scheduler = scheduler;
        expect(flow.connect<"out", "in">(probe, sink).has_value());
        model->setGraph(std::move(flow));
        gr::MsgPortOut toScheduler;
        expect(toScheduler.connect(scheduler->msgIn).has_value());

        std::thread runner([&model] { std::ignore = model->runAndWait(); });
        expect(qa_sched::awaitCondition([] { return qa_sched::gMarkWorkCalls.load() > 0UZ; })) << "the first run made no work() call";
        qa_sched::sendRestartBatch(toScheduler, scheduler->unique_name);
        expect(qa_sched::awaitCondition([] { return qa_sched::gMarkStarts.load() >= 2UZ; })) << "the start in the batch never started the blocks";
        const std::size_t callsAfterRestart = qa_sched::gMarkWorkCalls.load();
        expect(qa_sched::awaitCondition([callsAfterRestart] { return qa_sched::gMarkWorkCalls.load() > callsAfterRestart; })) << "the restarted run made no work() call";
        gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler->unique_name, gr::block::property::kLifeCycleState, gr::property_map{{"state", std::string("REQUESTED_STOP")}});
        runner.join();

        const std::size_t nWorkCalls = qa_sched::gMarkWorkCalls.load();
        const std::size_t nOwn       = qa_sched::gMarkOwnWorkerCalls.load();
        std::println("scheduler from a shared object: {} of {} work() calls on its own worker, first start admitted a swap: {}, restart admitted a swap: {}", nOwn, nWorkCalls, qa_sched::gMarkFirstStartAdmitted.load(), qa_sched::gMarkRestartAdmitted.load());
        expect(eq(nOwn, nWorkCalls)) << "a work() call on the scheduler's worker did not read as its own worker";
        expect(!qa_sched::gMarkFirstStartAdmitted.load()) << "the caller's thread was admitted to swap the starting run";
        expect(qa_sched::gMarkRestartAdmitted.load()) << "the thread that applies the restart was refused a swap";
    };
#endif
};

const boost::ut::suite<"a child's error drained after the stop"> drainedErrorAfterStopTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // the stop arrives by message, and a worker runs it. The sink's stop hook reports an error. The same message pass
    // drains that error on the worker after the stop retired the run, with no reader on msgOut
    "a child's error drained on a worker after the stop leaves STOPPED, fails runAndWait() with the child's name and lets a restart run"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::StopActionSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        const std::string sinkName(sink.unique_name);
        sink._onStop = [&sink] {
            if (sink._nStopCalls == 0) {
                sink.emitErrorMessage("stop", qa_sched::kFlushFailure);
            }
        };
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        gr::MsgPortOut toScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());

        auto runOnce = [&scheduler](auto stopRun) {
            std::expected<void, gr::Error> outcome;
            std::atomic<bool>              done{false};
            std::thread                    runner([&scheduler, &outcome, &done] {
                outcome = scheduler.runAndWait();
                done.store(true, std::memory_order_release);
            });
            expect(qa_sched::awaitObservedSamplesAbove(qa_sched::gObservedSamples.load(std::memory_order_relaxed))) << "the run moved no samples";
            stopRun();
            if (!qa_sched::awaitCondition([&done] { return done.load(std::memory_order_acquire); })) {
                std::ignore = scheduler.changeStateTo(REQUESTED_STOP);
            }
            runner.join();
            return outcome;
        };

        const auto first = runOnce([&] { qa_sched::sendLifecycleRequest(toScheduler, scheduler.unique_name, REQUESTED_STOP); });
        expect(eq(sink._nStopCalls, 1)) << "the stop by message did not reach the sink";
        expect(!first.has_value()) << "a run whose child reported an error while stopping is reported as a clean stop";
        if (!first.has_value()) {
            expect(first.error().message.find(sinkName) != std::string::npos) << "the run's error does not name the child";
            expect(first.error().message.find(qa_sched::kFlushFailure) != std::string::npos) << "the run's error does not carry the child's error";
        }
        expect(scheduler.state() == STOPPED) << std::format("the stop's STOPPED must stay the scheduler's state, it reads {}", gr::meta::enumName(scheduler.state()).value_or(""));

        const auto second = runOnce([&scheduler] { std::ignore = scheduler.changeStateTo(REQUESTED_STOP); });
        expect(second.has_value()) << "the restart after the stop failed";
        expect(eq(sink._nStopCalls, 2)) << "the restarted run did not stop";
    };
};

const boost::ut::suite<"a message output that nothing drains"> undrainedOutputTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // A reader is connected to msgOut and never consumes. The sink's notifications fill msgOut, and those that do not
    // fit are dropped. A request to the scheduler and one to the sink arrive while msgOut is full. The run keeps
    // moving samples, and both replies arrive once the reader drains msgOut.
    "a reply to a full message output waits for room and the run continues"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::NotifyingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::TestScheduler scheduler;
        gr::MsgPortOut          toScheduler;
        gr::MsgPortIn           fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());

        const std::size_t capacity = fromScheduler.buffer().streamBuffer.size();
        expect(qa_sched::awaitCondition([&] { return fromScheduler.streamReader().available() >= capacity; })) << "msgOut never filled";
        const std::size_t droppedAtFull = gr::message::droppedMessageCount().load();
        expect(qa_sched::awaitCondition([&] { return gr::message::droppedMessageCount().load() > droppedAtFull; })) << "no notification was dropped from a full msgOut";

        gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::block::property::kEcho, gr::property_map{}, "scheduler-request");
        gr::sendMessage<gr::message::Command::Set>(toScheduler, sink.unique_name, gr::block::property::kEcho, gr::property_map{}, "sink-request");
        expect(qa_sched::awaitCondition([&] { return scheduler.msgIn.streamReader().available() == 0UZ; })) << "the scheduler did not take the requests";
        const std::size_t samplesAtRequests = sink._nReceived.load();
        expect(qa_sched::awaitCondition([&] { return sink._nReceived.load() > samplesAtRequests; })) << "the run stopped moving samples after the requests";
        expect(scheduler.state() == RUNNING) << "the run left RUNNING";

        bool schedulerReplied = false;
        bool sinkReplied      = false;
        expect(qa_sched::awaitCondition([&] {
            auto messages = fromScheduler.streamReader().get();
            for (const gr::Message& message : messages) {
                schedulerReplied = schedulerReplied || (message.clientRequestID == "scheduler-request" && message.cmd == gr::message::Command::Final);
                sinkReplied      = sinkReplied || (message.clientRequestID == "sink-request" && message.cmd == gr::message::Command::Final);
            }
            std::ignore = messages.consume(messages.size());
            return schedulerReplied && sinkReplied;
        }));
        expect(schedulerReplied) << "the scheduler's reply never arrived";
        expect(sinkReplied) << "the sink's reply never arrived";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the run did not stop";
    };
};

namespace qa_sched {

constexpr std::string_view kOwnRequestPoolName = "qa_own_request_cpu";

template<typename TScheduler>
struct WorkQuiescenceProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] std::size_t nWorkQuiescenceRequests() { return gr::atomic_ref(this->_nWorkQuiescenceRequests).load_acquire(); }

    [[nodiscard]] bool workQuiescenceRequested() { return nWorkQuiescenceRequests() > 0UZ; }

    // a request for work quiescence is in force while a counted work() call is open
    [[nodiscard]] bool requestWaitsForWork() { return workQuiescenceRequested() && gr::atomic_ref(this->_nWorkersInWork).load_acquire() > 0UZ; }
};

// shared by a source, a stage and a sink. The stage sends a request to its own scheduler from inside its first
// processOne() call. With holdSource, the source first enters a work() call that it holds until the scheduler requests
// work quiescence, at most kStageWait. The source and the sink count the stop() and pause() hooks that ran while they
// were inside processOne() or processBulk().
struct OwnRequestProbe {
    std::function<bool()>              request;
    std::function<bool()>              workQuiescenceRequested;
    bool                               holdSource = false;
    std::atomic<bool>                  stageWaits{false};
    std::atomic<bool>                  sourceHeld{false};
    std::atomic<bool>                  requestAccepted{false};
    std::atomic<bool>                  requestReturned{false};
    std::array<std::atomic<bool>, 3UZ> inWork{};
    std::atomic<std::size_t>           nHooksDuringWork{0UZ};

    void hookRan(std::size_t index) {
        if (inWork[index].load(std::memory_order_acquire)) {
            nHooksDuringWork.fetch_add(1UZ, std::memory_order_relaxed);
        }
    }
};

// one sample per work() call
struct OwnRequestSource : gr::Block<OwnRequestSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OwnRequestSource, out);

    OwnRequestProbe* _probe = nullptr;

    void stop() { _probe->hookRan(0UZ); }
    void pause() { _probe->hookRan(0UZ); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (outSpan.size() == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        _probe->inWork[0UZ].store(true, std::memory_order_release);
        if (_probe->holdSource && _probe->stageWaits.load(std::memory_order_acquire) && !_probe->sourceHeld.exchange(true, std::memory_order_acq_rel)) {
            std::ignore = awaitCondition(_probe->workQuiescenceRequested, kStageWait);
        }
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        _probe->inWork[0UZ].store(false, std::memory_order_release);
        return gr::work::Status::OK;
    }
};

struct OwnRequestStage : gr::Block<OwnRequestStage> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OwnRequestStage, in, out);

    OwnRequestProbe* _probe = nullptr;

    [[nodiscard]] float processOne(float sample) {
        if (!_probe->stageWaits.exchange(true, std::memory_order_acq_rel)) {
            if (_probe->holdSource) {
                std::ignore = awaitCondition([this] { return _probe->sourceHeld.load(std::memory_order_acquire); }, kStageWait);
            }
            _probe->requestAccepted.store(_probe->request(), std::memory_order_release);
            _probe->requestReturned.store(true, std::memory_order_release);
        }
        return sample;
    }
};

struct OwnRequestSink : gr::Block<OwnRequestSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(OwnRequestSink, in);

    OwnRequestProbe* _probe = nullptr;

    void stop() { _probe->hookRan(2UZ); }
    void pause() { _probe->hookRan(2UZ); }

    void processOne(float) const {
        _probe->inWork[2UZ].store(true, std::memory_order_release);
        _probe->inWork[2UZ].store(false, std::memory_order_release);
    }
};

// runs source, stage and sink under TScheduler, and the stage sends `request` to the scheduler from inside its own
// processOne() call. Under multi_threaded the source holds a work() call of its own worker when the request arrives. A
// pause is followed by a stop from the test's thread. A scheduler whose request or run does not return is leaked with
// its probe. The case then fails instead of hanging.
template<typename TScheduler>
void expectRequestFromOwnWorkReturns(gr::lifecycle::State request) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;
    static constexpr bool kWorkerPerBlock = TScheduler::executionPolicy() == gr::scheduler::ExecutionPolicy::multi_threaded;

    auto pool         = fixedPool(kOwnRequestPoolName, 4U);
    auto probe        = std::make_unique<OwnRequestProbe>();
    probe->holdSource = kWorkerPerBlock;
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<OwnRequestSource>();
    auto&     stage  = flow.emplaceBlock<OwnRequestStage>();
    auto&     sink   = flow.emplaceBlock<OwnRequestSink>();
    source._probe    = probe.get();
    stage._probe     = probe.get();
    sink._probe      = probe.get();
    expect(flow.connect<"out", "in">(source, stage).has_value());
    expect(flow.connect<"out", "in">(stage, sink).has_value());

    auto scheduler = std::make_unique<WorkQuiescenceProbe<TScheduler>>(gr::property_map{{"poolName", std::string(kOwnRequestPoolName)}});
    expect(scheduler->exchange(std::move(flow)).has_value());
    WorkQuiescenceProbe<TScheduler>* raw = scheduler.get();
    probe->request                       = [raw, request] { return raw->changeStateTo(request).has_value(); };
    probe->workQuiescenceRequested       = [raw] { return raw->workQuiescenceRequested(); };

    auto        runnerDone = std::make_shared<std::atomic<bool>>(false);
    auto        result     = std::make_shared<std::expected<void, gr::Error>>();
    std::thread runner([raw, runnerDone, result] {
        *result = raw->runAndWait();
        runnerDone->store(true, std::memory_order_release);
    });

    const bool returned = awaitCondition([&probe] { return probe->requestReturned.load(std::memory_order_acquire); });
    expect(returned) << "the request made inside a work() call waited for that call";
    if (returned && request == REQUESTED_PAUSE) {
        expect(raw->state() == PAUSED) << "the scheduler did not pause";
        expect(raw->changeStateTo(REQUESTED_STOP).has_value());
    }
    const bool ended = returned && awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); });
    expect(ended) << "the run did not end";
    if (!ended) {
        runner.detach();
        std::ignore = scheduler.release();
        std::ignore = probe.release();
        return;
    }
    runner.join();
    expect(probe->requestAccepted.load(std::memory_order_acquire)) << "the scheduler refused the request";
    expect(result->has_value()) << "a stopped run must succeed";
    expect(raw->state() == STOPPED) << "the run must end STOPPED";
    expect(probe->sourceHeld.load(std::memory_order_acquire) == kWorkerPerBlock) << "the source made no work() call while the stage waited";
    expect(eq(probe->nHooksDuringWork.load(), 0UZ)) << "a hook of another block ran during its own work() call";
}

constexpr std::string_view kHeldWorkPoolName = "qa_held_work_cpu";

// shared by a HeldWorkGate and the HeldWorkSource that feeds it. The source holds one work() call while mayHold()
// allows it, until endHold() reads true or the source's stop() hook runs, at most kStageWait. The gate comes first in the graph, and a sweep reaches it before the source. The gate's first stop() hook waits until the
// source holds its call or the scheduler requests work quiescence, at most kStageWait. A sweep that does not wait for
// the held call then runs the source's stop() hook during that call.
struct HeldWorkProbe {
    std::function<bool()>    workQuiescenceRequested;
    std::function<bool()>    endHold;
    std::function<bool()>    mayHold;
    std::atomic<bool>        held{false};
    std::atomic<bool>        inWork{false};
    std::atomic<bool>        gateWaited{false};
    std::atomic<std::size_t> nSourceHooks{0UZ};
    std::atomic<std::size_t> nHooksDuringWork{0UZ};
};

// one sample per work() call
struct HeldWorkSource : gr::Block<HeldWorkSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HeldWorkSource, out);

    HeldWorkProbe* _probe = nullptr;

    void stop() {
        if (_probe->inWork.load(std::memory_order_acquire)) {
            _probe->nHooksDuringWork.fetch_add(1UZ, std::memory_order_relaxed);
        }
        _probe->nSourceHooks.fetch_add(1UZ, std::memory_order_release);
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (outSpan.size() == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        if (_probe->mayHold() && !_probe->held.exchange(true, std::memory_order_acq_rel)) {
            _probe->inWork.store(true, std::memory_order_release);
            std::ignore = awaitCondition([this] { return _probe->endHold() || _probe->nSourceHooks.load(std::memory_order_acquire) > 0UZ; }, kStageWait);
            _probe->inWork.store(false, std::memory_order_release);
        }
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        return gr::work::Status::OK;
    }
};

struct HeldWorkGate : gr::Block<HeldWorkGate> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(HeldWorkGate, in);

    HeldWorkProbe* _probe = nullptr;

    void stop() {
        if (!_probe->gateWaited.exchange(true, std::memory_order_acq_rel)) {
            std::ignore = awaitCondition([this] { return _probe->inWork.load(std::memory_order_acquire) || _probe->workQuiescenceRequested(); }, kStageWait);
        }
    }

    void processOne(float) {}
};

// runs a HeldWorkGate and the HeldWorkSource that feeds it under TScheduler, and replaces the graph by message while the
// source holds a work() call. A scheduler whose run does not end is leaked with its probe. The case then fails instead
// of hanging.
template<typename TScheduler>
void expectReplacementWaitsForHeldWork() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    auto      pool  = fixedPool(kHeldWorkPoolName, 4U);
    auto      probe = std::make_unique<HeldWorkProbe>();
    gr::Graph flow;
    auto&     gate   = flow.emplaceBlock<HeldWorkGate>();
    auto&     source = flow.emplaceBlock<HeldWorkSource>();
    gate._probe      = probe.get();
    source._probe    = probe.get();
    expect(flow.connect<"out", "in">(source, gate).has_value());

    auto scheduler   = std::make_unique<WorkQuiescenceProbe<TScheduler>>(gr::property_map{{"poolName", std::string(kHeldWorkPoolName)}});
    auto toScheduler = std::make_unique<gr::MsgPortOut>();
    expect(toScheduler->connect(scheduler->msgIn).has_value());
    expect(scheduler->exchange(std::move(flow)).has_value());
    WorkQuiescenceProbe<TScheduler>* raw = scheduler.get();
    probe->workQuiescenceRequested       = [raw] { return raw->workQuiescenceRequested(); };
    probe->endHold                       = [raw] { return raw->requestWaitsForWork(); };
    probe->mayHold                       = [raw] { return raw->state() == RUNNING; };

    auto        runnerDone = std::make_shared<std::atomic<bool>>(false);
    std::thread runner([raw, runnerDone] {
        std::ignore = raw->runAndWait();
        runnerDone->store(true, std::memory_order_release);
    });

    expect(awaitCondition([&probe] { return probe->inWork.load(std::memory_order_acquire); })) << "the source did not hold a work() call";
    gr::sendMessage<gr::message::Command::Set>(*toScheduler, raw->unique_name, gr::scheduler::property::kGraphGRC, gr::property_map{{"value", gr::saveGrc(gr::globalPluginLoader(), gr::Graph{})}}, "replace");
    expect(awaitCondition([&probe] { return probe->nSourceHooks.load(std::memory_order_acquire) > 0UZ; })) << "the replacement did not stop the source";
    if (gr::lifecycle::isActive(raw->state())) {
        std::ignore = raw->changeStateTo(REQUESTED_STOP);
    }
    const bool ended = awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); });
    expect(ended) << "the run did not end";
    if (!ended) {
        runner.detach();
        std::ignore = scheduler.release();
        std::ignore = toScheduler.release();
        std::ignore = probe.release();
        return;
    }
    runner.join();
    expect(eq(probe->nHooksDuringWork.load(), 0UZ)) << "the replacement ran the source's stop() hook during its held work() call";
}

constexpr std::string_view kNestedBlockingPoolName      = "qa_nested_blocking_cpu";
constexpr std::string_view kNestedBlockingInnerPoolName = "qa_nested_blocking_inner_cpu";

// shared by two StopAwaitingSources, one in each slot
struct StopAwaitProbe {
    std::array<std::atomic<bool>, 2UZ> waiting{};
    std::array<std::atomic<bool>, 2UZ> stopped{};
    std::array<std::atomic<bool>, 2UZ> endedByHook{};
    std::array<std::atomic<bool>, 2UZ> waitEnded{};
};

// a device that blocks in work() until its stop() hook runs. The first work() call waits for the hook, at most
// kStageWait, and records whether the hook ended the wait. One sample per work() call
struct StopAwaitingSource : gr::Block<StopAwaitingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(StopAwaitingSource, out);

    StopAwaitProbe* _probe = nullptr;
    std::size_t     _slot  = 0UZ;

    [[nodiscard]] constexpr bool isBlocking() const noexcept { return true; }

    void stop() { _probe->stopped[_slot].store(true, std::memory_order_release); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (outSpan.size() == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        if (!_probe->waiting[_slot].exchange(true, std::memory_order_acq_rel)) {
            const bool byHook = awaitCondition([this] { return _probe->stopped[_slot].load(std::memory_order_acquire); }, kStageWait);
            _probe->endedByHook[_slot].store(byHook, std::memory_order_release);
            _probe->waitEnded[_slot].store(true, std::memory_order_release);
        }
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        return gr::work::Status::OK;
    }
};

// runs a StopAwaitingSource inside a transparent subgraph and one inside a sub-scheduler, each feeding a CountingSink,
// under TestScheduler. Once both wait in work(), a message replaces the graph. A scheduler whose run does not end is
// leaked with its probe. The case then fails instead of hanging.
void expectGraphReplacementStopsNestedBlockingBlocks() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    auto pool      = fixedPool(kNestedBlockingPoolName, 4U);
    auto innerPool = fixedPool(kNestedBlockingInnerPoolName, 3U);
    auto probe     = std::make_unique<StopAwaitProbe>();

    auto  subgraph        = std::make_shared<gr::GraphWrapper<gr::Graph>>();
    auto& subgraphSource  = subgraph->graph()->emplaceBlock<StopAwaitingSource>();
    auto& subgraphSink    = subgraph->graph()->emplaceBlock<CountingSink>();
    subgraphSource._probe = probe.get();
    subgraphSource._slot  = 0UZ;
    expect(subgraph->graph()->connect<"out", "in">(subgraphSource, subgraphSink).has_value());

    gr::Graph innerFlow;
    auto&     innerSource = innerFlow.emplaceBlock<StopAwaitingSource>();
    auto&     innerSink   = innerFlow.emplaceBlock<CountingSink>();
    innerSource._probe    = probe.get();
    innerSource._slot     = 1UZ;
    expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
    auto inner = std::make_shared<gr::SchedulerWrapper<TestScheduler>>(gr::property_map{{"poolName", std::string(kNestedBlockingInnerPoolName)}});
    inner->setGraph(std::move(innerFlow));

    gr::Graph flow;
    std::ignore = flow.addBlock(subgraph);
    std::ignore = flow.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));

    auto scheduler   = std::make_unique<TestScheduler>(gr::property_map{{"poolName", std::string(kNestedBlockingPoolName)}});
    auto toScheduler = std::make_unique<gr::MsgPortOut>();
    expect(toScheduler->connect(scheduler->msgIn).has_value());
    expect(scheduler->exchange(std::move(flow)).has_value());
    TestScheduler* raw = scheduler.get();

    auto        runnerDone = std::make_shared<std::atomic<bool>>(false);
    std::thread runner([raw, runnerDone] {
        std::ignore = raw->runAndWait();
        runnerDone->store(true, std::memory_order_release);
    });

    expect(awaitCondition([&probe] { return probe->waiting[0UZ].load(std::memory_order_acquire) && probe->waiting[1UZ].load(std::memory_order_acquire); })) << "a blocking source made no work() call";
    gr::sendMessage<gr::message::Command::Set>(*toScheduler, raw->unique_name, gr::scheduler::property::kGraphGRC, gr::property_map{{"value", gr::saveGrc(gr::globalPluginLoader(), gr::Graph{})}}, "replace");
    expect(awaitCondition([&probe] { return probe->waitEnded[0UZ].load(std::memory_order_acquire) && probe->waitEnded[1UZ].load(std::memory_order_acquire); })) << "a blocking source did not end its wait in work()";
    expect(probe->endedByHook[0UZ].load(std::memory_order_acquire)) << "the graph replacement did not stop the blocking source inside the transparent subgraph during its wait in work()";
    expect(probe->endedByHook[1UZ].load(std::memory_order_acquire)) << "the graph replacement did not stop the blocking source inside the sub-scheduler during its wait in work()";
    if (gr::lifecycle::isActive(raw->state())) {
        std::ignore = raw->changeStateTo(REQUESTED_STOP);
    }
    const bool ended = awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); });
    expect(ended) << "the run did not end";
    if (!ended) {
        runner.detach();
        std::ignore = scheduler.release();
        std::ignore = toScheduler.release();
        std::ignore = probe.release();
        return;
    }
    runner.join();
}

constexpr std::string_view kRetiredSubgraphPoolName = "qa_retired_subgraph_cpu";

// records the first run of a StopRecordingSource's stop() hook and whether the subgraph that holds the source was
// still alive then
struct RetiredSubgraphProbe {
    std::weak_ptr<gr::BlockModel> subgraph;
    std::atomic<bool>             worked{false};
    std::atomic<bool>             hookEntered{false};
    std::atomic<bool>             subgraphAlive{false};
    std::atomic<bool>             hookRan{false};
};

// a source that does not block in work(). One sample per processOne() call
struct StopRecordingSource : gr::Block<StopRecordingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(StopRecordingSource, out);

    RetiredSubgraphProbe* _probe = nullptr;

    void stop() {
        if (!_probe->hookEntered.exchange(true, std::memory_order_acq_rel)) {
            _probe->subgraphAlive.store(!_probe->subgraph.expired(), std::memory_order_release);
            _probe->hookRan.store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] float processOne() noexcept {
        _probe->worked.store(true, std::memory_order_release);
        return 1.0f;
    }
};

// runs a StopRecordingSource and a CountingSink inside a transparent subgraph under TestScheduler and replaces the
// graph by message once the source has run. The scheduler holds the only references to the subgraph. A scheduler whose
// run does not end is leaked with its probe. The case then fails instead of hanging.
void expectGraphReplacementStopsSubgraphBlockBeforeDestruction() {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    auto pool  = fixedPool(kRetiredSubgraphPoolName, 2U);
    auto probe = std::make_unique<RetiredSubgraphProbe>();

    auto  subgraph        = std::make_shared<gr::GraphWrapper<gr::Graph>>();
    auto& subgraphSource  = subgraph->graph()->emplaceBlock<StopRecordingSource>();
    auto& subgraphSink    = subgraph->graph()->emplaceBlock<CountingSink>();
    subgraphSource._probe = probe.get();
    expect(subgraph->graph()->connect<"out", "in">(subgraphSource, subgraphSink).has_value());
    probe->subgraph = subgraph;

    gr::Graph flow;
    std::ignore = flow.addBlock(subgraph);
    subgraph.reset();

    auto scheduler   = std::make_unique<TestScheduler>(gr::property_map{{"poolName", std::string(kRetiredSubgraphPoolName)}});
    auto toScheduler = std::make_unique<gr::MsgPortOut>();
    expect(toScheduler->connect(scheduler->msgIn).has_value());
    expect(scheduler->exchange(std::move(flow)).has_value());
    TestScheduler* raw = scheduler.get();

    auto        runnerDone = std::make_shared<std::atomic<bool>>(false);
    std::thread runner([raw, runnerDone] {
        std::ignore = raw->runAndWait();
        runnerDone->store(true, std::memory_order_release);
    });

    expect(awaitCondition([&probe] { return probe->worked.load(std::memory_order_acquire); })) << "the source inside the transparent subgraph made no work() call";
    expect(!probe->subgraph.expired()) << "the running graph does not hold the subgraph";
    expect(!probe->hookRan.load(std::memory_order_acquire)) << "the source's stop() hook ran before the graph replacement";
    gr::sendMessage<gr::message::Command::Set>(*toScheduler, raw->unique_name, gr::scheduler::property::kGraphGRC, gr::property_map{{"value", gr::saveGrc(gr::globalPluginLoader(), gr::Graph{})}}, "replace");
    expect(awaitCondition([&probe] { return probe->hookRan.load(std::memory_order_acquire); })) << "the graph replacement did not run the stop() hook of the source inside the transparent subgraph";
    expect(probe->subgraphAlive.load(std::memory_order_acquire)) << "the source's stop() hook ran only once the retired subgraph was destroyed";
    if (gr::lifecycle::isActive(raw->state())) {
        std::ignore = raw->changeStateTo(REQUESTED_STOP);
    }
    const bool ended = awaitCondition([&runnerDone] { return runnerDone->load(std::memory_order_acquire); });
    expect(ended) << "the run did not end";
    if (!ended) {
        runner.detach();
        std::ignore = scheduler.release();
        std::ignore = toScheduler.release();
        std::ignore = probe.release();
        return;
    }
    runner.join();
}

} // namespace qa_sched

const boost::ut::suite<"a stop or a pause from inside work()"> ownRequestTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop made inside a work() call waits for the other workers' calls and not for its own"_test = [] {
        qa_sched::expectRequestFromOwnWorkReturns<qa_sched::TestScheduler>(REQUESTED_STOP);
        qa_sched::expectRequestFromOwnWorkReturns<qa_sched::SerialScheduler>(REQUESTED_STOP);
    };

    "a pause made inside a work() call waits for the other workers' calls and not for its own"_test = [] {
        qa_sched::expectRequestFromOwnWorkReturns<qa_sched::TestScheduler>(REQUESTED_PAUSE);
        qa_sched::expectRequestFromOwnWorkReturns<qa_sched::SerialScheduler>(REQUESTED_PAUSE);
    };
};

const boost::ut::suite<"a block whose work() call holds while a sweep stops it"> heldWorkTests = [] {
    using namespace boost::ut;

    "a graph replacement by message stops the running graph's blocks between their work() calls"_test = [] { //
        qa_sched::expectReplacementWaitsForHeldWork<qa_sched::TestScheduler>();
    };

    "a graph replacement by message stops a blocking block inside a transparent subgraph and one inside a sub-scheduler during their waits in work()"_test = [] { //
        qa_sched::expectGraphReplacementStopsNestedBlockingBlocks();
    };

    "a graph replacement by message stops a non-blocking block inside a transparent subgraph before the retired graph is destroyed"_test = [] { //
        qa_sched::expectGraphReplacementStopsSubgraphBlockBeforeDestruction();
    };
};
