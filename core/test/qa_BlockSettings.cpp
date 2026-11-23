#include <boost/ut.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/Settings.hpp>

#include "settings_utils.hpp"

namespace qa_block_settings {

using namespace boost::ut;
using namespace std::chrono_literals;
using gr::property_map;
using gr::settings::Rejected;
using gr::settings::Rejection;
using gr::settings::Values;
using gr::settings::detail::BlockState;
using gr::testing::CerrCapture;
using PmtValue = gr::pmt::Value;
using Entry    = gr::settings::Value;

struct FakeGraph : gr::settings::detail::GraphLink {
    std::size_t connected = 0UZ; // the ports of each collection below this index hold an edge
    int         refreshes = 0;

    std::optional<std::string> edgeAtOrPast(std::string_view collection, std::size_t count) const override { return count < connected ? std::optional<std::string>(std::format("{}#{}", collection, count)) : std::nullopt; }
    void                       refreshPorts() override { ++refreshes; }
};

// a scheduler as a block's settings see it, which drops the notifications pushed into it
struct FakeScheduler : gr::settings::detail::SchedulerLink {
    std::optional<gr::settings::NotificationLevel> inherited{};
    std::chrono::milliseconds                      timeout{1000};

    void                                           wake() override {}
    void                                           push(gr::settings::Notification) override {}
    std::optional<gr::settings::NotificationLevel> level() const override { return inherited; }
    std::chrono::milliseconds                      defaultTimeout() const override { return timeout; }
};

// a scheduler at level info whose delivery prints each notification at once, as the default reader prints
struct InfoScheduler : FakeScheduler {
    InfoScheduler() { inherited = gr::settings::NotificationLevel::info; }

    void push(gr::settings::Notification notification) override { gr::settings::detail::printNotification(notification); }
};

struct Plain : gr::Block<Plain> {
    std::vector<gr::PortIn<float>> inputs{2UZ};

    struct Settings {
        gr::Annotated<float, gr::Limits<gr::Min<0.f>, gr::Max<50.f>>> gain       = 1.f;
        double                                                        ppm        = 0.0;
        std::int32_t                                                  a          = 0;
        std::int32_t                                                  b          = 0;
        std::vector<float>                                            taps       = {1.f};
        bool                                                          enabled    = true;
        gr::Annotated<gr::Size_t, gr::StoppedOnly>                    burst_size = 16U;
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">>         n_inputs   = 2U;

        GR_MAKE_REFLECTABLE(Settings, gain, ppm, a, b, taps, enabled, burst_size, n_inputs);
    } settings;

    struct Status {
        float level = 0.f;

        GR_MAKE_REFLECTABLE(Status, level);
    } status;

    GR_MAKE_REFLECTABLE(Plain, inputs, settings, status);

    int                      applyCalls = 0;
    int                      resetCalls = 0;
    std::vector<std::string> lastChanged{}; // the settings the hook's last call found changed from `old`
    std::string              failKey{};     // the hook fails this setting when `failWhen` changed, else when it changed
    std::string              failWhen{};
    bool                     roundGain     = false;
    bool                     publishInHook = false; // the hook publishes the gain and the ppm when the gain changed
    bool                     deriveB       = false;
    bool                     readAWhenA    = false;
    std::optional<float>     assignGain{}; // the hook assigns this gain when `assignGainWhen` changed
    std::string              assignGainWhen = "gain";
    std::vector<bool>        given{}; // the hook's isGiven for `a`, `b` and `ppm`, at its last call

    std::optional<std::expected<std::int32_t, Rejected>> ownRead{}; // the hook's read of its own block

    explicit Plain(property_map init = {}) : gr::Block<Plain>(std::move(init)) {}

    gr::work::Status processBulk(auto& inSpans) {
        for (auto& inSpan : inSpans) {
            std::ignore = inSpan.consume(inSpan.size());
        }
        return gr::work::Status::OK;
    }

