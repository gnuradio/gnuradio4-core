#include <boost/ut.hpp>

#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Graph_yaml_importer.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

#include "settings_utils.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * The GRC round trip: a graph saved by gr::saveGrc and read back by gr::loadGrc is the same graph.
 *
 * Blocks, settings, meta_information, collection ports, transparent subgraphs and exported ports all
 * travel through the YAML, and a graph that came back through it runs and terminates like the one it
 * was written from.
 *
 * gnuradio4-core carries no standard block library, so the blocks are defined and registered here.
 */

namespace qa_grc {

using namespace gr;
using boost::ut::eq;
using boost::ut::expect;

inline std::mutex& collectorMutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::map<std::string, std::vector<float>>& collector() {
    static std::map<std::string, std::vector<float>> collected;
    return collected;
}

inline std::vector<float> takeCollected(const std::string& sinkName) {
    std::lock_guard guard(collectorMutex());
    auto            entry = collector().find(sinkName);
    if (entry == collector().end()) {
        return {};
    }
    std::vector<float> result = std::move(entry->second);
    collector().erase(entry);
    return result;
}

struct RampSource : Block<RampSource> {
    PortOut<float> out;

    struct Settings {
        Annotated<gr::Size_t, Doc<"samples to emit before finishing, or 0 to run until stopped">> n_samples = 4096U;

        GR_MAKE_REFLECTABLE(Settings, n_samples);
    } settings;

    GR_MAKE_REFLECTABLE(RampSource, out, settings);

    gr::Size_t emitted = 0U;

    explicit RampSource(property_map init = {}) : Block<RampSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        if (settings.n_samples > 0U && emitted >= settings.n_samples) {
            outSpan.publish(0UZ);
            return work::Status::DONE;
        }
        const std::size_t room = settings.n_samples > 0U ? std::min(outSpan.size(), static_cast<std::size_t>(settings.n_samples - emitted)) : outSpan.size();
        if (room == 0UZ) {
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < room; ++i) {
            outSpan[i] = static_cast<float>(emitted + static_cast<gr::Size_t>(i));
        }
        emitted += static_cast<gr::Size_t>(room);
        outSpan.publish(room);
        return work::Status::OK;
    }
};

struct Scale : Block<Scale> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float, Doc<"output = gain * input">>        gain    = 1.0f;
        Annotated<std::string>                                label   = "scale";
        Annotated<bool>                                       enabled = true;
        Annotated<std::vector<float>, Doc<"carried, unused">> taps    = std::vector<float>{1.0f};

        GR_MAKE_REFLECTABLE(Settings, gain, label, enabled, taps);
    } settings;

    GR_MAKE_REFLECTABLE(Scale, in, out, settings);

    explicit Scale(property_map init = {}) : Block<Scale>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return settings.enabled ? value * settings.gain : value; }
};

/// a multi-input block: its inputs are one collection port, addressed "in#0" and "in#1"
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
        std::ranges::copy(inSpans[0], outSpan.begin());
        for (std::size_t port = 1UZ; port < inSpans.size(); ++port) {
            std::ranges::transform(outSpan, inSpans[port], outSpan.begin(), std::plus<float>{});
        }
        return work::Status::OK;
    }
};

/// Two inputs with the same external name deliberately suppress the port schema.
struct AmbiguousInputs : Block<AmbiguousInputs> {
    PortIn<float>         first;
    PortIn<float>         second;
    static constexpr auto offset = refl::data_member_count<Block<AmbiguousInputs>>;
    using OverridePortList       = meta::typelist<PortIn<float>::make_port_descriptor<"in", gr::detail::SinglePort, 0, offset>, PortIn<float>::make_port_descriptor<"in", gr::detail::SinglePort, 0, offset + 1>>;
    GR_MAKE_REFLECTABLE(AmbiguousInputs, first, second);

    void processOne(float, float) const noexcept {}
};

struct RecordingSink : Block<RecordingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(RecordingSink, in);

    explicit RecordingSink(property_map init = {}) : Block<RecordingSink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        {
            std::lock_guard     guard(collectorMutex());
            std::vector<float>& samples = collector()[std::string(this->name)];
            samples.insert(samples.end(), inSpan.begin(), inSpan.end());
        }
        inSpan.consumeTags(inSpan.size());
        std::ignore = inSpan.consume(inSpan.size());
        return work::Status::OK;
    }
};

/// a block that reads a setting in its constructor, as a block sizing itself from its construction argument does
struct ConstructionRecorder : Block<ConstructionRecorder> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float> gain           = 1.0f;
        std::string      ui_constraints = "unset";

        GR_MAKE_REFLECTABLE(Settings, gain, ui_constraints);
    } settings;

    GR_MAKE_REFLECTABLE(ConstructionRecorder, in, out, settings);

    std::string          constraintsAtConstruction;
    std::optional<float> gainAtConstruction; // the gain in the constructor's argument, if it held one

    // a graph file's untagged real number is a double, a caller's setting here a float
    explicit ConstructionRecorder(property_map init = {}) : Block<ConstructionRecorder>(init) {
        if (const auto it = init.find("ui_constraints"); it != init.end()) {
            constraintsAtConstruction = it->second.value_or(std::string_view{});
        }
        if (const auto it = init.find("gain"); it != init.end()) {
            if (const float* given = it->second.get_if<float>(); given != nullptr) {
                gainAtConstruction = *given;
            } else if (const double* fromFile = it->second.get_if<double>(); fromFile != nullptr) {
                gainAtConstruction = static_cast<float>(*fromFile);
            }
        }
    }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.gain; }
};

inline void registerTestBlocks() {
    static const bool registered = [] {
        BlockRegistry& registry = globalBlockRegistry();
        return registry.insert<RampSource>("=qa::RampSource") && registry.insert<Scale>("=qa::Scale")                  //
               && registry.insert<SumInputs>("=qa::SumInputs") && registry.insert<RecordingSink>("=qa::RecordingSink") //
               && registry.insert<ConstructionRecorder>("=qa::ConstructionRecorder");
    }();
    expect(registered) << "the test blocks must reach the global registry";
}

/// a scheduler that keeps the map its constructor receives
struct ConstructionRecordingScheduler : gr::scheduler::Simple<> {
    property_map constructedWith; // the constructor's argument

    explicit ConstructionRecordingScheduler(property_map init = {}) : gr::scheduler::Simple<>(init), constructedWith(std::move(init)) {}
};

/// a scheduler a graph file can name for a managed subgraph
inline void registerTestScheduler() {
    static const bool registered = gr::globalSchedulerRegistry().insert<ConstructionRecordingScheduler>("=qa::Simple");
    expect(registered) << "the test scheduler must reach the global registry";
}

inline BlockModel& onlyBlock(const gr::Graph& graph) {
    expect(boost::ut::fatal(eq(graph.blocks().size(), 1UZ)));
    return *graph.blocks().front();
}

inline void collectUniqueNames(const gr::Graph& graph, std::vector<std::string>& names) {
    for (const auto& block : graph.blocks()) {
        names.emplace_back(block->uniqueName());
        if (const gr::Graph* interior = block->graph(); interior != nullptr) {
            collectUniqueNames(*interior, names);
        }
    }
}

/**
 * The dump with every unique name replaced by the position of its block in the graph.
 *
 * Unique names are minted per process, so the same structure saved twice never produces the same text.
 * The result is the parsed document rather than its text: a property_map does not serialize its keys in
 * a stable order, so two dumps of the same graph differ as text and not as structure. Comparing the
 * parsed documents is the statement worth making about the blocks, their settings and their connections.
 */
inline gr::property_map canonicalGrc(PluginLoader& loader, const gr::Graph& graph) {
    std::string text = gr::saveGrc(loader, graph);

    std::vector<std::string> names;
    collectUniqueNames(graph, names);

    std::vector<std::pair<std::string, std::string>> substitutions;
    substitutions.reserve(names.size());
    for (std::size_t index = 0UZ; index < names.size(); ++index) {
        substitutions.emplace_back(names[index], std::format("<block{}>", index));
    }
    // longest first, so one unique name that is a prefix of another cannot claim its text
    std::ranges::stable_sort(substitutions, [](const auto& lhs, const auto& rhs) { return lhs.first.size() > rhs.first.size(); });

    for (const auto& [from, to] : substitutions) {
        for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
            text.replace(at, from.size(), to);
        }
    }

    auto parsed = pmt::yaml::deserialize(text);
    boost::ut::expect(parsed.has_value()) << "a dump this writer produced must parse";
    return parsed.value_or(gr::property_map{});
}

/// the graph, saved, loaded and saved again -- so the second document is what the reader made of the first
inline std::pair<gr::property_map, gr::property_map> roundTrip(PluginLoader& loader, const gr::Graph& graph) {
    gr::property_map before = canonicalGrc(loader, graph);
    auto             loaded = gr::loadGrc(loader, gr::saveGrc(loader, graph));
    return {std::move(before), canonicalGrc(loader, *loaded)};
}

/**
 * The first field the two documents disagree on, or an empty string when they agree.
 *
 * This is the comparison, not just a message for one: maps are compared key by key and sequences element
 * by element, so a container that carries the same values under different internal extents counts as
 * equal. pmt::Value::operator== does not, and a YAML round trip does not preserve that metadata.
 */
