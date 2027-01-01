#include <boost/ut.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Runtime.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/YamlPmt.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "build_configure.hpp"
#include "settings_utils.hpp"

/**
 * A graph built and run through gr::Runtime by name, against the same graph built with the typed API. Every writable
 * member is settable through the erased path, and the two arms deliver identical samples and tags.
 *
 * gnuradio4-core carries no standard block library. The blocks are defined and registered here.
 */

namespace qa_runtime {

using namespace gr;
using boost::ut::expect;

struct TagRecord {
    std::size_t  index{};
    property_map map{};
};

struct Collected {
    std::vector<float>     samples;
    std::vector<TagRecord> tags;
};

inline std::mutex& collectorMutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::map<std::string, Collected>& collector() {
    static std::map<std::string, Collected> collected;
    return collected;
}

inline std::map<std::string, std::size_t>& counted() {
    static std::map<std::string, std::size_t> nCounted;
    return nCounted;
}

inline Collected takeCollected(const std::string& sinkName) {
    std::lock_guard guard(collectorMutex());
    auto            entry = collector().find(sinkName);
    if (entry == collector().end()) {
        return {};
    }
    Collected result = std::move(entry->second);
    collector().erase(entry);
    return result;
}

inline std::string messageOf(const auto& expected) {
    if (expected.has_value()) {
        return {};
    }
    if constexpr (std::same_as<std::remove_cvref_t<decltype(expected.error())>, gr::settings::Rejected>) {
        return gr::settings::describeRejected(expected.error());
    } else {
        return expected.error().message;
    }
}

/// whether `refused` is the one entry `<unique name>.<key>` with `reason`, the unique name of a block of type `typeName`,
/// `<typeName>#<number>`
inline bool isUniqueEntry(const gr::settings::Rejected& refused, std::string_view typeName, std::string_view key, std::string_view reason) {
    if (refused.size() != 1UZ || refused.front().reason != reason) {
        return false;
    }
    const std::string      prefix = std::format("{}#", typeName);
    const std::string_view named  = refused.front().key;
    if (!named.starts_with(prefix)) {
        return false;
    }
    const std::string_view numbered = named.substr(prefix.size());
    const std::size_t      dot      = numbered.find('.');
    return dot != std::string_view::npos && dot > 0UZ && numbered.substr(dot + 1UZ) == key && std::ranges::all_of(numbered.substr(0UZ, dot), [](char c) { return c >= '0' && c <= '9'; });
}

/// counts up from zero and tags every `tag_every` samples. Both arms see one deterministic stream.
struct RampSource : Block<RampSource> {
    PortOut<float> out;

    struct Settings {
        Annotated<gr::Size_t, Doc<"samples to emit before finishing">>            n_samples = 4096U;
        Annotated<gr::Size_t, Doc<"tag period in samples, 0 to disable tagging">> tag_every = 512U;

        GR_MAKE_REFLECTABLE(Settings, n_samples, tag_every);
    } settings;

    GR_MAKE_REFLECTABLE(RampSource, out, settings);

    gr::Size_t emitted = 0U;

    explicit RampSource(property_map init = {}) : Block<RampSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        if (emitted >= settings.n_samples) {
            outSpan.publish(0UZ);
            return work::Status::DONE;
        }
        const std::size_t n = std::min(outSpan.size(), static_cast<std::size_t>(settings.n_samples - emitted));
        if (n == 0UZ) {
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < n; ++i) {
            const gr::Size_t index = emitted + static_cast<gr::Size_t>(i);
            outSpan[i]             = static_cast<float>(index);
            if (settings.tag_every > 0U && index % settings.tag_every == 0U) {
                outSpan.publishTag(property_map{{"trigger_name", std::format("t{}", index)}}, i);
            }
        }
        emitted += static_cast<gr::Size_t>(n);
        outSpan.publish(n);
        return work::Status::OK;
    }
};

struct Scale : Block<Scale> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float>              gain    = 1.0f;
        Annotated<std::string>        label   = "scale";
        Annotated<bool>               enabled = true;
        Annotated<std::vector<float>> taps    = std::vector<float>{1.0f};

        GR_MAKE_REFLECTABLE(Settings, gain, label, enabled, taps);
    } settings;

    GR_MAKE_REFLECTABLE(Scale, in, out, settings);

    explicit Scale(property_map init = {}) : Block<Scale>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return settings.enabled ? value * settings.gain : value; }
};

/// the shape of a multi-input arithmetic block, whose inputs are one collection port addressed as "in#0"
struct SumInputs : Block<SumInputs> {
    std::vector<PortIn<float>> in;
    PortOut<float>             out;

    struct Settings {
        Annotated<gr::Size_t, Limits<Min<1U>, Max<8U>>, PortCountFor<"in">> n_inputs = 2U;

        GR_MAKE_REFLECTABLE(Settings, n_inputs);
    } settings;

    GR_MAKE_REFLECTABLE(SumInputs, in, out, settings);

    explicit SumInputs(property_map init = {}) : Block<SumInputs>(std::move(init)) { in.resize(settings.n_inputs); }

    void applySettings(const Settings& s) { in.resize(s.n_inputs); }

    template<InputSpanLike TInSpan>
    work::Status processBulk(const std::span<TInSpan>& inSpans, OutputSpanLike auto& outSpan) const {
        std::copy(inSpans[0].begin(), inSpans[0].end(), outSpan.begin());
        for (std::size_t port = 1UZ; port < inSpans.size(); ++port) {
            std::transform(outSpan.begin(), outSpan.end(), inSpans[port].begin(), outSpan.begin(), std::plus<float>{});
        }
        return work::Status::OK;
    }
};

struct RecordingSink : Block<RecordingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(RecordingSink, in);

    explicit RecordingSink(property_map init = {}) : Block<RecordingSink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            Collected&      collected = collector()[std::string(this->name)];
            collected.samples.insert(collected.samples.end(), inSpan.begin(), inSpan.begin() + static_cast<std::ptrdiff_t>(n));
            for (const Tag& tag : inSpan.rawTags) {
                collected.tags.push_back(TagRecord{tag.index, tag.map});
            }
        }
        inSpan.consumeTags(n);
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// publishes zeros until the run is stopped
struct EndlessSource : Block<EndlessSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndlessSource, out);

    explicit EndlessSource(property_map init = {}) : Block<EndlessSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        std::fill(outSpan.begin(), outSpan.end(), 0.0f);
        outSpan.publish(outSpan.size());
        return work::Status::OK;
    }
};

/// counts the samples it consumes and keeps none. An endless source can feed it for a whole case.
struct CountingSink : Block<CountingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    explicit CountingSink(property_map init = {}) : Block<CountingSink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            counted()[std::string(this->name)] += n;
        }
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// counts the samples it consumes in a status value, which the block writes while it runs
struct TallySink : Block<TallySink> {
    PortIn<float> in;

    struct Status {
        Annotated<gr::Size_t, Doc<"samples consumed">> n_consumed = 0U;

        GR_MAKE_REFLECTABLE(Status, n_consumed);
    } status;

    GR_MAKE_REFLECTABLE(TallySink, in, status);

    explicit TallySink(property_map init = {}) : Block<TallySink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        std::ignore         = inSpan.consume(n);
        status.n_consumed   = static_cast<gr::Size_t>(status.n_consumed.value + n); // the count its settings read
        return work::Status::OK;
    }
};

/// a message input, an optional asynchronous input that declares its sample counts, and an output
struct ControlledChunks : Block<ControlledChunks> {
    MsgPortIn                                                   control;
    PortIn<float, RequiredSamples<64U, 1024U>, Async, Optional> in;
    PortOut<float>                                              out;

    GR_MAKE_REFLECTABLE(ControlledChunks, control, in, out);

    work::Status processBulk(InputSpanLike auto&, OutputSpanLike auto&) { return work::Status::OK; }
};

/// a source whose start() throws. Every run of its graph fails.
struct FailingStartSource : Block<FailingStartSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(FailingStartSource, out);

    explicit FailingStartSource(property_map init = {}) : Block<FailingStartSource>(std::move(init)) {}

    void start() { throw gr::exception("the source refused to start"); }

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return work::Status::DONE;
    }
};

/// a source that reports an error on the message plane once and ends
struct ReportingSource : Block<ReportingSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(ReportingSource, out);

    explicit ReportingSource(property_map init = {}) : Block<ReportingSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        this->emitErrorMessage("processBulk", "the source reports a fault");
        outSpan.publish(0UZ);
        return work::Status::DONE;
    }
};

/// holds each GatedStopSink's stop() until a case opens it, for at most ten seconds, and counts the stops it held
struct StopGate {
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    isOpen = false;
    std::size_t             nStops = 0UZ;
};

inline StopGate& stopGate() {
    static StopGate gate;
    return gate;
}

/// counts the samples it consumes as CountingSink does, and its stop() returns only once stopGate() opens
struct GatedStopSink : Block<GatedStopSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(GatedStopSink, in);

    explicit GatedStopSink(property_map init = {}) : Block<GatedStopSink>(std::move(init)) {}

    void stop() {
        StopGate&        gate = stopGate();
        std::unique_lock lock(gate.mutex);
        ++gate.nStops;
        gate.changed.notify_all();
        std::ignore = gate.changed.wait_for(lock, std::chrono::seconds(10), [&gate] { return gate.isOpen; });
    }

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            counted()[std::string(this->name)] += n;
        }
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// lets a LatchedStartSource's start() return once a case opens it, for at most ten seconds
struct StartLatch {
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    entered = false;
    bool                    isOpen  = false;
};

inline StartLatch& startLatch() {
    static StartLatch latch;
    return latch;
}

/// an endless source whose start() returns only once startLatch() opens
struct LatchedStartSource : Block<LatchedStartSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(LatchedStartSource, out);

    explicit LatchedStartSource(property_map init = {}) : Block<LatchedStartSource>(std::move(init)) {}

    void start() {
        StartLatch&      latch = startLatch();
        std::unique_lock lock(latch.mutex);
        latch.entered = true;
        latch.changed.notify_all();
        std::ignore = latch.changed.wait_for(lock, std::chrono::seconds(10), [&latch] { return latch.isOpen; });
    }

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return work::Status::OK;
    }
};

