#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/LifeCycle.hpp>
#include <gnuradio-4.0/Message.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

namespace qa_start_stop {

// the block hooks the scheduler's child sweeps ran, counted per cycle
inline std::atomic<int> gStartHooks{0};
inline std::atomic<int> gStopHooks{0};

// hold start()'s child sweep open so that a stop can be placed inside it
inline std::atomic<bool> gSweepEntered{false};
inline std::atomic<bool> gSweepRelease{false};

struct ParkedStartSource : gr::Block<ParkedStartSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(ParkedStartSource, out);

    void start() {
        gStartHooks.fetch_add(1, std::memory_order_relaxed);
        gSweepEntered.store(true, std::memory_order_release);
        gSweepEntered.notify_all();
        gSweepRelease.wait(false, std::memory_order_acquire);
    }

    void stop() { gStopHooks.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct CountingSink : gr::Block<CountingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    void start() { gStartHooks.fetch_add(1, std::memory_order_relaxed); }

    void stop() { gStopHooks.fetch_add(1, std::memory_order_relaxed); }

    void processOne(float) {}
};

using TestScheduler = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>;

// the stop claims the scheduler's transition before its own child sweep runs, so this returns inside
// the window under test
[[nodiscard]] bool awaitShutdownClaim(const TestScheduler& scheduler) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!gr::lifecycle::isShuttingDown(scheduler.state())) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// the messages on kCountedEndpoint that reach a block
inline constexpr std::string_view kCountedEndpoint = "qa_counted";

inline std::size_t countCounted(std::span<const gr::Message> messages) { return static_cast<std::size_t>(std::ranges::count(messages, kCountedEndpoint, &gr::Message::endpoint)); }

// spends kSlowWork in each work() call and reads its msgIn between the calls
inline constexpr std::chrono::milliseconds kSlowWork{50};

struct SlowSource : gr::Block<SlowSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SlowSource, out);

    std::atomic<std::size_t> _nCounted{0UZ};

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        std::this_thread::sleep_for(kSlowWork);
        outSpan.publish(0UZ);
        return gr::work::Status::OK;
    }

    void processMessages(const gr::MsgPortInBuiltin& port, std::span<const gr::Message> messages) {
        _nCounted.fetch_add(countCounted(messages), std::memory_order_relaxed);
        gr::BlockBase::processMessages(port, messages);
    }
};

struct MessageCountingSink : gr::Block<MessageCountingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(MessageCountingSink, in);

    std::atomic<std::size_t> _nCounted{0UZ};

    void processOne(float) {}

    void processMessages(const gr::MsgPortInBuiltin& port, std::span<const gr::Message> messages) {
        _nCounted.fetch_add(countCounted(messages), std::memory_order_relaxed);
        gr::BlockBase::processMessages(port, messages);
    }
};

struct OnesSource : gr::Block<OnesSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OnesSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

// registers a pool under its name for the case. At the end of the case the name resolves to the default CPU pool
struct ScopedPool {
    std::string                                    name;
    std::shared_ptr<gr::thread_pool::TaskExecutor> pool;

    ScopedPool(std::string_view poolName, std::shared_ptr<gr::thread_pool::TaskExecutor> namedPool) : name(poolName), pool(std::move(namedPool)) { gr::thread_pool::Manager::instance().replacePool(name, pool); }
    ScopedPool(const ScopedPool&)            = delete;
    ScopedPool& operator=(const ScopedPool&) = delete;
    ~ScopedPool() { gr::thread_pool::Manager::instance().replacePool(name, gr::thread_pool::Manager::defaultCpuPool()); }
};

template<typename TCondition>
[[nodiscard]] bool awaitCondition(TCondition condition, std::chrono::milliseconds bound = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// records the clientRequestID of each message on kCountedEndpoint that reaches it, in arrival order
struct MessageRecordingSink : gr::Block<MessageRecordingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(MessageRecordingSink, in);

    std::mutex               _recordMutex;
    std::vector<std::string> _recorded;

    void processOne(float) {}

    void processMessages(const gr::MsgPortInBuiltin& port, std::span<const gr::Message> messages) {
        for (const gr::Message& msg : messages) {
            if (msg.endpoint == kCountedEndpoint) {
                std::lock_guard guard(_recordMutex);
                _recorded.push_back(msg.clientRequestID);
            }
        }
        gr::BlockBase::processMessages(port, messages);
    }

    [[nodiscard]] std::vector<std::string> recorded() {
        std::lock_guard guard(_recordMutex);
        return _recorded;
    }
};