inline std::string describeDifference(const gr::property_map& lhs, const gr::property_map& rhs, const std::string& path = {});

inline std::string describeValueDifference(const pmt::Value& lhs, const pmt::Value& rhs, const std::string& path) {
    if (const auto lhsMap = lhs.get_if<gr::property_map>(), rhsMap = rhs.get_if<gr::property_map>(); lhsMap != nullptr && rhsMap != nullptr) {
        return describeDifference(*lhsMap, *rhsMap, path);
    }
    if (const auto lhsSeq = lhs.get_if<Tensor<pmt::Value>>(), rhsSeq = rhs.get_if<Tensor<pmt::Value>>(); lhsSeq != nullptr && rhsSeq != nullptr) {
        if (lhsSeq->size() != rhsSeq->size()) {
            return std::format("{}: {} entries became {}", path, lhsSeq->size(), rhsSeq->size());
        }
        for (std::size_t index = 0UZ; index < lhsSeq->size(); ++index) {
            if (std::string difference = describeValueDifference((*lhsSeq)[index], (*rhsSeq)[index], std::format("{}[{}]", path, index)); !difference.empty()) {
                return difference;
            }
        }
        return {};
    }
    if (lhs == rhs || std::format("{}", lhs) == std::format("{}", rhs)) {
        return {};
    }
    return std::format("{}: {} became {}", path, lhs, rhs);
}

inline std::string describeDifference(const gr::property_map& lhs, const gr::property_map& rhs, const std::string& path) {
    for (const auto& [key, value] : lhs) {
        const auto found = rhs.find(key);
        if (found == rhs.cend()) {
            return std::format("{}/{} was dropped", path, std::string(key));
        }
        if (std::string difference = describeValueDifference(value, found->second, std::format("{}/{}", path, std::string(key))); !difference.empty()) {
            return difference;
        }
    }
    for (const auto& [key, value] : rhs) {
        if (!lhs.contains(key)) {
            return std::format("{}/{} appeared", path, std::string(key));
        }
    }
    return {};
}

/**
 * A definitions root carrying one recipe, written to a temporary directory.
 *
 * A recipe reaches a graph file only through a PluginLoader's definition roots, and its interior
 * gain is derived from `gain_factor`, which is declared without a default and is therefore
 * required: the composite cannot be built until the value is known.
 */
struct RecipeAssetRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "gr4_qa_grc_recipe";

    RecipeAssetRoot() {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        std::ofstream index(path / "index.yaml");
        index << "assets:\n  - file: gain_recipe.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-15-10:00:00\"\n    block_type: qa::GainRecipe\n";
        std::ofstream asset(path / "gain_recipe.yaml");
        asset << R"yaml(definition_metadata:
  block_type: qa::GainRecipe
blocks:
  - id: SUBGRAPH
    parameters:
      name: gain_recipe
    meta_information:
      role: demod
    exported_parameters:
      - name: gain_factor
        type: float32
      - name: ui_constraints
        type: float32
        default: !!float32 1.0
    graph:
      blocks:
        - id: "qa::Scale"
          parameters:
            name: inner
            gain: "=gain_factor"
      exported_ports:
        - [inner, INPUT, in, in]
        - [inner, OUTPUT, out, out]
)yaml";
    }

    RecipeAssetRoot(const RecipeAssetRoot&)            = delete;
    RecipeAssetRoot& operator=(const RecipeAssetRoot&) = delete;

    ~RecipeAssetRoot() { std::filesystem::remove_all(path); }
};

/// a loader over its own registry, so the recipe's interior id resolves without the global one
inline gr::PluginLoader recipeLoader(const std::vector<std::string>& roots) {
    static BlockRegistry     registry;
    static SchedulerRegistry schedulers;
    static const bool        registered = registry.insert<Scale>("=qa::Scale");
    boost::ut::expect(registered) << "the interior block must reach the recipe loader's registry";
    return PluginLoader(registry, schedulers, roots);
}

/// the unique names of the graph's blocks in insertion order, comma separated
inline std::string blockNames(const gr::Graph& graph) {
    std::string names;
    for (const std::shared_ptr<BlockModel>& block : graph.blocks()) {
        names += std::format("{}{}", names.empty() ? "" : ", ", block->uniqueName());
    }
    return names;
}

/// `disconnect_on_done` as the block's settings read it, true when it is missing
inline bool disconnectsOnDone(const BlockModel& block) { return block.get<bool>("disconnect_on_done").value_or(true); }

/// the message of the gr::exception `call` throws, empty when it throws none
inline std::string refusalOf(const std::function<void()>& call) {
    try {
        call();
    } catch (const gr::exception& refusal) {
        return refusal.message;
    }
    return {};
}

inline std::size_t countCategory(const gr::Graph& graph, block::Category category) {
    return static_cast<std::size_t>(std::ranges::count_if(graph.blocks(), [category](const auto& block) { return block->blockCategory() == category; }));
}

} // namespace qa_grc

