#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Runtime.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>
#include <gnuradio-4.0/Settings.hpp>

#include "settings_utils.hpp"

namespace qa_settings_messages {

using namespace boost::ut;
using namespace std::chrono_literals;
using gr::property_map;
using gr::settings::Rejected;
using gr::settings::Rejection;
using gr::settings::Values;
using gr::testing::CerrCapture;
using gr::testing::textOf;
using gr::testing::waitUntil;
using Entry = gr::settings::Value;
using enum gr::scheduler::ExecutionPolicy;

// emits `n_samples` ones; with `n_samples` 0 it emits nothing and ends once `finish` is set
struct Ones : gr::Block<Ones> {
    gr::PortOut<float> out;

    struct Settings {
        gr::Size_t n_samples = 0U;

        GR_MAKE_REFLECTABLE(Settings, n_samples);
    } settings;

    GR_MAKE_REFLECTABLE(Ones, out, settings);

    std::size_t       sent = 0UZ;
    std::atomic<bool> finish{false};

    void start() { sent = 0UZ; }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (settings.n_samples == 0U) {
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

// a gain whose device refuses a gain above `failAbove`
struct Gain : gr::Block<Gain> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        float       gain = 1.f;
        std::string code{};

        GR_MAKE_REFLECTABLE(Settings, gain, code);
    } settings;

    GR_MAKE_REFLECTABLE(Gain, in, out, settings);

    float failAbove = 1e9f;

    // a failed gain takes back every key of the call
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

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        std::ignore = inSpan.consume(inSpan.size());
        return gr::work::Status::OK;
    }
};

// a block without ports with four keys, each its own notification slot
struct Knobs : gr::Block<Knobs> {
    struct Settings {
        float a = 0.f;
        float b = 0.f;
        float c = 0.f;
        float d = 0.f;

        GR_MAKE_REFLECTABLE(Settings, a, b, c, d);
    } settings;

    GR_MAKE_REFLECTABLE(Knobs, settings);

    [[nodiscard]] gr::work::Status processBulk() { return gr::work::Status::OK; }
};

// a block without ports that sends its gains, then `refused`, as Sets without a request id to the block `target` names,
// from one work call once `armed` is set
struct Sender : gr::Block<Sender> {
    GR_MAKE_REFLECTABLE(Sender);

    gr::MsgPortOut     control;
    std::string        target{};
    std::vector<float> gains{};
    property_map       refused{};
    std::atomic<bool>  armed{false};
    std::atomic<bool>  sent{false};

    [[nodiscard]] gr::work::Status processBulk() {
        if (armed.load() && !sent.load()) {
            for (const float value : gains) {
                gr::sendMessage<gr::message::Command::Set>(control, target, gr::block::property::kSetting, property_map{{"gain", value}});
            }
            if (!refused.empty()) {
                gr::sendMessage<gr::message::Command::Set>(control, target, gr::block::property::kSetting, refused);
            }
            sent.store(true);
        }
        return gr::work::Status::OK;
    }
};

// a silent source feeding a gain and a sink; the source ends once it is told to finish
struct Chain {
    gr::Graph flow;
    Ones&     source = flow.emplaceBlock<Ones>();
    Gain&     gain   = flow.emplaceBlock<Gain>();
    Record&   sink   = flow.emplaceBlock<Record>();

    Chain() {
        expect(fatal(flow.connect<"out", "in">(source, gain).has_value()));
        expect(fatal(flow.connect<"out", "in">(gain, sink).has_value()));
    }
};

// a test's ends of a scheduler's or a block's message ports, with every message read from it so far
struct Plane {
    gr::MsgPortOut           toScheduler;
    gr::MsgPortIn            fromScheduler;
    std::vector<gr::Message> received{};

    template<typename TTarget>
    explicit Plane(TTarget& target) {
        expect(fatal(toScheduler.connect(target.msgIn).has_value())) << "the request port did not connect";
        expect(fatal(target.msgOut.connect(fromScheduler).has_value())) << "the reply port did not connect";
    }