/// closes startLatch(), then on its own thread asks the runtime's stop once a LatchedStartSource's start() has entered,
/// and opens the latch once the stop moved the runtime on from running or ten seconds have passed
inline std::thread stopDuringStart(gr::Runtime& runtime) {
    {
        StartLatch&     latch = startLatch();
        std::lock_guard lock(latch.mutex);
        latch.entered = false;
        latch.isOpen  = false;
    }
    return std::thread([&runtime] {
        using namespace std::chrono_literals;
        StartLatch& latch = startLatch();
        {
            std::unique_lock lock(latch.mutex);
            std::ignore = latch.changed.wait_for(lock, 10s, [&latch] { return latch.entered; });
        }
        std::ignore         = runtime.stopFor(0ns); // the request goes on on the runtime's own thread
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (runtime.state() == gr::Runtime::State::Running && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        std::lock_guard lock(latch.mutex);
        latch.isOpen = true;
        latch.changed.notify_all();
    });
}

/// a block without ports whose start() fails a gain above 10, which its device lacks, and which runs until stopped
struct GainCappedAtStart : Block<GainCappedAtStart> {
    struct Settings {
        float gain = 1.f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(GainCappedAtStart, settings);

    explicit GainCappedAtStart(property_map init = {}) : Block<GainCappedAtStart>(std::move(init)) {}

    void start() {
        if (settings.gain > 10.f) {
            this->fail("gain", "the device runs a gain of 10 at most");
        }
    }

    [[nodiscard]] work::Status processBulk() { return work::Status::OK; }
};

/// a block whose declared sample rate lies outside its limits, which is not ready until a `set` gives one
struct RateUnset : Block<RateUnset> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float, Limits<Min<1.f>, Max<1e7f>>> sample_rate = 0.f;

        GR_MAKE_REFLECTABLE(Settings, sample_rate);
    } settings;

    GR_MAKE_REFLECTABLE(RateUnset, in, out, settings);

    explicit RateUnset(property_map init = {}) : Block<RateUnset>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

/// a ramp through a `RateUnset` into a sink named `sinkName`, under a runtime
inline std::expected<gr::Runtime, gr::RuntimeError> rateUnsetChain(std::string_view sinkName, std::string& unsetName) {
    auto  flow   = std::make_unique<gr::Graph>();
    auto& source = flow->emplaceBlock<RampSource>({{"n_samples", gr::Size_t{16U}}});
    auto& unset  = flow->emplaceBlock<RateUnset>();
    auto& sink   = flow->emplaceBlock<RecordingSink>({{"name", std::string(sinkName)}});
    expect(flow->connect<"out", "in">(source, unset).has_value());
    expect(flow->connect<"out", "in">(unset, sink).has_value());
    unsetName = std::string(unset.unique_name);
    return Runtime::create(RuntimeGraph::adopt(std::move(flow), {}));
}

inline void registerTestBlocks() {
    static const bool registered = [] {
        BlockRegistry& registry = globalBlockRegistry();
        return registry.insert<RampSource>("=qa::RampSource") && registry.insert<Scale>("=qa::Scale")                                        //
               && registry.insert<RecordingSink>("=qa::RecordingSink") && registry.insert<SumInputs>("=qa::SumInputs")                       //
               && registry.insert<EndlessSource>("=qa::EndlessSource") && registry.insert<CountingSink>("=qa::CountingSink")                 //
               && registry.insert<FailingStartSource>("=qa::FailingStartSource") && registry.insert<TallySink>("=qa::TallySink")             //
               && registry.insert<ReportingSource>("=qa::ReportingSource") && registry.insert<LatchedStartSource>("=qa::LatchedStartSource") //
               && registry.insert<GainCappedAtStart>("=qa::GainCappedAtStart");
    }();
    expect(registered) << "the test blocks must reach the global registry";
}

/// the same three-block chain, built with the typed API
inline gr::Graph typedChain(std::string_view sinkName, gr::Size_t nSamples, float gain) {
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", nSamples}});
    auto&     scale  = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", gain}});
    auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string(sinkName)}});
    expect(flow.connect<"out", "in">(source, scale).has_value());
    expect(flow.connect<"out", "in">(scale, sink).has_value());
    return flow;
}

inline void runTyped(gr::Graph&& flow) {
    gr::scheduler::Simple<> scheduler;
    expect(scheduler.exchange(std::move(flow)).has_value());
    expect(scheduler.runAndWait().has_value());
}

/// the same three-block chain, built through the entry
inline std::expected<gr::Runtime, gr::RuntimeError> erasedChain(std::string_view sinkName, gr::Size_t nSamples, float gain) {
    RuntimeGraph graph;
    auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", nSamples}});
    auto         scale  = graph.emplace("qa::Scale", "scale", {{"gain", gain}});
    auto         sink   = graph.emplace("qa::RecordingSink", sinkName);
    expect(source.has_value() && scale.has_value() && sink.has_value());
    expect(graph.connect(*source, "out", *scale, "in").has_value());
    expect(graph.connect(*scale, "out", *sink, "in").has_value());
    return Runtime::create(std::move(graph));
}

/// an endless source feeding a sink that counts and keeps nothing
inline std::expected<gr::Runtime, gr::RuntimeError> endlessChain(std::string_view sinkName) {
    RuntimeGraph graph;
    auto         source = graph.emplace("qa::EndlessSource", "source");
    auto         sink   = graph.emplace("qa::CountingSink", sinkName);
    expect(source.has_value() && sink.has_value());
    expect(graph.connect(*source, "out", *sink, "in").has_value());
    return Runtime::create(std::move(graph));
}

inline std::size_t countedSize(const std::string& sinkName) {
    std::lock_guard guard(collectorMutex());
    const auto      entry = counted().find(sinkName);
    return entry == counted().end() ? 0UZ : entry->second;
}

/// waits until the sink has counted more than `nBefore` samples, for at most three seconds, and returns its count
inline std::size_t awaitCountAbove(const std::string& sinkName, std::size_t nBefore) {
    const auto started = std::chrono::steady_clock::now();
    while (countedSize(sinkName) <= nBefore && std::chrono::steady_clock::now() - started < std::chrono::seconds(3)) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return countedSize(sinkName);
}

/// closes the gate and clears its count
inline void closeStopGate() {
    StopGate&       gate = stopGate();
    std::lock_guard lock(gate.mutex);
    gate.isOpen = false;
    gate.nStops = 0UZ;
}

inline void openStopGate() {
    StopGate&       gate = stopGate();
    std::lock_guard lock(gate.mutex);
    gate.isOpen = true;
    gate.changed.notify_all();
}

/// waits until the gate has held `nStops` stops, for at most three seconds, and returns how many it held
inline std::size_t awaitHeldStops(std::size_t nStops) {
    StopGate&        gate = stopGate();
    std::unique_lock lock(gate.mutex);
    std::ignore = gate.changed.wait_for(lock, std::chrono::seconds(3), [&gate, nStops] { return gate.nStops >= nStops; });
    return gate.nStops;
}

inline std::optional<float> floatAt(const property_map& map, const std::string& key) {
    const auto entry = map.find(convert_string_domain(key));
    if (entry == map.end() || entry->second.get_if<float>() == nullptr) {
        return std::nullopt;
    }
    return *entry->second.get_if<float>();
}

inline bool sameTags(const std::vector<TagRecord>& lhs, const std::vector<TagRecord>& rhs) {
    return std::ranges::equal(lhs, rhs, [](const TagRecord& a, const TagRecord& b) { return a.index == b.index && a.map == b.map; });
}

/// a definitions root holding two recipes in a temporary directory. The exported parameter `level` of
/// `qa::LevelRecipe` has no default and is required. `qa::CountRecipe` sizes the inputs of an inner `qa::SumInputs` by
/// its exported parameter `count`
struct LevelRecipeRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "gr4_qa_erased_runtime_recipe";

    LevelRecipeRoot() {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        std::ofstream(path / "index.yaml") << "assets:\n  - file: level_recipe.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-01-00:00:00\"\n    block_type: qa::LevelRecipe\n"
                                              "  - file: count_recipe.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-01-00:00:00\"\n    block_type: qa::CountRecipe\n";
        std::ofstream(path / "count_recipe.yaml") << R"yaml(definition_metadata:
  block_type: qa::CountRecipe
blocks:
  - id: SUBGRAPH
    parameters:
      name: count_recipe
    exported_parameters:
      - name: count
        type: uint32
    graph:
      blocks:
        - id: "qa::SumInputs"
          parameters:
            name: inner_sum
            n_inputs: "=count"
)yaml";
        std::ofstream(path / "level_recipe.yaml") << R"yaml(definition_metadata:
  block_type: qa::LevelRecipe
blocks:
  - id: SUBGRAPH
    parameters:
      name: level_recipe
    exported_parameters:
      - name: level
        type: float32
    graph:
      blocks:
        - id: "qa::Scale"
          parameters:
            name: inner
            gain: "=level"
      exported_ports:
        - [inner, INPUT, in, in]
        - [inner, OUTPUT, out, out]
)yaml";
    }

    LevelRecipeRoot(const LevelRecipeRoot&)            = delete;
    LevelRecipeRoot& operator=(const LevelRecipeRoot&) = delete;

    ~LevelRecipeRoot() { std::filesystem::remove_all(path); }
};

/// a graph holding one `qa::Scale` named `scale`, over a loader that reads `root`
inline std::expected<RuntimeGraph, RuntimeError> recipeGraph(const LevelRecipeRoot& root) {
    auto loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{root.path.string()});
    return RuntimeGraph::fromYaml(std::move(loader), "blocks:\n  - id: qa::Scale\n    parameters:\n      name: scale\n");
}

} // namespace qa_runtime

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
namespace qa_runtime {

inline bool setEnvironment(const char* name, const std::string& value) {
#ifdef _WIN32
    return ::_putenv_s(name, value.c_str()) == 0;
#else
    return ::setenv(name, value.c_str(), 1) == 0;
#endif
}

} // namespace qa_runtime

/**
 * A graph over a loader the program builds, which reads that loader and not the process's one.
 *
 * The suites of this file run in the order they appear, and this one runs first. The process's loader reads
 * GNURADIO4_PLUGIN_DIRECTORIES once, when a case first uses it. The case names a directory that does not exist before
 * that. The process's loader then holds no plugin.
 */
const boost::ut::suite<"a program's own loader"> programLoaderTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using qa_runtime::messageOf;

    "a document naming a plugin block loads through the program's loader and not the process's, and the graph, its runtime and its handles keep that loader"_test = [] {
        constexpr std::string_view kSourceKey       = "good::fixed_source<float32>";
        constexpr std::string_view kDocument        = "blocks:\n  - id: good::fixed_source<float32>\n    parameters:\n      name: source\n";
        constexpr gr::Size_t       kChosenTimeout   = 37U;
        const std::string          missingDirectory = std::string(TESTS_BINARY_PATH) + "/no_such_plugin_directory";
        expect(fatal(qa_runtime::setEnvironment("GNURADIO4_PLUGIN_DIRECTORIES", missingDirectory)));
        expect(fatal(!std::ranges::contains(globalPluginLoader().availableBlocks(), kSourceKey))) << "the process's loader holds the plugin block already";

        auto loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{std::string(TESTS_BINARY_PATH) + "/plugins"});
        expect(fatal(std::ranges::contains(loader->availableBlocks(), kSourceKey))) << "the program's loader holds no plugin block";

        const auto throughProcess = RuntimeGraph::fromYaml(nullptr, kDocument);
        expect(fatal(!throughProcess.has_value())) << "the process's loader resolved a block only the program's loader holds";
        expect(throughProcess.error().message.contains(kSourceKey)) << throughProcess.error().message;

        const std::vector<std::string> schedulers = loader->availableSchedulers();
        const auto                     scheduler  = std::ranges::find_if(schedulers, [](const std::string& name) { return name.contains("GoodMathScheduler"); });
        expect(fatal(scheduler != schedulers.end())) << "the program's loader holds no plugin scheduler";
        expect(!Runtime::create(RuntimeGraph{}, *scheduler).has_value()) << "the process's loader built the plugin scheduler";

        const std::weak_ptr<PluginLoader> watched = loader;
        BlockHandle                       pluginBlock;
        BlockHandle                       pluginScheduler;
        {
            auto graph = RuntimeGraph::fromYaml(std::move(loader), kDocument);
            expect(fatal(graph.has_value())) << messageOf(graph);
            const auto found = graph->find("source");
            expect(fatal(found.has_value())) << "the loaded block is not in the graph";
            pluginBlock = *found;
            expect(!watched.expired()) << "the graph does not keep its loader";

            const auto unconverted = Runtime::create(std::move(*graph), *scheduler, {{"timeout_ms", std::string("soon")}});
            expect(fatal(!unconverted.has_value())) << "a value that does not convert to the plugin scheduler's setting was taken";
            expect(unconverted.error().message.contains("timeout_ms")) << unconverted.error().message;
            expect(fatal(graph->find("source").has_value())) << "a create that refused a value consumed the graph";

            const auto refused = Runtime::create(std::move(*graph), *scheduler, {{"process_stream_to_message_ratio", gr::Size_t{0U}}});
            expect(fatal(!refused.has_value())) << "a value the plugin scheduler's limits refuse was taken";
            expect(refused.error().message.contains("process_stream_to_message_ratio")) << refused.error().message;
            expect(fatal(graph->find("source").has_value())) << "a refused create consumed the graph";

            auto runtime = Runtime::create(std::move(*graph), *scheduler, {{"timeout_ms", kChosenTimeout}});
            expect(fatal(runtime.has_value())) << messageOf(runtime);
            expect(!watched.expired()) << "the runtime does not keep its graph's loader";
            pluginScheduler = runtime->scheduler();
        }
        const std::expected<gr::Size_t, settings::Rejected> timeout = pluginScheduler.get<gr::Size_t>("timeout_ms");
        expect(fatal(timeout.has_value())) << "the plugin scheduler's handle reports no timeout_ms: " << messageOf(timeout);
        expect(eq(*timeout, kChosenTimeout)) << "a plugin scheduler whose constructor takes no settings was not given the caller's";
        // the plugin's code stays mapped while a handle holds one of its objects
        expect(fatal(!watched.expired())) << "the handles do not keep the loader of their graph";
        expect(eq(pluginBlock.name(), std::string("source")));
        expect(pluginBlock.typeName().contains("fixed_source")) << pluginBlock.typeName();
        expect(!settings::heldValues(pluginBlock.get()).empty()) << "the plugin block's handle reads no settings";
        expect(!pluginScheduler.writableMembers().empty()) << "the plugin scheduler's handle reads no settings";

        pluginBlock = BlockHandle{};
        expect(!watched.expired()) << "the scheduler's handle does not keep the loader";
        pluginScheduler = BlockHandle{};
        expect(watched.expired()) << "the loader outlives the graph, the runtime and the handles that held it";
    };
};
#endif

