#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Message.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

namespace qa_exchange {

std::atomic<std::size_t> gFirstGraphSamples{0UZ};
std::atomic<std::size_t> gSecondGraphSamples{0UZ};

// reacts to a message on its own msgIn, i.e. on the scheduler worker that also runs
// processScheduledMessages(): exchange() must not self-deadlock when called from that thread
struct SwapRequester : gr::Block<SwapRequester> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(SwapRequester, out);

    std::function<void()> _onSwapRequest;
    std::function<void()> _onReset;
    std::atomic<bool>*    _swapReturned = nullptr;

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }

    void reset() {
        if (_onReset) {
            _onReset();
        }
    }

    void processMessages(const gr::MsgPortInBuiltin&, std::span<const gr::Message> messages) {
        for (const gr::Message& message : messages) {
            if (message.endpoint != "swapGraph" || !_onSwapRequest) {
                continue;
            }
            _onSwapRequest();
            if (_swapReturned != nullptr) {
                _swapReturned->store(true);
                _swapReturned->notify_all();
            }
        }
    }
};

constexpr std::size_t kFiniteSamples = 4096UZ;

// publishes kFiniteSamples samples and then ends its stream
struct FiniteSource : gr::Block<FiniteSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(FiniteSource, out);

    std::size_t _nRemaining = kFiniteSamples;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t nPublish = std::min(outSpan.size(), _nRemaining);
        for (std::size_t i = 0UZ; i < nPublish; ++i) {
            outSpan[i] = 1.0f;
        }
        outSpan.publish(nPublish);
        _nRemaining -= nPublish;
        return _nRemaining == 0UZ ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

template<std::atomic<std::size_t>* counter>
struct CountingSink : gr::Block<CountingSink<counter>> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    void processOne(float) { counter->fetch_add(1UZ, std::memory_order_relaxed); }
};

using FirstSink         = CountingSink<&gFirstGraphSamples>;
using SecondSink        = CountingSink<&gSecondGraphSamples>;
using TestScheduler     = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>;
using SerialScheduler   = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded>;
using BlockingScheduler = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded_blocking>;

// exposes the handler of a graph replacement by message, to call it from a thread of the test's choosing
struct GrcProbe : SerialScheduler {
    using SerialScheduler::propertyCallbackGraphGRC;
    using SerialScheduler::SerialScheduler;
};

template<typename TSink>
[[nodiscard]] gr::Graph makeFiniteGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<FiniteSource>();
    auto&     sink   = flow.emplaceBlock<TSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

[[nodiscard]] gr::Message makeGraphReplacement(std::string yaml) {
    gr::Message request;
    request.cmd      = gr::message::Command::Set;
    request.endpoint = gr::scheduler::property::kGraphGRC;
    request.data     = gr::property_map{{"value", std::move(yaml)}};
    return request;
}

// counts the samples of a graph that a replacement by message loads
struct ReplacementSink : gr::Block<ReplacementSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(ReplacementSink, in);

    void processOne(float) { gSecondGraphSamples.fetch_add(1UZ, std::memory_order_relaxed); }
};

// the graph that a replacement by message loads: an endless source and a sink that counts into gSecondGraphSamples
[[nodiscard]] std::string replacementGraphYaml() {
    using namespace boost::ut;
    static const bool registered = [] {
        std::ignore = gr::globalBlockRegistry().insert<SwapRequester>();
        std::ignore = gr::globalBlockRegistry().insert<ReplacementSink>();
        return true;
    }();
    std::ignore = registered;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<SwapRequester>();
    auto&     sink   = flow.emplaceBlock<ReplacementSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return gr::saveGrc(gr::globalPluginLoader(), flow);
}

// a lifecycle command that sets the scheduler's state
[[nodiscard]] gr::Message makeStateChange(std::string_view schedulerName, gr::lifecycle::State state) {
    gr::Message message;
    message.cmd         = gr::message::Command::Set;
    message.serviceName = schedulerName;
    message.endpoint    = gr::block::property::kLifeCycleState;
    message.data        = gr::property_map{{"state", std::string(gr::meta::enumName(state).value_or(""))}};
    return message;
}

