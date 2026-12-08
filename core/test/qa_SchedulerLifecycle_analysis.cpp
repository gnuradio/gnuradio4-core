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
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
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

constexpr std::size_t kSamplesBeforeTerminal = 32UZ;

// ends its stream with DONE after kSamplesBeforeTerminal samples, with no stop requested from outside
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

// consumes none of the items on its asynchronous input. Once the stream ends behind the items queued there, the block
// drains, and only the bound on its calls in which nothing moved ends it
struct UntakenRemainderRelay : gr::Block<UntakenRemainderRelay> {
    gr::PortIn<float, gr::Async>  in;
    gr::PortOut<float, gr::Async> out;

    GR_MAKE_REFLECTABLE(UntakenRemainderRelay, in, out);

    std::size_t _nCalls = 0UZ;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        _nCalls++;
        std::ignore = inSpan.consume(0UZ);
        outSpan.publish(0UZ);
        return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }
};

// a source whose device is slow to open. start() returns once gSlowStartReleased is set. An open device delivers an
// endless stream.
inline std::atomic<bool> gSlowStartEntered{false};
inline std::atomic<bool> gSlowStartReleased{false};

struct SlowStartSource : gr::Block<SlowStartSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SlowStartSource, out);

    void start() {
        gSlowStartEntered.store(true, std::memory_order_release);
        gSlowStartReleased.wait(false, std::memory_order_acquire);
    }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

// the start()/stop() hooks of a start-then-stop cycle, observed from the requesting thread
inline std::atomic<int> gStartHooks{0};
inline std::atomic<int> gStopHooks{0};

struct RaceSource : gr::Block<RaceSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(RaceSource, out);

    void start() {
        gStartHooks.fetch_add(1, std::memory_order_release);
        gStartHooks.notify_all();
    }

    void stop() { gStopHooks.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct RaceSink : gr::Block<RaceSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(RaceSink, in);

    void start() {
        gStartHooks.fetch_add(1, std::memory_order_release);
        gStartHooks.notify_all();
    }

    void stop() { gStopHooks.fetch_add(1, std::memory_order_relaxed); }

    void processOne(float) {}
};

// A thread outside the scheduler offers samples, advances the block's progress sequence and notifies
// it, the way a capture source's receive thread does. The block's next call publishes what was offered.
// Each call records the time it began, up to kMaxTimedCalls calls.
inline constexpr std::size_t                                             kMaxTimedCalls = 1UZ << 14;
inline std::atomic<std::size_t>                                          gOfferedSamples{0UZ};
inline std::atomic<std::size_t>                                          gPublishedOffers{0UZ};
inline std::atomic<std::size_t>                                          gOfferedSourceCalls{0UZ};
inline std::array<std::chrono::steady_clock::time_point, kMaxTimedCalls> gOfferedSourceCallTimes{};

struct OfferedSource : gr::Block<OfferedSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OfferedSource, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t call = gOfferedSourceCalls.load(std::memory_order_relaxed);
        if (call < kMaxTimedCalls) {
            gOfferedSourceCallTimes[call] = std::chrono::steady_clock::now();
        }
        const std::size_t nPublish = std::min(gOfferedSamples.exchange(0UZ, std::memory_order_acq_rel), outSpan.size());
        gPublishedOffers.fetch_add(nPublish, std::memory_order_relaxed);
        outSpan.publish(nPublish);
        gOfferedSourceCalls.store(call + 1UZ, std::memory_order_release);
        gOfferedSourceCalls.notify_all();
        return gr::work::Status::OK;
    }
};

// returns the call count once it exceeds nCalls
inline std::size_t awaitOfferedSourceCallBeyond(std::size_t nCalls) {
    std::size_t seen = gOfferedSourceCalls.load(std::memory_order_acquire);
    while (seen <= nCalls) {
        gOfferedSourceCalls.wait(seen, std::memory_order_acquire);
        seen = gOfferedSourceCalls.load(std::memory_order_acquire);
    }
    return seen;
}

[[nodiscard]] inline double median(std::vector<double> values) {
    std::ranges::sort(values);
    return values.empty() ? 0.0 : values[values.size() / 2UZ];
}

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

struct WatchdogProbe : TestScheduler {
    using TestScheduler::TestScheduler;

    [[nodiscard]] std::size_t nWatchdogsRunning() { return gr::atomic_ref(this->_nWatchdogsRunning).load_acquire(); }

    // the watchdogs asleep in their period. A watchdog sleeps on the generation sequence that a retirement advances.
    // Nothing else waits on that sequence. A watchdog counts as running from the scheduler's start() on. The pool
    // starts it when one of its threads takes the task. One that starts after its run has ended returns without
    // sleeping.
    [[nodiscard]] std::size_t nSleepingWatchdogs() const { return this->_watchdogGeneration.nTimedWaiters(); }

    // retires the watchdogs and returns once each has returned
    void retireWatchdogs() { TestScheduler::retireWatchdogs(); }
};

// reads the scheduler's wake count. With no message sent and no lifecycle change, only the watchdog advances it: once
// per period in which the graph makes no progress
template<typename TScheduler>
struct WakeProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] std::size_t nWakes() const { return this->_wake->value(); }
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
constexpr auto       kSlowStart         = std::chrono::milliseconds(1500);

constexpr auto kRunBound   = std::chrono::milliseconds(500);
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

using PoolParkingScheduler    = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;
using PoolParkingBreadthFirst = gr::scheduler::BreadthFirst<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;
using PoolParkingDepthFirst   = gr::scheduler::DepthFirst<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>;

constexpr std::string_view kParkingPoolName = "qa_parking_cpu";
constexpr std::size_t      kFiniteSamples   = 1UZ << 16;

// The chain and release cases' sources wait inside work() for the test's signal. Their worker therefore never parks.
// The test signals them without advancing the progress sequence. The first wake that a parked worker can receive comes
// from the source's publication.

// waits inside work() until `_open` reads true, then publishes the values 0 to kFiniteSamples - 1 and ends the stream
struct GatedFiniteSource : gr::Block<GatedFiniteSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(GatedFiniteSource, out);

    const std::atomic<bool>* _open     = nullptr;
    std::size_t              _nEmitted = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_open == nullptr || !awaitCondition([this] { return _open->load(std::memory_order_acquire); })) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        if (_nEmitted >= kFiniteSamples) {
            outSpan.publish(0UZ);
            return gr::work::Status::DONE;
        }
        const std::size_t nPublish = std::min(outSpan.size(), kFiniteSamples - _nEmitted);
        for (std::size_t i = 0UZ; i < nPublish; ++i) {
            outSpan[i] = static_cast<float>(_nEmitted + i);
        }
        _nEmitted += nPublish;
        outSpan.publish(nPublish);
        return gr::work::Status::OK;
    }
};

// waits inside work() until a release arrives or `_holding` reads false, and publishes one sample for each release
struct HeldSource : gr::Block<HeldSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HeldSource, out);

    std::atomic<std::size_t>* _nReleased = nullptr;
    const std::atomic<bool>*  _holding   = nullptr;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const bool released = _nReleased != nullptr && _holding != nullptr && awaitCondition([this] { return _nReleased->load(std::memory_order_acquire) > 0UZ || !_holding->load(std::memory_order_acquire); });
        if (outSpan.size() == 0UZ || !released || _nReleased->load(std::memory_order_acquire) == 0UZ) {
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        _nReleased->fetch_sub(1UZ, std::memory_order_acq_rel);
        outSpan[0UZ] = 1.0f;
        outSpan.publish(1UZ);
        return gr::work::Status::OK;
    }
};

// forwards each sample and counts every work() call, those that find no sample among them
struct PassThrough : gr::Block<PassThrough> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(PassThrough, in, out);

    std::atomic<std::size_t> _nWorkCalls{0UZ};

    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max()) noexcept {
        _nWorkCalls.fetch_add(1UZ, std::memory_order_relaxed);
        return gr::Block<PassThrough>::work(requestedWork);
    }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

// counts the samples that arrive in the order GatedFiniteSource numbers them
struct OrderedSink : gr::Block<OrderedSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(OrderedSink, in);

    std::size_t _nInOrder = 0UZ;

    void processOne(float value) {
        if (value == static_cast<float>(_nInOrder)) {
            ++_nInOrder;
        }
    }
};

// records when work() first calls it and publishes nothing. Its output needs no reader.
struct FirstCallSource : gr::Block<FirstCallSource> {
    gr::PortOut<float, gr::Async, gr::Optional> out;

    GR_MAKE_REFLECTABLE(FirstCallSource, out);

    std::atomic<bool>                     _called{false};
    std::chrono::steady_clock::time_point _firstCallAt{};

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (!_called.load(std::memory_order_relaxed)) {
            _firstCallAt = std::chrono::steady_clock::now();
            _called.store(true, std::memory_order_release);
        }
        outSpan.publish(0UZ);
        return gr::work::Status::OK;
    }
};

// true once `count` threads wait on the graph's progress sequence
template<typename TScheduler>
[[nodiscard]] bool awaitParkedWorkers(const TScheduler& scheduler, std::size_t count) {
    return awaitCondition([&scheduler, count] { return scheduler.graph().progress().nTimedWaiters() == count; });
}

// reads the scheduler's wake count and whether a work quiescence is requested. The pool cases also read the count of
// workers that have not left their loop, and hand a block to a job list from the test's thread
template<typename TScheduler>
struct ParkingProbe : TScheduler {
    using TScheduler::TScheduler;

    [[nodiscard]] const gr::Sequence* wakeSequence() const { return this->_wake.get(); }

    [[nodiscard]] bool workQuiescenceRequested() { return gr::atomic_ref(this->_nWorkQuiescenceRequests).load_acquire() > 0UZ; }

    [[nodiscard]] std::size_t nRunningJobs() const { return this->_nRunningJobs->value(); }

    // adds a block to a job list of the running graph, as an EmplaceBlock message does once the block is emplaced
    void adopt(const std::shared_ptr<gr::BlockModel>& block) {
        const auto adopted = this->adoptBlock(block);
        boost::ut::expect(adopted.has_value() && adopted->has_value()) << std::format("'{}' joined no job list of the running graph", block->uniqueName());
    }

    // true once every worker has taken the blocks queued for its job list
    [[nodiscard]] bool adoptionQueuesEmpty() {
        std::lock_guard guard(this->_adoptionBlocksMutex);
        return std::ranges::all_of(this->_adoptionBlocks, [](const auto& queued) { return queued.empty(); });
    }

    // queues a block for job list `runnerID` and closes that list, as the list's worker does when it leaves its loop
    // with the block still queued
    void queueAndClose(std::size_t runnerID, const std::shared_ptr<gr::BlockModel>& block) {
        {
            std::lock_guard guard(this->_adoptionBlocksMutex);
            this->_adoptionBlocks.at(runnerID).push_back(block);
        }
        this->closeAdoptionList(runnerID);
    }
};

using BlockingProbe    = ParkingProbe<BlockingScheduler>;
using PoolParkingProbe = ParkingProbe<PoolParkingScheduler>;