    void read() {
        auto messages = fromScheduler.streamReader().get();
        received.insert(received.end(), messages.begin(), messages.end());
        std::ignore = messages.consume(messages.size());
    }

    [[nodiscard]] std::size_t nReplies(std::string_view requestId) {
        read();
        return static_cast<std::size_t>(std::ranges::count_if(received, [requestId](const gr::Message& message) { return message.cmd == gr::message::Command::Final && message.clientRequestID == requestId; }));
    }

    [[nodiscard]] std::optional<gr::Message> reply(std::string_view requestId) {
        read();
        const auto found = std::ranges::find_if(received, [requestId](const gr::Message& message) { return message.cmd == gr::message::Command::Final && message.clientRequestID == requestId; });
        return found != received.end() ? std::optional(*found) : std::nullopt;
    }

    void set(std::string_view endpoint, std::string_view block, property_map changes, std::string_view requestId = {}) { gr::sendMessage<gr::message::Command::Set>(toScheduler, block, endpoint, std::move(changes), requestId); }

    // the notifications of the blocks' settings read so far whose message data `matches`
    [[nodiscard]] std::size_t nNotifications(const std::function<bool(const property_map&)>& matches) {
        read();
        return static_cast<std::size_t>(std::ranges::count_if(received, [&matches](const gr::Message& message) { return message.cmd == gr::message::Command::Notify && message.endpoint == gr::block::property::kSettingsNotification && message.data.has_value() && matches(*message.data); }));
    }
};

[[nodiscard]] std::string textAt(const property_map& data, std::string_view key) {
    const auto it = data.find(key);
    return it != data.end() ? std::string(it->second.value_or(std::string_view{})) : std::string{};
}

// a scheduler whose idle workers park for up to 30 s, which no wake in these cases waits for, run by runAndWait() on a
// thread of its own
template<gr::scheduler::ExecutionPolicy kPolicy = multi_threaded_blocking>
struct ParkedRun {
    gr::scheduler::Simple<kPolicy> scheduler;
    Plane                          plane{scheduler};
    std::thread                    runner{};

    explicit ParkedRun(gr::Graph&& flow, gr::Size_t settingsTimeoutMs = 0U, gr::Size_t parkMs = 30000U) {
        const std::expected<Values, Rejected> parks = scheduler.set(property_map{{"timeout_ms", parkMs}, {"watchdog_timeout", gr::Size_t{30000U}}, {"settings_timeout_ms", settingsTimeoutMs}});
        expect(fatal(parks.has_value())) << "the scheduler refused its settings: " << textOf(parks);
        expect(fatal(scheduler.exchange(std::move(flow)).has_value())) << "the scheduler did not take the graph";
    }

    // a host's subscription to the notifications, sent before start(), which takes it before the first delivery
    void subscribe() { gr::sendMessage<gr::message::Command::Subscribe>(plane.toScheduler, scheduler.unique_name, gr::block::property::kSettingsNotification, property_map{}, "host"); }

    void start() {
        const gr::testing::SettingsRunning running(scheduler);
        runner = std::thread([this] { std::ignore = scheduler.runAndWait(); });
        expect(fatal(running.await())) << "the scheduler does not run";
    }

    ParkedRun(const ParkedRun&)            = delete;
    ParkedRun& operator=(const ParkedRun&) = delete;

    ~ParkedRun() { // a case that ends at a failed check still ends the run
        if (runner.joinable()) {
            std::ignore = scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP);
            runner.join();
        }
    }

    void stop(Ones& source) {
        source.finish = true;
        std::ignore   = scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP);
        runner.join();
    }
};