    // assigns `b` and the gain where the test asks it to, to pin how core takes a value the hook writes
    void applySettings(Settings& s, const Settings& old) {
        ++applyCalls;
        lastChanged        = changedFrom(old);
        given              = {this->isGiven(settings.a), this->isGiven(settings.b), this->isGiven(settings.ppm)};
        const auto changed = [this](std::string_view key) { return std::ranges::contains(lastChanged, key); };
        if (publishInHook && changed("gain")) {
            this->publish("gain", PmtValue(7.f), "the device runs 7");
            this->publish("ppm", PmtValue(7.0), "the device runs 7");
        }
        if (roundGain && changed("gain")) {
            s.gain = std::round(s.gain.value);
        }
        if (deriveB && changed("a")) {
            s.b = s.a * 2;
        }
        if (readAWhenA && changed("a")) {
            ownRead = this->get<std::int32_t>("a");
        }
        if (assignGain && changed(assignGainWhen)) {
            s.gain = *assignGain;
        }
        if (!failKey.empty() && changed(failWhen.empty() ? failKey : failWhen)) {
            this->fail(failKey, "the device refuses it");
        }
    }

    [[nodiscard]] std::vector<std::string> changedFrom(const Settings& old) const {
        std::vector<std::string> names;
        const auto               note = [&names](std::string_view key, bool moved) {
            if (moved) {
                names.emplace_back(key);
            }
        };
        note("a", settings.a != old.a);
        note("b", settings.b != old.b);
        note("burst_size", settings.burst_size.value != old.burst_size.value);
        note("enabled", settings.enabled != old.enabled);
        note("gain", settings.gain.value != old.gain.value);
        note("n_inputs", settings.n_inputs.value != old.n_inputs.value);
        note("ppm", settings.ppm != old.ppm);
        note("taps", settings.taps != old.taps);
        return names;
    }

    void reset() { ++resetCalls; }
};

struct OldHook {
    void settingsChanged(const property_map&, const property_map&) {}
};
struct TemplatedOldHook {
    template<typename T>
    void settingsChanged(const T&, const T&) {}
};
struct MutableCheck {
    struct Settings {
        float gain = 1.f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(MutableCheck, settings);

    std::optional<gr::Refused> checkSettings(const Settings&) { return {}; }
};
struct FinalOldHook final {
    void settingsChanged(const property_map&, const property_map&) {}
};

static_assert(gr::settings::detail::NamesSettingsChanged<OldHook>);
static_assert(gr::settings::detail::NamesSettingsChanged<TemplatedOldHook>);
static_assert(gr::settings::detail::NamesCheckSettings<MutableCheck> && !gr::settings::HasSettingsCheck<MutableCheck>);
static_assert(!gr::settings::detail::NamesSettingsChanged<Plain> && gr::settings::HasSettingsApply<Plain>);
static_assert(gr::settings::detail::NamesSettingsChanged<FinalOldHook>, "a final block type with the older hook is refused");

// a block alone, whose settings a case drives through the framework's calls in place of a graph and a scheduler
template<typename TBlock>
struct Fixture {
    TBlock            block;
    gr::SettingsBase& settings = gr::settings::detail::settingsOf(block);

    explicit Fixture(property_map constructedWith = {}) : block(std::move(constructedWith)) {}
};

[[nodiscard]] bool rejectedNames(const std::expected<Values, Rejected>& result, std::string_view key) {
    return !result.has_value() && std::ranges::any_of(result.error(), [&](const Rejection& entry) { return entry.key == key; });
}

// the reason the result gives for a key whose apply failed, or nothing
[[nodiscard]] std::optional<std::string> failedReason(const std::expected<Values, Rejected>& result, std::string_view key) {
    if (!result.has_value()) {
        return std::nullopt;
    }
    const auto it = result->find(key);
    return it != result->end() && it->second.isFailed() ? std::optional(it->second.reason) : std::nullopt;
}

[[nodiscard]] bool failedNames(const std::expected<Values, Rejected>& result, std::string_view key) { return failedReason(result, key).has_value(); }

[[nodiscard]] std::expected<Values, Rejected> setOne(gr::SettingsBase& settings, std::string_view key, PmtValue value, gr::settings::Timeout timeout = std::nullopt) { return settings.set(key, std::move(value), timeout); }

// the wait of a call that a case ends by an apply or a stop, far beyond the time any of them takes
constexpr std::chrono::milliseconds kLongWait{60000};

// the worker's side: applies until the block's hook has run `calls` times
template<typename TBlock>
void applyUntilHookCalls(Fixture<TBlock>& fixture, int calls) {
    while (fixture.block.applyCalls < calls) {
        std::ignore = gr::testing::applyStagedForTest(fixture.settings);
        std::this_thread::yield();
    }
}

const suite<"BlockSettings: the check"> checkTests = [] {
    "a call that fails the check takes no key"_test = [] {
        Fixture<Plain> fixture;
        expect(!fixture.settings.set(property_map{{"ppm", 9.0}, {"rx_gain", 1.0}}).has_value());
        expect(eq(fixture.block.settings.ppm, 0.0));
    };

    "check refuses as set would and stores nothing"_test = [] {
        Fixture<Plain> fixture;
        const auto     refused = fixture.settings.check(property_map{{"gain", 99.f}});
        expect(fatal(!refused.has_value()));
        expect(eq(refused.error().front().key, std::string("gain")));
        expect(fixture.settings.check(property_map{{"gain", 5.f}}).has_value());
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 1.f));
        expect(!fixture.settings.savedValues().contains("gain"));
    };

