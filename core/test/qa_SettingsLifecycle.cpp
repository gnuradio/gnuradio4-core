#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>
#include <gnuradio-4.0/Settings.hpp>

#include "settings_utils.hpp"

namespace qa_settings_lifecycle {

using namespace boost::ut;
using namespace std::chrono_literals;
using gr::property_map;
using gr::settings::Rejected;
using gr::settings::Rejection;
using gr::testing::CerrCapture;
using gr::testing::textOf;
using gr::testing::waitUntil;
using Entry = gr::settings::Value;

// a source that emits `n_samples` ones, or nothing at all until `finish` is set when `n_samples` is 0
struct Ones : gr::Block<Ones> {
    gr::PortOut<float> out;

    struct Settings {
        gr::Size_t n_samples = 64U;

        GR_MAKE_REFLECTABLE(Settings, n_samples);
    } settings;

    GR_MAKE_REFLECTABLE(Ones, out, settings);

    std::size_t              sent = 0UZ;
    std::atomic<bool>        finish{false};
    std::atomic<std::size_t> idleCalls{0UZ};

    void start() { sent = 0UZ; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (settings.n_samples == 0U) {
            ++idleCalls;
            outSpan.publish(0UZ);
            return finish.load() ? gr::work::Status::DONE : gr::work::Status::OK;
        }
        const std::size_t n = std::min(outSpan.size(), static_cast<std::size_t>(settings.n_samples) - sent);
        std::fill_n(outSpan.begin(), n, 1.f);
        outSpan.publish(n);
        sent += n;
        return sent >= settings.n_samples ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

struct Gain : gr::Block<Gain> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        float       gain = 1.f;
        std::string code{};

        GR_MAKE_REFLECTABLE(Settings, gain, code);
    } settings;

    GR_MAKE_REFLECTABLE(Gain, in, out, settings);

    std::atomic<int>      nStarts{0};
    std::atomic<int>      nStops{0};
    std::string           startThrow{};
    bool                  failCodeWithoutValue = false;
    float                 failAbove            = 1e9f;
    std::function<void()> inCheck{};

    std::optional<gr::Refused> checkSettings(const Settings&) const {
        if (inCheck) {
            inCheck();
        }
        return {};
    }

    void start() {
        ++nStarts;
        if (!startThrow.empty()) {
            throw std::runtime_error(startThrow);
        }
        if (failCodeWithoutValue) {
            this->fail("code", "the device has no code");
        }
    }

    void stop() { ++nStops; }

    // a gain the device refuses takes back its batch
    void applySettings(const Settings& s, const Settings& old) {
        if (s.gain != old.gain && s.gain > failAbove) {
            this->fail(s.gain, "the device refuses this gain");
        }
    }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.gain; }
};

struct Record : gr::Block<Record> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(Record, in);

    std::vector<float> samples;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        samples.insert(samples.end(), inSpan.begin(), inSpan.end());
        std::ignore = inSpan.consume(inSpan.size());
        return gr::work::Status::OK;
    }
};

// a block whose hook resizes its inputs from a setting that no PortCountFor names, the hazard core refuses at run time
struct UncountedSum : gr::Block<UncountedSum> {
    std::vector<gr::PortIn<float>> inputs{2UZ};
    gr::PortOut<float>             out;

    struct Settings {
        gr::Size_t n_inputs = 2U;

        GR_MAKE_REFLECTABLE(Settings, n_inputs);
    } settings;

    GR_MAKE_REFLECTABLE(UncountedSum, inputs, out, settings);

    void applySettings(const Settings& s) { inputs.resize(s.n_inputs); }

    template<gr::InputSpanLike TInSpan>
    gr::work::Status processBulk(const std::span<TInSpan>& inSpans, gr::OutputSpanLike auto& outSpan) const {
        std::ranges::copy(inSpans[0], outSpan.begin());
        return gr::work::Status::OK;
    }
};

// sums its inputs; the count of its inputs is a port key. A case may fail the count after the hook resized the inputs
struct Sum : gr::Block<Sum> {
    std::vector<gr::PortIn<float>> inputs{2UZ};
    gr::PortOut<float>             out;

    struct Settings {
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">> n_inputs = 2U;

        GR_MAKE_REFLECTABLE(Settings, n_inputs);
    } settings;

    GR_MAKE_REFLECTABLE(Sum, inputs, out, settings);

    bool failAfterResize = false;

    void applySettings(const Settings& s) {
        inputs.resize(s.n_inputs.value);
        if (failAfterResize) {
            this->fail(s.n_inputs, "the device cannot open the inputs");
        }
    }