const boost::ut::suite<"erased runtime"> erasedRuntimeTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "an unknown type and a mistyped port name are reported, not thrown"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;

        const auto missing = graph.emplace("qa::NoSuchBlock", "nope");
        expect(fatal(!missing.has_value()));
        expect(missing.error().message.contains("qa::NoSuchBlock")) << missing.error().message;

        const auto source = graph.emplace("qa::RampSource", "source");
        const auto sink   = graph.emplace("qa::RecordingSink", "sink");
        expect(fatal(source.has_value() && sink.has_value()));

        const auto typo = graph.connect(*source, "outt", *sink, "in");
        expect(fatal(!typo.has_value()));
        expect(typo.error().message.contains("[out]")) << "the refusal lists the ports the block has: " << typo.error().message;
    };

    "a setting the block does not declare is emplace()'s error, and nothing throws"_test = [] {
        registerTestBlocks();
        using Emplaced = std::expected<BlockHandle, RuntimeError>;
        RuntimeGraph graph;

        std::optional<Emplaced> misspelled;
        expect(nothrow([&] { misspelled.emplace(graph.emplace("qa::Scale", "scale", {{"gian", 2.0f}})); })) << "the refusal left emplace() as an exception";
        expect(fatal(misspelled.has_value() && !misspelled->has_value())) << "emplace() accepted a key the block does not declare";
        expect(misspelled->error().message.contains("gian")) << misspelled->error().message;
        expect(eq(misspelled->error().where, std::string("RuntimeGraph::emplace")));
        expect(graph.blocks().empty()) << "a refused block stayed in the graph";
    };

    "a block's port names are read from its handle, also after its graph moved into a runtime"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        const auto   source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        const auto   scale  = graph.emplace("qa::Scale", "scale");
        const auto   sink   = graph.emplace("qa::RecordingSink", "port-names");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));

        expect(scale->inputPortNames() == std::vector<std::string>{"in"});
        expect(scale->outputPortNames() == std::vector<std::string>{"out"});
        expect(source->inputPortNames().empty());
        expect(graph.connect(*source, source->outputPortNames().front(), *scale, scale->inputPortNames().front()).has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(scale->inputPortNames() == std::vector<std::string>{"in"}) << "the handle lost its port names when the graph moved";
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("port-names").samples.size(), 16UZ));
    };

    // A block the caller built is indistinguishable from an emplaced one. A factory therefore keeps its own typed
    // pointer and passes the graph the erased one.
    "an added block behaves exactly as an emplaced one"_test = [] {
        registerTestBlocks();
        runTyped(typedChain("add-reference", 4096U, 3.0f));
        const Collected reference = takeCollected("add-reference");

        auto         scaleBlock = std::make_shared<BlockWrapper<Scale>>(property_map{{"gain", 3.0f}});
        Scale* const typedScale = static_cast<Scale*>(scaleBlock->raw());
        auto         sinkBlock  = std::make_shared<BlockWrapper<RecordingSink>>();

        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         scale  = graph.add(std::shared_ptr<BlockModel>(scaleBlock), "scale");
        auto         sink   = graph.add(std::shared_ptr<BlockModel>(sinkBlock), "add-erased");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value())) << messageOf(scale);

        expect(eq(scale->name(), std::string("scale"))) << "add() must name the block before init() runs";
        expect(!scale->uniqueName().empty());
        expect(scale->typeName().contains("Scale")) << scale->typeName();

        // a staged value lands on the caller's own object when the run applies it
        expect(settings::heldValues(scale->get()).contains(convert_string_domain(std::string("gain"))));
        expect(scale->set(property_map{{"taps", std::vector<float>{2.0f}}}).has_value());
        expect(scale->set(property_map{{"label", std::string("adopted")}}).has_value());

        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());
        expect(graph.find(scale->uniqueName(), RuntimeGraph::Recursive::No).has_value());
        expect(eq(graph.blocks().size(), 3UZ));

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        expect(runtime->state() == Runtime::State::Stopped) << "the run must settle stopped";

        const Collected added = takeCollected("add-erased");
        expect(reference.samples == added.samples) << "an added block changed the stream";
        expect(sameTags(reference.tags, added.tags)) << "an added block changed the tag sequence";
        expect(eq(typedScale->settings.label.value, std::string("adopted")));
        expect(eq(typedScale->settings.gain.value, 3.0f));
    };

    "a collection input port is addressed element by element"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{1024U}}});
        auto         sum    = graph.emplace("qa::SumInputs", "sum", {{"n_inputs", gr::Size_t{2U}}});
        auto         sink   = graph.emplace("qa::RecordingSink", "collection");
        expect(fatal(source.has_value() && sum.has_value() && sink.has_value()));

        expect(sum->inputPortNames() == std::vector<std::string>{"in#0", "in#1"}) << "the listed names must be the ones connect accepts";

        // the base name of a collection resolves to nothing, here and when the graph starts alike
        const auto bare = graph.connect(*source, "out", *sum, "in");
        expect(fatal(!bare.has_value())) << "the base name of a collection must be refused at connect(), not at start()";
        expect(bare.error().message.contains("in#0")) << bare.error().message;

        expect(graph.connect(*source, "out", *sum, "in#0").has_value());
        expect(graph.connect(*source, "out", *sum, "in#1").has_value());
        expect(graph.connect(*sum, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());

        const Collected collected = takeCollected("collection");
        expect(fatal(eq(collected.samples.size(), 1024UZ)));
        expect(eq(collected.samples.back(), 2.0f * 1023.0f)) << "both elements of the collection must have carried the stream";
    };

    "every writable member of every registered block is read and staged through a handle"_test = [] {
        registerTestBlocks();

        std::vector<std::string> skipped;
        for (const std::string& key : globalBlockRegistry().keys()) {
            RuntimeGraph graph;
            auto         handle = graph.emplace(key, "probe");
            if (!handle.has_value()) {
                skipped.push_back(key);
                continue;
            }

            const std::set<std::string> writable = handle->writableMembers();
            const property_map          active   = settings::heldValues(handle->get());
            expect(!writable.empty()) << key << " reports no writable members";

            for (const std::string& member : writable) {
                const auto value = active.find(convert_string_domain(member));
                expect(value != active.end()) << std::format("{}: writable member '{}' is not in get()", key, member);
                if (value == active.end()) {
                    continue;
                }
                const auto staged = handle->set(property_map{{convert_string_domain(member), value->second}}, settings::noWait);
                expect(staged.has_value()) << std::format("{}: writable member '{}' was refused: {}", key, member, messageOf(staged));
            }
        }
        expect(skipped.empty()) << std::format("registered but not constructible through the entry: {}", skipped);
    };

    "typed and erased graphs deliver identical samples and tags"_test = [] {
        registerTestBlocks();
        runTyped(typedChain("parity-typed", 4096U, 3.0f));
        const Collected fromTyped = takeCollected("parity-typed");

        auto runtime = erasedChain("parity-erased", 4096U, 3.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        const Collected fromErased = takeCollected("parity-erased");

        expect(eq(fromTyped.samples.size(), 4096UZ));
        expect(fromTyped.samples == fromErased.samples) << "sample streams differ";
        expect(!fromTyped.tags.empty()) << "the source must have tagged the stream";
        expect(sameTags(fromTyped.tags, fromErased.tags)) << "tag sequences differ";
    };

    "a block handle can write back edited application metadata"_test = [] {
        registerTestBlocks();
        auto graph = RuntimeGraph::fromYaml(nullptr, R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
    meta_information:
      role: monitor
)yaml");
        expect(fatal(graph.has_value())) << messageOf(graph);
        auto block = graph->find("scale");
        expect(fatal(block.has_value())) << messageOf(block);
        auto metadata = block->metaInformation();
        expect(metadata.contains("role"));
        metadata["layout"] = property_map{{"x", 42}};
        expect(!block->metaInformation().contains("layout"));
        expect(block->setMetaInformation(metadata).has_value());
        expect(graph->blocks().front().metaInformation() == metadata);
        expect(block->setMetaInformation({}).has_value());
        expect(block->metaInformation().empty());
        expect(!BlockHandle{}.setMetaInformation({}).has_value());
    };

    "a document value a block refuses is an error that holds the block's refusal"_test = [] {
        registerTestBlocks();
        constexpr std::string_view                      document = "blocks:\n  - id: qa::SumInputs\n    parameters:\n      name: sum\n      n_inputs: 9\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a value outside the limits loaded";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
        expect(loaded.error().message.contains("block 'sum'")) << loaded.error().message;

        constexpr std::string_view                      unknownType = "blocks:\n  - id: qa::NoSuchBlock\n    parameters:\n      name: nope\n";
        const std::expected<RuntimeGraph, RuntimeError> unknown     = RuntimeGraph::fromYaml(nullptr, unknownType);
        expect(fatal(!unknown.has_value()));
        expect(unknown.error().rejected.empty()) << "an error that no setting caused holds no refusal";
    };

    "every key a block or a scheduler does not declare is an entry of one refusal, whose message names each"_test = [] {
        registerTestBlocks();
        const auto namesBoth = [](const RuntimeError& error) {
            const auto entryOf = [&error](std::string_view key) { return std::ranges::count_if(error.rejected, [key](const gr::settings::Rejection& entry) { return entry.key.ends_with(std::format(".{}", key)) && entry.reason == "unknown setting"; }); };
            return error.rejected.size() == 2UZ && entryOf("absent_a") == 1 && entryOf("absent_b") == 1 && error.message.contains("'absent_a'") && error.message.contains("'absent_b'");
        };
        constexpr std::string_view                      document = "blocks:\n  - id: qa::SumInputs\n    parameters:\n      name: sum\n      absent_a: 1\n      absent_b: 2\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a document with keys the block does not declare loaded";
        expect(namesBoth(loaded.error())) << loaded.error().message;

        const std::expected<Runtime, RuntimeError> created = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"absent_a", gr::Size_t{1U}}, {"absent_b", gr::Size_t{2U}}});
        expect(fatal(!created.has_value())) << "create() took keys the scheduler does not declare";
        expect(namesBoth(created.error())) << created.error().message;
    };

    "a value a block or a scheduler refuses is an error that holds the refusal on every path that builds one"_test = [] {
        registerTestBlocks();
        {
            RuntimeGraph                                   graph;
            const std::expected<BlockHandle, RuntimeError> emplaced = graph.emplace("qa::SumInputs", "sum", {{"n_inputs", gr::Size_t{9U}}});
            expect(fatal(!emplaced.has_value())) << "emplace() took a value outside the limits";
            expect(isUniqueEntry(emplaced.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << emplaced.error().message;

            const auto                                     block = std::make_shared<BlockWrapper<SumInputs>>(property_map{{"n_inputs", gr::Size_t{9U}}});
            const std::expected<BlockHandle, RuntimeError> added = graph.add(block, "sum");
            expect(fatal(!added.has_value())) << "add() took a value outside the limits";
            expect(added.error().rejected == gr::settings::Rejected{{.key = std::format("{}.n_inputs", block->uniqueName()), .reason = "out of range [1, 8]: 9"}}) << added.error().message;
        }
        const std::expected<Runtime, RuntimeError> undeclared = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"name", std::string("sched")}, {"no_such_key", gr::Size_t{1U}}});
        expect(fatal(!undeclared.has_value())) << "create() took a key the scheduler does not declare";
        expect(isUniqueEntry(undeclared.error().rejected, gr::meta::type_name<gr::scheduler::Simple<>>(), "no_such_key", "unknown setting")) << undeclared.error().message;

        const std::expected<Runtime, RuntimeError> refused = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"name", std::string("sched")}, {"process_stream_to_message_ratio", gr::Size_t{0U}}});
        expect(fatal(!refused.has_value())) << "create() took a value outside the scheduler's limits";
        expect(isUniqueEntry(refused.error().rejected, gr::meta::type_name<gr::scheduler::Simple<>>(), "process_stream_to_message_ratio", "out of range [1, inf): 0")) << refused.error().message;
    };

    "a value refused in a block definition is an error that holds the refusal"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{root.path.string()});

        constexpr std::string_view                      innerDocument = "blocks:\n  - id: qa::CountRecipe\n    parameters:\n      name: counts\n      count: !!uint32 9\n";
        const std::expected<RuntimeGraph, RuntimeError> inner         = RuntimeGraph::fromYaml(loader, innerDocument);
        expect(fatal(!inner.has_value())) << "an inner block took a value outside its limits";
        expect(isUniqueEntry(inner.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << inner.error().message;
        expect(inner.error().message.contains("inner_sum")) << inner.error().message;

        constexpr std::string_view                      remainingDocument = "blocks:\n  - id: qa::CountRecipe\n    parameters:\n      name: counts\n      count: !!uint32 2\n      compute_domain: 7.0\n";
        const std::expected<RuntimeGraph, RuntimeError> remaining         = RuntimeGraph::fromYaml(loader, remainingDocument);
        expect(fatal(!remaining.has_value())) << "the definition took a setting of the wrong type";
        expect(fatal(eq(remaining.error().rejected.size(), 1UZ))) << remaining.error().message;
        expect(isUniqueEntry(remaining.error().rejected, gr::meta::type_name<gr::Graph>(), "compute_domain", remaining.error().rejected.front().reason)) << remaining.error().message;

        auto graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);
        const std::expected<BlockHandle, RuntimeError> emplaced = graph->emplace("qa::CountRecipe", "counts", {{"count", gr::Size_t{9U}}});
        expect(fatal(!emplaced.has_value())) << "emplace() built a definition whose inner block refused its value";
        expect(isUniqueEntry(emplaced.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << emplaced.error().message;
    };

    "an entry refused inside a subgraph names the inner block by its unique name"_test = [] {
        registerTestBlocks();
        constexpr std::string_view                      document = "blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: a\n    graph:\n      blocks:\n"
                                                                   "        - id: qa::SumInputs\n          parameters:\n            name: g\n            n_inputs: 2\n"
                                                                   "  - id: SUBGRAPH\n    parameters:\n      name: b\n    graph:\n      blocks:\n"
                                                                   "        - id: qa::SumInputs\n          parameters:\n            name: g\n            n_inputs: 9\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "an inner block took a value outside its limits";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
    };

    "a value refused under a scheduler nested in a subgraph is an error that holds its entry"_test = [] {
        registerTestBlocks();
        const std::string                               document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: a\n    graph:\n      blocks:\n"
                                                                                                             "        - id: SUBGRAPH\n          parameters:\n            name: s\n          scheduler:\n            id: {}\n"
                                                                                                             "          graph:\n            blocks:\n              - id: qa::SumInputs\n                parameters:\n                  name: g\n                  n_inputs: 9\n",
                                          Runtime::kDefaultScheduler);
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a block under a nested scheduler took a value outside its limits";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
    };

    "a document the reader refuses is an error, never an exception"_test = [] {
        registerTestBlocks();
        using Loaded = std::expected<RuntimeGraph, RuntimeError>;

        // the quote on the fourth line never closes
        constexpr std::string_view malformed = "blocks:\n  - id: qa::Scale\n    parameters:\n      name: \"scale\n";
        std::optional<Loaded>      fromMalformed;
        expect(nothrow([&] { fromMalformed.emplace(RuntimeGraph::fromYaml(nullptr, malformed)); }));
        expect(fatal(fromMalformed.has_value() && !fromMalformed->has_value()));
        const auto parsed = pmt::yaml::deserialize(malformed);
        expect(fatal(!parsed.has_value()));
        const RuntimeError& parseError = fromMalformed->error();
        expect(parseError.message.starts_with(std::format("line {}, column {}: ", parsed.error().line, parsed.error().column))) << parseError.message;
        expect(parseError.message.contains(parsed.error().message)) << parseError.message;
        expect(eq(parseError.where, std::string("RuntimeGraph::fromYaml")));

        constexpr std::string_view unknownType = "blocks:\n  - id: qa::NoSuchBlock\n    parameters:\n      name: nope\n";
        std::optional<Loaded>      fromUnknownType;
        expect(nothrow([&] { fromUnknownType.emplace(RuntimeGraph::fromYaml(nullptr, unknownType)); }));
        expect(fatal(fromUnknownType.has_value() && !fromUnknownType->has_value()));
        expect(fromUnknownType->error().message.contains("qa::NoSuchBlock")) << fromUnknownType->error().message;
        expect(eq(fromUnknownType->error().where, std::string("RuntimeGraph::fromYaml")));
    };

    "the scheduler's own settings are read through its handle, which outlives the runtime"_test = [] {
        registerTestBlocks();
        const auto timeoutOf = [](const BlockHandle& scheduler) {
            const std::expected<gr::Size_t, settings::Rejected> value = scheduler.get<gr::Size_t>("timeout_ms");
            return value.has_value() ? std::optional<gr::Size_t>(*value) : std::nullopt;
        };

        auto withDefaults = Runtime::create(RuntimeGraph{});
        expect(fatal(withDefaults.has_value())) << messageOf(withDefaults);
        const std::optional<gr::Size_t> defaultTimeout = timeoutOf(withDefaults->scheduler());
        expect(fatal(defaultTimeout.has_value())) << "the scheduler handle reports no timeout_ms";

        const gr::Size_t chosenTimeout = *defaultTimeout + 23U;
        auto             runtime       = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"timeout_ms", chosenTimeout}});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(timeoutOf(runtime->scheduler()) == chosenTimeout) << "the handle reports the timeout the scheduler was created with";

        BlockHandle outliving;
        {
            Runtime moved = std::move(*runtime);
            expect(!runtime->scheduler().valid()) << "a moved-from Runtime has a scheduler";
            outliving = moved.scheduler();
        }
        expect(fatal(outliving.valid())) << "a scheduler handle does not outlive its Runtime";
        expect(timeoutOf(outliving) == chosenTimeout) << "a scheduler handle reads other settings after its Runtime is destroyed";
    };

    "find() takes a unique name or a name, and refuses a name two blocks share"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         scale  = graph.emplace("qa::Scale", "gain-stage");
        auto         first  = graph.emplace("qa::RecordingSink", "twin");
        auto         second = graph.emplace("qa::RecordingSink", "twin");
        expect(fatal(scale.has_value() && first.has_value() && second.has_value()));

        const auto byName = graph.find("gain-stage");
        expect(fatal(byName.has_value())) << "a name one block carries is not found";
        expect(eq(byName->uniqueName(), scale->uniqueName()));
        const auto byUniqueName = graph.find(second->uniqueName());
        expect(byUniqueName.has_value() && byUniqueName->uniqueName() == second->uniqueName()) << "a unique name does not find its block among blocks sharing a name";

        const auto shared = graph.find("twin");
        expect(fatal(!shared.has_value())) << "a name two blocks share found one of them";
        expect(shared.error().message.contains("'twin'")) << shared.error().message;
        const auto absent = graph.find("absent");
        expect(fatal(!absent.has_value())) << "a name no block carries found a block";
        expect(absent.error().message.contains("'absent'")) << absent.error().message;
    };

    "find() takes the unique_name a document gives a block"_test = [] {
        registerTestBlocks();
        constexpr std::string_view document = "blocks:\n"
                                              "  - id: qa::Scale\n    unique_name: left\n    parameters:\n      name: twin\n"
                                              "  - id: qa::Scale\n    unique_name: right\n    parameters:\n      name: twin\n";
        auto                       loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);

        const auto left  = loaded->find("left");
        const auto right = loaded->find("right");
        expect(fatal(left.has_value() && right.has_value())) << "a document's unique_name does not find its block";
        expect(left->uniqueName() != right->uniqueName()) << "two document names found one block";
        expect(eq(left->name(), std::string("twin")));
        expect(!loaded->find("twin").has_value()) << "a name two blocks share found one of them";
    };

    "blocks() without an argument lists the blocks of a nested graph, whose scheduler comes from a document"_test = [] {
        registerTestBlocks();
        const std::string document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: group\n    scheduler:\n      id: {}\n"
                                                 "    graph:\n      blocks:\n        - id: qa::Scale\n          parameters:\n            name: inner\n",
            Runtime::kDefaultScheduler);
        auto              loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);

        const std::vector<BlockHandle> topLevel = loaded->blocks(RuntimeGraph::Recursive::No);
        expect(fatal(eq(topLevel.size(), 1UZ))) << "the document's top level holds one block";
        expect(eq(topLevel.front().name(), std::string("group")));

        const std::vector<BlockHandle> all = loaded->blocks();
        expect(eq(all.size(), topLevel.size() + 1UZ)) << "blocks() without an argument left out the nested block";
        expect(std::ranges::any_of(all, [](const BlockHandle& block) { return block.name() == "inner"; })) << "the nested block is not listed";
        expect(loaded->find("inner").has_value()) << "find() does not reach the nested block";
    };

    "name() returns a copy, and a rename the run applies is read after it"_test = [] {
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().name()), std::string>);
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().uniqueName()), std::string>);
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().typeName()), std::string>);
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        auto         scale  = graph.emplace("qa::Scale", "before");
        auto         sink   = graph.emplace("qa::RecordingSink", "renamed");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        const auto nameBefore = scale->name();
        expect(fatal(scale->set({{"name", std::string("after")}}).has_value()));
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("renamed");

        expect(eq(scale->name(), std::string("after"))) << "the run did not apply the staged name";
        expect(eq(nameBefore, std::string("before"))) << "a name read before the rename changed with the block";
    };

    "get() after a run reads the value a block wrote while it ran"_test = [] {
        registerTestBlocks();
        static constexpr gr::Size_t kSamples = 1000U;
        const auto                  tallyRun = [](std::string_view tallyName) {
            RuntimeGraph graph;
            auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", kSamples}});
            auto         tally  = graph.emplace("qa::TallySink", tallyName);
            expect(fatal(source.has_value() && tally.has_value()));
            expect(graph.connect(*source, "out", *tally, "in").has_value());
            expect(tally->get<gr::Size_t>("n_consumed") == gr::Size_t{0U});
            auto runtime = Runtime::create(std::move(graph));
            expect(fatal(runtime.has_value())) << messageOf(runtime);
            return std::pair{std::move(*runtime), *tally};
        };

        auto [foreground, foregroundTally]          = tallyRun("tally-foreground");
        const std::expected<void, RuntimeError> ran = foreground.runAndWait();
        expect(fatal(ran.has_value())) << messageOf(ran);
        expect(foregroundTally.get<gr::Size_t>("n_consumed") == kSamples) << "runAndWait() returned before the settings held the count the block wrote";

        auto [background, backgroundTally] = tallyRun("tally-background");
        expect(fatal(background.start().has_value()));
        expect(fatal(background.waitFor(std::chrono::seconds(10)))) << "the finite run did not end";
        expect(backgroundTally.get<gr::Size_t>("n_consumed") == kSamples) << "the run's end did not refresh the settings";
    };
};