// publishes a message into msgIn from a thread exempt from the scheduler's wake, as a worker's thread publishes. No
// parked worker returns on that publication. The calling thread then runs the scheduler's message service until msgIn
// is empty, as a parent scheduler's worker runs a nested scheduler's. That thread runs none of the run's blocks
template<typename TProbe, typename TSend>
void serveOnCallingThread(TProbe& scheduler, TSend send) {
    const gr::Sequence* previousExempt = std::exchange(gr::detail::publishWakeExempt(), scheduler.wakeSequence());
    send();
    gr::detail::publishWakeExempt() = previousExempt;
    std::ignore                     = awaitCondition([&scheduler] {
        scheduler.processScheduledMessages();
        return scheduler.msgIn.streamReader().available() == 0UZ;
    });
}

// records when its msgIn first delivers a message with the endpoint "stamp"
struct MessageStampSink : gr::Block<MessageStampSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(MessageStampSink, in);

    std::atomic<bool>                     _stamped{false};
    std::chrono::steady_clock::time_point _stampedAt{};

    void processOne(float) {}

    void processMessages(const gr::MsgPortInBuiltin&, std::span<const gr::Message> messages) {
        if (!_stamped.load(std::memory_order_relaxed) && std::ranges::any_of(messages, [](const gr::Message& message) { return message.endpoint == "stamp"; })) {
            _stampedAt = std::chrono::steady_clock::now();
            _stamped.store(true, std::memory_order_release);
        }
    }
};

// records when a parent's worker first calls its work(). Its own workers call its blocks and never call it
struct CalledSubScheduler : gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> {
    using Base = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded>;
    using Base::Base;

    std::atomic<bool>                     _called{false};
    std::chrono::steady_clock::time_point _firstCallAt{};

    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max()) noexcept {
        if (!_called.load(std::memory_order_relaxed)) {
            _firstCallAt = std::chrono::steady_clock::now();
            _called.store(true, std::memory_order_release);
        }
        return Base::work(requestedWork);
    }
};

// a blocking source whose first work() call waits for a release. With `_releaseInPause` its pause() hook releases the
// call and waits up to kSweepParkBound for a worker to park on `_progress`. The worker's passes after the release then
// fall inside the pause's sweep, before the scheduler publishes PAUSED. Without it the call returns once
// `_pauseWaits()` holds, while pause() waits for the work() calls in progress. The call then spans the start of the
// pause
struct PauseProbeSource : gr::Block<PauseProbeSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(PauseProbeSource, out);

    static constexpr auto kSweepParkBound = std::chrono::milliseconds(100);

    const gr::Sequence*   _progress       = nullptr;
    bool                  _releaseInPause = true;
    std::function<bool()> _pauseWaits;
    std::atomic<bool>     _inside{false};
    std::atomic<bool>     _released{false};
    std::atomic<bool>     _parkedInSweep{false};

    [[nodiscard]] constexpr bool isBlocking() const noexcept { return true; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (!_released.load(std::memory_order_acquire)) {
            _inside.store(true, std::memory_order_release);
            std::ignore = awaitCondition([this] { return _released.load(std::memory_order_acquire) || (_pauseWaits && _pauseWaits()); });
        }
        outSpan.publish(0UZ);
        return gr::work::Status::OK;
    }

    void release() { _released.store(true, std::memory_order_release); }

    void pause() {
        if (!_releaseInPause) {
            return;
        }
        release();
        const bool parked = _progress != nullptr && awaitCondition([this] { return _progress->nTimedWaiters() > 0U; }, kSweepParkBound);
        _parkedInSweep.store(parked, std::memory_order_release);
    }
};

// a sink that reports itself blocking. While a worker of its run is inside the scheduler's loop, a removal or a
// replacement leaves the sink in REQUESTED_STOP until its own next work() call moves it to STOPPED
struct BlockingSink : gr::Block<BlockingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(BlockingSink, in);

    [[nodiscard]] constexpr bool isBlocking() const noexcept { return true; }

    void processOne(float) {}
};

// true once a message to `endpoint` arrives within `bound`. Every message read is consumed.
[[nodiscard]] bool awaitReply(gr::MsgPortIn& port, std::string_view endpoint, std::chrono::milliseconds bound) {
    return awaitCondition(
        [&port, endpoint] {
            auto       messages = port.streamReader().get();
            const bool found    = std::ranges::any_of(messages, [endpoint](const gr::Message& message) { return message.endpoint == endpoint; });
            std::ignore         = messages.consume(messages.size());
            return found;
        },
        bound);
}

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
#endif

} // namespace qa_sched

const boost::ut::suite<"stop requested during the start transient"> startStopRaceTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop landing inside start() still runs the blocks' stop lifecycle"_test = [] {
        static constexpr int nCycles = 64;

        std::size_t nCyclesLeftActive  = 0UZ;
        std::size_t nCyclesInError     = 0UZ;
        std::size_t nCyclesMissingStop = 0UZ;

        for (int cycle = 0; cycle < nCycles; ++cycle) {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_sched::RaceSource>();
            auto&     sink   = flow.emplaceBlock<qa_sched::RaceSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());

            qa_sched::TestScheduler scheduler;
            expect(scheduler.exchange(std::move(flow)).has_value());

            qa_sched::gStartHooks.store(0, std::memory_order_release);
            qa_sched::gStopHooks.store(0, std::memory_order_release);

            std::jthread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });

            // every block is RUNNING once both start() hooks have run, so the stop below lands while
            // start() is dispatching its pool workers
            for (int seen = qa_sched::gStartHooks.load(std::memory_order_acquire); seen < 2; seen = qa_sched::gStartHooks.load(std::memory_order_acquire)) {
                qa_sched::gStartHooks.wait(seen);
            }
            scheduler.requestStop();

            runner.join();

            if (qa_sched::gStopHooks.load(std::memory_order_acquire) != 2) {
                nCyclesMissingStop++;
            }
            if (gr::lifecycle::isActive(scheduler.state())) {
                nCyclesLeftActive++;
            }
            if (scheduler.state() == ERROR) {
                nCyclesInError++;
            }
        }

        expect(eq(nCyclesMissingStop, 0UZ)) << "cycles in which a block's stop() hook was skipped";
        expect(eq(nCyclesLeftActive, 0UZ)) << "cycles that left the scheduler in an active state";
        expect(eq(nCyclesInError, 0UZ)) << "cycles in which a worker drove the scheduler to ERROR";
    };
};

const boost::ut::suite<"stop requested before RUNNING"> preRunningStopTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a stop racing the startup transient after runAndWait is entered always releases runAndWait"_test = [] {
        static constexpr int nCycles = 12;

        std::size_t nCyclesBlocked    = 0UZ;
        std::size_t nCyclesLeftActive = 0UZ;

        for (int cycle = 0; cycle < nCycles && nCyclesBlocked == 0UZ; ++cycle) {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_sched::RaceSource>();
            auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());

            qa_sched::BlockingScheduler scheduler;
            expect(scheduler.exchange(std::move(flow)).has_value());

            // runAndWait() is entered once it has moved the scheduler out of IDLE. The stop lands wherever the runner
            // is after that
            if (!qa_sched::runAndWaitWithin(scheduler, qa_sched::kRunBound, [&scheduler] {
                    scheduler.waitOnState(IDLE);
                    scheduler.requestStop();
                })) {
                nCyclesBlocked++;
            }
            if (gr::lifecycle::isActive(scheduler.state())) {
                nCyclesLeftActive++;
            }
        }

        expect(eq(nCyclesBlocked, 0UZ)) << "cycles in which runAndWait() did not return within the deadline";
        expect(eq(nCyclesLeftActive, 0UZ)) << "cycles that left the scheduler in an active state";
    };
};

const boost::ut::suite<"job lists sized to the free pool threads"> jobListSizingTests = [] {
    using namespace boost::ut;

    // start() counts a worker generation before queueing it, so a stop that publishes STOPPED can
    // leave counted workers that never ran. start() drains those before acquiring
    // _executionOrderMutex, since a queued worker acquires the same mutex to copy its job list
    // before it can decrement. The drain terminates only because the workers are retired first: a
    // task that reaches the pool after the stop releases its count instead of running. Occupying
    // every thread of a fixed-size pool keeps a worker queued across the stop.
    "a restart completes while a worker of the previous generation is still queued"_test = [] {
        using enum gr::lifecycle::State;

        auto pool      = qa_sched::twoThreadPool();
        auto occupierA = std::make_unique<qa_sched::PoolOccupier>(*pool);
        auto occupierB = std::make_unique<qa_sched::PoolOccupier>(*pool);

        qa_sched::TestScheduler scheduler({{"poolName", std::string(qa_sched::kOccupiedPoolName)}});
        expect(scheduler.exchange(qa_sched::makeGraph()).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value()); // the generation is counted and queued behind the occupiers
        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the scheduler did not publish STOPPED with its workers still queued";

        std::mutex              mutex;
        std::condition_variable finished;
        bool                    restarted = false;

        std::thread restarter([&scheduler, &mutex, &finished, &restarted] {
            std::ignore = scheduler.changeStateTo(INITIALISED);
            std::ignore = scheduler.changeStateTo(RUNNING);
            {
                std::lock_guard lock(mutex);
                restarted = true;
            }
            finished.notify_one();
        });

        // changeStateTo() publishes the new state and only then runs the hook, so RUNNING is
        // already visible while start() sits in its drain, and the reset state is observable for no
        // longer than reset() takes. This step needs only the restart to have begun, and the state
        // leaving STOPPED shows that.
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() != STOPPED; })) << "the restart never left STOPPED";
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // let the restart reach the drain

        occupierA.reset(); // the queued generation becomes runnable only now
        occupierB.reset();

        bool inTime = false;
        {
            std::unique_lock lock(mutex);
            inTime = finished.wait_for(lock, std::chrono::seconds(5), [&restarted] { return restarted; });
        }
        expect(inTime) << "start() deadlocked against a queued worker of the previous generation";
        if (inTime) {
            restarter.join();
            expect(!scheduler.startError().has_value()) << "the restart could not start its blocks";
            std::ignore = scheduler.changeStateTo(REQUESTED_STOP);
            expect(qa_sched::awaitState(scheduler, STOPPED)) << "the restarted scheduler did not stop again";
        } else {
            restarter.detach(); // joining a thread stuck on the mutex would hang the suite instead of failing it
        }
    };
};