    template<gr::InputSpanLike TInSpan>
    gr::work::Status processBulk(const std::span<TInSpan>& inSpans, gr::OutputSpanLike auto& outSpan) const {
        std::ranges::copy(inSpans[0], outSpan.begin());
        for (std::size_t port = 1UZ; port < inSpans.size(); ++port) {
            std::ranges::transform(outSpan, inSpans[port], outSpan.begin(), std::plus<float>{});
        }
        return gr::work::Status::OK;
    }
};

// sets a key of another block from its work call, once
struct Caller : gr::Block<Caller> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(Caller, in, out);

    gr::SettingsBase*                                                          target = nullptr;
    std::optional<std::expected<gr::settings::Values, gr::settings::Rejected>> result{};
    std::atomic<bool>                                                          called{false}; // the test reads the result once this is set

    [[nodiscard]] float processOne(float value) {
        if (target != nullptr && !result) {
            result = target->set("gain", 5.f);
            called.store(true, std::memory_order_release);
        }
        return value;
    }
};

// a block without ports that reports its count from its settings hook and its work function, or writes its plain level
// directly from its work function
struct Publisher : gr::Block<Publisher> {
    struct Settings {
        float      gain    = 1.f;
        gr::Size_t trigger = 0U;
        float      level   = 0.f;

        GR_MAKE_REFLECTABLE(Settings, gain, trigger, level);
    } settings;

    struct Status {
        gr::Size_t count = 0U;

        GR_MAKE_REFLECTABLE(Status, count);
    } status;

    GR_MAKE_REFLECTABLE(Publisher, settings, status);

    bool writeDirectly = false;

    void applySettings(const Settings& s, const Settings& old) {
        if (s.trigger != old.trigger && s.trigger != 0U) {
            status.count = 9U;
        }
    }

    [[nodiscard]] gr::work::Status processBulk() {
        if (writeDirectly) {
            settings.level = 5.f;
        } else {
            status.count = 7U;
        }
        return gr::work::Status::OK;
    }
};

// a block without ports with one key declared Stopped and one key that declares no policy
struct Policies : gr::Block<Policies> {
    struct Settings {
        gr::Annotated<float, gr::StoppedOnly> at_start = 1.f;
        float                                 plain    = 1.f;

        GR_MAKE_REFLECTABLE(Settings, at_start, plain);
    } settings;

    GR_MAKE_REFLECTABLE(Policies, settings);

    [[nodiscard]] gr::work::Status processBulk() { return gr::work::Status::OK; }
};

// a source, a gain and a sink, the source silent until it is told to finish
struct Chain {
    gr::Graph flow;
    Ones&     source = flow.emplaceBlock<Ones>({{"n_samples", 0U}});
    Gain&     gain;
    Record&   sink = flow.emplaceBlock<Record>();

    explicit Chain(const property_map& gainSettings = {}) : gain(flow.emplaceBlock<Gain>(gainSettings)) {
        expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));
    }
};

// the error messages a scheduler sent on msgOut whose text holds `text`
[[nodiscard]] std::size_t errorMessages(gr::MsgPortIn& port, std::string_view text) {
    std::size_t count = 0UZ;
    for (const gr::Message& message : port.streamReader().get()) {
        count += !message.data.has_value() && message.data.error().message.contains(text) ? 1UZ : 0UZ;
    }
    return count;
}

// runs `block` alone: init, start, then the work calls the test makes
template<typename TBlock>
void startAlone(TBlock& block) {
    block.init(std::make_shared<gr::Sequence>());
    expect(fatal(block.changeStateTo(gr::lifecycle::State::RUNNING).has_value()));
}

template<typename TBlock>
void stopAlone(TBlock& block) {
    expect(fatal(block.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()));
    expect(fatal(block.changeStateTo(gr::lifecycle::State::STOPPED).has_value()));
}