const boost::ut::suite<"background run"> backgroundRunTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;
    using namespace std::chrono_literals;

    "a finite graph started in the background ends by itself, and its result is success"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("background-finite", 1024U, 2.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        const std::expected<gr::settings::Values, RuntimeError> started = runtime->start();
        expect(fatal(started.has_value())) << messageOf(started);
        expect(fatal(runtime->waitFor(10s))) << "the finite run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(result.has_value()) << messageOf(result);
        expect(runtime->state() == Runtime::State::Stopped) << "a run that ended by itself settles stopped";
        expect(eq(takeCollected("background-finite").samples.size(), 1024UZ));
    };

    "start() returns its refusal as an expected error"_test = [] {
        static_assert(std::same_as<decltype(std::declval<Runtime&>().start()), std::expected<gr::settings::Values, RuntimeError>>);
        registerTestBlocks();
        auto runtime = endlessChain("start-refused");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        const std::expected<gr::settings::Values, RuntimeError> second = runtime->start();
        expect(fatal(!second.has_value())) << "a second start() during the run was accepted";
        expect(second.error().rejected.empty()) << gr::settings::describeRejected(second.error().rejected);
        runtime->stop();
    };

    auto latchedRuntime = [](std::string_view sinkName) {
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::LatchedStartSource", "latched");
        auto         sink   = graph.emplace("qa::CountingSink", sinkName);
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        return Runtime::create(std::move(graph));
    };

    "a stop asked while a block's start hook runs leaves the graph stopped, start() returns the refusal and the result is success"_test = [&latchedRuntime] {
        registerTestBlocks();
        auto runtime = latchedRuntime("stop-during-start");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        std::thread                                             stopper = stopDuringStart(*runtime);
        const std::expected<gr::settings::Values, RuntimeError> started = runtime->start();
        stopper.join();
        expect(fatal(!started.has_value())) << "a start that a stop ended before the graph ran returned values";
        expect(started.error().rejected.empty()) << gr::settings::describeRejected(started.error().rejected);
        expect(fatal(runtime->waitFor(10s))) << "the stopped run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(result.has_value()) << "a stop during the start failed the run: " << messageOf(result);
        expect(runtime->state() == Runtime::State::Stopped) << "a stop during the start must leave the scheduler stopped, not in error";
        expect(eq(countedSize("stop-during-start"), 0UZ)) << "a sample flowed after the stop";
    };

    "a key a start hook fails is a failed value of start(), named by its block, and the graph runs"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         capped = graph.emplace("qa::GainCappedAtStart", "capped", {{"gain", 30.f}});
        expect(fatal(capped.has_value()));
        const std::string key     = std::format("{}.gain", capped->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, RuntimeError> started = runtime->start();
        expect(fatal(started.has_value())) << messageOf(started);
        expect(fatal(started->contains(key))) << std::format("start() returned no entry {}", key);
        expect(started->at(key).state == gr::settings::Value::State::failed);
        expect(started->at(key).reason.contains("at most")) << started->at(key).reason;
        expect(runtime->state() == Runtime::State::Running) << "a key failed at the start stopped the graph";
        runtime->stop();
    };

    "start() returns the values of the blocks of a nested scheduler"_test = [] {
        registerTestBlocks();
        const std::string document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: group\n    scheduler:\n      id: {}\n"
                                                 "    graph:\n      blocks:\n        - id: qa::GainCappedAtStart\n          parameters:\n            name: inner\n            gain: 30.0\n",
            Runtime::kDefaultScheduler);
        auto              loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const auto inner = loaded->find("inner");
        expect(fatal(inner.has_value()));
        const std::string key     = std::format("{}.gain", inner->uniqueName());
        auto              runtime = Runtime::create(std::move(*loaded));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, RuntimeError> started = runtime->start();
        expect(fatal(started.has_value())) << messageOf(started);
        expect(fatal(started->contains(key))) << std::format("start() returned no entry {} for the nested block", key);
        expect(started->at(key).state == gr::settings::Value::State::failed);
        runtime->stop();
    };

    "a start that a block that is not ready refused returns its entries as <unique name>.<key>, from start() and from runAndWait()"_test = [] {
        constexpr std::string_view reason = "default out of range [1, 1e+07]: 0";
        std::string                unsetName;
        auto                       background = rateUnsetChain("not-ready-background", unsetName);
        expect(fatal(background.has_value())) << messageOf(background);
        const std::expected<gr::settings::Values, RuntimeError> started = background->start();
        expect(fatal(!started.has_value())) << "a graph started with a block that is not ready";
        expect(fatal(background->waitFor(10s))) << "the refused run did not end";
        const gr::settings::Rejected entries{{.key = std::format("{}.sample_rate", unsetName), .reason = std::string(reason)}};
        expect(started.error().rejected == entries) << gr::settings::describeRejected(started.error().rejected);
        const std::expected<void, RuntimeError> result = background->result();
        expect(fatal(!result.has_value())) << "a refused start reported success";
        expect(result.error().rejected == entries) << gr::settings::describeRejected(result.error().rejected);

        auto foreground = rateUnsetChain("not-ready-foreground", unsetName);
        expect(fatal(foreground.has_value())) << messageOf(foreground);
        const std::expected<void, RuntimeError> ran = foreground->runAndWait();
        expect(fatal(!ran.has_value())) << "a graph ran with a block that is not ready";
        expect(ran.error().rejected == gr::settings::Rejected{{.key = std::format("{}.sample_rate", unsetName), .reason = std::string(reason)}}) << gr::settings::describeRejected(ran.error().rejected);
        expect(ran.error().message.contains(std::format("block '{}': start refused: ", unsetName))) << ran.error().message;
        std::ignore = takeCollected("not-ready-background");
        std::ignore = takeCollected("not-ready-foreground");
    };

    "a failed run's result carries the block's error"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::FailingStartSource", "failing");
        auto         sink   = graph.emplace("qa::RecordingSink", "background-failed");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sourceName(source->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, RuntimeError> started = runtime->start();
        expect(fatal(!started.has_value())) << "a start that left the graph not running returned values";
        expect(started.error().rejected.empty()) << gr::settings::describeRejected(started.error().rejected);
        expect(started.error().message.contains("the source refused to start")) << started.error().message;
        expect(fatal(runtime->waitFor(10s))) << "the failing run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(fatal(!result.has_value())) << "a run whose block could not start reported success";
        expect(result.error().message.contains("the source refused to start")) << result.error().message;
        expect(result.error().message.contains(sourceName)) << result.error().message;
        expect(runtime->state() == Runtime::State::Error);
        runtime->stop();
        expect(runtime->state() == Runtime::State::Error) << "a stop after the failed run changed the state";
        expect(eq(takeCollected("background-failed").samples.size(), 0UZ));
    };

    "a stop before any run leaves the next run whole"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("stopped-first", 1024U, 1.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        runtime->stop();
        expect(runtime->state() == Runtime::State::Idle) << "a stop without a run changed the state";
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("stopped-first").samples.size(), 1024UZ)) << "the run after a stop without a run delivered less than the stream";
    };

    "a second stop and a stop after the run ended leave the scheduler stopped"_test = [] {
        registerTestBlocks();
        auto endless = endlessChain("stopped-endless");
        expect(fatal(endless.has_value())) << messageOf(endless);
        expect(fatal(endless->start().has_value()));
        expect(gt(awaitCountAbove("stopped-endless", 0UZ), 0UZ)) << "the endless run delivered nothing";
        endless->stop();
        expect(endless->waitFor(0ns)) << "stop() returned before the run ended";
        expect(endless->state() == Runtime::State::Stopped);
        endless->stop();
        expect(endless->state() == Runtime::State::Stopped) << "a second stop changed the state";
        expect(endless->result().has_value()) << "a stopped run is a successful run";

        auto foreground = erasedChain("stopped-foreground", 256U, 1.0f);
        expect(fatal(foreground.has_value())) << messageOf(foreground);
        expect(foreground->runAndWait().has_value());
        foreground->stop();
        expect(foreground->state() == Runtime::State::Stopped) << "a stop after runAndWait() returned changed the state";
        std::ignore = takeCollected("stopped-foreground");
    };

    "a run after a stop runs the graph again"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("run-again");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("run-again", 0UZ), 0UZ)) << "the first run delivered nothing";
        runtime->stop();
        const std::size_t nFirst = countedSize("run-again");
        expect(fatal(runtime->start().has_value())) << "a start after a stop was refused";
        expect(gt(awaitCountAbove("run-again", nFirst), nFirst)) << "the second run delivered nothing";
        runtime->stop();
        expect(runtime->state() == Runtime::State::Stopped);
        expect(runtime->result().has_value());
    };

    "a start or a foreground run while a run is in progress is refused"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("in-progress");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("in-progress", 0UZ), 0UZ)) << "the run delivered nothing";

        const std::expected<void, RuntimeError> foreground = runtime->runAndWait();
        expect(fatal(!foreground.has_value())) << "runAndWait() during the run was accepted";
        expect(foreground.error().message.contains("a run is in progress")) << foreground.error().message;
        expect(!runtime->waitFor(0ns)) << "a refused run ended the run in progress";
        expect(!runtime->result().has_value()) << "result() reported a run in progress as ended";

        runtime->stop();
        expect(runtime->result().has_value()) << "the refusal changed the result of the run it did not start";
    };

    "a wait and a stop at the largest timeout wait for the end of the run"_test = [] {
        registerTestBlocks();
        constexpr std::chrono::nanoseconds kForever = std::chrono::nanoseconds::max();
        auto                               runtime  = endlessChain("largest-timeout");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->waitFor(kForever)) << "a wait without a run returned false";

        expect(fatal(runtime->start().has_value()));
        std::thread stopper([&runtime] {
            std::ignore = awaitCountAbove("largest-timeout", 0UZ);
            runtime->stop();
        });
        const bool  ended = runtime->waitFor(kForever);
        stopper.join();
        expect(ended) << "a wait at the largest timeout returned before the run ended";

        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("largest-timeout", countedSize("largest-timeout")), 0UZ));
        expect(runtime->stopFor(kForever)) << "a stop at the largest timeout returned before the run ended";
        expect(runtime->waitFor(0ns));
    };

    "a runtime destroyed during a run stops the run and joins its thread"_test = [] {
        registerTestBlocks();
        std::optional<Runtime> runtime;
        {
            auto created = endlessChain("destroyed");
            expect(fatal(created.has_value())) << messageOf(created);
            runtime.emplace(std::move(*created));
        }
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("destroyed", 0UZ), 0UZ)) << "the run delivered nothing";
        runtime.reset(); // a joinable thread destroyed unjoined terminates the process, and an unstopped run never ends
    };

    "a stop held in a block's stop() past the timeout returns false, and a later call waits for the same stop"_test = [] {
        registerTestBlocks();
        closeStopGate();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         sink   = graph.add(std::make_shared<BlockWrapper<GatedStopSink>>(), "gated");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(fatal(gt(awaitCountAbove("gated", 0UZ), 0UZ))) << "the gated sink consumed nothing, and its stop() would not run";

        constexpr std::chrono::milliseconds kTimeout{20};
        expect(!runtime->stopFor(kTimeout)) << "a stop held in a block's stop() read as ended";
        expect(eq(awaitHeldStops(1UZ), 1UZ)) << "the stop did not reach the block";
        const auto beforeLaterCall = std::chrono::steady_clock::now();
        expect(!runtime->stopFor(kTimeout)) << "a later call read the held stop as ended";
        expect(std::chrono::steady_clock::now() - beforeLaterCall < 5s) << "a later call waited for the held stop() past its own timeout";
        expect(!runtime->waitFor(0ns)) << "the run ended while its block was inside stop()";

        openStopGate();
        expect(runtime->stopFor(10s)) << "the run did not end once the block's stop() returned";
        expect(eq(awaitHeldStops(1UZ), 1UZ)) << "the block's stop() ran more than once";
        expect(runtime->state() == Runtime::State::Stopped);
        expect(runtime->result().has_value()) << "a stopped run is a successful run";
    };
};