const boost::ut::suite<"GRC round trip"> grcTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_grc;

    "a flat graph is the same graph after a round trip"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 1024U}});
        auto&     scale  = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 3.0f}, {"label", std::string("front")}, {"enabled", true}});
        auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string("flat-sink")}});
        expect(flow.connect<"out", "in">(source, scale).has_value());
        expect(flow.connect<"out", "in">(scale, sink).has_value());

        const auto [before, after]   = roundTrip(loader, flow);
        const std::string difference = describeDifference(before, after);
        expect(difference.empty()) << difference;
    };

    "the current block alone supplies the port schema on reload"_test = [] {
        BlockRegistry     oldRegistry, currentRegistry, ambiguousRegistry;
        SchedulerRegistry schedulers;
        expect(fatal(oldRegistry.insert<RecordingSink>("=qa::ChangingBlock")));
        expect(fatal(currentRegistry.insert<Scale>("=qa::ChangingBlock")));
        expect(fatal(ambiguousRegistry.insert<AmbiguousInputs>("=qa::ChangingBlock")));
        PluginLoader oldLoader(oldRegistry, schedulers, {});
        PluginLoader currentLoader(currentRegistry, schedulers, {});
        PluginLoader ambiguousLoader(ambiguousRegistry, schedulers, {});

        constexpr std::string_view legacy   = R"yaml(blocks:
  - id: qa::ChangingBlock
    parameters:
      name: example
      ui_constraints: {x: 10}
    meta_information:
      application: keep
      "gr:port_schema": {version: 42}
      "gain::access": read_only
      "bogus::type": int64
)yaml";
        const auto                 original = gr::loadGrc(oldLoader, legacy);
        const auto                 saved    = gr::saveGrc(oldLoader, *original);
        expect(saved.contains("meta_information") && !saved.contains("ui_constraints"));
        const auto& implementation = onlyBlock(*original).typeDeclarations();
        expect(implementation == RecordingSink::typeDeclarations());
        expect(!implementation.contains("bogus::type") && !implementation.contains("gain::access"));

        const auto  current = gr::loadGrc(currentLoader, saved);
        const auto& meta    = onlyBlock(*current).typeDeclarations();
        expect(meta.at("gr:port_schema") == Scale::typeDeclarations().at("gr:port_schema"));
        expect(!meta.contains("application"));
        expect(onlyBlock(*current).metaInformation() == onlyBlock(*original).metaInformation());
        expect(onlyBlock(*current).writableMembers().contains("gain"));
        const auto forged = gr::loadGrc(currentLoader, legacy);
        expect(onlyBlock(*forged).typeDeclarations() == meta);

        const auto  ambiguous = gr::loadGrc(ambiguousLoader, legacy);
        const auto& omitted   = onlyBlock(*ambiguous).typeDeclarations();
        expect(!omitted.contains("gr:port_schema"));
        expect(!omitted.contains("application"));
        expect(onlyBlock(*ambiguous).metaInformation().contains("gr:port_schema"));
        expect(gr::saveGrc(ambiguousLoader, *ambiguous).contains("gr:port_schema"));
    };

    "a subgraph preserves opaque metadata without declaring a port schema"_test = [] {
        auto&       loader = gr::globalPluginLoader();
        const auto  graph  = gr::loadGrc(loader, R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: group
    meta_information:
      application: keep
      "gr:port_schema":
        version: !!uint32 1
        inputs: {}
        outputs: {}
    graph:
      blocks: []
)yaml");
        const auto& meta   = onlyBlock(*graph).typeDeclarations();
        expect(!meta.contains("gr:port_schema"));
        expect(!meta.contains("application"));
        const auto saved = gr::saveGrc(loader, *graph);
        expect(saved.contains("gr:port_schema"));
        const auto reloaded = gr::loadGrc(loader, saved);
        expect(onlyBlock(*reloaded).metaInformation() == onlyBlock(*graph).metaInformation());
    };

    "settings survive the round trip"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     scale = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 2.5f}, {"label", std::string("carried")}, {"enabled", false}});
        std::ignore     = scale;

        auto loaded = gr::loadGrc(loader, gr::saveGrc(loader, flow));
        expect(eq(loaded->blocks().size(), 1UZ));

        const property_map parameters = gr::settings::heldValues(loaded->blocks().front()->get());
        expect(parameters.at("gain") == pmt::Value(2.5f)) << "a float setting did not survive";
        expect(parameters.at("label") == pmt::Value(std::string("carried"))) << "a string setting did not survive";
        expect(parameters.at("enabled") == pmt::Value(false)) << "a bool setting did not survive";
    };

    "a block's tag couplings survive the round trip, and the loaded block follows its key"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph          flow;
        auto&              scale = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 2.5f}});
        const property_map couplings{{"gain", std::string("foo:gain")}};
        expect(scale.setTagCouplings(couplings).has_value());

        const std::string dump = gr::saveGrc(loader, flow);
        expect(dump.contains("tag_couplings")) << "the saved graph holds no tag_couplings: " << dump;
        auto loaded = gr::loadGrc(loader, dump);
        expect(fatal(eq(loaded->blocks().size(), 1UZ)));
        gr::SettingsBase& settings = gr::settings::detail::settingsOf(*loaded->blocks().front());
        expect(settings.tagCouplings() == couplings) << "the table does not survive the round trip";

        const float taggedGain = 4.0f;
        std::ignore            = settings.tagEnters(property_map{{"foo:gain", taggedGain}});
        std::ignore            = gr::testing::applyStagedForTest(settings);
        expect(settings.get<float>("gain") == taggedGain) << "the gain the file sets does not follow the key the file couples it to";
    };

    "a graph file that couples a setting to a key the framework acts on is refused, naming the block"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::string document = R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
    tag_couplings:
      gain: "gr:reset_default"
)yaml";

        std::string reported;
        try {
            const auto loaded = gr::loadGrc(loader, document);
            expect(false) << std::format("{} blocks loaded; a coupling to gr:reset_default must be refused", loaded->blocks().size());
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("'scale'") && reported.contains("qa::Scale")) << reported;
        expect(reported.contains("gain") && reported.contains("gr:reset_default")) << reported;
    };

    // a list without a type tag reaches the block as a sequence of type-erased values
    "an untagged list in a graph file sets a vector setting"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::string document = R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
      taps: [0.5, 2, 0.25]
)yaml";

        std::string        reported;
        std::vector<float> applied;
        try {
            auto loaded = gr::loadGrc(loader, document);
            expect(eq(loaded->blocks().size(), 1UZ));
            applied = static_cast<Scale*>(loaded->blocks().front()->raw())->settings.taps.value;
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.empty()) << reported;
        expect(eq(applied.size(), 3UZ)) << "the block holds the list";
        if (applied.size() == 3UZ) {
            expect(eq(applied[0], 0.5f));
            expect(eq(applied[1], 2.0f));
            expect(eq(applied[2], 0.25f));
        }
    };

    "an untagged list element that does not convert refuses the graph file"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::string document = R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
      taps: [0.5, two]
)yaml";

        std::string reported;
        try {
            const auto loaded = gr::loadGrc(loader, document);
            expect(false) << std::format("{} blocks loaded; a list element that does not convert must be refused", loaded->blocks().size());
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("taps")) << reported;
    };

    // the writer keyed edges by name; two blocks may share one, and the second then claimed both ends
    "two blocks sharing a name keep their own edges"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 64U}});
        auto&     first  = flow.emplaceBlock<Scale>({{"name", std::string("stage")}, {"gain", 2.0f}});
        auto&     second = flow.emplaceBlock<Scale>({{"name", std::string("stage")}, {"gain", 5.0f}});
        auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string("shared-name-sink")}});
        expect(flow.connect<"out", "in">(source, first).has_value());
        expect(flow.connect<"out", "in">(first, second).has_value());
        expect(flow.connect<"out", "in">(second, sink).has_value());

        auto loaded = gr::loadGrc(loader, gr::saveGrc(loader, flow));
        expect(eq(loaded->blocks().size(), 4UZ));
        expect(eq(loaded->edges().size(), 3UZ)) << "an edge was lost to the shared name";
        for (const Edge& edge : loaded->edges()) {
            expect(edge.sourceBlock() != edge.destinationBlock()) << "a shared name folded an edge onto one block";
        }

        gr::scheduler::Simple<> scheduler;
        expect(scheduler.exchange(std::move(loaded)).has_value());
        expect(scheduler.runAndWait().has_value());

        const std::vector<float> samples = takeCollected("shared-name-sink");
        expect(eq(samples.size(), 64UZ));
        expect(eq(samples.back(), 63.0f * 2.0f * 5.0f)) << "the two stages did not both run";
    };

    // the writer emitted a subgraph's name at the top level and no parameters key, and the reader
    // demanded parameters/name before it looked at the id
    "a subgraph written by saveGrc loads again"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 256U}});
        auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string("nested-sink")}});

        auto  wrapper  = std::make_shared<GraphWrapper<gr::Graph>>();
        auto& interior = *wrapper->graph();
        auto& scale    = interior.emplaceBlock<Scale>({{"name", std::string("inner-scale")}, {"gain", 4.0f}});

        const std::shared_ptr<BlockModel>& subgraph = flow.addBlock(wrapper);
        expect(fatal(subgraph->setName("inner").has_value()));
        subgraph->metaInformation()["application:role"] = std::string("demodulator");
        scale.meta_information["application:disabled"]  = false;
        expect(wrapper->exportPort(true, std::string(scale.unique_name), PortDirection::INPUT, "in", "in").has_value());
        expect(wrapper->exportPort(true, std::string(scale.unique_name), PortDirection::OUTPUT, "out", "out").has_value());

        expect(flow.connect(flow.blocks()[0], PortDefinition{"out"}, subgraph, PortDefinition{"in"}).has_value());
        expect(flow.connect(subgraph, PortDefinition{"out"}, flow.blocks()[1], PortDefinition{"in"}).has_value());
        std::ignore = source;
        std::ignore = sink;

        const auto [before, after]   = roundTrip(loader, flow);
        const std::string difference = describeDifference(before, after);
        expect(difference.empty()) << difference;

        // the document is skimmable and deterministic: a block's id is the first thing under it
        const std::string dump = gr::saveGrc(loader, flow);
        expect(dump.find("id:") != std::string::npos && dump.find("id:") < dump.find("parameters:")) << "a block must lead with its id";
        expect(eq(dump, gr::saveGrc(loader, flow))) << "two saves of one graph must be byte-identical";

        auto loaded = gr::loadGrc(loader, gr::saveGrc(loader, flow));
        expect(eq(countCategory(*loaded, block::Category::TransparentBlockGroup), 1UZ)) << "the subgraph did not come back";

        const auto group = std::ranges::find_if(loaded->blocks(), [](const auto& block) { return block->blockCategory() == block::Category::TransparentBlockGroup; });
        expect(group != loaded->blocks().end());
        expect(eq((*group)->graph()->blocks().size(), 1UZ)) << "the subgraph's child did not come back";
        expect(eq((*group)->dynamicInputPorts().size(), 1UZ)) << "the exported input port did not come back";
        expect(eq((*group)->dynamicOutputPorts().size(), 1UZ)) << "the exported output port did not come back";
        expect(eq(loaded->edges().size(), 2UZ)) << "the edges onto the subgraph did not come back";

        const auto& groupMeta = (*group)->metaInformation();
        const auto  role      = groupMeta.find("application:role");
        expect(role != groupMeta.cend() && role->second == pmt::Value(std::string("demodulator"))) << "the subgraph's meta_information did not come back";
        const auto& innerMeta = (*group)->graph()->blocks().front()->metaInformation();
        const auto  disabled  = innerMeta.find("application:disabled");
        expect(disabled != innerMeta.cend() && disabled->second == pmt::Value(false)) << "an interior block's meta_information did not come back";
    };

    "a collection port survives the round trip"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     left  = flow.emplaceBlock<RampSource>({{"name", std::string("left")}, {"n_samples", 128U}});
        auto&     right = flow.emplaceBlock<RampSource>({{"name", std::string("right")}, {"n_samples", 128U}});
        auto&     sum   = flow.emplaceBlock<SumInputs>({{"name", std::string("sum")}, {"n_inputs", 2U}});
        auto&     sink  = flow.emplaceBlock<RecordingSink>({{"name", std::string("collection-sink")}});
        expect(flow.connect(flow.blocks()[0], PortDefinition{"out"}, flow.blocks()[2], PortDefinition{"in#0"}).has_value());
        expect(flow.connect(flow.blocks()[1], PortDefinition{"out"}, flow.blocks()[2], PortDefinition{"in#1"}).has_value());
        expect(flow.connect<"out", "in">(sum, sink).has_value());
        std::ignore = left;
        std::ignore = right;

        const auto [before, after]   = roundTrip(loader, flow);
        const std::string difference = describeDifference(before, after);
        expect(difference.empty()) << difference;

        auto                    loaded = gr::loadGrc(loader, gr::saveGrc(loader, flow));
        gr::scheduler::Simple<> scheduler;
        expect(scheduler.exchange(std::move(loaded)).has_value());
        expect(scheduler.runAndWait().has_value());

        const std::vector<float> samples = takeCollected("collection-sink");
        expect(eq(samples.size(), 128UZ));
        expect(eq(samples.back(), 2.0f * 127.0f)) << "both collection elements must reach the sum";
    };

    // serialization reads the graph; committing what the caller staged is a side effect on a live receiver
    "saving a graph does not commit its staged parameters"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     scale = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 3.0f}});
        expect(scale.set({{"gain", 9.0f}}, gr::settings::noWait).has_value()) << "the staged value must be accepted";
        expect(gr::settings::detail::settingsOf(scale).hasWork()) << "the value must be staged, not applied";

        const std::string dump = gr::saveGrc(loader, flow);

        expect(gr::settings::detail::settingsOf(scale).hasWork()) << "saveGrc committed the staged parameters";
        expect(eq(scale.settings.gain.value, 3.0f)) << "saveGrc changed the graph it saved";

        auto loaded = gr::loadGrc(loader, dump);
        expect(eq(loaded->blocks().size(), 1UZ));
        expect(gr::settings::heldValues(loaded->blocks().front()->get()).at("gain") == pmt::Value(9.0f)) << "the dump must carry what the block would use";
    };

    // the end-to-end statement: the graph that came back through the YAML runs, and delivers what the
    // flat chain it was written from delivers
    "a round-tripped subgraph delivers the flat chain's stream"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        {
            gr::Graph flat;
            auto&     source = flat.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 512U}});
            auto&     scale  = flat.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 2.0f}});
            auto&     sink   = flat.emplaceBlock<RecordingSink>({{"name", std::string("rt-flat")}});
            expect(flat.connect<"out", "in">(source, scale).has_value());
            expect(flat.connect<"out", "in">(scale, sink).has_value());

            gr::scheduler::Simple<> scheduler;
            expect(scheduler.exchange(std::move(flat)).has_value());
            expect(scheduler.runAndWait().has_value());
        }

        gr::Graph nested;
        std::ignore = nested.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 512U}});
        std::ignore = nested.emplaceBlock<RecordingSink>({{"name", std::string("rt-nested")}});

        auto  wrapper  = std::make_shared<GraphWrapper<gr::Graph>>();
        auto& interior = *wrapper->graph();
        auto& scale    = interior.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", 2.0f}});

        const std::shared_ptr<BlockModel>& subgraph = nested.addBlock(wrapper);
        expect(fatal(subgraph->setName("inner").has_value()));
        expect(wrapper->exportPort(true, std::string(scale.unique_name), PortDirection::INPUT, "in", "in").has_value());
        expect(wrapper->exportPort(true, std::string(scale.unique_name), PortDirection::OUTPUT, "out", "out").has_value());
        expect(nested.connect(nested.blocks()[0], PortDefinition{"out"}, subgraph, PortDefinition{"in"}).has_value());
        expect(nested.connect(subgraph, PortDefinition{"out"}, nested.blocks()[1], PortDefinition{"in"}).has_value());

        auto loaded = gr::loadGrc(loader, gr::saveGrc(loader, nested));

        gr::scheduler::Simple<> scheduler;
        expect(scheduler.exchange(std::move(loaded)).has_value());
        expect(scheduler.runAndWait().has_value());

        const std::vector<float> flatSamples   = takeCollected("rt-flat");
        const std::vector<float> nestedSamples = takeCollected("rt-nested");
        expect(eq(flatSamples.size(), 512UZ));
        expect(flatSamples == nestedSamples) << "the round-tripped subgraph changed the stream";
    };

    "a loaded graph and its subgraphs bind the loader that loaded them"_test = [] {
        registerTestBlocks();

        BlockRegistry     localRegistry;
        SchedulerRegistry localSchedulers;
        expect(localRegistry.insert<RampSource>("=qa::RampSource") && localRegistry.insert<Scale>("=qa::Scale"));
        PluginLoader localLoader(localRegistry, localSchedulers, {});
        expect(&localLoader != &gr::globalPluginLoader());

        gr::Graph nested;
        std::ignore  = nested.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", 16U}});
        auto wrapper = std::make_shared<GraphWrapper<gr::Graph>>();
        std::ignore  = wrapper->graph()->emplaceBlock<Scale>({{"name", std::string("scale")}});
        expect(fatal(nested.addBlock(wrapper)->setName("inner").has_value()));

        auto loaded = gr::loadGrc(localLoader, gr::saveGrc(localLoader, nested));
        expect(loaded->_pluginLoader == &localLoader) << "the root graph bound a loader other than the one that loaded it";

        bool sawSubgraph = false;
        for (const auto& block : loaded->blocks()) {
            if (gr::Graph* interior = block->graph(); interior != nullptr) {
                sawSubgraph = true;
                expect(interior->_pluginLoader == &localLoader) << "a loaded subgraph bound a loader other than the one that loaded it";
            }
        }
        expect(sawSubgraph) << "the loaded graph carries no subgraph, so nothing was checked";
    };

    "a subgraph whose graph field is not a map is refused"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::string document = R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: group
    graph: 42
)yaml";

        std::string reported;
        try {
            const auto loaded = gr::loadGrc(loader, document);
            expect(false) << std::format("{} blocks loaded; a subgraph whose graph field is a scalar must be refused", loaded->blocks().size());
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("group")) << reported;
        expect(reported.contains("SUBGRAPH")) << reported;
        expect(reported.contains("graph")) << reported;
    };

    // the same shape in the rest of the reader: each of these fields carries a report for a value
    // of the wrong type, and the non-terminating read is what lets that report be emitted
    "a malformed field elsewhere in the document is refused"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::vector<std::pair<std::string, std::string>> documents{
            {"parameters is not a map", R"yaml(blocks:
  - id: qa::Scale
    parameters: 42
)yaml"},
            {"a scheduler is not a map", R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: group
    scheduler: 42
    graph:
      blocks: []
)yaml"},
            {"an exported_ports entry is not a list", R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: group
    graph:
      blocks:
        - id: qa::Scale
          parameters:
            name: inner
      exported_ports:
        - 42
)yaml"},
            {"a connections entry is not a list", R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
connections:
  - 42
)yaml"},
            {"a port index is neither a name nor a number", R"yaml(blocks:
  - id: qa::RampSource
    parameters:
      name: src
  - id: qa::Scale
    parameters:
      name: scale
connections:
  - [src, {}, scale, in]
)yaml"},
        };

        for (const auto& [what, document] : documents) {
            bool refused = false;
            try {
                const auto loaded = gr::loadGrc(loader, document);
                expect(false) << std::format("{}: {} blocks loaded, the file must be refused", what, loaded->blocks().size());
            } catch (const gr::exception&) {
                refused = true;
            }
            expect(refused) << what;
        }
    };

    "a blocks entry that is not a map is passed over"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const auto loaded = gr::loadGrc(loader, "blocks:\n  - 42\n");
        expect(eq(loaded->blocks().size(), 0UZ)) << "an entry that is not a block must be passed over, not fatal";
    };

    // the reader asks getProperty for a std::string everywhere today, which takes the other branch
    // of its if constexpr; the non-string branch is exercised directly so that its incorrect-type
    // report is pinned for the first T that needs it
    "getProperty reports a non-string field of the wrong type"_test = [] {
        const gr::property_map object{{"count", std::string("many")}};

        const auto read = gr::detail::getProperty<std::int64_t>(object, "count");
        expect(!read.has_value()) << "a string where an integer belongs must not be read as one";
        if (!read.has_value()) {
            expect(read.error().message.contains("count")) << read.error().message;
        }
    };

    // a recipe derives its interior from the exported parameters. The reader therefore supplies them
    // at instantiation rather than staging them after the block exists
    "a graph file names a recipe and supplies its required parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        const std::string document = R"yaml(blocks:
  - id: qa::GainRecipe
    parameters:
      name: demod
      gain_factor: !!float32 3.5
      ui_constraints: !!float32 7.0
)yaml";

        auto loaded = gr::loadGrc(loader, document);
        expect(eq(loaded->blocks().size(), 1UZ));
        const std::shared_ptr<BlockModel>& composite = loaded->blocks().front();
        expect(composite->graph() != nullptr) << "the recipe must come back as a composite";
        if (composite->graph() == nullptr || composite->graph()->blocks().empty()) {
            expect(false) << "the composite carries no interior block";
            return;
        }

        expect(eq(std::string(composite->name()), std::string("demod"))) << "the file's own name did not reach the block";
        expect(!composite->metaInformation().contains("gain_factor")) << "a recipe parameter must not be left behind as meta_information";

        expect(eq(composite->get<float>("ui_constraints").value_or(0.f), 7.f));
        const auto reloaded = gr::loadGrc(loader, gr::saveGrc(loader, *loaded));
        expect(eq(onlyBlock(*reloaded).get<float>("ui_constraints").value_or(0.f), 7.f));
        const auto gain = composite->graph()->blocks().front()->get<float>("gain");
        expect(gain.has_value());
        expect(eq(gain.value_or(float{}), 3.5f)) << "the supplied parameter did not reach the interior setting";
    };

    "graph entries extend and override recipe root metadata"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});
        const auto            loaded = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::GainRecipe
    parameters:
      name: inherited
      gain_factor: !!float32 1.0
    meta_information:
      note: mine
  - id: qa::GainRecipe
    parameters:
      name: overridden
      gain_factor: !!float32 1.0
    meta_information:
      note: mine
      role: monitor
)yaml");
        expect(fatal(eq(loaded->blocks().size(), 2UZ)));
        const auto checkMetadata = [](const BlockModel& block, std::string_view expectedRole) {
            const auto& meta = block.metaInformation();
            const auto  role = meta.find("role");
            const auto  note = meta.find("note");
            expect(role != meta.end() && role->second == pmt::Value(std::string(expectedRole))) << block.name();
            expect(note != meta.end() && note->second == pmt::Value(std::string("mine"))) << block.name();
        };
        checkMetadata(*loaded->blocks()[0], "demod");
        checkMetadata(*loaded->blocks()[1], "monitor");
    };

    "a recipe's parameter record round-trips through a saved graph"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        gr::Graph                          graph(loader);
        const std::shared_ptr<BlockModel>& composite = graph.emplaceBlock("qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}});
        expect(gr::settings::detail::settingsOf(*composite).savedValues().contains("gain_factor")) << "the parameter the recipe is built with is given";
        expect(eq(composite->typeName(), std::string_view("gr::Graph"))) << "a message to its graph finds a graph";
        expect(eq(composite->recipeType(), std::string_view("qa::GainRecipe")));
        expect(fatal(composite->set(gr::property_map{{"gain_factor", 4.5f}}, gr::settings::noWait).has_value()));
        expect(fatal(composite->setTagCouplings(gr::property_map{{"gain_factor", std::string("qa:gain")}}).has_value()));

        const std::string saved = gr::saveGrc(loader, graph);
        expect(saved.contains("gain_factor") && saved.contains("qa:gain")) << saved;
        auto loaded = gr::loadGrc(loader, saved);
        expect(fatal(eq(loaded->blocks().size(), 1UZ)));
        const std::shared_ptr<BlockModel>& reloaded = loaded->blocks().front();
        expect(gr::settings::detail::settingsOf(*reloaded).savedValues().contains("gain_factor")) << "the loaded composite's record holds the parameter";
        expect(eq(reloaded->get<float>("gain_factor").value_or(0.f), 4.5f));
        const gr::property_map couplings = reloaded->tagCouplings();
        expect(couplings.contains("gain_factor") && couplings.at("gain_factor") == pmt::Value(std::string("qa:gain"))) << "the parameter's coupling came back";
        expect(fatal(reloaded->graph() != nullptr && !reloaded->graph()->blocks().empty()));
        expect(eq(reloaded->graph()->blocks().front()->get<float>("gain").value_or(0.f), 4.5f)) << "the load derives the inner gain from the saved parameter";
    };

    "a graph file that omits a recipe's required parameter names the block and the parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        const std::string document = R"yaml(blocks:
  - id: qa::GainRecipe
    parameters:
      name: demod
)yaml";

        std::string reported;
        try {
            const auto loaded = gr::loadGrc(loader, document);
            expect(loaded->blocks().empty()) << "a recipe without its required parameter must not load";
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("demod")) << reported;
        expect(reported.contains("qa::GainRecipe")) << reported;
        expect(reported.contains("gain_factor")) << reported;
    };

    // emplaceBlock hands a recipe its exported parameters and applies the caller's `name` as the label
    "emplaceBlock names a recipe and supplies its required parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        gr::Graph                          graph(loader);
        const std::shared_ptr<BlockModel>& composite = graph.emplaceBlock("qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}});

        expect(composite->graph() != nullptr) << "the recipe must come back as a composite";
        if (composite->graph() == nullptr || composite->graph()->blocks().empty()) {
            expect(false) << "the composite carries no interior block";
            return;
        }

        expect(eq(std::string(composite->name()), std::string("demod"))) << "the caller's name did not reach the block";
        expect(!composite->metaInformation().contains("gain_factor")) << "a recipe parameter must not be left behind as meta_information";

        const auto gain = composite->graph()->blocks().front()->get<float>("gain");
        expect(gain.has_value());
        expect(eq(gain.value_or(float{}), 3.5f)) << "the supplied parameter did not reach the interior setting";
    };

    "emplaceBlock without a recipe's required parameter names the block and the parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        gr::Graph   graph(loader);
        std::string reported;
        try {
            graph.emplaceBlock("qa::GainRecipe", {{"name", std::string("demod")}});
            expect(false) << "a recipe without its required parameter must not be placed";
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("demod")) << reported;
        expect(reported.contains("qa::GainRecipe")) << reported;
        expect(reported.contains("gain_factor")) << reported;
    };

    // replaceBlock builds the recipe as emplaceBlock does
    "replaceBlock puts a recipe in the place of a block and supplies its required parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        gr::Graph         graph(loader);
        const std::string replacedName(graph.emplaceBlock("qa::Scale", {{"name", std::string("scale")}, {"gain", 2.0f}})->uniqueName());

        const property_map metadata{{"application:label", "receiver"}};
        graph.blocks().front()->metaInformation() = metadata;
        const auto [original, replacement]        = graph.replaceBlock(replacedName, "qa::Scale", {});
        expect(replacement->metaInformation() == metadata);

        const auto [oldBlock, composite] = graph.replaceBlock(replacement->uniqueName(), "qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}});

        expect(composite->metaInformation() == metadata);
        expect(composite->graph() != nullptr) << "the recipe must come back as a composite";
        if (composite->graph() == nullptr || composite->graph()->blocks().empty()) {
            expect(false) << "the composite carries no interior block";
            return;
        }

        expect(eq(std::string(composite->name()), std::string("demod"))) << "the caller's name did not reach the block";
        expect(!composite->metaInformation().contains("gain_factor")) << "a recipe parameter must not be left behind as meta_information";

        const auto gain = composite->graph()->blocks().front()->get<float>("gain");
        expect(gain.has_value());
        expect(eq(gain.value_or(float{}), 3.5f)) << "the supplied parameter did not reach the interior setting";
    };

    "replaceBlock without a recipe's required parameter names the block and the parameter"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});

        gr::Graph         graph(loader);
        const std::string replacedName(graph.emplaceBlock("qa::Scale", {{"name", std::string("scale")}})->uniqueName());

        std::string reported;
        try {
            std::ignore = graph.replaceBlock(replacedName, "qa::GainRecipe", {{"name", std::string("demod")}});
            expect(false) << "a recipe without its required parameter must not replace a block";
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("demod")) << reported;
        expect(reported.contains("qa::GainRecipe")) << reported;
        expect(reported.contains("gain_factor")) << reported;
    };

    // the composite takes the settings its definition does not export before it joins the graph, so a refused value
    // leaves the graph with the blocks it held
    "emplaceBlock with a setting a recipe refuses leaves the recipe out of the graph"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});
        gr::Graph             graph(loader);
        std::ignore                     = graph.emplaceBlock("qa::Scale", {{"name", std::string("before")}});
        const std::size_t nBlocksBefore = graph.blocks().size();
        const std::string namesBefore   = blockNames(graph);

        const std::string unknown = refusalOf([&] { std::ignore = graph.emplaceBlock("qa::GainRecipe", {{"gain_factor", 3.5f}, {"misspelled", 7.0f}}); });
        expect(unknown.contains("misspelled") && unknown.contains("unknown setting")) << unknown;
        const std::string refused = refusalOf([&] { std::ignore = graph.emplaceBlock("qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}, {"compute_domain", 7.0f}}); });
        expect(refused.contains("'demod'") && refused.contains("qa::GainRecipe") && refused.contains("compute_domain")) << "the refusal names the block, its type and the key: " << refused;
        expect(eq(graph.blocks().size(), nBlocksBefore)) << "the refused recipe joined the graph";
        expect(eq(blockNames(graph), namesBefore));

        const std::shared_ptr<BlockModel>& accepted = graph.emplaceBlock("qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}, {"disconnect_on_done", false}});
        expect(eq(graph.blocks().size(), nBlocksBefore + 1UZ)) << "a recipe with settings it takes joins the graph";
        expect(!disconnectsOnDone(*accepted)) << "a setting the recipe does not export is in force once the recipe is in the graph";
    };

    "replaceBlock with a setting a recipe refuses leaves the replaced block in place"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});
        gr::Graph             graph(loader);
        std::ignore = graph.emplaceBlock("qa::Scale", {{"name", std::string("before")}});
        const std::string replacedName(graph.emplaceBlock("qa::Scale", {{"name", std::string("scale")}})->uniqueName());
        const std::size_t nBlocksBefore = graph.blocks().size();
        const std::string namesBefore   = blockNames(graph);

        const std::string refused = refusalOf([&] { std::ignore = graph.replaceBlock(replacedName, "qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}, {"compute_domain", 7.0f}}); });
        expect(refused.contains("'demod'") && refused.contains("qa::GainRecipe") && refused.contains("compute_domain")) << "the refusal names the block, its type and the key: " << refused;
        expect(eq(graph.blocks().size(), nBlocksBefore));
        expect(eq(blockNames(graph), namesBefore)) << "the block to be replaced left the graph";

        const auto [oldBlock, composite] = graph.replaceBlock(replacedName, "qa::GainRecipe", {{"name", std::string("demod")}, {"gain_factor", 3.5f}, {"disconnect_on_done", false}});
        expect(eq(std::string(oldBlock->uniqueName()), replacedName)) << "a recipe with settings it takes replaces the block";
        expect(eq(graph.blocks().size(), nBlocksBefore));
        expect(!disconnectsOnDone(*composite)) << "a setting the recipe does not export is in force once the recipe is in the graph";
    };

    "a graph file with a setting a recipe refuses leaves the recipe out of the graph"_test = [] {
        const RecipeAssetRoot assets;
        auto                  loader = recipeLoader({assets.path.string()});
        gr::Graph             graph(loader);
        std::ignore                     = graph.emplaceBlock("qa::Scale", {{"name", std::string("before")}});
        const std::size_t nBlocksBefore = graph.blocks().size();
        const std::string namesBefore   = blockNames(graph);

        const auto document = [](std::string_view setting) {
            const auto parsed = gr::pmt::yaml::deserialize(std::format("blocks:\n  - id: qa::GainRecipe\n    parameters:\n      name: demod\n      gain_factor: !!float32 3.5\n      {}\n", setting));
            expect(parsed.has_value()) << "the fixture document must parse";
            return parsed.has_value() ? *parsed : gr::property_map{};
        };
        const std::string refused = refusalOf([&] { std::ignore = gr::detail::loadGraphFromMap(loader, graph, document("compute_domain: 7")); });
        expect(refused.contains("'demod'") && refused.contains("qa::GainRecipe") && refused.contains("compute_domain")) << "the refusal names the block, its type and the key: " << refused;
        expect(eq(graph.blocks().size(), nBlocksBefore)) << "the refused recipe joined the graph";
        expect(eq(blockNames(graph), namesBefore));

        const std::string accepted = refusalOf([&] { std::ignore = gr::detail::loadGraphFromMap(loader, graph, document("disconnect_on_done: false")); });
        expect(accepted.empty()) << "a recipe with settings it takes loads: " << accepted;
        expect(fatal(graph.blocks().size() == nBlocksBefore + 1UZ)) << "and joins the graph";
        expect(!disconnectsOnDone(*graph.blocks().back())) << "a setting the recipe does not export is in force once the recipe is in the graph";
    };

    // the two connections name the one input by name and by index
    "a graph file with two connections into one stream input is refused"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const std::string document = R"yaml(blocks:
  - id: qa::RampSource
    parameters:
      name: first
  - id: qa::RampSource
    parameters:
      name: second
  - id: qa::RecordingSink
    parameters:
      name: joined
connections:
  - [first, out, joined, in]
  - [second, out, joined, 0]
)yaml";

        std::string reported;
        try {
            const auto loaded = gr::loadGrc(loader, document);
            expect(false) << std::format("{} edges loaded; a stream input with two sources must be refused", loaded->edges().size());
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("joined/")) << reported;
        expect(reported.contains("first/out")) << reported;
        expect(reported.contains("second/out")) << reported;
    };

    "a saved graph carries the listed edge and not the refused second edge into its input"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        gr::Graph flow;
        auto&     first  = flow.emplaceBlock<RampSource>({{"name", std::string("first")}, {"n_samples", 64U}});
        auto&     second = flow.emplaceBlock<RampSource>({{"name", std::string("second")}, {"n_samples", 64U}});
        auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string("replaced-edge-sink")}});
        expect(flow.connect<"out", "in">(first, sink).has_value());
        expect(!flow.connect<"out", "in">(second, sink).has_value()) << "a second edge into the input was accepted";

        const auto saved = pmt::yaml::deserialize(gr::saveGrc(loader, flow));
        expect(fatal(saved.has_value())) << "a dump this writer produced must parse";
        const auto* connections = saved->at("connections").get_if<Tensor<pmt::Value>>();
        expect(fatal(connections != nullptr)) << "the saved graph has no connections list";
        expect(fatal(eq(connections->size(), 1UZ))) << "the saved graph keeps the refused edge";
        const auto* connection = (*connections)[0].get_if<Tensor<pmt::Value>>();
        expect(fatal(connection != nullptr && connection->size() >= 4UZ));
        expect(eq((*connection)[0].value_or(std::string_view{}), std::string_view(first.unique_name))) << "the saved edge is not the listed one";

        const auto loaded = gr::loadGrc(loader, gr::saveGrc(loader, flow));
        expect(eq(loaded->edges().size(), 1UZ));
    };
};