const suite<"settings of a graph's block"> graphLinkTests = [] {
    "a stopped graph holds a change for its start, which applies it before the first sample"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Ones>();
        auto&     gain   = flow.emplaceBlock<Gain>();
        auto&     sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));

        const std::expected<gr::settings::Values, Rejected> held = gain.set("gain", 3.f);
        expect(fatal(held.has_value())) << textOf(held);
        expect(held->at("gain").state == Entry::State::pending);
        expect(eq(held->at("gain").reason, std::string("not running")));
        expect(eq(gain.settings.gain, 1.f)) << "a stopped graph's block applied a change at the call";
        expect(eq(gain.get<float>("gain").value_or(0.f), 3.f)) << "a read shows the change that waits for the start";

        gr::scheduler::Simple<> scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        expect(fatal(scheduler.runAndWait().has_value()));
        expect(fatal(eq(sink.samples.size(), 64UZ)));
        expect(std::ranges::all_of(sink.samples, [](float sample) { return sample == 3.f; })) << "a sample left before the held change applied";
    };

    "a port key that would leave an edge on a removed port is refused while the graph is stopped"_test = [] {
        gr::Graph flow;
        auto&     left  = flow.emplaceBlock<Ones>();
        auto&     right = flow.emplaceBlock<Ones>();
        auto&     sum   = flow.emplaceBlock<Sum>();
        expect(fatal(flow.connect(flow.blocks()[0], gr::PortDefinition{"out"}, flow.blocks()[2], gr::PortDefinition{"inputs#0"}).has_value()));
        expect(fatal(flow.connect(flow.blocks()[1], gr::PortDefinition{"out"}, flow.blocks()[2], gr::PortDefinition{"inputs#1"}).has_value()));
        std::ignore = left;
        std::ignore = right;

        const std::expected<gr::settings::Values, Rejected> lowered = sum.set("n_inputs", 1U);
        expect(fatal(!lowered.has_value())) << "a count that removes a connected port was accepted";
        expect(fatal(!lowered.error().empty()));
        expect(eq(lowered.error().front().key, std::string("n_inputs")));
        expect(lowered.error().front().reason.contains("inputs#1")) << lowered.error().front().reason;

        const std::expected<gr::settings::Values, Rejected> raised = sum.set("n_inputs", 3U);
        expect(fatal(raised.has_value())) << textOf(raised);
        expect(eq(sum.inputs.size(), 3UZ)) << "a port key applies at the call on a stopped graph";
        expect(eq(flow.blocks()[2]->dynamicInputPortsSize(0UZ), 3UZ)) << "the graph did not list the block's ports again";
    };

    "a port key of a collection a subgraph exports a port of is refused naming the port, and taken once the export ends"_test = [] {
        gr::Graph flow;
        auto      wrapper = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto&     sum     = wrapper->graph()->emplaceBlock<Sum>();
        std::ignore       = flow.addBlock(wrapper);
        expect(fatal(wrapper->exportPort(true, sum.unique_name, gr::PortDirection::INPUT, "inputs#1", "in").has_value()));

        // each count taken, or refused without naming the exported port, with its result
        std::string missed;
        for (const gr::Size_t count : {gr::Size_t{1U}, gr::Size_t{3U}}) { // a shrink destroys the port, a growth may move it
            const std::expected<gr::settings::Values, Rejected> changed = sum.set("n_inputs", count);
            if (changed.has_value() || changed.error().empty() || changed.error().front().key != "n_inputs" || !changed.error().front().reason.contains("inputs#1")) {
                missed += std::format("{}: {}; ", count, textOf(changed));
            }
        }
        expect(missed.empty()) << "a count that moves or removes an exported port is not refused naming it: " << missed;

        expect(fatal(wrapper->exportPort(false, sum.unique_name, gr::PortDirection::INPUT, "inputs#1", "in").has_value()));
        const std::expected<gr::settings::Values, Rejected> raised = sum.set("n_inputs", 3U);
        expect(fatal(raised.has_value())) << textOf(raised);
        expect(eq(sum.inputs.size(), 3UZ));
    };

    "a hook that resizes its inputs and then fails leaves them at the restored count, and the graph's list agrees"_test = [] {
        gr::Graph flow;
        auto&     sum       = flow.emplaceBlock<Sum>();
        sum.failAfterResize = true;
        for (const gr::Size_t count : {3U, 1U}) {
            const std::expected<gr::settings::Values, Rejected> failed = sum.set("n_inputs", count);
            expect(fatal(failed.has_value())) << textOf(failed);
            expect(fatal(failed->contains("n_inputs") && failed->at("n_inputs").isFailed())) << textOf(failed);
            expect(eq(sum.settings.n_inputs.value, 2U)) << "the count went back";
            expect(eq(sum.inputs.size(), 2UZ)) << "the inputs keep the size the failed hook gave them, from a count of " << count;
            expect(eq(flow.blocks()[0]->dynamicInputPortsSize(0UZ), 2UZ)) << "the graph lists the inputs the failed hook made, from a count of " << count;
        }
    };

    "a hook that resizes a port collection no PortCountFor names fails the batch, and the collection keeps its size"_test = [] {
        UncountedSum block;
        expect(fatal(block.check({}).has_value())) << "the setup refused a hook that keeps the size";
        const std::expected<gr::settings::Values, Rejected> resized = block.set("n_inputs", 3U);
        expect(fatal(resized.has_value() && resized->contains("n_inputs"))) << gr::testing::textOf(resized);
        expect(resized->at("n_inputs").isFailed());
        expect(eq(resized->at("n_inputs").reason, std::string("port collection 'inputs': resized by applySettings() without PortCountFor")));
        expect(eq(block.inputs.size(), 2UZ)) << "the collection took back the size it had before the hook";
        expect(eq(block.settings.n_inputs, 2U)) << "the failed count stayed in force";
    };

    "a block renamed and placed through its model after it joined a graph keeps both through a run, reads and saves them"_test = [] {
        gr::Graph flow;
        std::ignore = flow.emplaceBlock<Ones>();
        std::ignore = flow.emplaceBlock<Gain>();
        std::ignore = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect(flow.blocks()[0], gr::PortDefinition{"out"}, flow.blocks()[1], gr::PortDefinition{"in"}).has_value()));
        expect(fatal(flow.connect(flow.blocks()[1], gr::PortDefinition{"out"}, flow.blocks()[2], gr::PortDefinition{"in"}).has_value()));
        const std::shared_ptr<gr::BlockModel> gain = flow.blocks()[1];

        CerrCapture captured;
        expect(fatal(gain->setName("renamed").has_value()));
        expect(fatal(gain->set("ui_constraints", property_map{{"x", std::string("left")}}).has_value()));
        expect(fatal(gain->set("gain", 2.f).has_value()));
        expect(eq(gain->get<std::string>("name").value_or(""), std::string("renamed"))) << "a read misses the name that waits for the start";
        const property_map  savedBlock = gr::serializeBlock(gr::globalPluginLoader(), gain, gr::BlockSerializationFlags::Settings);
        const property_map* parameters = savedBlock.at(std::pmr::string(gr::serialization_fields::BLOCK_PARAMETERS)).get_if<property_map>();
        expect(fatal(parameters != nullptr));
        expect(parameters->at(std::pmr::string("name")) == gr::pmt::Value(std::string("renamed"))) << "a save misses the name that waits for the start";
        gr::scheduler::Simple<> scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        expect(fatal(scheduler.runAndWait().has_value()));

        expect(eq(gain->name(), std::string_view("renamed"))) << "the run took back the name";
        expect(eq(gain->get<std::string>("name").value_or(""), std::string("renamed")));
        const std::expected<gr::settings::Value, Rejected> placed = gain->get("ui_constraints");
        expect(fatal(placed.has_value()));
        const property_map* placedMap = placed->value.get_if<property_map>();
        expect(placedMap != nullptr && placedMap->contains("x")) << "the run took back the UI map";
        const property_map saved = gr::settings::detail::settingsOf(*gain).savedValues();
        expect(saved.contains("name") && saved.at("name") == gr::pmt::Value(std::string("renamed"))) << "the saved settings lack the name";
        const auto savedPlace = saved.find("ui_constraints");
        expect(savedPlace != saved.end() && savedPlace->second.get_if<property_map>() != nullptr && savedPlace->second.get_if<property_map>()->contains("x")) << "the saved settings lack the UI map";
        expect(eq(captured.lines("outside applySettings()"), 0UZ)) << captured.str();
    };

    "a subgraph renamed through its model after it joined a stopped graph saves the new name"_test = [] {
        gr::Graph flow;
        auto      wrapper                              = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        std::ignore                                    = wrapper->graph()->emplaceBlock<Gain>();
        const std::shared_ptr<gr::BlockModel> subgraph = flow.addBlock(wrapper);
        expect(fatal(gr::settings::detail::settingsOf(*subgraph).isSetUp())) << "the rename would not go through the subgraph's settings";

        expect(fatal(subgraph->setName("inner").has_value()));
        expect(eq(subgraph->get<std::string>("name").value_or(""), std::string("inner"))) << "a read misses the new name";
        expect(eq(subgraph->name(), std::string_view("inner"))) << "no work call reaches a subgraph, so its new name applies at the call";
        const property_map  savedBlock = gr::serializeBlock(gr::globalPluginLoader(), subgraph, gr::BlockSerializationFlags::Settings);
        const property_map* parameters = savedBlock.at(std::pmr::string(gr::serialization_fields::BLOCK_PARAMETERS)).get_if<property_map>();
        expect(fatal(parameters != nullptr));
        expect(parameters->at(std::pmr::string("name")) == gr::pmt::Value(std::string("inner"))) << "a save writes the subgraph's old name";
    };
};