const boost::ut::suite<"events and send"> eventTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "the scheduler answers a Get on the graph endpoint with the running graph as a document"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("graph-document", 256U, 1.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        expect(runtime->send(RuntimeCommand::Get, "", Runtime::kGraphGRCEndpoint).has_value());
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("graph-document");

        const std::vector<RuntimeEvent> events = runtime->pollEvents();
        const auto                      reply  = std::ranges::find_if(events, [](const RuntimeEvent& event) { return event.endpoint == Runtime::kGraphGRCEndpoint; });
        expect(fatal(reply != events.end())) << "the scheduler did not answer on the graph endpoint";
        expect(!reply->isError) << reply->text;
        const auto document = reply->data.find(convert_string_domain(std::string("value")));
        expect(fatal(document != reply->data.end())) << "the reply carried no graph document";
        expect(document->second.value_or(std::string_view{}).contains("qa::Scale")) << "the document does not name the graph's block type";
    };

    // a reply is told from a notification by its command and matched to its request by its id
    "an event carries its message's command and request id"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         scale  = graph.emplace("qa::Scale", "scale");
        auto         sink   = graph.emplace("qa::CountingSink", "event-ids");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        // the scheduler takes the lifecycle endpoint's messages itself; the requests queued before the run are handled
        // by its first sweeps, and the stop notifies the subscription of the states it passes
        const std::string lifecycle(block::property::kLifeCycleState);
        expect(runtime->send(RuntimeCommand::Get, "", lifecycle, {}, "get-1").has_value());
        expect(runtime->send(RuntimeCommand::Subscribe, "", lifecycle, {}, "subscribe-2").has_value());
        expect(runtime->send(RuntimeCommand::Get, "", lifecycle).has_value());
        const property_map absentEdge{{std::pmr::string(serialization_fields::EDGE_SOURCE_BLOCK), std::string("qa_no_such_block")}, {std::pmr::string(serialization_fields::EDGE_SOURCE_PORT), std::string("out")}};
        expect(runtime->send(RuntimeCommand::Set, "", gr::scheduler::property::kRemoveEdge, absentEdge, "remove-3").has_value());
        expect(fatal(runtime->start().has_value()));

        std::vector<RuntimeEvent> events;
        const auto                fromLifecycle = [&events, &lifecycle](RuntimeCommand command, std::string_view id) {
            std::vector<RuntimeEvent> matching;
            std::ranges::copy_if(events, std::back_inserter(matching), [&](const RuntimeEvent& event) { return event.endpoint == lifecycle && event.command == command && event.clientRequestID == id; });
            return matching;
        };
        for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10); fromLifecycle(RuntimeCommand::Final, "").empty() && std::chrono::steady_clock::now() < deadline;) {
            std::ranges::move(runtime->pollEvents(), std::back_inserter(events));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        runtime->stop();
        std::ranges::move(runtime->pollEvents(), std::back_inserter(events));
        expect(!fromLifecycle(RuntimeCommand::Notify, "subscribe-2").empty()) << "a Notify carries the subscription's id";

        const std::vector<RuntimeEvent> replies = fromLifecycle(RuntimeCommand::Final, "get-1");
        expect(fatal(eq(replies.size(), 1UZ))) << "a Get with an id is answered exactly once, by a Final carrying that id";
        expect(!replies.front().isError) << replies.front().text;
        expect(replies.front().data.contains("state")) << "the reply holds the scheduler's state";
        expect(fromLifecycle(RuntimeCommand::Final, "subscribe-2").empty()) << "a Subscribe got a reply";
        expect(eq(fromLifecycle(RuntimeCommand::Final, "").size(), 1UZ)) << "the reply to a Get sent without an id carries an empty id";

        const auto refused = std::ranges::find_if(events, [](const RuntimeEvent& event) { return event.isError && event.clientRequestID == "remove-3"; });
        expect(fatal(refused != events.end())) << "an error reply carries the id of its request";
        expect(refused->command == RuntimeCommand::Final) << "an error reply is a Final";
    };

    "an error event carries the block's message, and the source location apart from it"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::ReportingSource", "reporting");
        auto         sink   = graph.emplace("qa::RecordingSink", "error-event");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sourceName(source->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        std::ignore = runtime->runAndWait();

        const std::vector<RuntimeEvent> events   = runtime->pollEvents();
        const auto                      reported = std::ranges::find_if(events, [&sourceName](const RuntimeEvent& event) { return event.isError && event.source == sourceName; });
        expect(fatal(reported != events.end())) << "the block's error reached no event";
        expect(eq(reported->text, std::string("the source reports a fault")));
        expect(eq(reported->endpoint, std::string("processBulk")));
        expect(!reported->where.empty()) << "the event carries no source location";
        expect(gt(reported->time, 0ULL)) << "the event carries no time";
        std::ignore = takeCollected("error-event");
    };

    "pollEvents() without a count takes every pending event, and with one takes at most that many"_test = [] {
        registerTestBlocks();
        constexpr std::size_t kRequests = 3UZ;
        RuntimeGraph          graph;
        auto                  source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{1U << 20U}}, {"tag_every", gr::Size_t{0U}}});
        auto                  sink   = graph.emplace("qa::RecordingSink", "all-pending");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sinkName(sink->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        for (std::size_t request = 0UZ; request < kRequests; ++request) {
            expect(fatal(runtime->send(RuntimeCommand::Set, sinkName, block::property::kEcho, {}, std::format("poll-{}", request)).has_value()));
        }
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("all-pending");

        const auto                      isReply = [](const RuntimeEvent& event) { return event.command == RuntimeCommand::Final && event.clientRequestID.starts_with("poll-"); };
        const std::vector<RuntimeEvent> first   = runtime->pollEvents(1UZ);
        expect(fatal(eq(first.size(), 1UZ))) << "a poll with a count of one took another number of events";
        const std::vector<RuntimeEvent> rest     = runtime->pollEvents();
        const std::size_t               nReplies = static_cast<std::size_t>(std::ranges::count_if(first, isReply) + std::ranges::count_if(rest, isReply));
        expect(eq(nReplies, kRequests)) << "a poll without a count left replies pending";
        expect(runtime->pollEvents().empty()) << "a poll after the one that took everything found events";
    };

    // The requests number fewer than the 1024 events the Runtime keeps. A burst of replies then loses none.
    "requests several threads send at once each reach the block and are answered once"_test = [] {
        registerTestBlocks();
        constexpr std::size_t kThreads           = 2UZ;
        constexpr std::size_t kRequestsPerThread = 16UZ;
        constexpr std::size_t kRequests          = kThreads * kRequestsPerThread;
        const std::string     sinkName("concurrent-send");
        auto                  runtime = endlessChain(sinkName);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        std::atomic<std::size_t>           nRefused{0UZ};
        std::vector<std::set<std::size_t>> refused(kThreads); // the refused requests of each thread, read once it has ended
        std::latch                         allReady(static_cast<std::ptrdiff_t>(kThreads));
        std::vector<std::thread>           senders;
        senders.reserve(kThreads);
        for (std::size_t thread = 0UZ; thread < kThreads; ++thread) {
            senders.emplace_back([&runtime, &nRefused, &refused, &allReady, &sinkName, thread] {
                allReady.arrive_and_wait();
                for (std::size_t request = 0UZ; request < kRequestsPerThread; ++request) {
                    if (!runtime->send(RuntimeCommand::Set, sinkName, block::property::kEcho, {}, std::format("send-{}-{}", thread, request))) {
                        refused[thread].insert(request);
                        nRefused.fetch_add(1UZ, std::memory_order_relaxed);
                    }
                }
            });
        }

        std::map<std::string, std::size_t> nAnswers;
        const auto                         takeAnswers = [&runtime, &nAnswers] {
            for (const RuntimeEvent& event : runtime->pollEvents()) {
                if (event.command == RuntimeCommand::Final && event.clientRequestID.starts_with("send-")) {
                    ++nAnswers[event.clientRequestID];
                }
            }
        };
        constexpr std::chrono::seconds kAnswerLimit{30};
        const auto                     deadline = std::chrono::steady_clock::now() + kAnswerLimit;
        while (nAnswers.size() + nRefused.load() < kRequests && std::chrono::steady_clock::now() < deadline) {
            takeAnswers();
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        for (std::thread& sender : senders) {
            sender.join();
        }
        runtime->stop();
        takeAnswers();

        std::size_t              nAnsweredOnce = 0UZ;
        std::vector<std::string> missing; // the requests taken and not answered
        for (std::size_t thread = 0UZ; thread < kThreads; ++thread) {
            for (std::size_t request = 0UZ; request < kRequestsPerThread; ++request) {
                const std::string id       = std::format("send-{}-{}", thread, request);
                const auto        answered = nAnswers.find(id);
                nAnsweredOnce += answered != nAnswers.end() && answered->second == 1UZ ? 1UZ : 0UZ;
                if (answered == nAnswers.end() && !refused[thread].contains(request)) {
                    missing.push_back(id);
                }
            }
        }
        const std::vector<std::string> named(missing.begin(), missing.begin() + static_cast<std::ptrdiff_t>(std::min(missing.size(), 10UZ)));
        expect(missing.empty()) << std::format("{} answers and {} refused sends came of {} requests, waited for at most {} s; missing replies ({}, at most ten named): {}", nAnswers.size(), nRefused.load(), kRequests, kAnswerLimit.count(), missing.size(), gr::join(named));
        expect(eq(nRefused.load(), 0UZ)) << "a send to an input with room was refused";
        expect(eq(nAnsweredOnce, kRequests)) << "a request was lost or answered twice";
        expect(eq(nAnswers.size(), kRequests)) << "a reply carried an id no thread sent";
    };

    "a message the full scheduler input drops is send()'s error, and every message it takes is a success"_test = [] {
        auto runtime = Runtime::create(RuntimeGraph{});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        const auto nDropped = [] { return message::droppedMessageCount().load(std::memory_order_relaxed); };

        // No run drains the scheduler's input. The loop ends at the first drop. The cap stops it if nothing drops.
        constexpr std::size_t             kMaxSends     = 1UZ << 16U;
        std::size_t                       nSent         = 0UZ;
        std::size_t                       nTakenRefused = 0UZ;
        bool                              dropped       = false;
        std::expected<void, RuntimeError> sentAtDrop;
        while (!dropped && nSent < kMaxSends) {
            const std::size_t                 nDroppedBefore = nDropped();
            std::expected<void, RuntimeError> sent           = runtime->send(RuntimeCommand::Heartbeat, "", "qa_flood");
            ++nSent;
            dropped = nDropped() != nDroppedBefore;
            if (dropped) {
                sentAtDrop = sent;
            } else if (!sent) {
                ++nTakenRefused;
            }
        }
        expect(fatal(dropped)) << std::format("{} sends filled no input", nSent);
        expect(eq(nTakenRefused, 0UZ)) << "a message the input took was reported as an error";
        expect(fatal(!sentAtDrop.has_value())) << std::format("send {} was dropped and returned success", nSent);
        expect(sentAtDrop.error().message.contains("full")) << sentAtDrop.error().message;

        const std::size_t nDroppedBefore = nDropped();
        expect(!runtime->send(RuntimeCommand::Set, "", "qa_flood", {{"gain", 1.0f}}).has_value()) << "a second send to the full input returned success";
        expect(eq(nDropped() - nDroppedBefore, 1UZ)) << "the refused send was not counted as one drop";
    };
};