    "a running block refuses a changed port count and keeps its ports"_test = [] {
        Fixture<Plain> fixture;
        fixture.block.init(std::make_shared<gr::Sequence>());
        expect(fatal(fixture.block.changeStateTo(gr::lifecycle::State::RUNNING).has_value()));
        const auto refused = fixture.block.set("n_inputs", 3U, gr::settings::noWait);
        expect(fatal(rejectedNames(refused, "n_inputs")));
        expect(eq(refused.error().front().reason, std::string("not allowed while running")));
        expect(eq(fixture.block.settings.n_inputs.value, 2U));
        expect(eq(fixture.block.inputs.size(), 2UZ));
        expect(fatal(fixture.block.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()));
        expect(fatal(fixture.block.changeStateTo(gr::lifecycle::State::STOPPED).has_value()));
    };
};

const suite<"BlockSettings: the apply"> applyTests = [] {
    "a block no graph holds applies at the call"_test = [] {
        Fixture<Plain> fixture(property_map{{"a", 5}});
        const auto     result = setOne(fixture.settings, "b", 7);
        expect(fatal(result.has_value()));
        expect(result->empty()) << "every key is in force as sent";
        expect(eq(fixture.block.settings.a, 5));
        expect(eq(fixture.block.settings.b, 7));
        expect(eq(fixture.block.applyCalls, 2)) << "INIT and the call";
    };

    "two calls before one apply apply together"_test = [] {
        Fixture<Plain> fixture;
        FakeGraph      graph;
        fixture.settings.attachGraph(&graph);
        expect(fixture.settings.check({}).has_value());
        expect(setOne(fixture.settings, "a", 1).has_value());
        expect(setOne(fixture.settings, "b", 2).has_value());
        expect(eq(fixture.block.applyCalls, 1)) << "a stopped block a graph holds keeps the calls pending";
        expect(gr::testing::applyStagedForTest(fixture.settings).empty());
        expect(eq(fixture.block.applyCalls, 2));
        expect(fixture.block.lastChanged == std::vector<std::string>{"a", "b"});
    };

    "a key the hook fails takes back the call's other keys, the value the hook assigned among them, each failed naming it"_test = [] {
        Fixture<Plain> fixture;
        expect(fixture.settings.check({}).has_value());
        fixture.block.failKey   = "ppm";
        fixture.block.roundGain = true;
        const auto result       = fixture.settings.set(property_map{{"gain", 2.6f}, {"ppm", 3.0}});
        expect(fatal(result.has_value())) << "a failed key leaves the call's result whole";
        expect(eq(failedReason(result, "ppm").value_or(""), std::string("the device refuses it")));
        expect(eq(failedReason(result, "gain").value_or(""), std::string("ppm: the device refuses it"))) << gr::testing::textOf(result);
        expect(eq(fixture.block.settings.gain.value, 1.f)) << "the field takes back its value before the batch, not the one the hook assigned";
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 1.f));
        expect(!fixture.settings.savedValues().contains("gain")) << "a saved graph keeps a key of the failed batch";
    };

    "a setting or status value the hook fails outside its batch takes back the key the call changed, failed under that name"_test = [] {
        for (const std::string otherKey : {"ppm", "level"}) {
            InfoScheduler  scheduler;
            Fixture<Plain> fixture;
            fixture.settings.attachScheduler(&scheduler);
            expect(fixture.settings.check({}).has_value());
            fixture.block.failKey  = otherKey;
            fixture.block.failWhen = "gain";
            CerrCapture       captured;
            const auto        result = setOne(fixture.settings, "gain", 5.f);
            const std::string reason = std::format("{}: the device refuses it", otherKey);
            expect(fatal(result.has_value())) << otherKey;
            expect(eq(result->size(), 1UZ)) << gr::testing::textOf(result);
            expect(eq(failedReason(result, "gain").value_or(""), reason));
            expect(eq(fixture.block.settings.gain.value, 1.f)) << "the field takes back its earlier value";
            expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 1.f)) << "in force takes back its earlier value";
            expect(eq(captured.lines(std::format("failed 'gain': {}", reason)), 1UZ)) << captured.str();
            expect(eq(captured.lines(std::format("'{}'", otherKey)), 0UZ)) << captured.str();
            expect(eq(captured.lines("changed 'gain'"), 0UZ)) << captured.str();
            expect(!fixture.settings.savedValues().contains("gain"));
            expect(!fixture.settings.savedValues().contains("gain"));

            fixture.block.failKey.clear();
            const auto again = setOne(fixture.settings, "gain", 5.f);
            expect(fatal(again.has_value()));
            expect(again->empty()) << "a second call takes: " << gr::testing::textOf(again);
            expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 5.f));
        }
    };

    "a value the hook assigns outside the key's limits fails the key, which takes back its earlier value"_test = [] {
        Fixture<Plain> fixture;
        expect(fixture.settings.check({}).has_value());
        fixture.block.assignGain = 60.f;
        const auto        result = setOne(fixture.settings, "gain", 5.f);
        const std::string reason = failedReason(result, "gain").value_or("");
        expect(reason.starts_with("out of range") && reason.ends_with(": 60 (assigned by the block)")) << reason;
        expect(eq(fixture.block.settings.gain.value, 1.f));
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 1.f));
        expect(!fixture.settings.savedValues().contains("gain"));

        fixture.block.assignGain = 40.f;
        const auto inside        = setOne(fixture.settings, "gain", 5.f);
        expect(fatal(inside.has_value()));
        expect(inside->contains("gain") && inside->at("gain").isValue()) << "a value inside the limits is the one a host reads";
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 40.f));

        fixture.block.assignGain = 60.f;
        const auto batch         = fixture.settings.set(property_map{{"gain", 5.f}, {"ppm", 3.0}});
        expect(failedReason(batch, "ppm").value_or("").starts_with("gain: out of range")) << "the batch's other key: " << gr::testing::textOf(batch);
    };

    "an apply notifies each key it changed at info, one the hook assigned among them"_test = [] {
        InfoScheduler  scheduler;
        Fixture<Plain> fixture;
        fixture.settings.attachScheduler(&scheduler);
        fixture.block.roundGain = true;
        fixture.block.deriveB   = true;
        expect(fixture.settings.check({}).has_value());
        CerrCapture captured;
        expect(fixture.settings.set(property_map{{"gain", 2.4f}, {"ppm", 3.0}, {"a", 4}}).has_value());
        expect(eq(captured.lines("changed 'gain'"), 1UZ)) << "a key of the batch the hook assigned: " << captured.str();
        expect(eq(captured.lines("changed 'ppm'"), 1UZ));
        expect(eq(captured.lines("changed 'a'"), 1UZ));
        expect(eq(captured.lines("changed 'b'"), 1UZ)) << "a setting the hook assigns from another: " << captured.str();
        expect(eq(fixture.settings.get<std::int32_t>("b").value_or(0), 8)) << "a read returns the value the hook assigned";
        expect(eq(captured.lines(std::string(fixture.block.unique_name)), 4UZ));
    };

    "a value the hook assigns to a key of its batch comes back in place of the value sent"_test = [] {
        Fixture<Plain> fixture;
        fixture.block.roundGain = true;
        const auto result       = setOne(fixture.settings, "gain", 2.4f);
        expect(fatal(result.has_value()));
        const Entry& entry = result->at("gain");
        expect(entry.isValue());
        expect(eq(entry.as<float>().value_or(0.f), 2.f));
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 2.f));
    };

    "a publish during the apply changes no key and notifies one failure for each, telling the block to assign"_test = [] {
        InfoScheduler  scheduler;
        Fixture<Plain> fixture;
        fixture.settings.attachScheduler(&scheduler);
        fixture.block.publishInHook = true;
        expect(fixture.settings.check({}).has_value());
        CerrCapture captured;
        const auto  result = setOne(fixture.settings, "gain", 3.f);
        expect(fatal(result.has_value()));
        expect(result->empty()) << "the gain sent is in force: " << gr::testing::textOf(result);
        expect(eq(fixture.settings.get<float>("gain").value_or(0.f), 3.f)) << "a key of the batch keeps the value sent";
        expect(eq(fixture.settings.get<double>("ppm").value_or(-1.0), 0.0)) << "a key outside the batch keeps its value";
        expect(fixture.settings.get("gain").value().reason.empty());
        const std::string_view refusal = "publish not allowed in applySettings()";
        expect(eq(captured.lines(std::format("failed 'gain': {}", refusal)), 1UZ)) << captured.str();
        expect(eq(captured.lines(std::format("failed 'ppm': {}", refusal)), 1UZ)) << captured.str();
        expect(eq(captured.lines("the device runs 7"), 0UZ)) << captured.str();
        expect(eq(captured.lines("changed 'gain'"), 1UZ)) << captured.str();
    };

    "a settings hook's get on its own block reads the batch's value, at the setup as after it"_test = [] {
        for (const bool atInit : {true, false}) {
            Fixture<Plain> fixture(atInit ? property_map{{"a", 5}} : property_map{});
            fixture.block.readAWhenA = atInit;
            expect(fixture.settings.check({}).has_value());
            if (!atInit) {
                fixture.block.readAWhenA = true;
                expect(setOne(fixture.settings, "a", 5).has_value());
            }
            expect(fatal(fixture.block.ownRead.has_value())) << atInit;
            expect(eq(fixture.block.ownRead->value_or(0), 5)) << "get on the own thread reads" << atInit;
        }
    };

    "a save holds the keys a caller gave, not a value the hook derived"_test = [] {
        Fixture<Plain> fixture;
        expect(fatal(fixture.settings.check({}).has_value()));
        fixture.block.deriveB = true;
        expect(fatal(setOne(fixture.settings, "a", 3).has_value()));
        expect(fatal(eq(fixture.settings.get<std::int32_t>("b").value_or(0), 6))) << "the hook derives no value";
        const property_map saved = fixture.settings.savedValues();
        expect(saved.contains("a")) << "a save leaves out a key a caller gave";
        expect(!saved.contains("b")) << "a save holds a value the hook derived";
    };

    "a settings hook reads a value given at construction or by a set as given, even at the default, and a default as not given"_test = [] {
        Fixture<Plain> fixture(property_map{{"a", 5}});
        expect(fatal(fixture.settings.check({}).has_value()));
        expect(fixture.block.given == std::vector<bool>{true, false, false}) << "at the setup";
        expect(fatal(fixture.settings.set(property_map{{"b", 0}, {"enabled", false}}).has_value()));
        expect(eq(fixture.block.applyCalls, 2));
        expect(fixture.block.given == std::vector<bool>{true, true, false}) << "a set of the default value is given";
    };
};