const suite<"the start and the stop of a block's settings"> startTests = [] {
    "a start hook that throws fails the start, and the block's stop hook runs once"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Ones>();
        auto&     gain   = flow.emplaceBlock<Gain>();
        auto&     sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));
        gain.startThrow = "no device answers";

        gr::scheduler::Simple<> scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        const std::expected<void, gr::Error> ran = scheduler.runAndWait();
        expect(fatal(!ran.has_value()));
        expect(ran.error().message.contains("no device answers")) << ran.error().message;
        expect(eq(gain.nStarts.load(), 1));
        expect(eq(gain.nStops.load(), 1)) << "the stop hook of a failed start must run once";
    };
};

// whether each worker of a running blocking scheduler waits in its park on the graph's progress
template<typename TScheduler>
[[nodiscard]] bool allWorkersParked(const TScheduler& scheduler) {
    const std::shared_ptr<gr::scheduler::JobLists> jobLists = scheduler.jobs();
    const std::size_t                              nWorkers = gr::scheduler::isMultiThreaded(TScheduler::executionPolicy()) ? (jobLists ? jobLists->size() : 0UZ) : 1UZ;
    return nWorkers > 0UZ && static_cast<std::size_t>(scheduler.graph().progress().nTimedWaiters()) >= nWorkers;
}