// a blocking block leaves REQUESTED_STOP in its own work() call. In these cases no worker calls work() after the stop:
// - the run's worker is still queued
// - no run has started since the reset
// - a pause has parked the workers
// - a running worker reads the stop before its next call
const boost::ut::suite<"a blocking block reaches STOPPED when its scheduler stops"> blockingBlockStopTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // the stop lands between two work() calls at a point the test cannot choose. The case stops and restarts one
    // running graph many times and ends at the first restart that moves no sample
    "a blocking block of a running graph reaches STOPPED at every stop and runs after every restart"_test = [] {
        static constexpr std::size_t kCycles = 20UZ;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::BlockingSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

        qa_sched::TestScheduler scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::size_t nRuns                 = 0UZ;
        std::size_t nStopsWithoutWorkers  = 0UZ;
        std::size_t nStopsShortOfStopped  = 0UZ;
        std::size_t nStopsThatDidNotDrain = 0UZ;
        for (std::size_t cycle = 0UZ; cycle < kCycles; ++cycle) {
            const std::size_t nBefore = qa_sched::gObservedSamples.load(std::memory_order_relaxed);
            std::ignore               = scheduler.changeStateTo(INITIALISED);
            std::ignore               = scheduler.changeStateTo(RUNNING);
            if (!qa_sched::awaitObservedSamplesAbove(nBefore)) {
                break;
            }
            nRuns++;
            nStopsWithoutWorkers += scheduler.isProcessing() ? 0UZ : 1UZ;

            std::ignore = scheduler.changeStateTo(REQUESTED_STOP);
            if (!qa_sched::awaitState(scheduler, STOPPED) || !qa_sched::awaitCondition([&scheduler] { return !scheduler.isProcessing(); })) {
                nStopsThatDidNotDrain++;
                break;
            }
            nStopsShortOfStopped += source.state() == STOPPED ? 0UZ : 1UZ;
        }

        expect(eq(nStopsWithoutWorkers, 0UZ)) << "every stop must land on a run whose workers are inside their loop";
        expect(eq(nStopsThatDidNotDrain, 0UZ)) << "a stop of the running graph did not end its workers";
        expect(eq(nStopsShortOfStopped, 0UZ)) << "stops of a running graph that left the blocking block short of STOPPED";
        expect(eq(nRuns, kCycles)) << "every restart after a stop of the running graph must run the blocking block";
    };
};

const boost::ut::suite<"adopting a sub-scheduler"> subSchedulerAdoptionTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // a start still in progress has no worker yet and is not a failure. The adoption keeps waiting for the worker.
    "an adopted sub-scheduler whose start outlasts watchdog_timeout is waited for and runs"_test = [] {
        qa_sched::gSubSchedulerSamples.store(0UZ, std::memory_order_relaxed);
        qa_sched::gSlowStartEntered.store(false, std::memory_order_release);
        qa_sched::gSlowStartReleased.store(false, std::memory_order_release);
        auto pool = qa_sched::fixedPool(qa_sched::kAdoptionPoolName, 3U);

        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::SlowStartSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::SharedCountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());

        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::TestScheduler>>(gr::property_map{{"poolName", std::string(qa_sched::kAdoptionPoolName)}});
        inner->setGraph(std::move(innerFlow));
        const std::shared_ptr<gr::BlockModel> innerBlock = gr::SchedulerModel::asBlockModelPtr(inner);

        qa_sched::AdoptingScheduler outer({{"poolName", std::string(qa_sched::kAdoptionPoolName)}, {"watchdog_timeout", qa_sched::kShortStartLimitMs}});
        expect(outer.exchange(qa_sched::makeEndlessGraph()).has_value());

        gr::MsgPortIn fromOuter;
        expect(outer.msgOut.connect(fromOuter).has_value());

        std::thread runner([&outer] { std::ignore = outer.runAndWait(); });
        expect(qa_sched::awaitState(outer, RUNNING)) << "the adopting scheduler did not reach RUNNING";
        expect(qa_sched::awaitCondition([&outer] { return outer.nWorkersStarted() >= 2UZ; })) << "the adopting scheduler did not claim its own threads";

        std::atomic<bool> returned{false};
        std::thread       adopter([&outer, &innerBlock, &returned] {
            outer.adoptBlock(innerBlock);
            returned.store(true, std::memory_order_release);
        });

        expect(qa_sched::awaitCondition([] { return qa_sched::gSlowStartEntered.load(std::memory_order_acquire); })) << "the sub-scheduler's start never reached its source";
        std::this_thread::sleep_for(qa_sched::kSlowStart); // the start stays in progress for longer than watchdog_timeout
        const bool returnedDuringStart = returned.load(std::memory_order_acquire);
        qa_sched::gSlowStartReleased.store(true, std::memory_order_release);
        qa_sched::gSlowStartReleased.notify_all();
        adopter.join();

        expect(!returnedDuringStart) << "adoptBlock must wait for a sub-scheduler whose start is still in progress";
        const std::string reported = qa_sched::awaitErrorMessage(fromOuter, "adoptBlock", 1UZ);
        expect(reported.empty()) << std::format("a slow start must not be reported as failing: '{}'", reported);
        expect(innerBlock->state() == RUNNING) << "a sub-scheduler whose start completed must be running when adoptBlock returns";
        expect(inner->workerStarted()) << "adoptBlock returned before the sub-scheduler's worker began executing";
        expect(qa_sched::awaitCondition([] { return qa_sched::gSubSchedulerSamples.load(std::memory_order_relaxed) > 0UZ; })) << "the adopted graph never moved a sample";

        inner->stop();
        outer.requestStop();
        runner.join();
    };
};

const boost::ut::suite<"watchdog lifetime"> watchdogTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a retired watchdog returns without waiting out its period"_test = [] {
        // timed on the wall clock, from the retirement to the watchdog's return, without the graph's teardown. Each
        // retirement meets a watchdog asleep in a 60 s period after the run has stopped. Each run is held until its
        // watchdog sleeps. A watchdog that polls for its retirement between plain sleeps never counts as asleep and
        // fails that wait. The ten retirements together return within 100 ms. The bound leaves room for the scheduling
        // delays of a loaded runner. A watchdog that leaves its sleep in slices of 100 ms instead of on the retirement
        // spends about 500 ms over the ten. A timeout_ms of 1 keeps every interval derived from timeout_ms short. The
        // destructor and a graph swap retire the watchdog the same way.
        static constexpr std::size_t kCycles  = 10UZ;
        static constexpr std::size_t kSamples = 4096UZ;
        static constexpr auto        kBound   = std::chrono::milliseconds(100);

        std::chrono::steady_clock::duration exitTime{};
        std::size_t                         nRetired = 0UZ;
        for (std::size_t cycle = 0UZ; cycle < kCycles && exitTime < kBound; ++cycle) {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_sched::EndlessSource>();
            auto&     sink   = flow.emplaceBlock<qa_sched::ObservedSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());
            qa_sched::gObservedSamples.store(0UZ, std::memory_order_relaxed);

            qa_sched::WatchdogProbe scheduler(gr::property_map{{"watchdog_timeout", gr::Size_t(60'000)}, {"timeout_ms", gr::Size_t(1)}});
            expect(scheduler.exchange(std::move(flow)).has_value());
            expect(scheduler.changeStateTo(INITIALISED).has_value());
            expect(scheduler.changeStateTo(RUNNING).has_value());
            expect(qa_sched::awaitObservedSamplesAbove(kSamples)) << std::format("cycle {} moved no samples", cycle);
            expect(qa_sched::awaitCondition([&scheduler] { return scheduler.nSleepingWatchdogs() == 1UZ; })) << std::format("cycle {}: the watchdog never slept in its period", cycle);
            expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
            expect(qa_sched::awaitState(scheduler, STOPPED)) << std::format("cycle {} did not reach STOPPED", cycle);
            expect(eq(scheduler.nWatchdogsRunning(), 1UZ)) << std::format("cycle {} has no watchdog to retire", cycle);
            expect(eq(scheduler.nSleepingWatchdogs(), 1UZ)) << std::format("cycle {}: the watchdog left its sleep before the retirement", cycle);

            const auto retiredAt = std::chrono::steady_clock::now();
            scheduler.retireWatchdogs();
            exitTime += std::chrono::steady_clock::now() - retiredAt;
            ++nRetired;
        }

        expect(exitTime < kBound) << std::format("{} retired watchdogs took {} to return", nRetired, std::chrono::duration_cast<std::chrono::microseconds>(exitTime));
    };
};

namespace qa_sched {

// a parent whose graph holds a finite chain and a single-threaded sub-scheduler. Each release lets the source of the
// sub-scheduler's graph move one sample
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

    // the parent's own chain ends, and a sub-scheduler then keeps its run going. The test releases one sample to the
    // sub-scheduler's graph after each period that the parent's watchdog finds idle, which advances the parent's wake
    // count. The sub-scheduler exports no port, so only its own graph moves. The test thread must release each sample
    // within four 20 ms periods of the wake before it, a pace that a loaded runner can miss
    "a parent whose own blocks have ended reports no stall while its sub-scheduler's graph moves"_test = [] {
        static constexpr std::size_t kStalledPeriods = 4UZ;
        static constexpr std::size_t kReleases       = 3UZ * kStalledPeriods;

        std::atomic<std::size_t>                     nReleased{0UZ};
        qa_sched::ParentOfReleasedSubScheduler       parent = qa_sched::makeParentOfReleasedSubScheduler(nReleased);
        qa_sched::WakeProbe<qa_sched::TestScheduler> scheduler({{"watchdog_timeout", gr::Size_t(20)}, {"timeout_inactivity_count", gr::Size_t(kStalledPeriods)}});
        gr::MsgPortIn                                fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(parent.flow)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_sched::awaitCondition([&parent] { return parent.finiteSink->state() == STOPPED; })) << "the parent's own chain must end";

        qa_sched::StallReports reports{.serviceName = std::string(scheduler.unique_name)};
        for (std::size_t release = 0UZ; release < kReleases; ++release) {
            const std::size_t nWakes = scheduler.nWakes();
            expect(qa_sched::awaitCondition([&scheduler, nWakes] { return scheduler.nWakes() > nWakes; })) << "the parent's watchdog stopped observing its graph";
            nReleased.fetch_add(1UZ, std::memory_order_acq_rel);
        }
        expect(qa_sched::awaitCondition([&nReleased] { return nReleased.load(std::memory_order_acquire) == 0UZ; })) << "the sub-scheduler's graph must move each released sample";
        reports.take(fromScheduler);
        expect(eq(reports.count, 0UZ)) << "the parent reported a stall while its sub-scheduler's graph moved";

        // no sample moves from here on, and the same watchdog reports the stall
        expect(qa_sched::awaitCondition([&reports, &fromScheduler] { return (reports.take(fromScheduler), reports.count >= 1UZ); })) << "the parent did not report the stall once its sub-scheduler's graph stopped";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_sched::awaitState(scheduler, STOPPED)) << "the parent did not stop";
        parent.inner->stop();
    };
};