const suite<"BlockSettings: waiting calls"> waitTests = [] {
    "noWait and a negative timeout answer pending on a running block until its next work call, in every form"_test = [] {
        Fixture<Plain> fixture;
        expect(fixture.settings.check({}).has_value());
        fixture.settings.moveState(BlockState::running);
        const Values                                           read{{"gain", Entry{.value = PmtValue(5.f)}}};
        const std::array<std::expected<Values, Rejected>, 3UZ> results{
            fixture.settings.set(property_map{{"gain", 5.f}}, gr::settings::noWait),
            fixture.settings.set(gr::settings::heldValues(read), gr::settings::noWait),
            fixture.settings.set("gain", PmtValue(5.f), -1ms),
        };
        for (const std::expected<Values, Rejected>& result : results) {
            expect(fatal(result.has_value()));
            expect(result->at("gain") == Entry{.state = Entry::State::pending, .value = {}, .reason = std::string(gr::settings::kPendingOnWorker)}) << "a call that does not wait names no timeout";
        }
    };

    "a deadline ends a wait with timeout, and a stop with not running"_test = [] {
        Fixture<Plain> fixture;
        expect(fixture.settings.check({}).has_value());
        fixture.settings.moveState(BlockState::running);
        const std::expected<Values, Rejected> timedOut = setOne(fixture.settings, "gain", 3.f, 20ms); // no work call applies it
        expect(fatal(timedOut.has_value()));
        expect(timedOut->at("gain").reason == gr::settings::kPendingTimeout);
        applyUntilHookCalls(fixture, 2);
        expect(fatal(!fixture.settings.hasWork()));
        std::expected<Values, Rejected> stopped;
        std::thread                     second([&] { stopped = setOne(fixture.settings, "gain", 4.f, kLongWait); });
        while (!fixture.settings.hasWork()) { // the call merged its key, and waits
            std::this_thread::yield();
        }
        fixture.settings.moveState(BlockState::stopped);
        second.join();
        expect(fatal(stopped.has_value()));
        expect(stopped->at("gain").reason == gr::settings::kPendingNotRunning);
    };

    "a call that names no timeout waits the link's default, else one second"_test = [] {
        Fixture<Plain> fixture;
        expect(fixture.settings.check({}).has_value());
        fixture.settings.moveState(BlockState::running);
        const auto alone = std::chrono::steady_clock::now();
        const auto first = setOne(fixture.settings, "gain", 2.f);
        expect(std::chrono::steady_clock::now() - alone >= gr::settings::kDefaultTimeout);
        expect(fatal(first.has_value()));
        expect(first->at("gain").reason == gr::settings::kPendingTimeout);
        FakeScheduler scheduler;
        scheduler.timeout = 1200ms;
        fixture.settings.attachScheduler(&scheduler);
        const auto linked = std::chrono::steady_clock::now();
        const auto second = setOne(fixture.settings, "gain", 3.f);
        expect(std::chrono::steady_clock::now() - linked >= 1200ms);
        expect(fatal(second.has_value()));
        expect(second->at("gain").reason == gr::settings::kPendingTimeout);
    };
};