/**
 * `loadGrc` with a caller's settings. Each block reads them with the file's parameters. A name or a key the graph
 * cannot take is refused before the graph is returned.
 */
const boost::ut::suite<"GRC load with settings"> grcSettingsTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_grc;

    static constexpr std::string_view kSummedRamps = R"yaml(blocks:
  - id: qa::RampSource
    parameters:
      name: left
      n_samples: 64
  - id: qa::RampSource
    parameters:
      name: middle
      n_samples: 64
  - id: qa::RampSource
    parameters:
      name: right
      n_samples: 64
  - id: qa::SumInputs
    parameters:
      name: sum
      n_inputs: 2
  - id: qa::RecordingSink
    parameters:
      name: summed-sink
connections:
  - [left, out, sum, [0, 0]]
  - [middle, out, sum, [0, 1]]
  - [right, out, sum, [0, 2]]
  - [sum, out, summed-sink, in]
)yaml";

    "a given n_inputs sizes the collection before the connections are made"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        auto loaded = gr::loadGrc(loader, kSummedRamps, gr::BlockSettings{{"sum", {{"n_inputs", gr::Size_t{3U}}}}});
        expect(eq(loaded->edges().size(), 4UZ)) << "the third input exists when the file connects it";

        gr::scheduler::Simple<> scheduler;
        expect(scheduler.exchange(std::move(loaded)).has_value());
        expect(scheduler.runAndWait().has_value());
        const std::vector<float> samples = takeCollected("summed-sink");
        expect(eq(samples.size(), 64UZ));
        expect(eq(samples.back(), 3.0f * 63.0f)) << "all three ramps reach the sum";
    };

    // the edges are resolved when the scheduler takes the graph, so the file's own count shows at the run
    "the file alone does not bring the third ramp to the sum"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        auto                    loaded = gr::loadGrc(loader, kSummedRamps);
        gr::scheduler::Simple<> scheduler;
        bool                    summedThree = false;
        if (scheduler.exchange(std::move(loaded)).has_value() && scheduler.runAndWait().has_value()) {
            const std::vector<float> samples = takeCollected("summed-sink");
            summedThree                      = !samples.empty() && samples.back() == 3.0f * 63.0f;
        }
        std::ignore = takeCollected("summed-sink");
        expect(!summedThree) << "the file's own n_inputs of 2 leaves in#2 absent";
    };

    "a given value replaces the file's value and leaves the other keys"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const auto             loaded   = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
      gain: 3.0
      label: from-the-file
)yaml",
                          gr::BlockSettings{{"scale", {{"gain", 5.0f}}}});
        const gr::property_map settings = gr::settings::heldValues(loaded->blocks().front()->get());
        expect(settings.at("gain") == pmt::Value(5.0f));
        expect(settings.at("label") == pmt::Value(std::string("from-the-file")));
    };

    "a name no block carries and a key a block does not declare are refused by name"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        auto reportOf = [&loader](const gr::BlockSettings& overrides) {
            try {
                std::ignore = gr::loadGrc(loader, kSummedRamps, overrides);
            } catch (const gr::exception& e) {
                return e.message;
            }
            return std::string{};
        };

        const std::string unknownBlock = reportOf({{"summ", {{"n_inputs", gr::Size_t{3U}}}}});
        expect(unknownBlock.contains("block 'summ'")) << unknownBlock;

        const std::string unknownKey = reportOf({{"sum", {{"n_input", gr::Size_t{3U}}}}});
        expect(unknownKey.contains("declares no setting named 'n_input'")) << unknownKey;
    };

    "a name two blocks share is refused"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        std::string reported;
        try {
            std::ignore = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: twin
  - id: qa::Scale
    parameters:
      name: twin
)yaml",
                gr::BlockSettings{{"twin", {{"gain", 2.0f}}}});
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("settings are given for block 'twin', and 2 blocks carry that unique_name or name")) << reported;
    };

    "a key that is one block's unique_name and another's name is refused, as are two keys for one block"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        auto reportOf = [&loader](std::string_view document, const gr::BlockSettings& overrides) {
            try {
                std::ignore = gr::loadGrc(loader, document, overrides);
            } catch (const gr::exception& e) {
                return e.message;
            }
            return std::string{};
        };

        const std::string collision = reportOf(R"yaml(blocks:
  - id: qa::Scale
    unique_name: target
    parameters:
      name: first
  - id: qa::Scale
    parameters:
      name: target
)yaml",
            {{"target", {{"gain", 9.0f}}}});
        expect(collision.contains("block 'target', and 2 blocks carry")) << collision;
        expect(collision.contains("block 0 'first' of type 'qa::Scale' with unique_name 'target'")) << collision;
        expect(collision.contains("block 1 'target' of type 'qa::Scale'")) << collision;

        const std::string twice = reportOf(R"yaml(blocks:
  - id: qa::Scale
    unique_name: only
    parameters:
      name: scale
)yaml",
            {{"only", {{"gain", 2.0f}}}, {"scale", {{"gain", 3.0f}}}});
        expect(twice.contains("settings are given twice for block 0 'scale'")) << twice;
    };

    "a key that is a block's unique_name reaches that block alone, beside another of the same name"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        const auto loaded = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::Scale
    unique_name: left-scale
    parameters:
      name: scale
      gain: 3.0
  - id: qa::Scale
    parameters:
      name: scale
      gain: 3.0
)yaml",
            gr::BlockSettings{{"left-scale", {{"gain", 5.0f}}}});
        expect(eq(loaded->blocks().size(), 2UZ));
        if (loaded->blocks().size() == 2UZ) {
            expect(eq(static_cast<Scale*>(loaded->blocks()[0]->raw())->settings.gain.value, 5.0f)) << "the block of that unique_name takes the entry";
            expect(eq(static_cast<Scale*>(loaded->blocks()[1]->raw())->settings.gain.value, 3.0f)) << "the other block keeps the file's value";
        }
    };

    "every block is constructed with its parameters, merged where it has an entry"_test = [] {
        registerTestBlocks();
        PluginLoader& loader = gr::globalPluginLoader();

        auto recorderOf = [](const std::shared_ptr<BlockModel>& block) -> ConstructionRecorder& { return *static_cast<ConstructionRecorder*>(block->raw()); };

        const std::shared_ptr<BlockModel> direct = loader.instantiate("qa::ConstructionRecorder", {{"gain", 4.0f}});
        expect(direct != nullptr);
        if (direct != nullptr) {
            expect(recorderOf(direct).gainAtConstruction == std::optional(4.0f)) << "the registry hands its argument to the constructor";
        }

        const auto loaded = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::ConstructionRecorder
    meta_information:
      unread: a value the block does not declare
    parameters:
      name: given
      gain: 3.0
  - id: qa::ConstructionRecorder
    meta_information:
      unread: a value the block does not declare
    parameters:
      name: from-file
      gain: 3.0
)yaml",
            gr::BlockSettings{{"given", {{"gain", 5.0f}}}});
        expect(eq(loaded->blocks().size(), 2UZ));
        if (loaded->blocks().size() == 2UZ) {
            const std::shared_ptr<BlockModel>& given    = loaded->blocks()[0];
            const std::shared_ptr<BlockModel>& fromFile = loaded->blocks()[1];
            expect(recorderOf(given).gainAtConstruction == std::optional(5.0f)) << "the constructor reads the given value";
            expect(eq(recorderOf(given).settings.gain.value, 5.0f)) << "the settings hold the given value";
            expect(given->metaInformation().contains("unread")) << "the entry's meta_information reaches the block";
            expect(recorderOf(fromFile).gainAtConstruction == std::optional(3.0f)) << "a block without an entry is constructed with the file's parameters";
            expect(eq(recorderOf(fromFile).settings.gain.value, 3.0f));
            expect(fromFile->metaInformation().contains("unread")) << "the entry's meta_information reaches the block";
        }

        const auto alone = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::ConstructionRecorder
    parameters:
      name: alone
      gain: 3.0
)yaml");
        expect(eq(alone->blocks().size(), 1UZ));
        if (alone->blocks().size() == 1UZ) {
            expect(recorderOf(alone->blocks().front()).gainAtConstruction == std::optional(3.0f)) << "a load without settings constructs the block with the file's parameters";
        }
    };

    // the location parameter follows the settings. A call that passes a location third does not compile.
    "loadGrc compiles with two arguments, with settings, and with settings and a location"_test = [] {
        static_assert(requires(PluginLoader& loader) { gr::loadGrc(loader, std::string_view{}); });
        static_assert(requires(PluginLoader& loader) { gr::loadGrc(loader, std::string_view{}, gr::BlockSettings{}); });
        static_assert(requires(PluginLoader& loader) { gr::loadGrc(loader, std::string_view{}, {}); });
        static_assert(requires(PluginLoader& loader) { gr::loadGrc(loader, std::string_view{}, gr::BlockSettings{}, std::source_location::current()); });
        static_assert(requires(PluginLoader& loader) { gr::loadGrc(loader, std::string_view{}, {}, std::source_location::current()); });

        registerTestBlocks();
        const auto loaded = gr::loadGrc(gr::globalPluginLoader(), R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
)yaml",
            {});
        expect(eq(loaded->blocks().size(), 1UZ));
    };
};