const suite<"a Set by message on the Settings endpoint"> settingsEndpointTests = [] {
    using gr::block::property::kEcho;
    using gr::block::property::kSetting;

    "a Set with a request id gets no reply, applies as one without, and its refusal is notified at error"_test = [] {
        Chain chain;
        chain.gain.failAbove = 10.f;
        const std::string gainName(chain.gain.unique_name);
        ParkedRun<>       run(std::move(chain.flow));
        run.subscribe();
        run.start();

        run.plane.set(kSetting, gainName, {{"gain", 4.f}}, "applied");
        run.plane.set(kSetting, gainName, {{"no_such_key", 1.f}}, "refused");
        const auto naming = [](std::string_view key) { return [key](const property_map& data) { return textAt(data, "level") == "error" && textAt(data, "what") == "failed" && textAt(data, "reason").contains(key); }; };
        expect(fatal(waitUntil([&] { return run.plane.nNotifications(naming("no_such_key")) == 1UZ; }))) << "the refusal of a Set with a request id reached no host";
        expect(waitUntil([&] { return chain.gain.get<float>("gain").value_or(0.f) == 4.f; })) << "the Set with a request id did not apply";
        run.plane.set(kSetting, gainName, {{"gain", 20.f}});
        expect(waitUntil([&] { return run.plane.nNotifications(naming("refuses")) == 1UZ; })) << "the failed apply of a Set reached no host";
        // the block answers in order, so the reply to this Echo bounds any reply to the Sets before it
        run.plane.set(kEcho, gainName, {}, "after");
        expect(fatal(waitUntil([&] { return run.plane.reply("after").has_value(); }))) << "the Echo got no reply";
        expect(eq(run.plane.nReplies("applied"), 0UZ)) << "a Set with a request id got a reply";
        expect(eq(run.plane.nReplies("refused"), 0UZ)) << "a refused Set with a request id got a reply";
        run.stop(chain.source);
    };
};

const suite<"the messages between blocks and the runtime's Set"> sendTests = [] {
    "a Set another block sends without a request id applies at the receiver, the last to arrive winning, and a refusal is notified"_test = [] {
        Chain   chain;
        Sender& sender = chain.flow.emplaceBlock<Sender>();
        sender.target  = std::string(chain.gain.unique_name);
        sender.gains   = {2.f, 3.f};
        sender.refused = {{"no_such_key", 1.f}};
        ParkedRun<multi_threaded> run(std::move(chain.flow));
        expect(fatal(sender.control.connect(run.scheduler.msgIn).has_value())); // the scheduler passes what the sender sends on to its blocks
        // msgIn now reads the sender's port alone, so the host's subscription goes by that port
        gr::sendMessage<gr::message::Command::Subscribe>(sender.control, run.scheduler.unique_name, gr::block::property::kSettingsNotification, property_map{}, "host");
        run.start();
        sender.armed = true;
        expect(waitUntil([&] { return sender.sent.load() && chain.gain.get<float>("gain").value_or(0.f) == 3.f; })) << "the receiver does not read the last gain sent";
        const auto refusal = [&chain](const property_map& data) { return textAt(data, "level") == "error" && textAt(data, "what") == "failed" && textAt(data, "block") == chain.gain.unique_name && textAt(data, "reason").contains("no_such_key"); };
        expect(waitUntil([&] { return run.plane.nNotifications(refusal) == 1UZ; })) << "the refused Set from a block reached no host";
        run.stop(chain.source);
    };

    "a Set sent to a graph that does not run waits in the message queue and applies once the graph starts"_test = [] {
        auto                                                   gainBlock = std::make_shared<gr::BlockWrapper<Gain>>();
        Gain&                                                  gain      = gainBlock->blockRef();
        gr::RuntimeGraph                                       graph;
        const std::expected<gr::BlockHandle, gr::RuntimeError> source = graph.add(std::make_shared<gr::BlockWrapper<Ones>>());
        const std::expected<gr::BlockHandle, gr::RuntimeError> handle = graph.add(gainBlock);
        const std::expected<gr::BlockHandle, gr::RuntimeError> sink   = graph.add(std::make_shared<gr::BlockWrapper<Record>>());
        expect(fatal(source.has_value() && handle.has_value() && sink.has_value()));
        expect(fatal(graph.connect(*source, "out", *handle, "in").has_value()));
        expect(fatal(graph.connect(*handle, "out", *sink, "in").has_value()));
        std::expected<gr::Runtime, gr::RuntimeError> runtime = gr::Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value()));

        expect(fatal(runtime->send(gr::RuntimeCommand::Set, handle->uniqueName(), gr::Runtime::kSettingsEndpoint, {{"gain", 4.f}}).has_value()));
        expect(eq(handle->get<float>("gain").value_or(0.f), 1.f)) << "the Set was taken before the graph started";
        expect(fatal(runtime->start().has_value()));
        expect(waitUntil([&] { return handle->get<float>("gain").value_or(0.f) == 4.f; })) << "the Set that waited did not apply after the start";
        runtime->stop();
        expect(eq(gain.settings.gain, 4.f));
    };
};