template<typename TScheduler>
void waitingSetReturnsAfterTheWake(bool nested) {
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<Ones>({{"n_samples", 0U}});
    auto&     gain   = flow.emplaceBlock<Gain>();
    auto&     sink   = flow.emplaceBlock<Record>();
    expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
    expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));

    // an idle worker parks for up to timeout_ms, and the watchdog ends a park each watchdog_timeout; both outlast the call
    const property_map               parks{{"timeout_ms", 30000U}, {"watchdog_timeout", 30000U}};
    gr::SchedulerWrapper<TScheduler> scheduler(parks);
    const TScheduler*                runsGain = std::addressof(scheduler.blockRef());
    if (nested) {
        auto inner = std::make_shared<gr::SchedulerWrapper<TScheduler>>(parks);
        inner->setGraph(std::move(flow));
        runsGain = std::addressof(inner->blockRef());
        gr::Graph outer;
        outer.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        scheduler.setGraph(std::move(outer));
    } else {
        scheduler.setGraph(std::move(flow));
    }
    const gr::testing::SettingsRunning running(scheduler);
    expect(fatal(scheduler.start().has_value()));
    expect(fatal(running.await()));
    // the workers find nothing to do and park, so only the set's wake can end the park of the gain's worker in time
    expect(fatal(waitUntil([runsGain] { return allWorkersParked(*runsGain); }))) << "the workers running the gain did not park";

    // the call's timeout is a third of a park: a call the wake did not reach comes back pending. A call the apply did
    // not signal comes back applied, but only at its timeout, which the bound of half the timeout catches
    const auto                                          calledAt = std::chrono::steady_clock::now();
    const std::expected<gr::settings::Values, Rejected> applied  = gain.set("gain", 4.f, 10000ms);
    const auto                                          took     = std::chrono::steady_clock::now() - calledAt;
    expect(applied.has_value()) << textOf(applied);
    expect(applied.has_value() && applied->empty()) << "the change came back pending";
    expect(took < 5000ms) << std::format("the call returned after {} ms, at its timeout", std::chrono::duration_cast<std::chrono::milliseconds>(took).count());
    expect(eq(gain.settings.gain, 4.f));
    source.finish = true;
    scheduler.stop();
}