const suite<"BlockSettings: reading"> readTests = [] {
    "a read before INIT gives the constructed values and runs no hook"_test = [] {
        Fixture<Plain> fixture(property_map{{"a", 5}});
        expect(eq(fixture.settings.get<std::int32_t>("a").value_or(0), 5));
        expect(eq(fixture.block.settings.a, 0));
        expect(eq(fixture.block.applyCalls, 0));
    };
};

const suite<"BlockSettings: a moved block"> moveTests = [] {
    "the settings move with their block to a new owner"_test = [] {
        Plain     first(property_map{{"a", 5}});
        FakeGraph graph;
        gr::settings::detail::settingsOf(first).attachGraph(&graph);
        expect(first.check({}).has_value());
        expect(setOne(gr::settings::detail::settingsOf(first), "b", 7).has_value());
        Plain             second = std::move(first);
        gr::SettingsBase& moved  = gr::settings::detail::settingsOf(second);
        expect(eq(moved.get<std::int32_t>("b").value_or(0), 7)) << "the waiting value moves";
        const property_map saved = moved.savedValues();
        expect(saved.contains("a") && saved.contains("b"));
        expect(gr::testing::applyStagedForTest(moved).empty());
        expect(eq(second.settings.b, 7));
        expect(eq(first.settings.b, 0)) << "the apply writes the new owner's field";
        expect(eq(second.applyCalls, 2));
        expect(setOne(moved, "b", 8).has_value());
        expect(gr::testing::applyStagedForTest(moved).empty());
        expect(eq(second.settings.b, 8));
    };
};

const suite<"BlockSettings: reset"> resetTests = [] {
    "a reset is a set of the stored defaults, then one reset hook"_test = [] {
        Fixture<Plain> fixture;
        expect(setOne(fixture.settings, "gain", 5.f).has_value());
        const int calls = fixture.block.applyCalls;
        expect(fixture.settings.resetDefaults().has_value());
        expect(eq(fixture.block.applyCalls, calls + 1));
        expect(eq(fixture.block.resetCalls, 1));
        expect(eq(fixture.block.settings.gain.value, 1.f));
        expect(fixture.settings.savedValues().contains("gain"));
        expect(fixture.settings.resetDefaults().has_value());
        expect(eq(fixture.block.applyCalls, calls + 1)) << "a reset that changes nothing calls no apply hook";
        expect(eq(fixture.block.resetCalls, 2));
    };

    "a reset returns the values in force when the initialization ended, the constructed ones among them"_test = [] {
        Fixture<Plain> fixture({{"gain", 5.f}});
        expect(setOne(fixture.settings, "gain", 7.f).has_value());
        expect(fixture.settings.resetDefaults().has_value());
        expect(eq(fixture.block.settings.gain.value, 5.f));
    };
};

} // namespace qa_block_settings