const boost::ut::suite<"the zero-progress park"> zeroProgressParkTests = [] {
    using namespace boost::ut;

    // With timeout_ms 1 a park that nothing ends early lasts one millisecond. The test alternates two
    // trials in one run. Each starts at a call that the worker follows with a park. In the first, a
    // notify arrives kSettle into the park, and the trial times the source's next call. In the second,
    // the park is left alone, and the trial times from call to call. A notify that ends the park brings
    // the next call in a fraction of the undisturbed park.
    "a producer's notify ends the park"_test = [] {
        using Micros                              = std::chrono::duration<double, std::micro>;
        static constexpr std::size_t kTrials      = 25UZ;
        static constexpr std::size_t kMaxAttempts = 2000UZ;
        static constexpr auto        kSettle      = std::chrono::microseconds(100); // the worker reaches its park well inside this

        qa_sched::gOfferedSamples.store(0UZ);
        qa_sched::gPublishedOffers.store(0UZ);
        qa_sched::gOfferedSourceCalls.store(0UZ);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::OfferedSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::BlockingScheduler scheduler({{"timeout_ms", gr::Size_t(1)}, {"timeout_inactivity_count", gr::Size_t(0)}, {"watchdog_timeout", gr::Size_t(10'000)}});
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::vector<double> notifiedWakeUs;
        std::vector<double> undisturbedParkUs;
        std::size_t         nOffered = 0UZ;

        const bool completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            bool notifyTurn = true;
            for (std::size_t attempt = 0UZ; attempt < kMaxAttempts && (notifiedWakeUs.size() < kTrials || undisturbedParkUs.size() < kTrials); ++attempt) {
                const std::size_t nCalls = qa_sched::awaitOfferedSourceCallBeyond(qa_sched::gOfferedSourceCalls.load(std::memory_order_acquire));
                if (nCalls + 2UZ >= qa_sched::kMaxTimedCalls) {
                    break;
                }
                std::this_thread::sleep_for(kSettle);
                if (qa_sched::gOfferedSourceCalls.load(std::memory_order_acquire) != nCalls) {
                    continue; // another pass followed that call within kSettle, and no park came between them
                }
                if (notifyTurn) {
                    const auto notifiedAt = std::chrono::steady_clock::now();
                    qa_sched::gOfferedSamples.fetch_add(1UZ, std::memory_order_acq_rel);
                    ++nOffered;
                    source.progress->incrementAndGet();
                    source.progress->notify_all();
                    std::ignore       = qa_sched::awaitOfferedSourceCallBeyond(nCalls);
                    const auto wokeAt = qa_sched::gOfferedSourceCallTimes[nCalls];
                    if (wokeAt < notifiedAt) {
                        continue; // the park ended on its timeout before the notify
                    }
                    notifiedWakeUs.push_back(Micros(wokeAt - notifiedAt).count());
                } else {
                    std::ignore = qa_sched::awaitOfferedSourceCallBeyond(nCalls);
                    undisturbedParkUs.push_back(Micros(qa_sched::gOfferedSourceCallTimes[nCalls] - qa_sched::gOfferedSourceCallTimes[nCalls - 1UZ]).count());
                }
                notifyTurn = !notifyTurn;
            }
            std::ignore = qa_sched::awaitCondition([&nOffered] { return qa_sched::gPublishedOffers.load(std::memory_order_relaxed) == nOffered; });
            scheduler.requestStop();
        });

        const double notifiedMedianUs    = qa_sched::median(notifiedWakeUs);
        const double undisturbedMedianUs = qa_sched::median(undisturbedParkUs);
        std::println("notify to next call: median {:.0f} us over {} trials; undisturbed park: median {:.0f} us over {} trials", notifiedMedianUs, notifiedWakeUs.size(), undisturbedMedianUs, undisturbedParkUs.size());

        expect(completed) << "the run did not end after its trials";
        expect(ge(notifiedWakeUs.size(), kTrials)) << "too few notifies reached a parked worker";
        expect(ge(undisturbedParkUs.size(), kTrials)) << "too few parks ran undisturbed";
        expect(eq(qa_sched::gPublishedOffers.load(), nOffered)) << "an offered sample was not published";
        expect(lt(notifiedMedianUs, undisturbedMedianUs / 2.0)) << std::format("the worker resumed {:.0f} us after a notify, and an undisturbed park lasted {:.0f} us", notifiedMedianUs, undisturbedMedianUs);
    };
};

namespace qa_sched {

using Millis = std::chrono::duration<double, std::milli>;

// The parked runs below never move, so a blocking worker parks for kParkTimeoutMs after each pass; their watchdog
// period lies beyond every case, and each request goes out once the worker has parked again after the last reply.
constexpr gr::Size_t  kParkTimeoutMs = 200U;
constexpr std::size_t kWakeTrials    = 5UZ;
constexpr double      kWakeBoundMs   = static_cast<double>(kParkTimeoutMs) / 4.0;

[[nodiscard]] inline gr::property_map parkingSettings() { return {{"timeout_ms", kParkTimeoutMs}, {"timeout_inactivity_count", gr::Size_t(0)}, {"watchdog_timeout", gr::Size_t(60'000)}}; }

// the calls of every SilentSource whose _countCalls is set
inline std::atomic<std::size_t> gCountedSourceCalls{0UZ};

// a source that publishes nothing and never ends; on a "swapGraph" message its worker calls _onSwapRequest
struct SilentSource : gr::Block<SilentSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SilentSource, out);

    std::function<void()> _onSwapRequest;
    bool                  _countCalls = false;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_countCalls) {
            gCountedSourceCalls.fetch_add(1UZ, std::memory_order_release);
        }
        outSpan.publish(0UZ);
        return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }

    void processMessages(const gr::MsgPortInBuiltin&, std::span<const gr::Message> messages) {
        for (const gr::Message& message : messages) {
            if (message.endpoint == "swapGraph" && _onSwapRequest) {
                _onSwapRequest();
            }
        }
    }
};

// sends a notification from the thread that calls notifyFromOutside(), the way a block's own I/O thread does
struct OutsideNotifier : gr::Block<OutsideNotifier> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(OutsideNotifier, in);

    void processOne(float) {}

    void notifyFromOutside(std::string_view requestId) { this->emitMessage("outside", gr::property_map{}, requestId); }
};

[[nodiscard]] inline gr::Graph makeReplacementGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source   = flow.emplaceBlock<SilentSource>();
    auto&     sink     = flow.emplaceBlock<CountingSink>();
    source._countCalls = true;
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

// consumes every message waiting on the port and reports whether one carries the request ID
[[nodiscard]] inline bool takeReply(gr::MsgPortIn& port, std::string_view requestId) {
    auto messages = port.streamReader().get();
    bool found    = std::ranges::any_of(messages, [requestId](const gr::Message& message) { return message.clientRequestID == requestId; });
    std::ignore   = messages.consume(messages.size());
    return found;
}

// the time from send() to a message on fromScheduler with the request ID, for each of kWakeTrials requests. Each
// request goes out once the scheduler's one worker has parked
template<typename TScheduler, typename TSend>
[[nodiscard]] std::vector<double> replyTimes(const TScheduler& scheduler, gr::MsgPortIn& fromScheduler, std::string_view prefix, TSend send) {
    std::vector<double> times;
    for (std::size_t trial = 0UZ; trial < kWakeTrials; ++trial) {
        const std::string requestId = std::format("{}-{}", prefix, trial);
        boost::ut::expect(awaitParkedWorkers(scheduler, 1UZ)) << std::format("the worker did not park before {}", requestId);
        const auto sentAt = std::chrono::steady_clock::now();
        send(requestId);
        bool replied = false;
        while (!replied && std::chrono::steady_clock::now() - sentAt < kEventBound) {
            replied = takeReply(fromScheduler, requestId);
            if (!replied) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
        boost::ut::expect(replied) << std::format("no reply to {}", requestId);
        times.push_back(Millis(std::chrono::steady_clock::now() - sentAt).count());
    }
    return times;
}

#ifdef GR_TEST_WITH_BLOCK_LIBRARY
// a graph whose sink comes from the shared object. A counting SilentSource feeds it, or with sourceFromLibrary the
// object's own source does. It returns the sink's unique name
[[nodiscard]] inline std::pair<gr::Graph, std::string> libraryBlockGraph(bool sourceFromLibrary) {
    using namespace boost::ut;
    gr::Graph                       flow;
    std::shared_ptr<gr::BlockModel> source;
    if (sourceFromLibrary) {
        source = flow.addBlock(gr::globalBlockRegistry().create(kLibrarySource, {}));
    } else {
        auto& counting       = flow.emplaceBlock<SilentSource>();
        counting._countCalls = true;
        source               = flow.blocks().back();
    }
    std::shared_ptr<gr::BlockModel> sink = flow.addBlock(gr::globalBlockRegistry().create(kLibrarySink, {}));
    expect(fatal(source != nullptr && sink != nullptr));
    expect(flow.connect(source, gr::PortDefinition("out"), sink, gr::PortDefinition("in")).has_value());
    return {std::move(flow), std::string(sink->uniqueName())};
}
#endif

} // namespace qa_sched

const boost::ut::suite<"a message to a parked run"> parkedMessageTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "an echo request to a parked run is answered before the park times out"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::SilentSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::BlockingScheduler scheduler(qa_sched::parkingSettings());
        gr::MsgPortOut              toScheduler;
        gr::MsgPortIn               fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }));

        const std::vector<double> times = qa_sched::replyTimes(scheduler, fromScheduler, "settings", [&](std::string_view requestId) { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::block::property::kEcho, gr::property_map{}, requestId); });
        scheduler.requestStop();
        runner.join();

        const double medianMs = qa_sched::median(times);
        std::println("echo request to a parked run (timeout_ms {}): reply after median {:.2f} ms, min {:.2f}, max {:.2f}", qa_sched::kParkTimeoutMs, medianMs, std::ranges::min(times), std::ranges::max(times));
        expect(lt(medianMs, qa_sched::kWakeBoundMs)) << std::format("the reply waited {:.1f} ms of a {} ms park", medianMs, qa_sched::kParkTimeoutMs);
    };

    // a block handles the request on the worker and writes its reply into the ring that the scheduler forwards from.
    // The worker forwards the reply on its next message pass, before it parks again
    "an echo request to a block of a parked run is answered within a tenth of the park"_test = [] {
        constexpr double kBlockReplyBoundMs = static_cast<double>(qa_sched::kParkTimeoutMs) / 10.0;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::SilentSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        const std::string sinkName(sink.unique_name);

        qa_sched::BlockingScheduler scheduler(qa_sched::parkingSettings());
        gr::MsgPortOut              toScheduler;
        gr::MsgPortIn               fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }));

        const std::vector<double> times = qa_sched::replyTimes(scheduler, fromScheduler, "block-settings", [&](std::string_view requestId) { gr::sendMessage<gr::message::Command::Set>(toScheduler, sinkName, gr::block::property::kEcho, gr::property_map{}, requestId); });
        scheduler.requestStop();
        runner.join();

        const double medianMs = qa_sched::median(times);
        std::println("echo request to a block of a parked run (timeout_ms {}): reply after median {:.2f} ms, min {:.2f}, max {:.2f}", qa_sched::kParkTimeoutMs, medianMs, std::ranges::min(times), std::ranges::max(times));
        expect(lt(medianMs, kBlockReplyBoundMs)) << std::format("the block's reply waited {:.1f} ms of a {} ms park", medianMs, qa_sched::kParkTimeoutMs);
    };

    "a block's message sent from outside the worker reaches the scheduler's subscriber before the park times out"_test = [] {
        gr::Graph flow;
        auto&     source   = flow.emplaceBlock<qa_sched::SilentSource>();
        auto&     notifier = flow.emplaceBlock<qa_sched::OutsideNotifier>();
        expect(flow.connect<"out", "in">(source, notifier).has_value());

        qa_sched::BlockingScheduler scheduler(qa_sched::parkingSettings());
        gr::MsgPortIn               fromScheduler;
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }));

        const std::vector<double> times = qa_sched::replyTimes(scheduler, fromScheduler, "outside", [&notifier](std::string_view requestId) { notifier.notifyFromOutside(requestId); });
        scheduler.requestStop();
        runner.join();

        const double medianMs = qa_sched::median(times);
        std::println("block message from outside the worker of a parked run (timeout_ms {}): forwarded after median {:.2f} ms, min {:.2f}, max {:.2f}", qa_sched::kParkTimeoutMs, medianMs, std::ranges::min(times), std::ranges::max(times));
        expect(lt(medianMs, qa_sched::kWakeBoundMs)) << std::format("the message waited {:.1f} ms of a {} ms park", medianMs, qa_sched::kParkTimeoutMs);
    };

    // The requests around the swap request land before, during and after the graph exchange. After the swap the
    // retired graph's progress sequence is kept alive here, and a message must advance only the running graph's.
    "a message sent while a parked run replaces its graph is answered, and the retired graph's progress stays still"_test = [] {
        static constexpr std::size_t kAroundSwap = 40UZ;
        qa_sched::gCountedSourceCalls.store(0UZ);

        qa_sched::BlockingScheduler scheduler(qa_sched::parkingSettings());
        gr::Graph                   flow;
        auto&                       source = flow.emplaceBlock<qa_sched::SilentSource>();
        auto&                       sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        source._onSwapRequest                               = [&scheduler] { std::ignore = scheduler.exchange(qa_sched::makeReplacementGraph()); };
        const std::shared_ptr<gr::Sequence> retiredProgress = source.progress;

        gr::MsgPortOut toScheduler;
        gr::MsgPortIn  fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }));

        std::vector<std::string> pending;
        for (std::size_t i = 0UZ; i < kAroundSwap; ++i) {
            if (i == kAroundSwap / 2UZ) {
                gr::sendMessage<gr::message::Command::Set>(toScheduler, source.unique_name, "swapGraph", gr::property_map{});
            }
            pending.push_back(std::format("around-swap-{}", i));
            gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::block::property::kEcho, gr::property_map{}, pending.back());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(qa_sched::awaitCondition([] { return qa_sched::gCountedSourceCalls.load(std::memory_order_acquire) > 0UZ; })) << "the replacement graph never ran";
        const bool allAnswered = qa_sched::awaitCondition([&] {
            auto messages = fromScheduler.streamReader().get();
            for (const gr::Message& message : messages) {
                std::erase(pending, message.clientRequestID);
            }
            std::ignore = messages.consume(messages.size());
            return pending.empty();
        });
        expect(allAnswered) << std::format("{} requests sent around the swap were never answered", pending.size());

        const std::size_t         retiredValue = retiredProgress->value();
        const std::vector<double> times        = qa_sched::replyTimes(scheduler, fromScheduler, "after-swap", [&](std::string_view requestId) { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::block::property::kEcho, gr::property_map{}, requestId); });
        scheduler.requestStop();
        runner.join();

        const double medianMs = qa_sched::median(times);
        std::println("echo request to a parked run after a graph swap (timeout_ms {}): reply after median {:.2f} ms, min {:.2f}, max {:.2f}", qa_sched::kParkTimeoutMs, medianMs, std::ranges::min(times), std::ranges::max(times));
        expect(lt(medianMs, qa_sched::kWakeBoundMs)) << std::format("after the swap the reply waited {:.1f} ms of a {} ms park", medianMs, qa_sched::kParkTimeoutMs);
        expect(eq(retiredProgress->value(), retiredValue)) << "a message advanced the retired graph's progress sequence";
    };