const suite<"the scheduler wakes for a block's settings"> wakeTests = [] {
    using enum gr::scheduler::ExecutionPolicy;
    "a waiting set on a running block returns applied after the wake, on each scheduler kind"_test = [] {
        waitingSetReturnsAfterTheWake<gr::scheduler::Simple<single_threaded_blocking>>(false);
        waitingSetReturnsAfterTheWake<gr::scheduler::Simple<multi_threaded_blocking>>(false);
        waitingSetReturnsAfterTheWake<gr::scheduler::BreadthFirst<multi_threaded_blocking>>(false);
        waitingSetReturnsAfterTheWake<gr::scheduler::DepthFirst<multi_threaded_blocking>>(false);
    };

    "a waiting set on a block of a nested scheduler returns applied after the wake"_test = [] {
        waitingSetReturnsAfterTheWake<gr::scheduler::Simple<single_threaded_blocking>>(true);
        waitingSetReturnsAfterTheWake<gr::scheduler::Simple<multi_threaded_blocking>>(true);
    };

    "a worker that finds the settings locked after a wake retries before parking"_test = [] {
        gr::Graph flow;
        // Simple visits the gain first, so a call to the idle source witnesses a pass through the gain.
        auto& gain   = flow.emplaceBlock<Gain>();
        auto& source = flow.emplaceBlock<Ones>({{"n_samples", 0U}});
        auto& sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));

        gr::SchedulerWrapper<gr::scheduler::Simple<single_threaded_blocking>> scheduler({{"timeout_ms", 30000U}, {"watchdog_timeout", 30000U}});
        scheduler.setGraph(std::move(flow));
        const gr::testing::SettingsRunning running(scheduler);
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(running.await()));
        expect(fatal(waitUntil([&] { return allWorkersParked(scheduler.blockRef()); })));

        // Split the merge from its wake so the check holds the settings lock throughout the first attempt.
        auto&      settings = gr::settings::detail::settingsOf(gain);
        const auto merged   = settings.checkAndMerge({{"gain", 4.f}}, nullptr, false);
        expect(fatal(merged && merged->waking && merged->schedulerLink != nullptr));
        bool passedGain = false;
        gain.inCheck    = [&] {
            const auto before = source.idleCalls.load();
            merged->schedulerLink->wake();
            passedGain = waitUntil([&] { return source.idleCalls.load() != before; });
        };
        expect(gain.check({{"gain", 5.f}}).has_value());
        gain.inCheck = {};
        expect(passedGain) << "the worker did not pass the locked gain";
        expect(waitUntil([&] { return allWorkersParked(scheduler.blockRef()); })) << "the worker did not park again";
        expect(!settings.hasWork()) << "the worker parked with the gain still pending";
        source.finish = true;
        scheduler.stop();
        expect(eq(gain.settings.gain, 4.f));
    };

    "a set from a worker of any scheduler does not wait"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Ones>({{"n_samples", 1U}}); // the caller's input is silent, so a sample to call on comes from a source that emits once
        auto&     caller = flow.emplaceBlock<Caller>();
        auto&     gain   = flow.emplaceBlock<Gain>();
        auto&     sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, caller).has_value()));
        expect(fatal(flow.connect<"out", "in">(caller, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));

        gr::Graph otherFlow;
        auto&     otherSource = otherFlow.emplaceBlock<Ones>({{"n_samples", 1000000000U}});
        auto&     otherGain   = otherFlow.emplaceBlock<Gain>();
        auto&     otherSink   = otherFlow.emplaceBlock<Record>();
        expect(fatal(otherFlow.connect<"out", "in">(otherSource, otherGain).has_value()));
        expect(fatal(otherFlow.connect<"out", "in">(otherGain, otherSink).has_value()));
        caller.target = std::addressof(gr::settings::detail::settingsOf(otherGain));

        gr::SchedulerWrapper<gr::scheduler::Simple<multi_threaded>> other;
        other.setGraph(std::move(otherFlow));
        const gr::testing::SettingsRunning otherRunning(other);
        expect(fatal(other.start().has_value()));
        expect(fatal(otherRunning.await()));

        gr::SchedulerWrapper<gr::scheduler::Simple<multi_threaded>> scheduler;
        scheduler.setGraph(std::move(flow));
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(waitUntil([&] { return caller.called.load(std::memory_order_acquire); })));
        expect(fatal(caller.result->has_value())) << textOf(*caller.result);
        const std::string& cause = (*caller.result)->at("gain").reason;
        expect(cause == gr::settings::kPendingOnWorker || cause == gr::settings::kPendingQueued) << "a worker's call does not wait, and its result says so: " << cause;
        scheduler.stop();
        other.stop();
        std::ignore = gain;
    };
};

const suite<"a block's publish and its reports"> publishReportTests = [] {
    "a plain setting written outside the apply hook is reported at the next apply, and takes back its value in force"_test = [] {
        Publisher block;
        block.writeDirectly = true;
        startAlone(block);
        std::ignore = block.work();
        CerrCapture captured;
        expect(block.set("gain", 2.f, gr::settings::noWait).has_value());
        block.writeDirectly = false; // the next work call applies the set and writes nothing
        std::ignore         = block.work();
        expect(eq(block.settings.gain, 2.f)) << "the work call applied the set";
        expect(eq(captured.lines("'level'"), 1UZ)) << captured.str();
        expect(eq(captured.lines("outside applySettings()"), 1UZ)) << captured.str();
        expect(eq(block.get<float>("level").value_or(1.f), 0.f)) << "in force keeps its value";
        expect(eq(block.settings.level, 0.f)) << "the member takes back the value in force";
        stopAlone(block);
        expect(eq(captured.lines("outside applySettings()"), 1UZ)) << "the stop reports nothing more: " << captured.str();

        Publisher atStop;
        atStop.writeDirectly = true;
        startAlone(atStop);
        std::ignore = atStop.work();
        stopAlone(atStop);
        expect(eq(captured.lines("outside applySettings()"), 2UZ)) << "a write after the last apply is reported at the stop: " << captured.str();
    };

    "a publish of a key the block does not declare, or of a setting, is an error notification naming it"_test = [] {
        Publisher block;
        startAlone(block);
        CerrCapture captured;
        gr::settings::detail::settingsOf(block).publish("cuont", gr::Size_t{1U});
        expect(eq(captured.lines("cuont"), 1UZ)) << captured.str();
        expect(eq(captured.lines("unknown setting"), 1UZ)) << captured.str();
        expect(!block.get()->contains("cuont"));
        gr::settings::detail::settingsOf(block).publish("count", std::string("seven"));
        expect(eq(captured.lines("'count'"), 1UZ)) << "a value the field cannot hold: " << captured.str();
        gr::settings::detail::settingsOf(block).publish("gain", 2.5f);
        expect(eq(captured.lines("'gain'"), 1UZ)) << "a publish of a setting: " << captured.str();
        stopAlone(block);
    };
};