/**
 * A subgraph entry's `parameters` reach the subgraph's own settings as a block's reach the block's,
 * from the file, through the writer and from a caller's settings.
 */
const boost::ut::suite<"GRC subgraph settings"> grcSubgraphSettingsTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_grc;

    static constexpr std::string_view kGroup = R"yaml(blocks:
  - id: SUBGRAPH
    unique_name: the-group
    meta_information:
      unread: a value the subgraph does not declare
    parameters:
      name: group
      disconnect_on_done: false
      ui_constraints: {x: 4}
    graph:
      blocks:
        - id: qa::Scale
          parameters:
            name: inner
            gain: 2.0
)yaml";

    static constexpr std::string_view kManaged = R"yaml(blocks:
  - id: SUBGRAPH
    parameters:
      name: managed
      timeout_ms: 5
      watchdog_timeout: 300
    scheduler:
      id: qa::Simple
      parameters:
        name: from-the-scheduler
        timeout_ms: 7
        ui_constraints: {x: 4}
    graph:
      blocks:
        - id: qa::Scale
          parameters:
            name: inner
)yaml";

    "a subgraph's parameters load into its settings"_test = [] {
        registerTestBlocks();
        const auto  loaded = gr::loadGrc(gr::globalPluginLoader(), kGroup);
        BlockModel& group  = onlyBlock(*loaded);

        expect(eq(std::string(group.name()), std::string("group")));
        expect(gr::settings::heldValues(group.get()).at("disconnect_on_done") == pmt::Value(false)) << "the file's value must replace the default";
        expect(group.metaInformation().contains("unread")) << "the entry's meta_information reaches the subgraph";
        expect(fatal(group.graph() != nullptr));
        expect(eq(group.graph()->blocks().size(), 1UZ)) << "the interior loads beside the settings";
    };

    "a managed subgraph takes its scheduler's parameters over its own and keeps its own name"_test = [] {
        registerTestBlocks();
        registerTestScheduler();
        const auto         loaded     = gr::loadGrc(gr::globalPluginLoader(), kManaged);
        BlockModel&        managed    = onlyBlock(*loaded);
        const property_map parameters = gr::settings::heldValues(managed.get());

        expect(eq(std::string(managed.name()), std::string("managed")));
        expect(parameters.at("timeout_ms") == pmt::Value(gr::Size_t{7U})) << "the scheduler's value wins";
        expect(parameters.at("watchdog_timeout") == pmt::Value(gr::Size_t{300U})) << "a key the scheduler leaves out keeps the entry's value";

        const property_map& constructedWith = static_cast<ConstructionRecordingScheduler*>(managed.raw())->constructedWith;
        expect(!constructedWith.contains("ui_constraints"));
        expect(constructedWith.contains("watchdog_timeout")) << "the scheduler is constructed with the entry's parameters";
        expect(constructedWith.contains("timeout_ms") && constructedWith.at("timeout_ms") == pmt::Value(std::int64_t{7})) << "the scheduler is constructed with its own parameters over the entry's";
        expect(constructedWith.contains("name") && constructedWith.at("name").value_or(std::string_view{}) == "managed") << "the scheduler is constructed with the entry's name";
    };

    "a subgraph's settings survive the round trip"_test = [] {
        registerTestBlocks();
        registerTestScheduler();
        PluginLoader& loader = gr::globalPluginLoader();

        for (const std::string_view document : {kGroup, kManaged}) {
            const auto  loaded = gr::loadGrc(loader, document);
            BlockModel& outer  = onlyBlock(*loaded);
            expect(fatal(outer.graph() != nullptr));
            outer.metaInformation()["application:role"]                     = "group";
            onlyBlock(*outer.graph()).metaInformation()["application:role"] = "inner";

            const auto  reloaded = gr::loadGrc(loader, gr::saveGrc(loader, *loaded));
            BlockModel& restored = onlyBlock(*reloaded);
            expect(fatal(restored.graph() != nullptr));
            expect(restored.metaInformation() == outer.metaInformation());
            expect(onlyBlock(*restored.graph()).metaInformation() == onlyBlock(*outer.graph()).metaInformation());
            const auto [before, after]   = roundTrip(loader, *loaded);
            const std::string difference = describeDifference(before, after);
            expect(difference.empty()) << difference;
        }

        const auto  group = gr::loadGrc(loader, gr::saveGrc(loader, *gr::loadGrc(loader, kGroup)));
        BlockModel& saved = onlyBlock(*group);
        expect(gr::settings::heldValues(saved.get()).at("disconnect_on_done") == pmt::Value(false)) << "the writer must save the subgraph's settings";

        const auto  managed      = gr::loadGrc(loader, gr::saveGrc(loader, *gr::loadGrc(loader, kManaged)));
        BlockModel& savedManaged = onlyBlock(*managed);
        expect(eq(std::string(savedManaged.name()), std::string("managed")));
        expect(gr::settings::heldValues(savedManaged.get()).at("timeout_ms") == pmt::Value(gr::Size_t{7U})) << "the writer must save the scheduler's settings";
    };

    "a caller's settings reach a subgraph by its unique_name or its name"_test = [] {
        registerTestBlocks();
        registerTestScheduler();
        PluginLoader& loader = gr::globalPluginLoader();

        for (const std::string_view key : {"the-group", "group"}) {
            const auto  loaded = gr::loadGrc(loader, kGroup, gr::BlockSettings{{std::string(key), {{"disconnect_on_done", true}}}});
            BlockModel& group  = onlyBlock(*loaded);
            expect(gr::settings::heldValues(group.get()).at("disconnect_on_done") == pmt::Value(true)) << key;
            expect(eq(std::string(group.name()), std::string("group"))) << key;
        }

        const auto  loaded  = gr::loadGrc(loader, kManaged, gr::BlockSettings{{"managed", {{"timeout_ms", gr::Size_t{9U}}}}});
        BlockModel& managed = onlyBlock(*loaded);
        expect(gr::settings::heldValues(managed.get()).at("timeout_ms") == pmt::Value(gr::Size_t{9U})) << "the caller's value wins over the scheduler's";
        expect(gr::settings::heldValues(managed.get()).at("watchdog_timeout") == pmt::Value(gr::Size_t{300U}));
    };

    "a key the subgraph does not declare is refused by name"_test = [] {
        registerTestBlocks();
        registerTestScheduler();

        std::string reported;
        try {
            std::ignore = gr::loadGrc(gr::globalPluginLoader(), kGroup, gr::BlockSettings{{"group", {{"disconnect_on_don", true}}}});
        } catch (const gr::exception& e) {
            reported = e.message;
        }
        expect(reported.contains("block 'group'")) << reported;
        expect(reported.contains("declares no setting named 'disconnect_on_don'")) << reported;

        std::string reportedManaged;
        try {
            std::ignore = gr::loadGrc(gr::globalPluginLoader(), kManaged, gr::BlockSettings{{"managed", {{"timeout_m", gr::Size_t{9U}}}}});
        } catch (const gr::exception& e) {
            reportedManaged = e.message;
        }
        expect(reportedManaged.contains("block 'managed'")) << reportedManaged;
        expect(reportedManaged.contains("declares no setting named 'timeout_m'")) << reportedManaged;
    };
};