const boost::ut::suite<"refusals return"> refusalTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a recipe missing a required parameter is reported with its reason, not as an unknown type"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);

        const auto refused = graph->emplace("qa::LevelRecipe", "recipe");
        expect(fatal(!refused.has_value())) << "a recipe missing a required parameter was built";
        expect(!refused.error().message.contains("unknown block type")) << refused.error().message;
        expect(refused.error().message.contains("level")) << refused.error().message;
        expect(eq(graph->blocks(RuntimeGraph::Recursive::No).size(), 1UZ)) << "a refused recipe joined the graph";

        expect(graph->emplace("qa::LevelRecipe", "recipe", {{"level", 2.0f}}).has_value()) << "the recipe with its parameter is built";
    };

    // the recipe is built from the parameters its definition exports and takes the other keys as settings
    "a recipe takes its exported parameter and a setting its definition does not export"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);

        const auto refused = graph->emplace("qa::LevelRecipe", "refused", {{"level", 2.0f}, {"compute_domain", 7.0f}});
        expect(fatal(!refused.has_value())) << "a setting of the wrong type was taken";
        expect(refused.error().message.contains("compute_domain")) << refused.error().message;
        expect(eq(graph->blocks(RuntimeGraph::Recursive::No).size(), 1UZ)) << "a recipe whose setting was refused joined the graph";

        const auto recipe = graph->emplace("qa::LevelRecipe", "recipe", {{"level", 2.0f}, {"disconnect_on_done", false}});
        expect(fatal(recipe.has_value())) << messageOf(recipe);
        const std::expected<bool, settings::Rejected> disconnects = recipe->get<bool>("disconnect_on_done");
        expect(disconnects.has_value() && !*disconnects) << "the setting the recipe does not export is not in force";
        const auto inner = graph->find("inner");
        expect(fatal(inner.has_value())) << messageOf(inner);
        expect(eq(floatAt(settings::heldValues(inner->get()), "gain").value_or(0.0f), 2.0f)) << "the exported parameter did not reach the interior setting";
    };

    "a staged value the block cannot convert stages none of the keys beside it"_test = [] {
        registerTestBlocks();
        auto         scaleBlock = std::make_shared<BlockWrapper<Scale>>();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        auto         scale  = graph.add(std::shared_ptr<BlockModel>(scaleBlock), "scale");
        auto         sink   = graph.emplace("qa::RecordingSink", "refused-sink");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        // The map's key order is not fixed. Each key takes a turn as the refused one, so in some call a key whose value
        // converts comes before it.
        const property_map accepted{{"gain", 5.0f}, {"enabled", false}, {"taps", std::vector<float>{2.0f}}};
        const property_map before = settings::heldValues(scale->get());
        for (const std::string refusedKey : {"gain", "enabled", "taps"}) {
            property_map parameters = accepted;
            parameters.insert_or_assign(std::pmr::string(refusedKey), std::string("loud"));
            const std::expected<settings::Values, settings::Rejected> refused = scale->set(parameters);
            expect(fatal(!refused.has_value())) << refusedKey << ": a value that does not convert was taken";
            expect(settings::heldValues(scale->get()) == before) << refusedKey << ": a refused call staged the keys whose values converted";
        }

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("refused-sink");
        for (const auto& [key, value] : before) {
            expect(scale->get<pmt::Value>(std::string_view(key)) == value) << key << ": the run applied a value of a refused call";
        }
    };

    "a block built with a value it refuses is refused by add()"_test = [] {
        RuntimeGraph                                            graph;
        std::optional<std::expected<BlockHandle, RuntimeError>> refused;
        expect(nothrow([&] { refused.emplace(graph.add(std::make_shared<BlockWrapper<Scale>>(property_map{{"gain", std::string("loud")}}), "refused")); }));
        expect(fatal(refused.has_value() && !refused->has_value())) << "a block that refused its parameters was added";
        expect(graph.blocks().empty()) << "a refused block stayed in the graph";
    };

    "a scheduler setting that is misspelled or refused is refused by create()"_test = [] {
        registerTestBlocks();
        const auto misspelled = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_msx", gr::Size_t{10U}}});
        expect(fatal(!misspelled.has_value())) << "a key the scheduler does not declare was dropped";
        expect(misspelled.error().message.contains("timeout_msx")) << "the refusal names the key: " << misspelled.error().message;

        RuntimeGraph kept;
        expect(fatal(kept.emplace("qa::Scale", "scale").has_value()));
        expect(!Runtime::create(std::move(kept), Runtime::kDefaultScheduler, property_map{{"timeout_msx", gr::Size_t{10U}}}).has_value());
        expect(eq(kept.blocks().size(), 1UZ)) << "a refused create() took the caller's graph";
        expect(Runtime::create(std::move(kept)).has_value()) << "the graph a refused create() left is not taken by a good one";

        std::optional<std::expected<Runtime, RuntimeError>> refused;
        expect(nothrow([&] { refused.emplace(Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_ms", std::string("soon")}})); }));
        expect(fatal(refused.has_value() && !refused->has_value())) << "a value the scheduler refuses was taken";

        expect(!Runtime::create(RuntimeGraph{}, "gr::scheduler::NoSuchScheduler").has_value()) << "an unknown scheduler type was built";
        expect(Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_ms", gr::Size_t{10U}}}).has_value()) << "a declared key with a good value is refused";
    };

    "emplace() refuses a scheduler type and names fromYaml() as the place for a nested scheduler"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        const auto   nested = graph.emplace(Runtime::kDefaultScheduler, "nested");
        expect(fatal(!nested.has_value())) << "emplace() built a scheduler as a nested block";
        expect(nested.error().message.contains("fromYaml()")) << nested.error().message;
        expect(graph.blocks().empty()) << "a refused scheduler stayed in the graph";
    };

    "the scheduler's handle refuses a staged setting and names create() as the place for it"_test = [] {
        registerTestBlocks();
        auto runtime = Runtime::create(RuntimeGraph{});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        BlockHandle                                         scheduler = runtime->scheduler();
        const std::expected<gr::Size_t, settings::Rejected> before    = scheduler.get<gr::Size_t>("timeout_ms");
        expect(fatal(before.has_value())) << messageOf(before);
        expect(scheduler.writableMembers().contains("timeout_ms")) << "the scheduler does not list its own setting";

        const std::expected<settings::Values, settings::Rejected> refused = scheduler.set({{"timeout_ms", gr::Size_t{77U}}});
        expect(fatal(!refused.has_value())) << "the scheduler's handle set a setting outside Runtime::create()";
        expect(fatal(eq(refused.error().size(), 1UZ)));
        expect(refused.error().front().key.empty()) << "the handle's own refusal names a key";
        expect(refused.error().front().reason.contains("Runtime::create()")) << messageOf(refused);
        expect(!scheduler.check({{"timeout_ms", gr::Size_t{77U}}}).has_value()) << "the scheduler's handle checked a setting outside Runtime::create()";
        expect(scheduler.get<gr::Size_t>("timeout_ms") == before) << "the refused call changed the scheduler's setting";
    };

    "a block's handle sets, checks and reads as the block's settings do, and an empty handle refuses each call"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         scale  = graph.emplace("qa::Scale", "scale", {{"gain", 2.0f}});
        auto         sink   = graph.emplace("qa::CountingSink", "handle-forms");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        const std::expected<settings::Values, settings::Rejected> stopped = scale->set("gain", 3.0f, settings::noWait);
        expect(fatal(stopped.has_value() && stopped->contains("gain"))) << messageOf(stopped);
        expect(eq(stopped->at("gain").reason, std::string(settings::kPendingNotRunning)));
        expect(scale->get<float>("gain") == 3.0f) << "a read does not give the value that waits for the start";
        const std::expected<settings::Value, settings::Rejected> undeclared = scale->get("qa_undeclared");
        expect(fatal(!undeclared.has_value()));
        expect(eq(undeclared.error().front().key, std::string("qa_undeclared")));
        const std::expected<void, settings::Rejected> checked = scale->check({{"gain", std::string("loud")}});
        expect(fatal(!checked.has_value())) << "the check took a value that does not convert";
        expect(eq(checked.error().front().key, std::string("gain")));
        expect(scale->get<float>("gain") == 3.0f) << "a check stored its value";

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        // with no timeout the call waits for the running block's apply, so the key settles and the result holds no entry
        const std::expected<settings::Values, settings::Rejected> applied = scale->set({{"gain", 5.0f}});
        expect(applied.has_value() && applied->empty()) << messageOf(applied);
        const std::expected<settings::Values, settings::Rejected> read = scale->get();
        expect(fatal(read.has_value())) << messageOf(read);
        const std::expected<settings::Values, settings::Rejected> restored = scale->set(gr::testing::writableValues(*scale, read), std::chrono::milliseconds(30000));
        expect(restored.has_value() && restored->empty()) << messageOf(restored);
        expect(scale->get<float>("gain") == 5.0f);
        runtime->stop();

        BlockHandle                                               empty;
        const std::expected<settings::Values, settings::Rejected> setEmpty = empty.set({{"gain", 1.0f}});
        expect(fatal(!setEmpty.has_value() && eq(setEmpty.error().size(), 1UZ)));
        expect(setEmpty.error().front().key.empty());
        expect(!empty.check({}).has_value());
        expect(!empty.get().has_value());
        expect(!empty.get<float>("gain").has_value());
    };
};

const boost::ut::suite<"native graph adoption"> nativeAdoptionTests = [] {
    using namespace boost::ut;
    using namespace gr;
    "adopt preserves typed blocks and runs through Runtime"_test = [] {
        auto  graph  = std::make_unique<Graph>();
        auto& source = graph->emplaceBlock<qa_runtime::RampSource>({{"n_samples", gr::Size_t{64}}});
        auto& sink   = graph->emplaceBlock<qa_runtime::RecordingSink>({{"name", "adopted_sink"}});
        expect(graph->connect<"out", "in">(source, sink).has_value());
        auto adopted = RuntimeGraph::adopt(std::move(graph), {});
        expect(eq(adopted.blocks().size(), std::size_t{2}));
        auto runtime = Runtime::create(std::move(adopted));
        expect(runtime.has_value()) << fatal;
        bool called = false;
        runtime->withScheduler([&](SchedulerModel& scheduler) {
            called = true;
            expect(scheduler.asBlockModel() != nullptr);
        });
        expect(called);
        expect(eq(runtime->blocks().size(), std::size_t{2}));
        expect(runtime->runAndWait().has_value());
        expect(eq(qa_runtime::takeCollected("adopted_sink").samples.size(), std::size_t{64}));
    };
};

const boost::ut::suite<"graph editing and listing"> graphEditingTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a subgraph with exported ports carries the stream"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source   = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         subgraph = graph.emplaceSubgraph("amplifier");
        auto         sink     = graph.emplace("qa::RecordingSink", "subgraph-sink");
        expect(fatal(source.has_value() && subgraph.has_value() && sink.has_value()));

        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value())) << messageOf(inner);
        auto scale = inner->emplace("qa::Scale", "scale", {{"gain", 3.0f}});
        expect(fatal(scale.has_value())) << messageOf(scale);
        expect(inner->exportInputPort(*scale, "in").has_value());
        expect(inner->exportOutputPort(*scale, "out", "amplified").has_value());
        expect(subgraph->inputPortNames() == std::vector<std::string>{"in"});
        expect(subgraph->outputPortNames() == std::vector<std::string>{"amplified"});
        expect(eq(inner->exportedOutputPorts().size(), 1UZ));

        expect(graph.connect(*source, "out", *subgraph, "in").has_value());
        expect(graph.connect(*subgraph, "amplified", *sink, "in").has_value());
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());

        const Collected received = takeCollected("subgraph-sink");
        expect(fatal(eq(received.samples.size(), 4096UZ)));
        expect(eq(received.samples.back(), 3.0f * 4095.0f));
    };

    "an exported input takes no source from inside the subgraph"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         outside  = graph.emplace("qa::RampSource", "outside", {{"n_samples", gr::Size_t{128U}}});
        auto         subgraph = graph.emplaceSubgraph("group");
        expect(fatal(outside.has_value() && subgraph.has_value()));
        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value())) << messageOf(inner);
        auto inside   = inner->emplace("qa::RampSource", "inside", {{"n_samples", gr::Size_t{64U}}});
        auto fed      = inner->emplace("qa::RecordingSink", "fed-inside");
        auto exported = inner->emplace("qa::RecordingSink", "fed-outside");
        expect(fatal(inside.has_value() && fed.has_value() && exported.has_value()));

        expect(inner->connect(*inside, "out", *fed, "in").has_value());
        expect(!inner->exportInputPort(*fed, "in", "taken").has_value()) << "the input has a source inside";
        expect(inner->exportInputPort(*exported, "in", "feed").has_value());
        expect(graph.connect(*outside, "out", *subgraph, "feed").has_value());
        expect(!inner->connect(*inside, "out", *exported, "in").has_value()) << "the input's source is outside";
        expect(subgraph->inputPortNames() == std::vector<std::string>{"feed"});

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("fed-inside").samples.size(), 64UZ));
        expect(eq(takeCollected("fed-outside").samples.size(), 128UZ));
    };

    "a graph lists its edges, and a listed edge is disconnected"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source");
        auto         sum    = graph.emplace("qa::SumInputs", "sum");
        expect(fatal(source.has_value() && sum.has_value()));
        expect(graph.connect(*source, "out", *sum, "in#0").has_value());
        expect(graph.connect(*source, "out", *sum, "in#1", {.minBufferSize = 8192UZ, .weight = 7, .name = "delayed"}).has_value());

        const std::vector<RuntimeEdge> edges = graph.edges();
        expect(fatal(eq(edges.size(), 2UZ)));
        const RuntimeEdge& delayed = edges.back();
        expect(eq(delayed.sourceBlock.uniqueName(), source->uniqueName()));
        expect(eq(delayed.sourcePort, std::string("out")));
        expect(eq(delayed.destinationBlock.uniqueName(), sum->uniqueName()));
        expect(eq(delayed.destinationPort, std::string("in#1")));
        expect(eq(delayed.edge.minBufferSize, 8192UZ));
        expect(eq(delayed.edge.weight, 7));
        expect(eq(delayed.edge.name, std::string("delayed")));

        const auto disconnected = graph.disconnect(delayed.sourceBlock, delayed.sourcePort, delayed.destinationBlock, delayed.destinationPort);
        expect(disconnected.has_value()) << messageOf(disconnected);
        const std::vector<RuntimeEdge> remaining = graph.edges();
        expect(fatal(eq(remaining.size(), 1UZ)));
        expect(eq(remaining.front().destinationPort, std::string("in#0")));
    };

    "a removed block leaves with its edges, and the rest of the graph runs"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         kept   = graph.emplace("qa::RecordingSink", "kept-sink");
        auto         tap    = graph.emplace("qa::RecordingSink", "removed-sink");
        expect(fatal(source.has_value() && kept.has_value() && tap.has_value()));
        expect(graph.connect(*source, "out", *kept, "in").has_value());
        expect(graph.connect(*source, "out", *tap, "in").has_value());

        const auto removed = graph.remove(*tap);
        expect(removed.has_value()) << messageOf(removed);
        expect(!graph.find("removed-sink").has_value());
        expect(eq(graph.edges().size(), 1UZ));

        auto subgraph = graph.emplaceSubgraph("group");
        expect(fatal(subgraph.has_value()));
        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value())) << messageOf(inner);
        auto scale = inner->emplace("qa::Scale", "scale");
        expect(fatal(scale.has_value()));
        expect(inner->exportOutputPort(*scale, "out").has_value());
        expect(!inner->remove(*scale).has_value()) << "a block with an exported port is removed";
        expect(inner->unexportOutputPort(*scale, "out").has_value());
        expect(inner->remove(*scale).has_value());
        expect(subgraph->outputPortNames().empty());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("kept-sink").samples.size(), 4096UZ));
        expect(takeCollected("removed-sink").samples.empty());
    };

    "a block's ports are described"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         sum     = graph.emplace("qa::SumInputs", "sum");
        auto         chunked = graph.add(std::make_shared<BlockWrapper<ControlledChunks>>(), "chunked");
        expect(fatal(sum.has_value() && chunked.has_value()));

        const std::vector<RuntimePort> elements = graph.inputPorts(*sum);
        expect(fatal(eq(elements.size(), 2UZ)));
        expect(eq(elements[1].name, std::string("in#1")));
        expect(eq(elements[1].collection, std::string("in")));
        expect(eq(elements[1].index, 1UZ));

        const std::vector<RuntimePort> inputs = graph.inputPorts(*chunked);
        expect(fatal(eq(inputs.size(), 2UZ)));
        expect(eq(inputs[0].name, std::string("control")));
        expect(inputs[0].isMessage);
        expect(eq(inputs[1].name, std::string("in")));
        expect(eq(inputs[1].typeName, std::string("float32")));
        expect(inputs[1].isInput && inputs[1].isOptional && !inputs[1].isSynchronous && !inputs[1].isMessage && !inputs[1].isConnected);
        expect(eq(inputs[1].minSamples, 64UZ));
        expect(eq(inputs[1].maxSamples, 1024UZ));

        const std::vector<RuntimePort> outputs = graph.outputPorts(*chunked);
        expect(fatal(eq(outputs.size(), 1UZ)));
        expect(!outputs[0].isInput && !outputs[0].isOptional && outputs[0].isSynchronous);
    };

    "graph() reads the running graph"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("viewed-sink");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        const RuntimeGraph             running = runtime->graph();
        const std::vector<RuntimeEdge> edges   = running.edges();
        expect(eq(running.blocks().size(), 2UZ));
        expect(fatal(eq(edges.size(), 1UZ)));
        expect(eq(edges.front().sourceBlock.name(), std::string("source")));
        expect(eq(edges.front().destinationBlock.name(), std::string("viewed-sink")));
        const std::vector<RuntimePort> inputs = running.inputPorts(edges.front().destinationBlock);
        expect(fatal(eq(inputs.size(), 1UZ)));
        expect(inputs.front().isConnected);
        runtime->stop();
    };
};