const suite<"a setting assigned before the setup"> assignedBeforeSetupTests = [] {
    "a setting a host assigns before the setup holds the block not ready until a call gives it"_test = [] {
        Publisher block;
        block.settings.gain                       = 3.f;
        const std::expected<void, Rejected> ready = gr::settings::detail::settingsOf(block).ready();
        expect(fatal(!ready.has_value()));
        expect(eq(gr::settings::describeRejected(ready.error()), std::string("gain: assigned directly")));
        const std::expected<gr::settings::Values, Rejected> set = block.set("gain", 3.f);
        expect(fatal(set.has_value())) << textOf(set);
        expect(gr::settings::detail::settingsOf(block).ready().has_value());
        expect(eq(block.get<float>("gain").value_or(0.f), 3.f));

        Publisher given({{"gain", 3.f}});
        given.settings.gain = 5.f;
        expect(gr::settings::detail::settingsOf(given).ready().has_value()) << "a setting given at construction is no direct assignment";
    };
};

const suite<"a running block and the update policies"> policyTests = [] {
    "on a running block a Stopped key is refused, and an unannotated key applies within one work call"_test = [] {
        Policies block;
        block.init(std::make_shared<gr::Sequence>());
        expect(fatal(block.changeStateTo(gr::lifecycle::State::RUNNING).has_value()));
        const std::expected<gr::settings::Values, Rejected> atStart = block.set("at_start", 2.f, gr::settings::noWait);
        expect(fatal(!atStart.has_value())) << "a running block took a Stopped key";
        expect(fatal(!atStart.error().empty()));
        expect(eq(atStart.error().front().reason, std::string("not allowed while running")));
        expect(block.set("at_start", 1.f, gr::settings::noWait).has_value()) << "a Stopped key at its value in force passes";
        expect(block.set("plain", 2.f, gr::settings::noWait).has_value());
        expect(eq(block.settings.plain, 1.f)) << "a running block applies at its work call";
        std::ignore = block.work();
        expect(eq(block.settings.plain, 2.f));
        expect(eq(block.settings.at_start.value, 1.f));
        const property_map& metadata = gr::settings::detail::declarationTable<Policies>().keyMetadata;
        expect(!metadata.contains("plain::update_policy") && !metadata.contains("plain::access")) << "a key that declares nothing exports neither";
        expect(metadata.contains("at_start::update_policy"));
        expect(fatal(block.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()));
        expect(fatal(block.changeStateTo(gr::lifecycle::State::STOPPED).has_value()));
    };
};