const suite<"the delivery toward the event stream and the parent"> deliveryTests = [] {
    "the event stream carries every key's latest notification to a subscribed host"_test = [] {
        CerrCapture         captured;
        gr::RuntimeGraph    graph;
        std::vector<Knobs*> knobs;
        for (std::size_t i = 0UZ; i < 10UZ; ++i) {
            auto block = std::make_shared<gr::BlockWrapper<Knobs>>();
            knobs.push_back(std::addressof(block->blockRef()));
            expect(fatal(graph.add(block).has_value()));
        }
        std::expected<gr::Runtime, gr::RuntimeError> runtime = gr::Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value()));
        expect(fatal(runtime->send(gr::RuntimeCommand::Subscribe, "", gr::Runtime::kSettingsNotificationEndpoint, {}, "host").has_value()));
        // raised before the run, all 40 wait in the queue for the first message pass, which delivers them at once
        for (Knobs* block : knobs) {
            for (const char* key : {"a", "b", "c", "d"}) {
                gr::settings::detail::settingsOf(*block).fail(key, "the device lost its lock");
            }
        }
        expect(fatal(runtime->start().has_value()));

        std::vector<gr::RuntimeEvent> notifications;
        const auto                    poll = [&] {
            std::size_t nNew = 0UZ;
            for (gr::RuntimeEvent& event : runtime->pollEvents()) {
                if (event.endpoint == gr::Runtime::kSettingsNotificationEndpoint) {
                    notifications.push_back(std::move(event));
                    ++nNew;
                }
            }
            return nNew;
        };
        expect(fatal(waitUntil([&] {
            std::ignore = poll();
            return notifications.size() >= 40UZ;
        }))) << std::format("{} of the 40 notifications arrived", notifications.size());
        runtime->stop();

        std::set<std::string> slots;
        for (const gr::RuntimeEvent& event : notifications) {
            slots.insert(std::format("{}.{}", textAt(event.data, "block"), textAt(event.data, "key")));
            expect(eq(event.source, textAt(event.data, "block")));
            expect(eq(textAt(event.data, "what"), std::string("failed")));
            expect(eq(textAt(event.data, "reason"), std::string("the device lost its lock")));
        }
        expect(eq(slots.size(), 40UZ)) << "a key's notification arrived twice or not at all";
        expect(!captured.str().contains("lost its lock")) << "the default reader printed beside the event stream";
    };

    "a Runtime's host that does not subscribe reads a failure after the start on stderr, one that subscribes reads it as an event alone"_test = [] {
        for (const bool subscribes : {false, true}) {
            CerrCapture                                            captured;
            auto                                                   gainBlock   = std::make_shared<gr::BlockWrapper<Gain>>();
            auto                                                   sourceBlock = std::make_shared<gr::BlockWrapper<Ones>>();
            gr::RuntimeGraph                                       graph;
            const std::expected<gr::BlockHandle, gr::RuntimeError> source = graph.add(sourceBlock);
            const std::expected<gr::BlockHandle, gr::RuntimeError> handle = graph.add(gainBlock);
            const std::expected<gr::BlockHandle, gr::RuntimeError> sink   = graph.add(std::make_shared<gr::BlockWrapper<Record>>());
            expect(fatal(source.has_value() && handle.has_value() && sink.has_value()));
            expect(fatal(graph.connect(*source, "out", *handle, "in").has_value()));
            expect(fatal(graph.connect(*handle, "out", *sink, "in").has_value()));
            std::expected<gr::Runtime, gr::RuntimeError> runtime = gr::Runtime::create(std::move(graph));
            expect(fatal(runtime.has_value()));
            if (subscribes) {
                expect(fatal(runtime->send(gr::RuntimeCommand::Subscribe, "", gr::Runtime::kSettingsNotificationEndpoint, {}, "host").has_value()));
            }
            expect(fatal(runtime->start().has_value()));

            gr::settings::detail::settingsOf(gainBlock->blockRef()).fail("gain", "the device lost its lock"); // the device's thread, while the graph runs
            std::vector<gr::RuntimeEvent> notifications;
            const auto                    poll = [&] {
                for (gr::RuntimeEvent& event : runtime->pollEvents()) {
                    if (event.endpoint == gr::Runtime::kSettingsNotificationEndpoint) {
                        notifications.push_back(std::move(event));
                    }
                }
                return !notifications.empty();
            };
            if (subscribes) {
                expect(fatal(waitUntil(poll))) << "the subscribed host read no event";
            }
            sourceBlock->blockRef().finish = true;
            runtime->stop(); // the stop delivers what the run raised
            std::ignore = poll();

            expect(eq(notifications.size(), subscribes ? 1UZ : 0UZ)) << std::format("subscribed: {}", subscribes);
            expect(eq(captured.str().contains("lost its lock"), !subscribes)) << std::format("subscribed: {}, printed: {}", subscribes, captured.str());
            if (!notifications.empty()) {
                expect(eq(textAt(notifications.front().data, "key"), std::string("gain")));
                expect(eq(textAt(notifications.front().data, "level"), std::string("error")));
            }
        }
    };

    "an event that waits for room in the event stream is replaced by the next of its block, key and level, with the count"_test = [] {
        gr::Graph           flow;
        std::vector<Knobs*> knobs;
        for (std::size_t i = 0UZ; i < 5UZ; ++i) {
            knobs.push_back(std::addressof(flow.emplaceBlock<Knobs>()));
        }
        ParkedRun<multi_threaded> run(std::move(flow));
        run.subscribe();
        // raised before the run, the 20 reach the first delivery, which sends 16 and leaves the last 4 in the event queue
        for (Knobs* block : knobs) {
            for (const char* key : {"a", "b", "c", "d"}) {
                gr::settings::detail::settingsOf(*block).fail(key, "the device lost its lock");
            }
        }
        run.start();
        expect(fatal(waitUntil([&] { return run.plane.fromScheduler.streamReader().available() >= 16UZ; }))) << "the start's delivery filled no event stream";

        // the event stream holds what the host has not read, so a delivery before the read only replaces the waiting
        // event, and one after it sends the event it replaced
        const std::string lastBlock(knobs.back()->unique_name);
        gr::settings::detail::settingsOf(*knobs.back()).fail("d", "the device lost its lock again");
        run.plane.read();
        gr::settings::detail::settingsOf(*knobs.front()).fail("a", "a later failure"); // a delivery once the host has read
        const auto lastKeyEvents = [&] {
            std::vector<gr::Message> events;
            std::ranges::copy_if(run.plane.received, std::back_inserter(events), [&lastBlock](const gr::Message& message) { return message.cmd == gr::message::Command::Notify && message.endpoint == gr::block::property::kSettingsNotification && message.data.has_value() && textAt(*message.data, "block") == lastBlock && textAt(*message.data, "key") == "d"; });
            return events;
        };
        expect(fatal(waitUntil([&] {
            run.plane.read();
            return std::ranges::any_of(run.plane.received, [](const gr::Message& message) { return message.data.has_value() && textAt(*message.data, "reason") == "a later failure"; });
        }))) << "the delivery after the read sent nothing";
        const std::vector<gr::Message> events = lastKeyEvents();
        expect(fatal(eq(events.size(), 1UZ))) << "the waiting event was not replaced";
        expect(eq(textAt(*events.front().data, "reason"), std::string("the device lost its lock again")));
        expect(eq(events.front().data->at("replaced").value_or(std::uint64_t{0U}), std::uint64_t{1U})) << "the event does not count the one it replaced";
    };
};

