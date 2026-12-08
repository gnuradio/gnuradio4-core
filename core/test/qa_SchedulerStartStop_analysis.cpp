#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <memory_resource>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/LifeCycle.hpp>
#include <gnuradio-4.0/Message.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

namespace qa_start_stop {

// the start() hooks the scheduler's child sweep ran, counted per cycle
inline std::atomic<int> gStartHooks{0};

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

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct CountingSink : gr::Block<CountingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    void start() { gStartHooks.fetch_add(1, std::memory_order_relaxed); }

    void processOne(float) {}
};

struct OnesSource : gr::Block<OnesSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OnesSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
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

} // namespace qa_start_stop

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