const suite<"the scheduler's own settings"> schedulerSettingsTests = [] {
    "a running scheduler holds its settings timeout for its next start and refuses a key that waits for a stop"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Ones>({{"n_samples", 0U}});
        auto&     sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, sink).has_value()));
        gr::SchedulerWrapper<gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>> scheduler;
        scheduler.setGraph(std::move(flow));
        const gr::testing::SettingsRunning running(scheduler);
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(running.await()));

        const std::expected<gr::settings::Values, Rejected> timeout = scheduler.set("settings_timeout_ms", 250U);
        expect(timeout == gr::settings::Values{{"settings_timeout_ms", Entry{.state = Entry::State::pending, .value = {}, .reason = std::string(gr::settings::kPendingNextStart)}}}) << textOf(timeout);
        expect(eq(gr::settings::detail::settingsOf(source).schedulerLink()->defaultTimeout(), 1000ms)) << "the timeout applied while the scheduler runs";
        std::ignore = scheduler.set("notification_level", std::string("error"));

        const std::expected<gr::settings::Values, Rejected> atStart = scheduler.set("timeout_ms", 50U);
        expect(fatal(!atStart.has_value())) << "a running scheduler took a key that waits for a stop";
        expect(fatal(!atStart.error().empty()));
        expect(eq(atStart.error().front().reason, std::string("not allowed while running")));
        source.finish = true;
        scheduler.stop();

        source.finish = false;
        running.rearm();
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(running.await()));
        expect(eq(gr::settings::detail::settingsOf(source).schedulerLink()->defaultTimeout(), 250ms)) << "the next start dropped the held timeout";
        expect(gr::settings::detail::settingsOf(source).schedulerLink()->level() == gr::settings::NotificationLevel::error) << "the next start dropped the held level";
        source.finish = true;
        scheduler.stop();
    };

    "a nested scheduler's settings timeout and level follow its parent's while its own hold none"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Ones>();
        auto&     sink   = flow.emplaceBlock<Record>();
        expect(fatal(flow.connect<"out", "in">(source, sink).has_value()));
        auto inner = std::make_shared<gr::SchedulerWrapper<gr::scheduler::Simple<>>>();
        inner->setGraph(std::move(flow));
        gr::Graph outer;
        outer.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        gr::scheduler::Simple<> scheduler;
        expect(fatal(scheduler.exchange(std::move(outer)).has_value()));

        const gr::settings::detail::SchedulerLink* link = gr::settings::detail::settingsOf(source).schedulerLink();
        expect(fatal(link != nullptr));
        expect(eq(link->defaultTimeout(), 1000ms)) << "the top's default of 0 waits 1 s";
        expect(scheduler.set({{"settings_timeout_ms", 50U}, {"notification_level", std::string("info")}}).has_value());
        expect(eq(link->defaultTimeout(), 50ms));
        expect(link->level() == gr::settings::NotificationLevel::info);
        expect(inner->set({{"settings_timeout_ms", 70U}, {"notification_level", std::string("error")}}).has_value());
        expect(eq(link->defaultTimeout(), 70ms));
        expect(link->level() == gr::settings::NotificationLevel::error);
        expect(inner->set({{"settings_timeout_ms", 0U}, {"notification_level", std::string()}}).has_value());
        expect(eq(link->defaultTimeout(), 50ms)) << "a nested timeout set back to 0 inherits again";
        expect(link->level() == gr::settings::NotificationLevel::info);
    };

    "a scheduler's pool name is empty by default, and a name no pool has is reported and reads back empty"_test = [] {
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded> scheduler;
        expect(eq(scheduler.get<std::string>("poolName").value_or("?"), std::string()));
        gr::MsgPortIn messages;
        expect(fatal(scheduler.msgOut.connect(messages).has_value()));
        const std::expected<gr::settings::Values, Rejected> unknown = scheduler.set("poolName", std::string("no such pool"));
        expect(fatal(unknown.has_value())) << textOf(unknown);
        expect(eq(errorMessages(messages, "no such pool"), 1UZ)) << "an unknown pool name is one error message naming it";
        expect(fatal(scheduler.msgOut.disconnect().has_value()));
        expect(eq(scheduler.get<std::string>("poolName").value_or("?"), std::string())) << "an unknown pool name stayed in force";
        const std::expected<gr::settings::Values, Rejected> known = scheduler.set("poolName", std::string(gr::thread_pool::kDefaultIoPoolId));
        expect(known.has_value() && known->empty()) << textOf(known);
        expect(eq(scheduler.get<std::string>("poolName").value_or("?"), std::string(gr::thread_pool::kDefaultIoPoolId)));
    };
};

const suite<"the cases of a run's outcome, its delivery and its pool"> outcomeTests = [] {
    using enum gr::scheduler::ExecutionPolicy;

    "a key the start hook fails is a failed value, and a read lists it no more"_test = [] {
        Chain chain({{"code", std::string("A1")}});
        chain.gain.failCodeWithoutValue = true;
        gr::SchedulerWrapper<gr::scheduler::Simple<multi_threaded>> scheduler;
        scheduler.setGraph(std::move(chain.flow));
        const gr::testing::SettingsRunning running(scheduler);
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(running.await()));
        const gr::settings::Values outcome = gr::settings::detail::settingsOf(chain.gain).runOutcome();
        expect(fatal(outcome.contains("code")));
        expect(outcome.at("code").state == Entry::State::failed);
        expect(outcome.at("code").reason.contains("no code")) << outcome.at("code").reason;
        const std::expected<gr::settings::Values, Rejected> all = chain.gain.get();
        expect(fatal(all.has_value()));
        expect(!all->contains("code")) << "a read lists a key the device lacks";
        chain.source.finish = true;
        scheduler.stop();
    };

    "an inherited off silences a nested block, whose failure no default reader prints"_test = [] {
        Chain chain;
        chain.gain.failAbove = 10.f;
        auto inner           = std::make_shared<gr::SchedulerWrapper<gr::scheduler::Simple<multi_threaded>>>();
        inner->setGraph(std::move(chain.flow));
        expect(fatal(inner->set("notification_level", std::string("off")).has_value()));
        gr::Graph outer;
        outer.addBlock(gr::SchedulerModel::asBlockModelPtr(inner));
        CerrCapture                                                 captured; // swapped in before the workers start
        gr::SchedulerWrapper<gr::scheduler::Simple<multi_threaded>> scheduler;
        scheduler.setGraph(std::move(outer));
        const gr::testing::SettingsRunning running(scheduler);
        expect(fatal(scheduler.start().has_value()));
        expect(fatal(running.await()));

        expect(gr::testing::everyKeySent(property_map{{"gain", 20.f}}, chain.gain.set("gain", 20.f)).at("gain").isFailed());
        chain.source.finish = true;
        scheduler.stop();
        expect(eq(captured.lines("'gain'"), 0UZ)) << captured.str();
    };
};

} // namespace qa_settings_lifecycle