// ends the run in its first work() call
struct DoneSource : gr::Block<DoneSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(DoneSource, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return gr::work::Status::DONE;
    }
};

using SerialScheduler = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded>;

// nMessages Set messages on kCountedEndpoint to serviceName. The clientRequestID of each is its index
inline std::vector<gr::Message> countedMessages(std::string_view serviceName, std::size_t nMessages) {
    std::vector<gr::Message> messages(nMessages);
    for (std::size_t i = 0UZ; i < nMessages; ++i) {
        messages[i].cmd             = gr::message::Command::Set;
        messages[i].serviceName     = serviceName;
        messages[i].endpoint        = kCountedEndpoint;
        messages[i].clientRequestID = std::to_string(i);
        messages[i].data            = gr::property_map{};
    }
    return messages;
}

// a source of ones with a message output that no edge takes
struct EventingSource : gr::Block<EventingSource> {
    gr::PortOut<float> out;
    gr::MsgPortOut     events;

    GR_MAKE_REFLECTABLE(EventingSource, out, events);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

// a sink with a mandatory input, an optional input and a message input
struct ReferencedSink : gr::Block<ReferencedSink> {
    gr::PortIn<float>               in;
    gr::PortIn<float, gr::Optional> reference;
    gr::MsgPortIn                   commands;

    GR_MAKE_REFLECTABLE(ReferencedSink, in, reference, commands);

    gr::work::Status processBulk(gr::InputSpanLike auto&, gr::InputSpanLike auto&) { return gr::work::Status::OK; }
};

// a sink with a mandatory synchronous input and a mandatory asynchronous input
struct AuxiliarySink : gr::Block<AuxiliarySink> {
    gr::PortIn<float>            data;
    gr::PortIn<float, gr::Async> aux;

    GR_MAKE_REFLECTABLE(AuxiliarySink, data, aux);

    gr::work::Status processBulk(gr::InputSpanLike auto& dataSpan, gr::InputSpanLike auto& auxSpan) {
        std::ignore = dataSpan.consume(dataSpan.size());
        std::ignore = auxSpan.consume(auxSpan.size());
        return gr::work::Status::OK;
    }
};

// a sink whose two mandatory inputs are one collection, "in#0" and "in#1"
struct PairSink : gr::Block<PairSink> {
    std::vector<gr::PortIn<float>> in = std::vector<gr::PortIn<float>>(2UZ);

    GR_MAKE_REFLECTABLE(PairSink, in);

    template<gr::InputSpanLike TInSpan>
    gr::work::Status processBulk(const std::span<TInSpan>&) {
        return gr::work::Status::OK;
    }
};

// starts the scheduler, takes the messages it published on msgOut by then and stops it. The result holds the data of
// each notification on kInputWithoutEdge
[[nodiscard]] std::vector<gr::property_map> inputsWithoutEdgeAtStart(TestScheduler& scheduler) {
    using namespace boost::ut;
    using enum gr::lifecycle::State;
    gr::MsgPortIn fromScheduler;
    expect(fatal(scheduler.msgOut.connect(fromScheduler).has_value()));
    expect(fatal(scheduler.changeStateTo(INITIALISED).has_value()));
    expect(fatal(scheduler.changeStateTo(RUNNING).has_value()));

    std::vector<gr::property_map> reports;
    auto                          messages = fromScheduler.streamReader().get();
    for (const gr::Message& message : messages) {
        if (message.endpoint == gr::scheduler::property::kInputWithoutEdge && message.data.has_value()) {
            reports.push_back(*message.data);
        }
    }
    std::ignore = messages.consume(messages.size());

    expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
    expect(awaitCondition([&scheduler] { return scheduler.state() == STOPPED; })) << "the scheduler did not stop";
    return reports;
}

[[nodiscard]] bool namesPort(const gr::property_map& report, std::string_view blockName, std::string_view portName) {
    const auto block = report.find(std::pmr::string("block"));
    const auto port  = report.find(std::pmr::string("port"));
    return block != report.end() && port != report.end() && block->second.value_or(std::string_view{}) == blockName && port->second.value_or(std::string_view{}) == portName;
}

} // namespace qa_start_stop