#ifdef GR_TEST_WITH_BLOCK_LIBRARY
    // The scheduler forwards a request to every block of the graph, and each block counts the message pass in which
    // it handled one. Both blocks come from the shared object, which counts with code of its own. The pass that
    // handled the request wakes the worker, and the next pass forwards the reply
    "an echo request to a block from a shared object in a parked run is answered within a tenth of the park"_test = [] {
        constexpr double kBlockReplyBoundMs = static_cast<double>(qa_sched::kParkTimeoutMs) / 10.0;
        expect(fatal(qa_sched::loadCrossObjectLibrary())) << "the shared object did not load";
        auto [flow, sinkName] = qa_sched::libraryBlockGraph(true);

        qa_sched::BlockingScheduler scheduler(qa_sched::parkingSettings());
        gr::MsgPortOut              toScheduler;
        gr::MsgPortIn               fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_sched::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }));

        const std::vector<double> times = qa_sched::replyTimes(scheduler, fromScheduler, "library-settings", [&](std::string_view requestId) { gr::sendMessage<gr::message::Command::Set>(toScheduler, sinkName, gr::block::property::kEcho, gr::property_map{}, requestId); });
        scheduler.requestStop();
        runner.join();

        const double medianMs = qa_sched::median(times);
        std::println("echo request to a block from a shared object in a parked run (timeout_ms {}): reply after median {:.2f} ms, min {:.2f}, max {:.2f}", qa_sched::kParkTimeoutMs, medianMs, std::ranges::min(times), std::ranges::max(times));
        expect(lt(medianMs, kBlockReplyBoundMs)) << std::format("the reply of a block from a shared object waited {:.1f} ms of a {} ms park", medianMs, qa_sched::kParkTimeoutMs);
    };
#endif
};