/**
 * A graph file fails to load when a block refuses a key it does not declare or a value outside a setting's limits.
 */
const boost::ut::suite<"GRC load refusals"> grcRefusalTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_grc;

    auto reportOf = [](std::string_view yaml) {
        try {
            std::ignore = gr::loadGrc(gr::globalPluginLoader(), yaml);
        } catch (const gr::exception& e) {
            return e.message;
        }
        return std::string{};
    };

    "a file value outside a setting's limits fails the load naming the block, the key and both bounds"_test = [&reportOf] {
        registerTestBlocks();
        const std::string report = reportOf(R"yaml(blocks:
  - id: qa::SumInputs
    parameters:
      name: sum
      n_inputs: 9
)yaml");
        expect(report.contains("block 'sum'")) << report;
        expect(report.contains("n_inputs: out of range [1, 8]: 9")) << report;
    };

    "a file's misspelled parameter fails the load naming the key"_test = [&reportOf] {
        registerTestBlocks();
        const std::string report = reportOf(R"yaml(blocks:
  - id: qa::SumInputs
    parameters:
      name: sum
      n_input: 3
)yaml");
        expect(report.contains("block 'sum'")) << report;
        expect(report.contains("declares no setting named 'n_input'")) << report;
    };

    "a block entry holding context parameters fails the load naming the block, its type and the field"_test = [&reportOf] {
        registerTestBlocks();
        const std::string report = reportOf(R"yaml(blocks:
  - id: qa::SumInputs
    parameters:
      name: sum
    ctx_parameters:
      - context: night
        time: 0
        parameters:
          n_inputs: 3
)yaml");
        expect(report.contains("block 'sum'") && report.contains("qa::SumInputs") && report.contains("ctx_parameters")) << report;
    };

    "a file the writer made from every field it writes loads unchanged"_test = [] {
        registerTestBlocks();
        registerTestScheduler();
        PluginLoader& loader = gr::globalPluginLoader();

        // every field the writer writes, at every level: a block's unique_name, block_category, meta_information and
        // tag_couplings, a managed subgraph with its scheduler, a subgraph nested in it with its exported ports, and
        // a connection carrying its buffer size
        const auto loaded = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::RampSource
    unique_name: the-source
    block_category: NormalBlock
    meta_information:
      role: source
    parameters:
      name: source
      n_samples: 64
  - id: qa::Scale
    parameters:
      name: scale
      gain: 2.0
    tag_couplings:
      gain: qa:gain
  - id: SUBGRAPH
    meta_information:
      role: managed
    parameters:
      name: managed
    scheduler:
      id: qa::Simple
      parameters:
        timeout_ms: 7
    graph:
      blocks:
        - id: SUBGRAPH
          parameters:
            name: nested
          graph:
            blocks:
              - id: qa::Scale
                parameters:
                  name: inner
            exported_ports:
              - [inner, INPUT, in, in]
              - [inner, OUTPUT, out, out]
      exported_ports:
        - [nested, INPUT, in, in]
        - [nested, OUTPUT, out, out]
  - id: qa::RecordingSink
    parameters:
      name: sink
connections:
  - [the-source, out, scale, in, 4096]
  - [scale, out, managed, in]
  - [managed, out, sink, in]
)yaml");

        const std::string written = gr::saveGrc(loader, *loaded);
        for (const std::string_view field : {"unique_name:", "block_category:", "meta_information:", "tag_couplings:", "scheduler:", "exported_ports:", "4096"}) {
            expect(written.contains(field)) << std::format("the written file holds no '{}', so it pins nothing about that field: {}", field, written);
        }

        const auto [before, after]   = roundTrip(loader, *loaded);
        const std::string difference = describeDifference(before, after);
        expect(difference.empty()) << difference;
    };

    "a declared ui_constraints setting reaches construction and survives a save"_test = [] {
        registerTestBlocks();
        auto&       loader   = gr::globalPluginLoader();
        const auto  loaded   = gr::loadGrc(loader, R"yaml(blocks:
  - id: qa::ConstructionRecorder
    parameters:
      name: recorder
      ui_constraints: configured
)yaml");
        const auto  reloaded = gr::loadGrc(loader, gr::saveGrc(loader, *loaded));
        const auto& recorder = *static_cast<ConstructionRecorder*>(onlyBlock(*reloaded).raw());
        expect(eq(recorder.constraintsAtConstruction, std::string("configured")));
        expect(eq(recorder.settings.ui_constraints, std::string("configured")));
    };

    "a factory without a declaration accessor retains its own ui_constraints"_test = [] {
        BlockRegistry     registry;
        SchedulerRegistry schedulers;
        expect(registry.insert("manual", "", [](property_map init) -> std::unique_ptr<BlockModel> { return std::make_unique<BlockWrapper<ConstructionRecorder>>(std::move(init)); }));
        PluginLoader loader(registry, schedulers, {});
        expect(!loader.describeBlock("manual"));
        const auto loaded = gr::loadGrc(loader, R"yaml(blocks:
  - id: manual
    parameters:
      name: manual
      ui_constraints: configured
)yaml");
        expect(eq(onlyBlock(*loaded).get<std::string>("ui_constraints").value_or(""), std::string("configured")));
    };

    "a caller's ui_constraints override still needs a declaration"_test = [] {
        registerTestBlocks();
        const auto refused = refusalOf([] {
            std::ignore = gr::loadGrc(gr::globalPluginLoader(), R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
      ui_constraints: {x: 4}
)yaml",
                gr::BlockSettings{{"scale", {{"ui_constraints", 42}}}});
        });
        expect(refused.contains("ui_constraints")) << refused;
    };

    "legacy metadata cannot add settings or declarations"_test = [] {
        registerTestBlocks();
        const auto  loaded = gr::loadGrc(gr::globalPluginLoader(), R"yaml(blocks:
  - id: qa::Scale
    parameters:
      name: scale
      ui_constraints: {x: 4}
    meta_information:
      layout_hint: top-left
      application_note: free text
      " private#key ": preserved
      "[chain]": preserved
      description: forged
      "gain::visible": true
      chain: {mode: iq, ports: [0, 1], taps: true}
      paramaters:
        nested: 3
)yaml");
        BlockModel& scale  = onlyBlock(*loaded);
        for (const std::string_view key : {"layout_hint", "application_note", "paramaters"}) {
            expect(scale.metaInformation().contains(std::string(key))) << std::format("meta_information lost '{}'", key);
        }
        expect(scale.metaInformation().at("gain::visible") == pmt::Value(true));
        expect(!scale.typeDeclarations().contains("gain::visible"));
        expect(scale.typeDeclarations() == Scale::typeDeclarations());
        expect(scale.metaInformation().at("description") != scale.typeDeclarations().at("description"));
        scale.metaInformation()["edited"] = std::string("application");
        const auto reloaded               = gr::loadGrc(gr::globalPluginLoader(), gr::saveGrc(gr::globalPluginLoader(), *loaded));
        const auto difference             = describeDifference(onlyBlock(*reloaded).metaInformation(), scale.metaInformation());
        expect(difference.empty()) << difference;
        expect(!gr::settings::heldValues(scale.get()).contains("ui_constraints"));
        expect(!gr::saveGrc(gr::globalPluginLoader(), *loaded).contains("ui_constraints"));
        expect(!gr::settings::heldValues(scale.get()).contains("layout_hint")) << "a key under meta_information is no setting";
    };
};