const boost::ut::suite<"inputs without an edge at start"> inputsWithoutEdgeTests = [] {
    using namespace boost::ut;

    "a mandatory input without an edge is named at start, and the run starts"_test = [] {
        gr::Graph flow;
        auto&     source   = flow.emplaceBlock<qa_start_stop::EventingSource>();
        auto&     sink     = flow.emplaceBlock<qa_start_stop::ReferencedSink>();
        auto&     pair     = flow.emplaceBlock<qa_start_stop::PairSink>();
        auto&     stranded = flow.emplaceBlock<qa_start_stop::ReferencedSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        expect(flow.connect(source, gr::PortDefinition{"out"}, pair, gr::PortDefinition{"in#0"}).has_value());
        const std::string strandedName(stranded.unique_name);
        const std::string pairName(pair.unique_name);

        qa_start_stop::TestScheduler scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        const std::vector<gr::property_map> reports = qa_start_stop::inputsWithoutEdgeAtStart(scheduler);

        expect(eq(reports.size(), 2UZ)) << "one report for each mandatory input without an edge";
        expect(std::ranges::any_of(reports, [&](const gr::property_map& report) { return qa_start_stop::namesPort(report, strandedName, "in"); })) << "the stranded block's input is not named";
        expect(std::ranges::any_of(reports, [&](const gr::property_map& report) { return qa_start_stop::namesPort(report, pairName, "in#1"); })) << "the open member of the collection is not named";
    };

    "a graph with open optional inputs, an open asynchronous input and open message ports names nothing at start"_test = [] {
        gr::Graph flow;
        auto&     source    = flow.emplaceBlock<qa_start_stop::EventingSource>();
        auto&     sink      = flow.emplaceBlock<qa_start_stop::ReferencedSink>();
        auto&     pair      = flow.emplaceBlock<qa_start_stop::PairSink>();
        auto&     auxiliary = flow.emplaceBlock<qa_start_stop::AuxiliarySink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        expect(flow.connect<"out", "data">(source, auxiliary).has_value());
        expect(flow.connect(source, gr::PortDefinition{"out"}, pair, gr::PortDefinition{"in#0"}).has_value());
        expect(flow.connect(source, gr::PortDefinition{"out"}, pair, gr::PortDefinition{"in#1"}).has_value());

        qa_start_stop::TestScheduler scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        expect(qa_start_stop::inputsWithoutEdgeAtStart(scheduler).empty()) << "an optional input, an asynchronous input or a message port was named";
    };
};

const boost::ut::suite<"stop requested during the start transient"> startStopRaceTests = [] {
    using namespace boost::ut;

    // the scheduler claims RUNNING before start() has moved a single child, so a caller that waits for
    // RUNNING and then stops is inside start()'s sweep by construction
    "a stop claimed inside start()'s child sweep starts every child or none"_test = [] {
        constexpr int nCycles = 64;

        std::size_t nCyclesPartlyStarted = 0UZ;
        std::size_t nCyclesLeftActive    = 0UZ;
        std::size_t nCyclesUnclaimed     = 0UZ;

        for (int cycle = 0; cycle < nCycles; ++cycle) {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_start_stop::ParkedStartSource>();
            auto&     sink   = flow.emplaceBlock<qa_start_stop::CountingSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());

            qa_start_stop::gStartHooks.store(0, std::memory_order_release);
            qa_start_stop::gStopHooks.store(0, std::memory_order_release);
            qa_start_stop::gSweepEntered.store(false, std::memory_order_release);
            qa_start_stop::gSweepRelease.store(false, std::memory_order_release);

            qa_start_stop::TestScheduler scheduler({{"timeout_ms", gr::Size_t(5)}});
            expect(scheduler.exchange(std::move(flow)).has_value());

            std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
            qa_start_stop::gSweepEntered.wait(false, std::memory_order_acquire);

            std::thread stopper([&scheduler] { scheduler.requestStop(); });
            if (!qa_start_stop::awaitShutdownClaim(scheduler)) {
                nCyclesUnclaimed++;
            }

            qa_start_stop::gSweepRelease.store(true, std::memory_order_release);
            qa_start_stop::gSweepRelease.notify_all();

            stopper.join();
            runner.join();

            if (qa_start_stop::gStartHooks.load(std::memory_order_acquire) != 2) {
                nCyclesPartlyStarted++;
            }
            if (gr::lifecycle::isActive(scheduler.state())) {
                nCyclesLeftActive++;
            }
        }

        expect(eq(nCyclesUnclaimed, 0UZ)) << "cycles in which the stop never claimed the scheduler's transition";
        expect(eq(nCyclesPartlyStarted, 0UZ)) << "cycles in which the stop left a child that start() could then not start";
        expect(eq(nCyclesLeftActive, 0UZ)) << "cycles that left the scheduler in an active state";
    };
};