const suite<"the runtime's runs report their settings"> runTests = [] {
    "Runtime::resume() returns the resume's values, a failed apply among them, and the graph runs on"_test = [] {
        auto  gainBlock   = std::make_shared<gr::BlockWrapper<Gain>>();
        auto  sourceBlock = std::make_shared<gr::BlockWrapper<Ones>>();
        Gain& gain        = gainBlock->blockRef();
        gain.failAbove    = 10.f;
        gr::RuntimeGraph                                       graph;
        const std::expected<gr::BlockHandle, gr::RuntimeError> source = graph.add(sourceBlock);
        const std::expected<gr::BlockHandle, gr::RuntimeError> handle = graph.add(gainBlock);
        const std::expected<gr::BlockHandle, gr::RuntimeError> sink   = graph.add(std::make_shared<gr::BlockWrapper<Record>>());
        expect(fatal(source.has_value() && handle.has_value() && sink.has_value()));
        expect(fatal(graph.connect(*source, "out", *handle, "in").has_value()));
        expect(fatal(graph.connect(*handle, "out", *sink, "in").has_value()));
        std::expected<gr::Runtime, gr::RuntimeError> runtime = gr::Runtime::create(std::move(graph), "gr::scheduler::Simple<multi_threaded>");
        expect(fatal(runtime.has_value())) << (runtime ? std::string{} : runtime.error().message);
        expect(fatal(runtime->start().has_value()));

        const std::expected<Values, gr::RuntimeError> notPaused = runtime->resume();
        expect(fatal(!notPaused.has_value())) << "a running graph resumed";
        expect(notPaused.error().rejected.empty()) << gr::settings::describeRejected(notPaused.error().rejected);
        expect(notPaused.error().message.contains("not paused")) << notPaused.error().message;

        expect(fatal(runtime->pause().has_value()));
        expect(runtime->state() == gr::Runtime::State::Paused);
        expect(fatal(gain.set(property_map{{"gain", 20.f}, {"code", std::string("D")}}, gr::settings::noWait).has_value()));
        const std::expected<Values, gr::RuntimeError> resumed = runtime->resume();
        expect(fatal(resumed.has_value())) << (resumed ? std::string{} : resumed.error().message);
        const std::string gainKey = std::format("{}.gain", handle->uniqueName());
        expect(fatal(resumed->contains(gainKey))) << textOf(*resumed);
        expect(resumed->at(gainKey).state == Entry::State::failed);
        expect(resumed->at(gainKey).reason.contains("refuses")) << resumed->at(gainKey).reason;
        const std::string codeKey = std::format("{}.code", handle->uniqueName());
        expect(fatal(resumed->contains(codeKey))) << "the failed gain took back the code of its batch";
        expect(resumed->at(codeKey).state == Entry::State::failed);
        expect(resumed->at(codeKey).reason.starts_with("gain: ")) << resumed->at(codeKey).reason;
        expect(runtime->state() == gr::Runtime::State::Running);
        sourceBlock->blockRef().finish = true;
        runtime->stop();
    };
};

} // namespace qa_settings_messages