const boost::ut::suite<"workers that park"> parkingWorkerTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // Every pool case runs on a pool of its own with a thread for each job list the case needs. The default CPU pool
    // follows the host's core count and may hold fewer.
    static constexpr std::uint32_t kParkingThreads = 4U;

    // A park lasts up to kParkTimeout. A worker that returns within kWakeBound, a third of the park, was therefore
    // woken. A message, an edit, a handoff or a pause must reach a parked worker within kPromptBound, a tenth of the
    // park. The watchdog's period lies beyond both.
    static constexpr auto  kParkTimeout = std::chrono::milliseconds(3000);
    static constexpr auto  kWakeBound   = kParkTimeout / 3;
    static constexpr auto  kPromptBound = kParkTimeout / 10;
    const gr::property_map parkingSettings{{"timeout_ms", static_cast<gr::Size_t>(kParkTimeout.count())}, {"watchdog_timeout", gr::Size_t(60'000)}};
    const gr::property_map poolParkingSettings{{"timeout_ms", static_cast<gr::Size_t>(kParkTimeout.count())}, {"watchdog_timeout", gr::Size_t(60'000)}, {"poolName", std::string(qa_sched::kParkingPoolName)}};

    // Each block of the chain gets a job list of its own. The three workers downstream of the source park while the
    // source's worker waits inside work() for the gate. The test opens the gate without a progress notify. The source's
    // publication is then the only wake the parked workers can receive before their parks time out.
    auto deliversEverySample = [&]<typename TScheduler>(std::string_view schedulerName) {
        auto              pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<bool> open{false};

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::GatedFiniteSource>();
        auto&     first  = flow.emplaceBlock<qa_sched::PassThrough>();
        auto&     second = flow.emplaceBlock<qa_sched::PassThrough>();
        auto&     sink   = flow.emplaceBlock<qa_sched::OrderedSink>();
        source._open     = &open;
        expect(flow.connect<"out", "in">(source, first).has_value());
        expect(flow.connect<"out", "in">(first, second).has_value());
        expect(flow.connect<"out", "in">(second, sink).has_value());

        TScheduler scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        bool       allParked = false;
        const bool completed = qa_sched::runAndWaitWithin(scheduler, kWakeBound, [&] {
            allParked = qa_sched::awaitParkedWorkers(scheduler, std::size_t{kParkingThreads} - 1UZ);
            open.store(true, std::memory_order_release);
        });
        expect(eq(scheduler.jobs()->size(), std::size_t{kParkingThreads})) << schedulerName << "one job list per block";
        expect(allParked) << schedulerName << "the three workers downstream of the source did not all park";
        expect(completed) << schedulerName << "the finite graph waited for a park to time out";
        expect(eq(sink._nInOrder, qa_sched::kFiniteSamples)) << schedulerName << "samples delivered in order";
    };

    "a chain of parked workers delivers every sample under multi_threaded_blocking on Simple"_test       = [&] { deliversEverySample.template operator()<qa_sched::PoolParkingScheduler>("Simple"); };
    "a chain of parked workers delivers every sample under multi_threaded_blocking on BreadthFirst"_test = [&] { deliversEverySample.template operator()<qa_sched::PoolParkingBreadthFirst>("BreadthFirst"); };
    "a chain of parked workers delivers every sample under multi_threaded_blocking on DepthFirst"_test   = [&] { deliversEverySample.template operator()<qa_sched::PoolParkingDepthFirst>("DepthFirst"); };

    // A pool worker at the idle back-off's longest sleep calls its blocks every few hundred microseconds. A parked
    // one calls them only when the progress sequence moves, a wake arrives or the park times out, and none of these
    // happens here.
    "an idle pool worker parks and calls no work while nothing moves"_test = [&] {
        auto                     pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<std::size_t> nReleased{0UZ};

        gr::Graph flow;
        auto&     source  = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&     sink    = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased = &nReleased;
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::PoolParkingScheduler scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        static constexpr auto kQuietInterval = std::chrono::milliseconds(100);
        bool                  allParked      = false;
        std::size_t           nCallsParked   = 0UZ;
        std::size_t           nCallsLater    = 0UZ;
        const bool            completed      = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            allParked    = qa_sched::awaitParkedWorkers(scheduler, 2UZ);
            nCallsParked = source._nWorkCalls.load(std::memory_order_relaxed);
            std::this_thread::sleep_for(kQuietInterval);
            nCallsLater = source._nWorkCalls.load(std::memory_order_relaxed);
            scheduler.requestStop();
        });
        expect(completed);
        expect(eq(scheduler.jobs()->size(), 2UZ)) << "source and sink on two workers";
        expect(allParked) << "both workers park while nothing moves";
        expect(gt(nCallsParked, 0UZ)) << "the source ran before its worker parked";
        expect(eq(nCallsLater, nCallsParked)) << std::format("the parked source's worker called work() {} times in {} ms", nCallsLater - nCallsParked, kQuietInterval.count());
        expect(eq(sink._nReceived, 0UZ));
    };

    "a stop while every pool worker is parked returns before any park times out"_test = [&] {
        auto                     pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<std::size_t> nReleased{0UZ};

        gr::Graph flow;
        auto&     source  = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&     middle  = flow.emplaceBlock<qa_sched::PassThrough>();
        auto&     sink    = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased = &nReleased;
        expect(flow.connect<"out", "in">(source, middle).has_value());
        expect(flow.connect<"out", "in">(middle, sink).has_value());

        qa_sched::PoolParkingScheduler scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        bool       allParked = false;
        const bool stopped   = qa_sched::runAndWaitWithin(scheduler, kWakeBound, [&] {
            allParked = qa_sched::awaitParkedWorkers(scheduler, 3UZ);
            scheduler.requestStop();
        });
        expect(eq(scheduler.jobs()->size(), 3UZ)) << "one job list per block";
        expect(allParked) << "the three workers did not all park";
        expect(stopped) << "a parked worker held the run after the stop";
        expect(eq(sink._nReceived, 0UZ));
    };

    // The source's worker waits inside work() for a release while the sink's worker parks. The test releases a
    // sample without a progress notify. The source's publication must wake the sink's worker, since no park times out
    // within kWakeBound.
    "a source that resumes while the sink's pool worker is parked has its samples at the sink before the park times out"_test = [&] {
        auto                     pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<std::size_t> nReleased{0UZ};
        std::atomic<bool>        holding{true};

        gr::Graph flow;
        auto&     source  = flow.emplaceBlock<qa_sched::HeldSource>();
        auto&     sink    = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased = &nReleased;
        source._holding   = &holding;
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::PoolParkingScheduler scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        static constexpr std::size_t kRounds   = 3UZ;
        std::size_t                  nArrived  = 0UZ;
        bool                         allParked = true;
        std::string                  misses;
        const bool                   completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            for (std::size_t round = 1UZ; round <= kRounds; ++round) {
                allParked = allParked && qa_sched::awaitParkedWorkers(scheduler, 1UZ);
                nReleased.fetch_add(1UZ, std::memory_order_acq_rel);
                if (qa_sched::awaitCondition([&sink, round] { return gr::atomic_ref(sink._nReceived).load_acquire() == round; }, kWakeBound)) {
                    ++nArrived;
                } else {
                    misses += std::format(" round {}: {} samples at the sink, {} releases unpublished, {} workers parked;", round, gr::atomic_ref(sink._nReceived).load_acquire(), nReleased.load(), scheduler.graph().progress().nTimedWaiters());
                }
            }
            holding.store(false, std::memory_order_release);
            scheduler.requestStop();
        });
        expect(completed);
        expect(allParked) << "the sink's worker parks before each release";
        expect(eq(scheduler.jobs()->size(), 2UZ)) << "source and sink on two workers";
        expect(eq(nArrived, kRounds)) << "a released sample waited for a park to time out:" << misses;
    };

    // The first job list ends at once, and its worker leaves. A request to the scheduler then arrives from the test's
    // thread while the two remaining workers are parked. Its publication into msgIn wakes them, a worker answers, and
    // both workers park again.
    "a request sent while the remaining pool workers are parked is answered within a tenth of the park, and the workers park again"_test = [&] {
        auto                     pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<std::size_t> nReleased{0UZ};

        gr::Graph flow;
        auto&     ending     = flow.emplaceBlock<qa_sched::DoneSource>();
        auto&     endingSink = flow.emplaceBlock<qa_sched::CountingSink>();
        auto&     source     = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&     sink       = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased    = &nReleased;
        expect(flow.connect<"out", "in">(ending, endingSink).has_value());
        expect(flow.connect<"out", "in">(source, sink).has_value());
        const std::string endingName{ending.unique_name};

        qa_sched::PoolParkingProbe scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        gr::MsgPortOut toScheduler;
        gr::MsgPortIn  fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());

        bool       firstListEnded  = false;
        bool       remainingParked = false;
        bool       answered        = false;
        bool       parkedAgain     = false;
        double     answerMs        = 0.0;
        const bool completed       = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            firstListEnded    = qa_sched::awaitCondition([&scheduler] { return scheduler.nRunningJobs() == 2UZ; });
            remainingParked   = qa_sched::awaitParkedWorkers(scheduler, 2UZ);
            const auto sentAt = std::chrono::steady_clock::now();
            gr::sendMessage<gr::message::Command::Set>(toScheduler, "", gr::scheduler::property::kSchedulerInspect, gr::property_map{});
            answered    = qa_sched::awaitReply(fromScheduler, gr::scheduler::property::kSchedulerInspected, kWakeBound);
            answerMs    = qa_sched::Millis(std::chrono::steady_clock::now() - sentAt).count();
            parkedAgain = qa_sched::awaitParkedWorkers(scheduler, 2UZ);
            scheduler.requestStop();
        });
        std::println("request to a pool of parked workers (timeout_ms {}): answered after {:.2f} ms", kParkTimeout.count(), answerMs);
        expect(completed);
        expect(fatal(eq(scheduler.jobs()->size(), 4UZ))) << "one job list per block";
        expect(std::ranges::any_of(scheduler.jobs()->front(), [&endingName](const std::shared_ptr<gr::BlockModel>& block) { return block->uniqueName() == endingName; })) << "the ending source is not in the first job list";
        expect(firstListEnded) << "two workers did not leave";
        expect(remainingParked) << "the two remaining workers did not park";
        expect(answered) << "no worker answered the request";
        expect(lt(answerMs, static_cast<double>(kPromptBound.count()))) << std::format("the answer waited {:.1f} ms of a {} ms park", answerMs, kParkTimeout.count());
        expect(parkedAgain) << "the remaining workers did not park again after the answer";
    };

    // A source and a sink on two job lists park both workers. The test's thread then hands a block to a job list, the
    // way an EmplaceBlock message does or a worker that leaves its loop with the block still queued for its list. The
    // block comes from a graph of its own, and its calls move nothing. The hand-over is then the only wake the parked
    // worker that owns it can receive.
    auto handedBlockRuns = [&](bool viaLeavingWorker) {
        auto                     pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);
        std::atomic<std::size_t> nReleased{0UZ};

        gr::Graph                       holder;
        auto&                           handed      = holder.emplaceBlock<qa_sched::FirstCallSource>();
        std::shared_ptr<gr::BlockModel> handedModel = holder.blocks().front();
        gr::Graph                       flow;
        auto&                           source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                           sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased                      = &nReleased;
        expect(flow.connect<"out", "in">(source, sink).has_value());

        qa_sched::PoolParkingProbe scheduler(poolParkingSettings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        bool       allParked = false;
        bool       ran       = false;
        double     delayMs   = 0.0;
        const bool completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            allParked         = qa_sched::awaitParkedWorkers(scheduler, 2UZ);
            const auto handAt = std::chrono::steady_clock::now();
            if (viaLeavingWorker) {
                expect(handedModel->changeStateTo(INITIALISED).has_value());
                expect(handedModel->changeStateTo(RUNNING).has_value());
                scheduler.queueAndClose(0UZ, handedModel);
            } else {
                scheduler.adopt(handedModel);
            }
            ran     = qa_sched::awaitCondition([&handed] { return handed._called.load(std::memory_order_acquire); });
            delayMs = ran ? qa_sched::Millis(handed._firstCallAt - handAt).count() : 0.0;
            scheduler.requestStop();
        });
        expect(handedModel->changeStateTo(REQUESTED_STOP).has_value());
        expect(handedModel->changeStateTo(STOPPED).has_value());

        std::println("block handed to a parked pool worker {} (timeout_ms {}): first call after {:.2f} ms", viaLeavingWorker ? "by a closing job list" : "by adoption", kParkTimeout.count(), delayMs);
        expect(completed);
        expect(eq(scheduler.jobs()->size(), 2UZ)) << "source and sink on two workers";
        expect(allParked) << "both workers park while nothing moves";
        expect(ran) << "the handed block was never called";
        expect(lt(delayMs, static_cast<double>(kPromptBound.count()))) << std::format("the handed block waited {:.1f} ms of a {} ms park", delayMs, kParkTimeout.count());
    };

    "a block adopted while every pool worker is parked runs within a tenth of the park"_test                 = [&] { handedBlockRuns(false); };
    "a block that a leaving worker hands to a parked worker's job list runs within a tenth of the park"_test = [&] { handedBlockRuns(true); };

    // A parent's edit holds the work quiescence of each scheduler in its graph. The test's thread holds it here. A block
    // adopted meanwhile wakes the parked workers, but adoption into a worker's job list is deferred along with work()
    // while the quiescence holds. The workers park again with the block still queued. The end of the quiescence must
    // wake them to adopt and call the block before the park times out.
    auto adoptedUnderQuiescenceRuns = [&]<typename TProbe>(std::string_view policyName, const gr::property_map& settings, std::size_t nWorkers) {
        std::atomic<std::size_t> nReleased{0UZ};

        gr::Graph                       holder;
        auto&                           handed      = holder.emplaceBlock<qa_sched::FirstCallSource>();
        std::shared_ptr<gr::BlockModel> handedModel = holder.blocks().front();
        gr::Graph                       flow;
        auto&                           source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                           sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        source._nReleased                      = &nReleased;
        expect(flow.connect<"out", "in">(source, sink).has_value());

        TProbe scheduler(settings);
        expect(scheduler.exchange(std::move(flow)).has_value());

        bool                  allParked       = false;
        bool                  queuedWhileHeld = false;
        bool                  taken           = false;
        bool                  parkedAgain     = false;
        bool                  calledWhileHeld = false;
        std::optional<double> delayMs;
        const bool            completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            allParked = qa_sched::awaitParkedWorkers(scheduler, nWorkers);
            scheduler.requestWorkQuiescence();
            scheduler.adopt(handedModel);
            parkedAgain           = qa_sched::awaitParkedWorkers(scheduler, nWorkers);
            queuedWhileHeld       = !scheduler.adoptionQueuesEmpty();
            calledWhileHeld       = handed._called.load(std::memory_order_acquire);
            const auto releasedAt = std::chrono::steady_clock::now();
            scheduler.releaseWorkQuiescence();
            if (qa_sched::awaitCondition([&handed] { return handed._called.load(std::memory_order_acquire); })) {
                delayMs = qa_sched::Millis(handed._firstCallAt - releasedAt).count();
            }
            taken = scheduler.adoptionQueuesEmpty();
            scheduler.requestStop();
        });
        expect(handedModel->changeStateTo(REQUESTED_STOP).has_value());
        expect(handedModel->changeStateTo(STOPPED).has_value());

        std::println("block adopted under a held work quiescence, {} (timeout_ms {}): {}", policyName, kParkTimeout.count(), delayMs.has_value() ? std::format("first call {:.2f} ms after the release", *delayMs) : std::string("never called"));
        expect(completed) << policyName;
        expect(allParked) << policyName << "the workers did not all park";
        expect(queuedWhileHeld) << policyName << "the worker took the adopted block while the quiescence held";
        expect(taken) << policyName << "no worker took the adopted block";
        expect(parkedAgain) << policyName << "the woken worker did not park again";
        expect(!calledWhileHeld) << policyName << "the adopted block ran while the quiescence held";
        expect(lt(delayMs.value_or(static_cast<double>(kParkTimeout.count())), static_cast<double>(kPromptBound.count()))) << policyName << "the end of the quiescence left the worker parked";
    };

    "a block adopted during a held work quiescence runs within a tenth of the park after the quiescence ends under single_threaded_blocking"_test = [&] { adoptedUnderQuiescenceRuns.template operator()<qa_sched::BlockingProbe>("single_threaded_blocking", parkingSettings, 1UZ); };
    "a block adopted during a held work quiescence runs within a tenth of the park after the quiescence ends under multi_threaded_blocking"_test  = [&] {
        auto pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);

        adoptedUnderQuiescenceRuns.template operator()<qa_sched::PoolParkingProbe>("multi_threaded_blocking", poolParkingSettings, 2UZ);
    };

    // The test's thread runs the scheduler's message service, and the message reaches msgIn without a wake (see
    // serveOnCallingThread()). The handler's own wake is then the only one the parked worker that owns the affected
    // block can receive before its park times out. Each case times the block's response from the serve.
    auto respondsAfterServe = [&]<typename TProbe>(std::string_view what, const gr::property_map& settings, gr::Graph flow, std::size_t nWorkers, auto serve, auto respondedAt) {
        TProbe         scheduler(settings);
        gr::MsgPortOut toScheduler;
        gr::MsgPortIn  fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(std::move(flow)).has_value());

        bool                  allParked = false;
        std::optional<double> delayMs;
        const bool            completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            allParked           = qa_sched::awaitParkedWorkers(scheduler, nWorkers);
            const auto servedAt = std::chrono::steady_clock::now();
            serve(scheduler, toScheduler);
            std::optional<std::chrono::steady_clock::time_point> at;
            if (qa_sched::awaitCondition([&] { return (at = respondedAt(scheduler)).has_value(); })) {
                delayMs = qa_sched::Millis(*at - servedAt).count();
            }
            scheduler.requestStop();
        });
        std::println("{} on a parked run (timeout_ms {}): {}", what, kParkTimeout.count(), delayMs.has_value() ? std::format("after {:.2f} ms", *delayMs) : std::string("no response"));
        expect(completed) << what;
        expect(eq(scheduler.jobs()->size(), nWorkers)) << what << "one job list per block";
        expect(allParked) << what << "the workers did not all park";
        expect(delayMs.has_value()) << what << "the block did not respond";
        expect(lt(delayMs.value_or(static_cast<double>(kParkTimeout.count())), static_cast<double>(kPromptBound.count()))) << what << std::format("waited of a {} ms park", kParkTimeout.count());
    };
    auto poolRespondsAfterServe = [&](std::string_view what, gr::Graph flow, std::size_t nWorkers, auto serve, auto respondedAt) {
        auto pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);

        respondsAfterServe.template operator()<qa_sched::PoolParkingProbe>(what, poolParkingSettings, std::move(flow), nWorkers, serve, respondedAt);
    };
    auto stoppedAt = [](const gr::BlockModel* block) -> std::optional<std::chrono::steady_clock::time_point> { return block != nullptr && block->state() == STOPPED ? std::optional(std::chrono::steady_clock::now()) : std::nullopt; };

    "a message forwarded to a block from a thread that runs none of the pool's blocks reaches it within a tenth of the park"_test = [&] {
        gr::Graph         flow;
        auto&             source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&             sink   = flow.emplaceBlock<qa_sched::MessageStampSink>();
        const std::string sinkName(sink.unique_name);
        expect(flow.connect<"out", "in">(source, sink).has_value());
        poolRespondsAfterServe(
            "message forwarded to a block", std::move(flow), 2UZ, //
            [&](qa_sched::PoolParkingProbe& scheduler, gr::MsgPortOut& toScheduler) { qa_sched::serveOnCallingThread(scheduler, [&] { gr::sendMessage<gr::message::Command::Set>(toScheduler, sinkName, "stamp", gr::property_map{}); }); }, [&sink](auto&) { return sink._stamped.load(std::memory_order_acquire) ? std::optional(sink._stampedAt) : std::nullopt; });
    };

    // a source whose output loses its last reader requests its stop in its next work() call
    "a source whose only edge a message removes stops within a tenth of the park"_test = [&] {
        gr::Graph             flow;
        auto&                 source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                 sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        const std::string     sourceName(source.unique_name);
        const gr::BlockModel* sourceModel = flow.blocks().front().get();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        poolRespondsAfterServe(
            "source whose only edge is removed", std::move(flow), 2UZ, //
            [&](qa_sched::PoolParkingProbe& scheduler, gr::MsgPortOut& toScheduler) {
                using namespace gr::serialization_fields;
                qa_sched::serveOnCallingThread(scheduler, [&] { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::scheduler::property::kRemoveEdge, gr::property_map{{std::pmr::string(EDGE_SOURCE_BLOCK), sourceName}, {std::pmr::string(EDGE_SOURCE_PORT), std::string("out")}}); });
            },
            [&](auto&) { return stoppedAt(sourceModel); });
    };

    // the edge from the second source to the first sink displaces the first source's only edge
    "a source whose only edge an emplaced edge displaces stops within a tenth of the park"_test = [&] {
        gr::Graph             flow;
        auto&                 first      = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                 firstSink  = flow.emplaceBlock<qa_sched::CountingSink>();
        auto&                 second     = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                 secondSink = flow.emplaceBlock<qa_sched::CountingSink>();
        const gr::BlockModel* firstModel = flow.blocks().front().get();
        const std::string     secondName(second.unique_name);
        const std::string     firstSinkName(firstSink.unique_name);
        expect(flow.connect<"out", "in">(first, firstSink).has_value());
        expect(flow.connect<"out", "in">(second, secondSink).has_value());
        poolRespondsAfterServe(
            "source whose only edge is displaced", std::move(flow), 4UZ, //
            [&](qa_sched::PoolParkingProbe& scheduler, gr::MsgPortOut& toScheduler) {
                using namespace gr::serialization_fields;
                const gr::property_map edge{{std::pmr::string(EDGE_SOURCE_BLOCK), secondName}, {std::pmr::string(EDGE_SOURCE_PORT), std::string("out")}, {std::pmr::string(EDGE_DESTINATION_BLOCK), firstSinkName}, {std::pmr::string(EDGE_DESTINATION_PORT), std::string("in")}, //
                    {std::pmr::string(EDGE_MIN_BUFFER_SIZE), gr::undefined_Size}, {std::pmr::string(EDGE_WEIGHT), std::int32_t{0}}, {std::pmr::string(EDGE_NAME), std::string("displacing")}};
                qa_sched::serveOnCallingThread(scheduler, [&] { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::scheduler::property::kEmplaceEdge, edge); });
            },
            [&](auto&) { return stoppedAt(firstModel); });
    };

    // the removed sink reaches STOPPED in its own worker's next work() call (see BlockingSink)
    auto removedBlockStops = [&]<typename TProbe>(std::string_view what, const gr::property_map& settings, std::size_t nWorkers) {
        gr::Graph                       flow;
        auto&                           source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                           sink   = flow.emplaceBlock<qa_sched::BlockingSink>();
        const std::string               sinkName(sink.unique_name);
        std::shared_ptr<gr::BlockModel> sinkModel = flow.blocks().back();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        respondsAfterServe.template operator()<TProbe>(
            what, settings, std::move(flow), nWorkers, //
            [&](TProbe& scheduler, gr::MsgPortOut& toScheduler) { qa_sched::serveOnCallingThread(scheduler, [&] { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::scheduler::property::kRemoveBlock, gr::property_map{{"uniqueName", sinkName}}); }); }, [&](auto&) { return stoppedAt(sinkModel.get()); });
    };

    "a block that a message removes stops within a tenth of the park"_test = [&] {
        auto pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, kParkingThreads);

        removedBlockStops.template operator()<qa_sched::PoolParkingProbe>("removed block", poolParkingSettings, 2UZ);
    };
    "a block that a message served on another thread removes from a parked single_threaded_blocking run stops within a tenth of the park"_test = [&] { removedBlockStops.template operator()<qa_sched::BlockingProbe>("removed block, single_threaded_blocking", parkingSettings, 1UZ); };

    // the scheduler starts the added scheduler on a pool of its own and queues it for a job list. The added
    // scheduler's graph moves nothing. The queueing is then the only wake
    "a sub-scheduler adopted while every pool worker is parked is called within a tenth of the park"_test = [&] {
        auto      innerPool = qa_sched::fixedPool(qa_sched::kAdoptionPoolName, 2U);
        gr::Graph innerFlow;
        auto&     innerSource = innerFlow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&     innerSink   = innerFlow.emplaceBlock<qa_sched::CountingSink>();
        expect(innerFlow.connect<"out", "in">(innerSource, innerSink).has_value());
        auto inner = std::make_shared<gr::SchedulerWrapper<qa_sched::CalledSubScheduler>>(gr::property_map{{"poolName", std::string(qa_sched::kAdoptionPoolName)}, {"watchdog_timeout", gr::Size_t(60'000)}});
        inner->setGraph(std::move(innerFlow));
        const std::shared_ptr<gr::BlockModel> innerBlock = gr::SchedulerModel::asBlockModelPtr(inner);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        poolRespondsAfterServe(
            "sub-scheduler adopted", std::move(flow), 2UZ, //
            [&](qa_sched::PoolParkingProbe& scheduler, gr::MsgPortOut&) { scheduler.adopt(innerBlock); }, [&inner](auto&) { return inner->blockRef()._called.load(std::memory_order_acquire) ? std::optional(inner->blockRef()._firstCallAt) : std::nullopt; });
        inner->stop();
    };

    // The graph's plugin loader creates the replacement from the global registry. The replaced sink reaches STOPPED in
    // its own worker's next work() call (see BlockingSink).
    "a block that a message replaces stops within a tenth of the park"_test = [&] {
        std::ignore = gr::globalBlockRegistry().insert<qa_sched::CountingSink>();
        const std::string replacementType(gr::meta::type_name<qa_sched::CountingSink>());

        gr::Graph                       flow;
        auto&                           source = flow.emplaceBlock<qa_sched::ReleasedSource>();
        auto&                           sink   = flow.emplaceBlock<qa_sched::BlockingSink>();
        const std::string               sinkName(sink.unique_name);
        std::shared_ptr<gr::BlockModel> sinkModel = flow.blocks().back();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        poolRespondsAfterServe(
            "replaced block", std::move(flow), 2UZ, //
            [&](qa_sched::PoolParkingProbe& scheduler, gr::MsgPortOut& toScheduler) { qa_sched::serveOnCallingThread(scheduler, [&] { gr::sendMessage<gr::message::Command::Set>(toScheduler, scheduler.unique_name, gr::scheduler::property::kReplaceBlock, gr::property_map{{"uniqueName", sinkName}, {"type", replacementType}}); }); }, [&](auto&) { return stoppedAt(sinkModel.get()); });
    };

    // The source's first work() call holds the run's one worker until the pause reaches the source's pause() hook, or,
    // with `spansPause`, until pause() waits for the work() calls in progress. The scheduler reads REQUESTED_PAUSE before
    // pause() runs. A single-threaded worker reads the state in a message pass once per process_stream_to_message_ratio
    // passes. Its park falls due a few passes after the release, before its next message pass. The state read at the
    // park keeps it from parking on the RUNNING it read before the pause: in the sweep, where the hook would see the
    // park, and after PAUSED, where no wake follows.
    auto pauseParksNoWorker = [&]<typename TScheduler>(std::string_view caseName, bool spansPause, const gr::property_map& settings) {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::PauseProbeSource>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        source._releaseInPause = !spansPause;

        TScheduler scheduler(settings);
        expect(scheduler.exchange(std::move(flow)).has_value());
        source._progress = std::addressof(scheduler.graph().progress());
        if (spansPause) {
            source._pauseWaits = [&scheduler] { return scheduler.state() == REQUESTED_PAUSE && scheduler.workQuiescenceRequested(); };
        }

        bool       paused           = false;
        bool       parkedAfterPause = false;
        const bool completed        = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound, [&] {
            std::ignore = qa_sched::awaitCondition([&source] { return source._inside.load(std::memory_order_acquire); });
            expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
            paused = scheduler.state() == PAUSED;
            source.release();
            parkedAfterPause = qa_sched::awaitCondition([&scheduler] { return scheduler.graph().progress().nTimedWaiters() > 0U; }, kPromptBound);
            scheduler.requestStop();
        });
        const bool parkedInSweep    = source._parkedInSweep.load(std::memory_order_acquire);
        std::println("pause, {} (timeout_ms {}): parked during the sweep {}, parked within {} ms of PAUSED {}", caseName, kParkTimeout.count(), parkedInSweep, kPromptBound.count(), parkedAfterPause);
        expect(completed) << caseName;
        expect(paused) << caseName << "the pause did not publish PAUSED";
        expect(!parkedInSweep) << caseName << "a worker parked while the pause swept the blocks";
        expect(!parkedAfterPause) << caseName << "a worker parked after the scheduler read PAUSED";
    };

    "a single_threaded_blocking worker does not park while a pause sweeps the blocks"_test                              = [&] { pauseParksNoWorker.template operator()<qa_sched::BlockingProbe>("single_threaded_blocking, released in the sweep", false, parkingSettings); };
    "a single_threaded_blocking worker whose work() call spans the start of a pause does not park after the pause"_test = [&] { pauseParksNoWorker.template operator()<qa_sched::BlockingProbe>("single_threaded_blocking, work() spanning the start of the pause", true, parkingSettings); };
    // no pool worker parks in the sweep or within a tenth of the park after PAUSED
    "no pool worker parks while a pause sweeps the blocks under multi_threaded_blocking"_test = [&] {
        auto pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, 1U);

        pauseParksNoWorker.template operator()<qa_sched::PoolParkingProbe>("multi_threaded_blocking, released in the sweep", false, poolParkingSettings);
    };
    "a pool worker whose work() call spans the start of a pause does not park after the pause under multi_threaded_blocking"_test = [&] {
        auto pool = qa_sched::fixedPool(qa_sched::kParkingPoolName, 1U);

        pauseParksNoWorker.template operator()<qa_sched::PoolParkingProbe>("multi_threaded_blocking, work() spanning the start of the pause", true, poolParkingSettings);
    };

    // The source ends its stream behind items that the relay never takes. The relay then drains, and it ends after a
    // bound of calls in which nothing it waits on moved. Nothing else moves. A worker parked between those calls would
    // therefore call the relay once per park. Under multi_threaded the bound passes at the idle back-off's pace.
    auto untakenRemainderEnds = [&]<typename TScheduler>(std::string_view policyName) {
        static constexpr std::string_view kDrainPoolName = "qa_drain_cpu";
        auto                              pool           = qa_sched::fixedPool(kDrainPoolName, 3U);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_sched::DoneSource>();
        auto&     relay  = flow.emplaceBlock<qa_sched::UntakenRemainderRelay>();
        auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
        expect(flow.connect<"out", "in">(source, relay).has_value());
        expect(flow.connect<"out", "in">(relay, sink).has_value());

        TScheduler scheduler({{"timeout_ms", static_cast<gr::Size_t>(kParkTimeout.count())}, {"watchdog_timeout", gr::Size_t(60'000)}, {"poolName", std::string(kDrainPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());

        const auto startedAt = std::chrono::steady_clock::now();
        const bool completed = qa_sched::runAndWaitWithin(scheduler, qa_sched::kEventBound);
        const auto elapsedMs = qa_sched::Millis(std::chrono::steady_clock::now() - startedAt).count();
        std::println("untaken remainder, {} (timeout_ms {}): ended {} after {:.0f} ms, {} calls of the relay", policyName, kParkTimeout.count(), completed, elapsedMs, relay._nCalls);
        expect(completed) << policyName << "the drain waited for parks to time out";
        expect(eq(source._nEmitted, qa_sched::kSamplesBeforeTerminal)) << policyName;
        expect(gt(relay._nCalls, 1UZ)) << policyName << "the relay was not offered its remainder";
        expect(eq(sink._nReceived, 0UZ)) << policyName;
    };

    "a block that never takes its remainder keeps its worker from parking under single_threaded_blocking"_test = [&] { untakenRemainderEnds.template operator()<qa_sched::BlockingScheduler>("single_threaded_blocking"); };
    "a block that never takes its remainder keeps its worker from parking under multi_threaded_blocking"_test  = [&] { untakenRemainderEnds.template operator()<qa_sched::PoolParkingScheduler>("multi_threaded_blocking"); };
};

namespace qa_sched {

// moves nothing, and each of its work() calls takes about a millisecond. The calls are counted in gCountedSourceCalls
struct SlowIdleSource : gr::Block<SlowIdleSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SlowIdleSource, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        gCountedSourceCalls.fetch_add(1UZ, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        outSpan.publish(0UZ);
        return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }
};

using BlockingWakeProbe = WakeProbe<BlockingScheduler>;

// runs an idle graph under single_threaded_blocking with a park that outlasts the case. With kWakes set, it waits until
// the watchdog has woken the worker that many times. Without, it waits until the worker has parked and `window` has
// passed. It returns the source's work() calls, the wakes, and the time it waited
struct IdleRun {
    std::size_t                         nCalls = 0UZ;
    std::size_t                         nWakes = 0UZ;
    std::chrono::steady_clock::duration elapsed{};
};

constexpr gr::Size_t kIdleInactivityCount = 20U;

[[nodiscard]] inline IdleRun runIdle(gr::Size_t watchdogMs, std::size_t nWakesToAwait, std::chrono::steady_clock::duration window) {
    using namespace boost::ut;
    gCountedSourceCalls.store(0UZ);

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<SlowIdleSource>();
    auto&     sink   = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());

    BlockingWakeProbe scheduler({{"timeout_ms", gr::Size_t(60'000)}, {"timeout_inactivity_count", kIdleInactivityCount}, {"watchdog_timeout", watchdogMs}});
    expect(scheduler.exchange(std::move(flow)).has_value());

    std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
    const auto  startedAt = std::chrono::steady_clock::now();
    if (nWakesToAwait > 0UZ) {
        expect(awaitCondition([&scheduler, nWakesToAwait] { return scheduler.nWakes() >= nWakesToAwait; })) << "the watchdog did not wake the idle run";
    } else {
        expect(awaitParkedWorkers(scheduler, 1UZ)) << "the idle run's worker did not park";
        std::this_thread::sleep_until(startedAt + window);
    }
    IdleRun result{gCountedSourceCalls.load(std::memory_order_acquire), scheduler.nWakes(), std::chrono::steady_clock::now() - startedAt};
    scheduler.requestStop();
    runner.join();
    return result;
}

} // namespace qa_sched

const boost::ut::suite<"a watchdog wake"> watchdogWakeTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // The watchdog wakes a parked worker once per period without progress. The worker calls every block once and parks
    // again, because the wake leaves the inactivity count where it was. The control runs with a watchdog period beyond
    // its window: its worker parks once after the inactivity count and stays parked
    "a watchdog wake does not reset the inactivity count"_test = [] {
        static constexpr std::size_t kWakes = 10UZ;

        const qa_sched::IdleRun woken   = qa_sched::runIdle(gr::Size_t(10), kWakes, {});
        const qa_sched::IdleRun control = qa_sched::runIdle(gr::Size_t(60'000), 0UZ, woken.elapsed);

        std::println("idle single_threaded_blocking run: {} work() calls and {} wakes with a 10 ms watchdog, {} calls and {} wakes without one", woken.nCalls, woken.nWakes, control.nCalls, control.nWakes);
        expect(eq(control.nWakes, 0UZ)) << "the control's watchdog woke its worker";
        expect(le(control.nCalls, std::size_t(qa_sched::kIdleInactivityCount) + 2UZ)) << "the control's worker did not park after the inactivity count";
        // a wake that lands during a pass ends the next park at once, so each wake adds at most two passes
        expect(le(woken.nCalls, control.nCalls + 2UZ * woken.nWakes)) << std::format("{} work() calls for {} watchdog wakes: a wake restarted the inactivity count", woken.nCalls, woken.nWakes);
    };

    // The watchdog reads the state once per period and reports a stall after that read. Its next read comes at least
    // one period after the report. A pause and a resume between the two leave the stall marked as reported. The graph
    // makes no progress throughout, and the watchdog reports the stall only once. The report reaches the test after
    // the last poll that found none. An attempt whose resume ends a period or more after that poll may have met the
    // next read. The case then repeats the attempt on a new run. After three such attempts the case prints that it
    // skipped its check.
    "a pause and a resume during a stall leave the stall report intact once RUNNING again"_test = [] {
        static constexpr std::size_t kStalledPeriods = 2UZ;
        static constexpr std::size_t kAttempts       = 3UZ;
        static constexpr auto        kPeriod         = std::chrono::milliseconds(100);

        auto attempt = [&](std::size_t nAttempt) {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_sched::ReleasedSource>(); // never released: the graph stalls
            auto&     sink   = flow.emplaceBlock<qa_sched::CountingSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());

            qa_sched::WakeProbe<qa_sched::TestScheduler> scheduler({{"watchdog_timeout", static_cast<gr::Size_t>(kPeriod.count())}, {"timeout_inactivity_count", gr::Size_t(kStalledPeriods)}});
            gr::MsgPortIn                                fromScheduler;
            expect(scheduler.msgOut.connect(fromScheduler).has_value());
            expect(scheduler.exchange(std::move(flow)).has_value());
            expect(scheduler.changeStateTo(INITIALISED).has_value());
            expect(scheduler.changeStateTo(RUNNING).has_value());

            qa_sched::StallReports                               reports;
            std::optional<std::chrono::steady_clock::time_point> lastEmptyPoll;
            expect(qa_sched::awaitCondition([&] {
                const auto polledAt = std::chrono::steady_clock::now();
                reports.take(fromScheduler);
                if (reports.count == 0UZ) {
                    lastEmptyPoll = polledAt;
                }
                return reports.count >= 1UZ;
            })) << "the stall produced no report";

            const std::size_t progressBefore = scheduler.graph().progress().value();
            expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
            expect(qa_sched::awaitState(scheduler, PAUSED)) << "the scheduler did not pause";
            expect(scheduler.changeStateTo(RUNNING).has_value());
            const auto resumedAt = std::chrono::steady_clock::now();
            expect(eq(scheduler.graph().progress().value(), progressBefore)) << "the pause and the resume moved the progress sequence";

            const bool beforeNextRead = lastEmptyPoll.has_value() && resumedAt - *lastEmptyPoll < kPeriod;
            if (beforeNextRead) {
                const std::size_t nWakesToAwait = scheduler.nWakes() + 2UZ * kStalledPeriods + 2UZ;
                expect(qa_sched::awaitCondition([&scheduler, nWakesToAwait] { return scheduler.nWakes() >= nWakesToAwait; })) << "the watchdog stopped observing the stall";
                reports.take(fromScheduler);
                expect(eq(reports.count, 1UZ)) << "the stall was reported again after the pause and the resume";
            } else {
                std::println("attempt {}: the resume did not end within one watchdog period of the last poll before the report", nAttempt + 1UZ);
            }

            expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
            expect(qa_sched::awaitState(scheduler, STOPPED)) << "the stalled graph did not stop";
            return beforeNextRead;
        };

        bool tested = false;
        for (std::size_t nAttempt = 0UZ; nAttempt < kAttempts && !tested; ++nAttempt) {
            tested = attempt(nAttempt);
        }
        if (!tested) {
            std::println("a pause and a resume during a stall: skipped, no attempt of {} resumed within one watchdog period of the last poll before the report", kAttempts);
        }
    };
};