const boost::ut::suite<"the scheduler's messages to its children"> childMessageTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // a burst larger than the free room in the ring reaches every child once the slow block reads its messages
    "a child slow in work() costs no child its messages"_test = [] {
        constexpr std::string_view   kPoolName = "qa_start_stop_two_cpu";
        static constexpr std::size_t nMessages = 5000UZ;
        qa_start_stop::ScopedPool    pool(kPoolName, std::make_shared<gr::thread_pool::ThreadPoolWrapper>(std::make_unique<gr::thread_pool::BasicThreadPool>(kPoolName, gr::thread_pool::TaskType::CPU_BOUND, 2U, 2U), "CPU"));

        gr::Graph flow;
        auto&     slow = flow.emplaceBlock<qa_start_stop::SlowSource>();
        auto&     sink = flow.emplaceBlock<qa_start_stop::MessageCountingSink>();
        expect(flow.connect<"out", "in">(slow, sink).has_value());

        qa_start_stop::TestScheduler scheduler({{"poolName", std::string(kPoolName)}});
        expect(scheduler.exchange(std::move(flow)).has_value());
        gr::MsgPortOut toScheduler;
        expect(fatal(toScheduler.connect(scheduler.msgIn).has_value()));
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());

        const std::size_t droppedBefore = gr::message::droppedMessageCount().load();
        std::size_t       nSent         = 0UZ;
        const bool        allQueued     = qa_start_stop::awaitCondition([&] {
            const std::size_t nBatch = std::min(nMessages - nSent, toScheduler.streamWriter().available());
            for (std::size_t i = 0UZ; i < nBatch; ++i) {
                gr::sendMessage<gr::message::Command::Set>(toScheduler, "qa_no_such_block", qa_start_stop::kCountedEndpoint, gr::property_map{});
            }
            nSent += nBatch;
            return nSent == nMessages;
        });
        expect(allQueued) << "the scheduler stopped taking messages";
        expect(qa_start_stop::awaitCondition([&] { return slow._nCounted.load() == nSent && sink._nCounted.load() == nSent; })) << "a child missed messages";
        expect(eq(slow._nCounted.load(), nSent)) << "the slow block's deliveries";
        expect(eq(sink._nCounted.load(), nSent)) << "the other block's deliveries";
        expect(eq(gr::message::droppedMessageCount().load() - droppedBefore, 0UZ)) << "no message may be dropped";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_start_stop::awaitCondition([&scheduler] { return scheduler.state() == STOPPED; })) << "the scheduler did not stop";
    };

    "a graph swap drops the kept messages, and none reaches a block of the new graph"_test = [] {
        constexpr std::string_view kBlockName = "qa_named";
        gr::Graph                  oldFlow;
        auto&                      oldSource = oldFlow.emplaceBlock<qa_start_stop::DoneSource>();
        auto&                      oldSink   = oldFlow.emplaceBlock<qa_start_stop::MessageRecordingSink>({{"name", std::string(kBlockName)}});
        expect(oldFlow.connect<"out", "in">(oldSource, oldSink).has_value());

        qa_start_stop::SerialScheduler scheduler;
        expect(scheduler.exchange(std::move(oldFlow)).has_value());
        expect(fatal(scheduler.changeStateTo(INITIALISED).has_value()));
        expect(fatal(eq(oldSink.msgIn.streamReader().available(), 0UZ)));

        const std::size_t              ringSize      = oldSink.msgIn.buffer().streamBuffer.size();
        const std::vector<gr::Message> messages      = qa_start_stop::countedMessages(kBlockName, ringSize + 3UZ);
        const std::size_t              droppedBefore = gr::message::droppedMessageCount().load();
        scheduler.processMessages(scheduler.msgIn, messages);
        expect(fatal(eq(gr::message::droppedMessageCount().load() - droppedBefore, 0UZ)));

        gr::Graph newFlow;
        auto&     newSource = newFlow.emplaceBlock<qa_start_stop::DoneSource>();
        auto&     newSink   = newFlow.emplaceBlock<qa_start_stop::MessageRecordingSink>({{"name", std::string(kBlockName)}});
        expect(newFlow.connect<"out", "in">(newSource, newSink).has_value());
        expect(scheduler.exchange(std::move(newFlow)).has_value()); // the old graph is released with the returned value

        scheduler.processScheduledMessages();
        scheduler.processScheduledMessages();
        expect(newSink.recorded().empty()) << "a message kept for the old graph reached the new graph's block of the same name";
        expect(eq(gr::message::droppedMessageCount().load() - droppedBefore, messages.size() - ringSize)) << "the swap counts each kept message as dropped";
    };

};