const boost::ut::suite<"graph documents and type lists"> graphDocumentTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a graph saved and loaded again runs the same"_test = [] {
        registerTestBlocks();
        RuntimeGraph original;
        auto         source = original.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{1000U}}});
        auto         scale  = original.emplace("qa::Scale", "scale", {{"gain", 3.0f}});
        auto         sink   = original.emplace("qa::RecordingSink", "saved-sink");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(original.connect(*source, "out", *scale, "in", {.minBufferSize = 8192UZ}).has_value());
        expect(original.connect(*scale, "out", *sink, "in").has_value());

        const auto document = original.toYaml();
        expect(fatal(document.has_value())) << messageOf(document);
        auto loaded = RuntimeGraph::fromYaml(*document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const std::vector<RuntimeEdge> edges = loaded->edges();
        expect(eq(edges.size(), 2UZ));
        expect(std::ranges::any_of(edges, [](const RuntimeEdge& edge) { return edge.edge.minBufferSize == 8192UZ; }));

        auto runtime = Runtime::create(std::move(*loaded));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        const Collected received = takeCollected("saved-sink");
        expect(fatal(eq(received.samples.size(), 1000UZ)));
        expect(eq(received.samples.back(), 3.0f * 999.0f));
    };

    "an edge loaded by port index stays with its port when an export is withdrawn"_test = [] {
        registerTestBlocks();
        auto graph = RuntimeGraph::fromYaml(R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: pair
    graph:
      blocks:
        - id: qa::RampSource
          parameters:
            name: one
        - id: qa::RampSource
          parameters:
            name: two
      exported_ports:
        - [one, OUTPUT, out, first]
        - [two, OUTPUT, out, second]
  - id: qa::RecordingSink
    parameters:
      name: indexed-sink
connections:
  - [pair, 0, indexed-sink, 0]
)yaml");
        expect(fatal(graph.has_value())) << messageOf(graph);
        const auto pair = graph->find("pair");
        const auto sink = graph->find("indexed-sink");
        expect(fatal(pair.has_value() && sink.has_value()));
        auto inner = graph->interior(*pair);
        expect(fatal(inner.has_value())) << messageOf(inner);
        const auto one = inner->find("one");
        expect(fatal(one.has_value()));
        expect(inner->unexportOutputPort(*one, "out").has_value());

        const std::vector<RuntimeEdge> edges = graph->edges();
        expect(fatal(eq(edges.size(), 1UZ)));
        expect(eq(edges.front().sourcePort, std::string("first")));

        auto runtime = Runtime::create(std::move(*graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(!runtime->runAndWait().has_value()) << "the edge names a port that is gone";
        expect(runtime->graph().disconnect(*pair, "first", *sink, "in").has_value());
        expect(runtime->graph().edges().empty());
    };

    "the listed types are the ones a graph and a runtime take"_test = [] {
        registerTestBlocks();
        expect(std::ranges::contains(RuntimeGraph::availableBlockTypes(), "qa::Scale"));
        expect(std::ranges::contains(RuntimeGraph::availableSchedulerTypes(), Runtime::kDefaultScheduler));
    };
};
