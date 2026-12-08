#include <atomic>
#include <boost/ut.hpp>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <limits>
#include <thread>
#include <type_traits>
namespace finite_scheduler_completion {
struct Source : gr::Block<Source> {
    gr::PortIn<int, gr::Optional> clock;
    gr::PortOut<int>              out, second;
    GR_MAKE_REFLECTABLE(Source, clock, out, second);
    std::size_t              limit = 20, produced = 0;
    std::atomic<bool>        entered     = false;
    std::atomic<std::size_t> starts      = 0;
    bool                     failOnStart = false;
    bool                     waitForStop = false;
    std::atomic<bool>        stopped     = false;
    [[nodiscard]] bool       isBlocking() const noexcept { return waitForStop; }
    std::function<void()>    onStop;
    std::thread::id          workThread, stopThread;
    std::atomic<std::size_t> finishRequests{0};
    void                     requestFinish() {
        ++finishRequests;
        gr::Block<Source>::requestFinish();
    }
    void stop() {
        stopThread = std::this_thread::get_id();
        stopped    = true;
        if (onStop) {
            onStop();
        }
    }
    void start() {
        ++starts;
        if (failOnStart) {
            throw gr::exception("source refused to start");
        }
        produced = 0;
    }
    gr::work::Status processBulk(gr::InputSpanLike auto&, gr::OutputSpanLike auto& a, gr::OutputSpanLike auto& b) {
        workThread = std::this_thread::get_id();
        entered    = true;
        while (waitForStop && !stopped.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (produced == limit) {
            a.publish(0);
            b.publish(0);
            return gr::work::Status::DONE;
        }
        const auto n = std::min({a.size(), b.size(), limit - produced});
        for (std::size_t i = 0; i < n; ++i) {
            a[i] = b[i] = int(produced + i);
        }
        produced += n;
        a.publish(n);
        b.publish(n);
        return produced == limit ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};
struct Sink : gr::Block<Sink> {
    gr::PortIn<int> in;
    GR_MAKE_REFLECTABLE(Sink, in);
    std::size_t        consumed    = 0;
    bool               stall       = false;
    bool               failOnWork  = false;
    std::size_t        maxConsume  = std::numeric_limits<std::size_t>::max();
    std::atomic<bool>  entered     = false;
    bool               waitForStop = false;
    std::atomic<bool>  stopped     = false;
    [[nodiscard]] bool isBlocking() const noexcept { return waitForStop; }
    void               stop() { stopped = true; }
    gr::work::Status   processBulk(gr::InputSpanLike auto& input) {
        entered = true;
        while (waitForStop && !stopped.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (failOnWork) {
            return gr::work::Status::ERROR;
        }
        if (stall) {
            std::ignore = input.consume(0);
            return gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        const auto n = std::min(input.size(), maxConsume);
        consumed += n;
        std::ignore = input.consume(n);
        return gr::work::Status::OK;
    }
};
struct CustomWorkSource : gr::Block<CustomWorkSource> {
    gr::PortOut<int> out;
    GR_MAKE_REFLECTABLE(CustomWorkSource, out);
    std::atomic<bool> entered{false};
    gr::work::Status  processBulk(gr::OutputSpanLike auto& output) {
        output.publish(0);
        return gr::work::Status::OK;
    }
    void             stop() { publishEoS(); }
    gr::work::Result work(std::size_t requestedWork) {
        entered = true;
        if (this->state() == gr::lifecycle::State::REQUESTED_STOP) {
            std::ignore = this->changeStateTo(gr::lifecycle::State::STOPPED);
        }
        if (this->state() == gr::lifecycle::State::STOPPED) {
            return {requestedWork, 0UZ, gr::work::Status::DONE};
        }
        return {requestedWork, 0UZ, gr::work::Status::OK};
    }
};

struct ThrowingWorkSource : gr::Block<ThrowingWorkSource> {
    gr::PortOut<int> out;
    GR_MAKE_REFLECTABLE(ThrowingWorkSource, out);
    int              processOne() const { return 0; }
    gr::work::Result work(std::size_t) { throw gr::exception("mid-run exception"); }
};

struct OneSource : gr::Block<OneSource> {
    gr::PortOut<int> out;
    GR_MAKE_REFLECTABLE(OneSource, out);
    std::size_t       produced = 0;
    std::atomic<bool> entered{false};
    void              start() {
        produced = 0;
        entered  = false;
    }
    int processOne() {
        entered = true;
        return static_cast<int>(produced++);
    }
};

template<gr::scheduler::ExecutionPolicy Policy>
struct EntryGateScheduler : gr::scheduler::Simple<Policy> {
    using Base = gr::scheduler::Simple<Policy>;

    std::atomic<bool> entryHeld    = false;
    std::atomic<bool> releaseEntry = false;

    explicit EntryGateScheduler(const gr::property_map& settings = {}) : Base(settings) { this->propertyCallbacks["holdAsyncEntry"] = static_cast<gr::BlockBase::PropertyCallback>(&EntryGateScheduler::holdAsyncEntry); }

    std::optional<gr::Message> holdAsyncEntry(std::string_view, gr::Message) {
        entryHeld = true;
        releaseEntry.wait(false);
        return std::nullopt;
    }
};

bool wait(const auto& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}
} // namespace finite_scheduler_completion
template<gr::scheduler::ExecutionPolicy Policy>
void qualify() {
    using namespace boost::ut;
    using namespace finite_scheduler_completion;
    const auto policyTest = [](std::string_view name) {
        static std::deque<std::string> names;
        names.push_back(std::format("{} / {}", name, gr::meta::enumName(Policy).value_or("unknown")));
        return boost::ut::test(std::string_view{names.back()});
    };
    policyTest("silent blocking sources and consumers reach the drain deadline, including nested graphs") = [] {
        for (bool nested : {false, true}) {
            for (bool blockingSource : {false, true}) {
                gr::Graph flow;
                auto&     source   = flow.emplaceBlock<Source>();
                source.limit       = std::size_t(-1);
                source.waitForStop = blockingSource;
                auto& sink         = flow.emplaceBlock<Sink>();
                sink.waitForStop   = !blockingSource;
                expect(flow.connect<"out", "in">(source, sink).has_value());
                gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
                if (nested) {
                    auto inner = std::make_shared<gr::SchedulerWrapper<gr::scheduler::Simple<Policy>>>();
                    inner->setGraph(std::move(flow));
                    gr::Graph outer;
                    outer.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
                    scheduler.setGraph(std::move(outer));
                } else {
                    scheduler.setGraph(std::move(flow));
                }
                expect(scheduler.start().has_value());
                expect(wait([&] { return blockingSource ? source.entered.load() : sink.entered.load(); }));
                auto       drain     = std::async(std::launch::async, [&] { return scheduler.stopAfterDrain(std::chrono::milliseconds(50)); });
                const bool completed = drain.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
                expect(completed);
                if (!completed) {
                    source.stopped = true;
                    sink.stopped   = true;
                }
                expect(!drain.get());
                expect(source.stopped.load());
                expect(sink.stopped.load());
            }
        }
    };
    policyTest("a paused graph drains with an unlimited timeout") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<OneSource>();
        auto&     sink   = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, sink).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        expect(scheduler.start().has_value());
        expect(wait([&] { return source.entered.load(); }));
        expect(scheduler.blockRef().changeStateTo(gr::lifecycle::State::REQUESTED_PAUSE).has_value());
        expect(wait([&] { return scheduler.blockRef().state() == gr::lifecycle::State::PAUSED; }));
        expect(scheduler.stopAfterDrain(std::chrono::milliseconds::max()));
        expect(eq(source.produced, sink.consumed));
    };
    policyTest("drain rejects calls from workers and lifecycle hooks") = [] {
        for (bool drain : {false, true}) {
            gr::Graph graph;
            auto&     source = graph.emplaceBlock<Source>();
            source.limit     = std::size_t(-1);
            auto& sink       = graph.emplaceBlock<Sink>();
            expect(graph.connect<"out", "in">(source, sink).has_value());
            gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
            std::atomic<bool>                                   rejected = false;
            source.onStop                                                = [&] {
                try {
                    std::ignore = scheduler.stopAfterDrain(std::chrono::milliseconds(10));
                } catch (const gr::exception&) {
                    rejected = true;
                }
            };
            scheduler.setGraph(std::move(graph));
            expect(scheduler.start().has_value());
            expect(wait([&] { return source.entered.load(); }));
            if (drain) {
                expect(scheduler.stopAfterDrain(std::chrono::seconds(2)));
            } else {
                scheduler.stop();
            }
            expect(rejected.load());
        }
    };
    if constexpr (Policy == gr::scheduler::ExecutionPolicy::single_threaded || Policy == gr::scheduler::ExecutionPolicy::single_threaded_blocking) {
        policyTest("exceptions during synchronous work are run errors") = [] {
            gr::Graph graph;
            auto&     source = graph.emplaceBlock<ThrowingWorkSource>();
            auto&     sink   = graph.emplaceBlock<Sink>();
            expect(graph.connect<"out", "in">(source, sink).has_value());
            gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
            gr::MsgPortIn                                       reports;
            expect(scheduler.blockRef().msgOut.connect(reports).has_value());
            scheduler.setGraph(std::move(graph));
            expect(scheduler.start().has_value());
            expect(wait([&] { return scheduler.blockRef().state() == gr::lifecycle::State::ERROR; }));
            scheduler.stop();
            expect(!scheduler.startError().has_value());
            auto messages = reports.streamReader().get();
            expect(std::ranges::any_of(messages, [](const auto& message) { return message.endpoint == "error in the run"; }));
            expect(std::ranges::none_of(messages, [](const auto& message) { return message.endpoint == "start()"; }));
        };
    }
    policyTest("custom work sources fall back to their stop hook") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<CustomWorkSource>();
        auto&     sink   = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, sink).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        expect(scheduler.start().has_value());
        expect(wait([&] { return source.entered.load(); }));
        expect(scheduler.stopAfterDrain(std::chrono::seconds(2)));
    };
    policyTest("finish skips processOne and is cleared for the next run") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<OneSource>();
        auto&     sink   = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, sink).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        std::size_t previous = 0;
        for (int run = 0; run < 2; ++run) {
            source.entered = false; // fence this run, not the prior run's completed call
            expect(scheduler.start().has_value());
            expect(wait([&] { return source.entered.load(); }));
            expect(scheduler.stopAfterDrain(std::chrono::seconds(2)));
            expect(source.produced > 0UZ);
            expect(eq(sink.consumed - previous, source.produced)) << "run=" << run << " writer=" << source.out.streamWriter().position() << " reader=" << sink.in.streamReader().position();
            previous = sink.consumed;
        }
    };
    policyTest("an error during drain is not successful completion") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<Source>();
        source.limit     = std::size_t(-1);
        auto& sink       = graph.emplaceBlock<Sink>();
        sink.stall       = true;
        source.onStop    = [&] {
            sink.stall      = false;
            sink.failOnWork = true;
        };
        expect(graph.connect<"out", "in">(source, sink).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        gr::MsgPortIn messages;
        expect(scheduler.asBlockModel()->msgOut->connect(messages).has_value());
        expect(scheduler.start().has_value());
        expect(wait([&] { return sink.entered.load(); }));
        expect(!scheduler.stopAfterDrain(std::chrono::seconds(5)));
    };
    policyTest("async finite completion settles state and drains both output ports") = [] {
        // returns the size of the output ports' rings; the allocator may round the 4 samples asked for up to a page
        const auto finishTwice = [](std::size_t count) {
            gr::Graph graph;
            auto&     src = graph.emplaceBlock<Source>();
            src.limit     = count;
            auto& a       = graph.emplaceBlock<Sink>();
            auto& b       = graph.emplaceBlock<Sink>();
            expect(graph.connect<"out", "in">(src, a, gr::EdgeParameters{.minBufferSize = 4UZ}).has_value());
            expect(graph.connect<"second", "in">(src, b, gr::EdgeParameters{.minBufferSize = 4UZ}).has_value());
            gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
            scheduler.setGraph(std::move(graph));
            expect(scheduler.start().has_value());
            expect(wait([&] { return scheduler.state() == gr::lifecycle::State::STOPPED; }));
            const std::size_t ringSize = std::max(src.out.bufferSize(), src.second.bufferSize());
            scheduler.stop();
            expect(eq(a.consumed, std::size_t(count)));
            expect(eq(b.consumed, std::size_t(count)));
            expect(scheduler.start().has_value());
            expect(wait([&] { return scheduler.state() == gr::lifecycle::State::STOPPED; }));
            scheduler.stop();
            expect(eq(a.consumed, 2UZ * count));
            expect(eq(b.consumed, 2UZ * count));
            return ringSize;
        };
        const std::size_t ringSize = finishTwice(1UZ);
        std::ignore                = finishTwice(20UZ);
        // three rings and one sample: every ring wraps, and each run fills the rings a few times whatever size they got
        std::ignore = finishTwice(3UZ * ringSize + 1UZ);
    };
    policyTest("drain requests source-owned completion and consumes accepted data; stalled drain times out") = [] {
        for (const bool stall : {false, true}) {
            gr::Graph graph;
            auto&     src = graph.emplaceBlock<Source>();
            src.limit     = std::size_t(-1);
            auto& a       = graph.emplaceBlock<Sink>();
            auto& b       = graph.emplaceBlock<Sink>();
            a.stall       = stall;
            expect(graph.connect<"out", "in">(src, a, gr::EdgeParameters{.minBufferSize = 4UZ}).has_value());
            expect(graph.connect<"second", "in">(src, b, gr::EdgeParameters{.minBufferSize = 4UZ}).has_value());
            gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
            scheduler.setGraph(std::move(graph));
            expect(scheduler.start().has_value());
            expect(wait([&] { return a.entered.load(); }));
            expect(eq(scheduler.stopAfterDrain(stall ? std::chrono::milliseconds(50) : std::chrono::milliseconds(5000)), !stall));
            if (!stall) {
                expect(eq(src.produced, a.consumed));
                expect(eq(src.produced, b.consumed));
            }
            expect(scheduler.state() == gr::lifecycle::State::STOPPED);
        }
    };
    policyTest("drain forwards finish requests to nested source workers") = [] {
        gr::Graph innerGraph;
        auto&     source = innerGraph.emplaceBlock<Source>();
        source.limit     = std::size_t(-1);
        auto& first      = innerGraph.emplaceBlock<Sink>();
        auto& second     = innerGraph.emplaceBlock<Sink>();
        expect(innerGraph.connect<"out", "in">(source, first).has_value());
        expect(innerGraph.connect<"second", "in">(source, second).has_value());
        auto inner = std::make_shared<gr::SchedulerWrapper<gr::scheduler::Simple<Policy>>>();
        inner->setGraph(std::move(innerGraph));
        gr::Graph graph;
        graph.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        expect(scheduler.start().has_value());
        expect(wait([&] { return first.entered.load(); }));
        expect(scheduler.stopAfterDrain(std::chrono::seconds(2)));
        expect(eq(source.produced, first.consumed));
        expect(eq(source.produced, second.consumed));
        expect(scheduler.state() == gr::lifecycle::State::STOPPED);
    };
    policyTest("an asynchronous run error is not also a start failure") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<Source>();
        source.limit     = std::size_t(-1);
        auto& first      = graph.emplaceBlock<Sink>();
        first.failOnWork = true;
        auto& second     = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, first).has_value());
        expect(graph.connect<"second", "in">(source, second).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        gr::MsgPortIn messages;
        expect(scheduler.asBlockModel()->msgOut->connect(messages).has_value());
        expect(scheduler.start().has_value());
        expect(wait([&] { return scheduler.state() == gr::lifecycle::State::ERROR; }));
        scheduler.stop();
        expect(!scheduler.startError().has_value());
        auto replies = messages.streamReader().get(messages.streamReader().available());
        expect(eq(std::ranges::count_if(replies, [](const auto& m) { return m.endpoint == "error in the run"; }), std::ptrdiff_t{1}));
        expect(eq(std::ranges::count_if(replies, [](const auto& m) { return m.endpoint == "start()"; }), std::ptrdiff_t{0}));
    };
    policyTest("a refused asynchronous start keeps its startup error") = [] {
        gr::Graph graph;
        auto&     source   = graph.emplaceBlock<Source>();
        source.failOnStart = true;
        auto& first        = graph.emplaceBlock<Sink>();
        auto& second       = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, first).has_value());
        expect(graph.connect<"second", "in">(source, second).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        expect(scheduler.start().has_value());
        expect(wait([&] { return scheduler.state() == gr::lifecycle::State::ERROR; }));
        scheduler.stop();
        expect(scheduler.startError().has_value());
    };
    policyTest("drain waits for slow consumers on externally driven wrapped and bare runs") = [] {
        auto check = []<typename Scheduler>(Scheduler& scheduler) {
            gr::Graph graph;
            auto&     source  = graph.emplaceBlock<Source>();
            source.limit      = std::size_t(-1);
            auto& first       = graph.emplaceBlock<Sink>();
            first.maxConsume  = 1;
            auto& second      = graph.emplaceBlock<Sink>();
            second.maxConsume = 1;
            expect(graph.connect<"out", "in">(source, first, gr::EdgeParameters{.minBufferSize = 64UZ}).has_value());
            expect(graph.connect<"second", "in">(source, second, gr::EdgeParameters{.minBufferSize = 64UZ}).has_value());
            if constexpr (requires { scheduler.setGraph(std::move(graph)); }) {
                scheduler.setGraph(std::move(graph));
            } else {
                expect(scheduler.exchange(std::move(graph)).has_value());
            }
            std::expected<void, gr::Error> result;
            std::thread                    runner([&] { result = scheduler.runAndWait(); });
            expect(wait([&] { return first.entered.load(); }));
            expect(scheduler.stopAfterDrain(std::chrono::seconds(2)));
            runner.join();
            expect(result.has_value());
            expect(gt(source.produced, 1UZ));
            expect(eq(source.produced, first.consumed));
            expect(eq(source.produced, second.consumed));
        };
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> wrapped;
        check(wrapped);
        gr::scheduler::Simple<Policy> bare;
        check(bare);
        static_assert(!std::is_invocable_v<decltype(&gr::scheduler::Simple<Policy>::runAndWait), gr::scheduler::Simple<Policy>&, bool>);
    };
    policyTest("plain stop does not publish drain EOS and its graph restarts") = [] {
        gr::Graph graph;
        auto&     source = graph.emplaceBlock<Source>();
        source.limit     = std::size_t(-1);
        auto& first      = graph.emplaceBlock<Sink>();
        first.stall      = true;
        auto& second     = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, first).has_value());
        expect(graph.connect<"second", "in">(source, second).has_value());
        gr::SchedulerWrapper<gr::scheduler::Simple<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        for (int run = 0; run < 3; ++run) {
            first.entered = false;
            expect(scheduler.start().has_value());
            expect(wait([&] { return first.entered.load(); }));
            scheduler.stop();
            auto tags = first.in.tagReader().get(first.in.tagReader().available());
            expect(std::ranges::none_of(tags, [](const auto& streamTag) { return streamTag.map.contains(static_cast<std::pmr::string>(gr::tag::END_OF_STREAM)); }));
        }
    };
    policyTest("immediate stop cannot resurrect an async start") = [] {
        gr::MsgPortOut requests;
        gr::Graph      graph;
        auto&          source = graph.emplaceBlock<Source>();
        source.limit          = std::numeric_limits<std::size_t>::max();
        auto& first           = graph.emplaceBlock<Sink>();
        auto& second          = graph.emplaceBlock<Sink>();
        expect(graph.connect<"out", "in">(source, first).has_value());
        expect(graph.connect<"second", "in">(source, second).has_value());
        gr::SchedulerWrapper<EntryGateScheduler<Policy>> scheduler;
        scheduler.setGraph(std::move(graph));
        auto& implementation = scheduler.blockRef();
        expect(requests.connect(*scheduler.asBlockModel()->msgIn).has_value());
        expect(implementation.changeStateTo(gr::lifecycle::State::INITIALISED).has_value());
        // init() has already serviced its initial messages. The asynchronous
        // entry now takes this message before attempting its RUNNING transition.
        gr::sendMessage<gr::message::Command::Set>(requests, implementation.unique_name, "holdAsyncEntry", gr::property_map{});
        expect(scheduler.start().has_value());
        expect(wait([&] { return implementation.entryHeld.load(); }));
        auto stopped = std::async(std::launch::async, [&] { scheduler.stop(); });
        expect(wait([&] { return scheduler.state() == gr::lifecycle::State::STOPPED; }));
        implementation.releaseEntry = true;
        implementation.releaseEntry.notify_all();
        const bool joined = stopped.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        expect(joined) << "the accepted asynchronous start restarted after Stop";
        if (!joined) {
            // An unbounded resurrected run cannot complete on its own. Retire
            // it without competing with the controller's join of the thread.
            std::ignore = implementation.changeStateTo(gr::lifecycle::State::REQUESTED_STOP);
        }
        stopped.get();
        expect(scheduler.state() == gr::lifecycle::State::STOPPED);
        expect(eq(source.starts.load(), 0UZ));
        expect(!source.entered.load());
        expect(eq(source.produced, 0UZ));
        expect(eq(first.consumed, 0UZ));
        expect(eq(second.consumed, 0UZ));
    };
}
int main() {
    qualify<gr::scheduler::ExecutionPolicy::single_threaded>();
    qualify<gr::scheduler::ExecutionPolicy::multi_threaded>();
}