// sends a graph replacement, a reset and a start in one span to the scheduler's message port. One worker handles all
// three
void sendReplacementAndStart(gr::MsgPortOut& toScheduler, std::string_view schedulerName, std::string yaml) {
    using enum gr::lifecycle::State;
    auto span           = toScheduler.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(3UZ);
    span[0]             = makeGraphReplacement(std::move(yaml));
    span[0].serviceName = schedulerName;
    span[1]             = makeStateChange(schedulerName, INITIALISED);
    span[2]             = makeStateChange(schedulerName, RUNNING);
    span.publish(3UZ);
}

[[nodiscard]] gr::Graph makeFirstGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<SwapRequester>();
    auto&     sink   = flow.emplaceBlock<FirstSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

[[nodiscard]] gr::Graph makeSecondGraph() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<SwapRequester>();
    auto&     sink   = flow.emplaceBlock<SecondSink>();
    expect(flow.connect<"out", "in">(source, sink).has_value());
    return flow;
}

[[nodiscard]] bool awaitFlag(const std::atomic<bool>& flag) {
    for (std::size_t i = 0UZ; i < 3000UZ && !flag.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return flag.load();
}

template<typename TScheduler>
[[nodiscard]] bool awaitState(const TScheduler& scheduler, gr::lifecycle::State expected) {
    for (std::size_t i = 0UZ; i < 3000UZ && scheduler.state() != expected; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return scheduler.state() == expected;
}

[[nodiscard]] bool awaitCount(const std::atomic<std::size_t>& counter, std::size_t atLeast) {
    for (std::size_t i = 0UZ; i < 3000UZ && counter.load(std::memory_order_relaxed) < atLeast; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return counter.load(std::memory_order_relaxed) >= atLeast;
}

void requestSwap(SwapRequester& block) {
    gr::Message request;
    request.cmd      = gr::message::Command::Set;
    request.endpoint = "swapGraph";
    request.data     = gr::property_map{};

    auto writer = block.msgIn.buffer().streamBuffer.new_writer();
    auto span   = writer.tryReserve<gr::SpanReleasePolicy::ProcessAll>(1UZ);
    boost::ut::expect(!span.empty()) << "could not queue the swap request";
    span[0] = std::move(request);
    span.publish(1UZ);
}

// consumes every message waiting on the port and returns the lifecycle states among them, in order
[[nodiscard]] std::vector<std::string> takeStates(gr::MsgPortIn& port) {
    std::vector<std::string> states;
    auto                     messages = port.streamReader().get();
    for (const gr::Message& message : messages) {
        if (message.endpoint != gr::block::property::kLifeCycleState || !message.data.has_value()) {
            continue;
        }
        for (const auto& [key, value] : *message.data) {
            if (key == "state") {
                states.push_back(value.value_or(std::string()));
            }
        }
    }
    std::ignore = messages.consume(messages.size());
    return states;
}

std::atomic<std::size_t> gStagePassed{0UZ};
std::atomic<std::size_t> gFanOutSamples{0UZ};
std::atomic<std::size_t> gOtherSinkSamples{0UZ};

// publishes samples of value 1 for as long as it runs
struct OnesSource : gr::Block<OnesSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OnesSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

// passes kPassed samples, counted in gStagePassed, and then requests its own stop
struct EndingStage : gr::Block<EndingStage> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndingStage, in, out);

    static constexpr std::size_t kPassed = 64UZ;

    [[nodiscard]] float processOne(float value) {
        if (gStagePassed.fetch_add(1UZ) + 1UZ >= kPassed) {
            this->requestStop();
        }
        return value;
    }
};

using FanOutSink = CountingSink<&gFanOutSamples>;
using OtherSink  = CountingSink<&gOtherSinkSamples>;

template<typename TPredicate>
[[nodiscard]] bool awaitCondition(TPredicate satisfied) {
    for (std::size_t i = 0UZ; i < 3000UZ; ++i) {
        if (satisfied()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return satisfied();
}

// the reply that carries the clientRequestID, if one arrives. Consumes every message it reads
[[nodiscard]] std::optional<gr::Message> takeReplyTo(gr::MsgPortIn& port, std::string_view clientRequestID) {
    for (std::size_t i = 0UZ; i < 3000UZ; ++i) {
        auto                       messages = port.streamReader().get();
        std::optional<gr::Message> reply;
        if (const auto it = std::ranges::find_if(messages, [clientRequestID](const gr::Message& message) { return message.clientRequestID == clientRequestID; }); it != messages.end()) {
            reply = *it;
        }
        std::ignore = messages.consume(messages.size());
        if (reply.has_value()) {
            return reply;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

// the data of a RemoveEdge request for the edge from the source's "out" to the destination's "in"
[[nodiscard]] gr::property_map removeEdgeRequest(std::string_view sourceBlock, std::string_view destinationBlock) {
    using namespace gr::serialization_fields;
    return {{std::pmr::string(EDGE_SOURCE_BLOCK), std::string(sourceBlock)}, {std::pmr::string(EDGE_SOURCE_PORT), std::string("out")}, //
        {std::pmr::string(EDGE_DESTINATION_BLOCK), std::string(destinationBlock)}, {std::pmr::string(EDGE_DESTINATION_PORT), std::string("in")}};
}

} // namespace qa_exchange

const boost::ut::suite<"scheduler graph exchange"> schedulerExchangeTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a graph swap requested from a scheduler worker completes"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        std::atomic<bool>           swapReturned{false};
        qa_exchange::TestScheduler  scheduler;
        qa_exchange::SwapRequester* requester = nullptr;

        {
            gr::Graph flow;
            auto&     source = flow.emplaceBlock<qa_exchange::SwapRequester>();
            auto&     sink   = flow.emplaceBlock<qa_exchange::FirstSink>();
            expect(flow.connect<"out", "in">(source, sink).has_value());

            source._swapReturned  = &swapReturned;
            source._onSwapRequest = [&scheduler] { std::ignore = scheduler.exchange(qa_exchange::makeSecondGraph()); };
            requester             = &source; // the wrapper holding it lives on the heap, so this survives the move

            expect(scheduler.exchange(std::move(flow)).has_value());
        }

        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, 1UZ)) << "first graph never ran";

        qa_exchange::requestSwap(*requester);

        expect(qa_exchange::awaitFlag(swapReturned)) << "exchange() never returned from the worker thread";
        expect(qa_exchange::awaitState(scheduler, RUNNING)) << "the deferred swap never restarted the scheduler";
        expect(qa_exchange::awaitCount(qa_exchange::gSecondGraphSamples, 1UZ)) << "the exchanged-in graph never processed samples";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "scheduler did not settle after the swap";
    };

    "a restarted scheduler runs the graph it was given last"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        qa_exchange::TestScheduler scheduler;

        gr::Graph first;
        auto&     firstSource = first.emplaceBlock<qa_exchange::SwapRequester>();
        auto&     firstSink   = first.emplaceBlock<qa_exchange::FirstSink>();
        expect(first.connect<"out", "in">(firstSource, firstSink).has_value());

        expect(scheduler.exchange(std::move(first)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, 1UZ)) << "first graph never ran";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "first graph did not stop";

        expect(scheduler.exchange(qa_exchange::makeSecondGraph()).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_exchange::awaitCount(qa_exchange::gSecondGraphSamples, 1UZ)) << "the second graph's blocks never ran";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "second graph did not stop";
    };

    "an initialized scheduler given a new graph starts that graph"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        qa_exchange::TestScheduler scheduler;

        gr::Graph first;
        auto&     firstSource = first.emplaceBlock<qa_exchange::SwapRequester>();
        auto&     firstSink   = first.emplaceBlock<qa_exchange::FirstSink>();
        expect(first.connect<"out", "in">(firstSource, firstSink).has_value());

        expect(scheduler.exchange(std::move(first)).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.exchange(qa_exchange::makeSecondGraph()).has_value());
        expect(scheduler.state() == INITIALISED) << "the swap left the initialized state";

        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_exchange::awaitCount(qa_exchange::gSecondGraphSamples, 1UZ)) << "the start ran the job lists of the replaced graph";
        expect(eq(qa_exchange::gFirstGraphSamples.load(), 0UZ)) << "the replaced graph's blocks ran";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the new graph did not stop";
    };

    "a running single-threaded scheduler refuses a graph swap from another thread"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        qa_exchange::SerialScheduler scheduler;
        expect(scheduler.exchange(qa_exchange::makeFirstGraph()).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());

        // a single-threaded run executes on the thread that requests RUNNING and returns when the run ends
        std::thread runner([&scheduler] { std::ignore = scheduler.changeStateTo(RUNNING); });
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, 1UZ)) << "first graph never ran";

        std::atomic<bool> swapReturned{false};
        std::atomic<bool> swapRefused{false};
        std::thread       swapper([&scheduler, &swapReturned, &swapRefused] {
            swapRefused.store(!scheduler.exchange(qa_exchange::makeSecondGraph()).has_value());
            swapReturned.store(true);
        });

        expect(qa_exchange::awaitFlag(swapReturned)) << "exchange() blocked its caller";
        expect(swapRefused.load()) << "exchange() did not return an error";
        expect(scheduler.state() == RUNNING) << "the refused swap changed the scheduler's state";
        const std::size_t nFirstBefore = qa_exchange::gFirstGraphSamples.load(std::memory_order_relaxed);
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, nFirstBefore + 1UZ)) << "the running graph stopped";
        expect(eq(qa_exchange::gSecondGraphSamples.load(std::memory_order_relaxed), 0UZ)) << "the refused graph ran";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        swapper.join();
        runner.join();
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the scheduler did not stop";
    };

    "the thread that ran a finished single-threaded run swaps in and runs the next graph"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        qa_exchange::SerialScheduler scheduler;
        expect(scheduler.exchange(qa_exchange::makeFiniteGraph<qa_exchange::FirstSink>()).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value()); // runs the finite graph on this thread and returns when it ends
        expect(eq(qa_exchange::gFirstGraphSamples.load(std::memory_order_relaxed), qa_exchange::kFiniteSamples)) << "the first graph did not run to its end";

        expect(scheduler.exchange(qa_exchange::makeFiniteGraph<qa_exchange::SecondSink>()).has_value()) << "the thread that ran the finished graph was refused";
        expect(eq(qa_exchange::gSecondGraphSamples.load(std::memory_order_relaxed), qa_exchange::kFiniteSamples)) << "the swapped-in graph did not run on this thread";

        if (scheduler.state() == RUNNING) {
            expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        }
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the scheduler did not stop";
    };

    "a refused graph replacement by message keeps the running graph"_test = [] {
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;

        qa_exchange::GrcProbe scheduler;
        expect(scheduler.exchange(qa_exchange::makeFirstGraph()).has_value());
        expect(scheduler.changeStateTo(INITIALISED).has_value());

        std::thread runner([&scheduler] { std::ignore = scheduler.changeStateTo(RUNNING); });
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, 1UZ)) << "first graph never ran";

        const std::size_t          nBlocks = scheduler.graph().blocks().size();
        const gr::Message          request = qa_exchange::makeGraphReplacement(gr::saveGrc(gr::globalPluginLoader(), gr::Graph{}));
        std::optional<gr::Message> refused = scheduler.propertyCallbackGraphGRC(gr::scheduler::property::kGraphGRC, request);
        expect(refused.has_value() && !refused->data.has_value()) << "the refused replacement sent no error reply";
        expect(eq(scheduler.graph().blocks().size(), nBlocks)) << "the refused replacement retired the running graph's blocks";
        const std::size_t nFirstBefore = qa_exchange::gFirstGraphSamples.load(std::memory_order_relaxed);
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, nFirstBefore + 1UZ)) << "the running graph stopped";

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        runner.join();
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the scheduler did not stop";

        // the same request succeeds once the run has stopped: the refusal above came from the running worker alone
        std::optional<gr::Message> accepted = scheduler.propertyCallbackGraphGRC(gr::scheduler::property::kGraphGRC, request);
        expect(accepted.has_value() && accepted->data.has_value()) << "the stopped scheduler refused the replacement";
    };

    // The worker handles the replacement, which stops the run and keeps the new graph. The worker that handled the batch
    // claims it when it releases its count. The reset and the start follow in the same batch, and the start arrives while the swap is
    // pending. runAndWait() returns once the swap is applied, and every state the scheduler published is on the port
    "a graph replacement followed by a start in one message batch runs the new graph"_test = []<typename TPolicy>() {
        using TScheduler                 = typename TPolicy::type;
        qa_exchange::gFirstGraphSamples  = 0UZ;
        qa_exchange::gSecondGraphSamples = 0UZ;
        std::string yaml                 = qa_exchange::replacementGraphYaml();

        TScheduler     scheduler;
        gr::MsgPortOut toScheduler;
        gr::MsgPortIn  fromScheduler;
        expect(toScheduler.connect(scheduler.msgIn).has_value());
        expect(scheduler.msgOut.connect(fromScheduler).has_value());
        expect(scheduler.exchange(qa_exchange::makeFirstGraph()).has_value());
        gr::sendMessage<gr::message::Command::Subscribe>(toScheduler, scheduler.unique_name, gr::block::property::kLifeCycleState, gr::property_map{}, "states");

        std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
        expect(qa_exchange::awaitCount(qa_exchange::gFirstGraphSamples, 1UZ)) << "first graph never ran";

        qa_exchange::sendReplacementAndStart(toScheduler, scheduler.unique_name, std::move(yaml));
        expect(qa_exchange::awaitCount(qa_exchange::gSecondGraphSamples, 1UZ)) << "the start after the replacement never ran the new graph";
        expect(scheduler.state() == RUNNING) << "the scheduler left RUNNING";
        std::ignore = qa_exchange::takeStates(fromScheduler);

        std::ignore = scheduler.changeStateTo(REQUESTED_STOP);
        runner.join();
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the scheduler did not stop";
        const std::vector<std::string> statesAfterStop = qa_exchange::takeStates(fromScheduler);
        const std::string              resetState(gr::meta::enumName(INITIALISED).value_or(""));
        expect(std::ranges::find(statesAfterStop, resetState) == statesAfterStop.end()) << std::format("the scheduler was reset after the stop: {}", statesAfterStop);
    } | std::tuple<std::type_identity<qa_exchange::SerialScheduler>, std::type_identity<qa_exchange::BlockingScheduler>, std::type_identity<qa_exchange::TestScheduler>>{};

    // A source feeds a stage that ends, a counting sink and a sink. The stage releases its input when it stops. If the
    // removal of the sink's edge connected the stage's input again, the stage would never read the source's ring, the
    // source would stop after one ring, and the counting sink would take at most one ring after the reply. The case asks
    // for more than two rings.
    "a RemoveEdge of one fan-out edge leaves the input of a stopped sibling released, and the running sibling receives"_test = [] {
        qa_exchange::gStagePassed   = 0UZ;
        qa_exchange::gFanOutSamples = 0UZ;
        gr::Graph flow;
        auto&     source    = flow.emplaceBlock<qa_exchange::OnesSource>();
        auto&     stage     = flow.emplaceBlock<qa_exchange::EndingStage>();
        auto&     stageSink = flow.emplaceBlock<qa_exchange::OtherSink>();
        auto&     counting  = flow.emplaceBlock<qa_exchange::FanOutSink>();
        auto&     removed   = flow.emplaceBlock<qa_exchange::OtherSink>();
        expect(flow.connect<"out", "in">(source, stage).has_value());
        expect(flow.connect<"out", "in">(stage, stageSink).has_value());
        expect(flow.connect<"out", "in">(source, counting).has_value());
        expect(flow.connect<"out", "in">(source, removed).has_value());
        const std::string sourceName{source.unique_name};
        const std::string removedName{removed.unique_name};
        const auto*       stageBlock = &stage;

        qa_exchange::TestScheduler scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        gr::MsgPortOut toScheduler;
        gr::MsgPortIn  fromScheduler;
        expect(fatal(toScheduler.connect(scheduler.msgIn).has_value()));
        expect(fatal(scheduler.msgOut.connect(fromScheduler).has_value()));
        expect(scheduler.changeStateTo(INITIALISED).has_value());
        expect(scheduler.changeStateTo(RUNNING).has_value());
        expect(fatal(qa_exchange::awaitCondition([stageBlock] { return stageBlock->state() == STOPPED && !stageBlock->in.isConnected(); }))) << "the stage did not end, or kept its input";

        gr::sendMessage<gr::message::Command::Set>(toScheduler, "", gr::scheduler::property::kRemoveEdge, qa_exchange::removeEdgeRequest(sourceName, removedName), "fan-out");
        const std::optional<gr::Message> reply = qa_exchange::takeReplyTo(fromScheduler, "fan-out");
        expect(fatal(reply.has_value() && reply->data.has_value())) << "the removal of one edge of the fan-out was refused";
        expect(!stage.in.isConnected()) << "the removal connected the input of the stopped stage again";
        const std::size_t ringSize = source.out.bufferSize();
        const std::size_t nAtReply = qa_exchange::gFanOutSamples.load();
        expect(qa_exchange::awaitCondition([ringSize, nAtReply] { return qa_exchange::gFanOutSamples.load() - nAtReply > 2UZ * ringSize; })) << std::format("the counting sink took {} samples after the reply, the ring holds {}", qa_exchange::gFanOutSamples.load() - nAtReply, ringSize);

        expect(scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_exchange::awaitState(scheduler, STOPPED)) << "the scheduler did not stop";
    };
};