const boost::ut::suite<"the stream-to-message ratio"> messageRatioTests = [] {
    using namespace boost::ut;

    "a stream-to-message ratio of zero is refused at the call"_test = [] {
        qa_start_stop::TestScheduler scheduler;
        const gr::Size_t             ratioBefore = scheduler.settings.process_stream_to_message_ratio.value;
        const auto                   result      = scheduler.set({{"process_stream_to_message_ratio", 0U}}, gr::settings::noWait);
        expect(!result.has_value() && result.error().front().key == "process_stream_to_message_ratio") << "a ratio of zero must be refused";
        expect(eq(scheduler.settings.process_stream_to_message_ratio.value, ratioBefore)) << "a refused ratio must leave the setting alone";
    };
};

const boost::ut::suite<"the subscribers of the scheduler's lifecycle"> lifecycleSubscriberTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // the worker's message pass adds and removes subscribers while this thread pauses and resumes the run, and each
    // change of the state notifies the subscribers on this thread
    "a subscriber added during state changes on another thread leaves the kept subscriber its notifications"_test = [] {
        constexpr std::size_t        nCycles = 50UZ;
        qa_start_stop::TestScheduler scheduler;
        gr::MsgPortOut               toScheduler;
        gr::MsgPortIn                fromScheduler;
        expect(fatal(toScheduler.connect(scheduler.msgIn).has_value()));
        expect(fatal(scheduler.msgOut.connect(fromScheduler).has_value()));
        {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_start_stop::OnesSource>();
            auto&     sink   = flow.emplaceBlock<qa_start_stop::CountingSink>();
            expect(fatal(flow.connect<"out", "in">(source, sink).has_value()));
            expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        }
        gr::sendMessage<gr::message::Command::Subscribe>(toScheduler, scheduler.unique_name, gr::block::property::kLifeCycleState, gr::property_map{}, "kept");

        std::size_t nPausesSeen    = 0UZ;
        const auto  isPauseForKept = [](const gr::Message& message) -> bool {
            if (message.endpoint != gr::block::property::kLifeCycleState || message.clientRequestID != "kept" || !message.data.has_value()) {
                return false;
            }
            const auto state = message.data->find(std::pmr::string("state"));
            return state != message.data->end() && state->second.value_or(std::string_view{}) == "REQUESTED_PAUSE";
        };
        const auto takeNotifications = [&fromScheduler, &nPausesSeen, &isPauseForKept] {
            auto messages = fromScheduler.streamReader().get();
            nPausesSeen += static_cast<std::size_t>(std::ranges::count_if(messages, isPauseForKept));
            std::ignore = messages.consume(messages.size());
        };

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(fatal(qa_start_stop::awaitCondition([&scheduler] { return scheduler.state() == RUNNING; }))) << "the scheduler did not start";
        for (std::size_t cycle = 0UZ; cycle < nCycles; ++cycle) {
            const std::string client = std::format("passing-{}", cycle);
            gr::sendMessage<gr::message::Command::Subscribe>(toScheduler, scheduler.unique_name, gr::block::property::kLifeCycleState, gr::property_map{}, client);
            expect(scheduler.changeStateTo(REQUESTED_PAUSE).has_value());
            gr::sendMessage<gr::message::Command::Unsubscribe>(toScheduler, scheduler.unique_name, gr::block::property::kLifeCycleState, gr::property_map{}, client);
            expect(fatal(qa_start_stop::awaitCondition([&scheduler] { return scheduler.state() == PAUSED; }))) << "the scheduler did not pause in cycle " << cycle;
            expect(scheduler.changeStateTo(RUNNING).has_value());
            takeNotifications();
        }
        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        runner.join();
        takeNotifications();
        expect(eq(nPausesSeen, nCycles)) << "the kept subscriber missed a pause";
    };
};
