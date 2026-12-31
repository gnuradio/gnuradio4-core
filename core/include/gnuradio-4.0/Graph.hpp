#ifndef GNURADIO_GRAPH_HPP
#define GNURADIO_GRAPH_HPP

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/Buffer.hpp>
#include <gnuradio-4.0/CircularBuffer.hpp>
#include <gnuradio-4.0/CompositeSettings.hpp>
#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/RecipeParameters.hpp>
#include <gnuradio-4.0/Sequence.hpp>
#include <gnuradio-4.0/meta/reflection.hpp>
#include <gnuradio-4.0/meta/typelist.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include <algorithm>
#include <bit>
#include <map>
#include <tuple>
#include <unordered_set>
#include <variant>

#if !__has_include(<source_location> )
#define HAVE_SOURCE_LOCATION 0
#else

#include <source_location>

#if defined __cpp_lib_source_location && __cpp_lib_source_location >= 201907L
#define HAVE_SOURCE_LOCATION 1
#else
#define HAVE_SOURCE_LOCATION 0
#endif
#endif

namespace gr {
template<typename T>
concept GraphLike = requires(T t, const T& tc) {
    { tc.blocks() } -> std::same_as<std::span<const std::shared_ptr<BlockModel>>>;
    { t.blocks() } -> std::same_as<std::span<std::shared_ptr<BlockModel>>>;
    { tc.edges() } -> std::same_as<std::span<const Edge>>;
    { t.edges() } -> std::same_as<std::span<Edge>>;
};

using namespace std::string_literals;

class PluginLoader;

namespace graph::property {
inline const char* const kInspectBlock   = "InspectBlock";
inline const char* const kBlockInspected = "BlockInspected";
inline const char* const kGraphInspect   = "GraphInspect";
inline const char* const kGraphInspected = "GraphInspected";

inline const char* const kRegistryBlockTypes     = "RegistryBlockTypes";
inline const char* const kRegistrySchedulerTypes = "RegistrySchedulerTypes";

inline const char* const kSubgraphExportPort   = "SubgraphExportPort";
inline const char* const kSubgraphExportedPort = "SubgraphExportedPort";
} // namespace graph::property

namespace detail {
struct PortNameIndexPair {
    std::string_view portName;
    std::size_t      portIndex = 0;
};

constexpr PortNameIndexPair parsePort(std::string_view portString) {
    std::size_t pos = portString.find("#");
    if (pos == std::string_view::npos) {
        return {portString, meta::invalid_index};
    }

    std::string_view name = portString.substr(0, pos);
    std::string_view tail = portString.substr(pos + 1);

    std::size_t num = 0UZ;

    for (char c : tail) {
        if (c >= '0' && c <= '9') {
            num = num * 10 + static_cast<std::size_t>(c - '0');
        } else {
            break;
        }
    }
    return {name, num};
}

template<fixed_string Name>
struct for_name {
    static constexpr std::string_view name   = Name;
    static constexpr std::size_t      endPos = name.find('#');
    static constexpr std::size_t      size   = endPos == std::string_view::npos ? name.size() : endPos;

    template<typename TPort>
    static consteval bool matcherImpl() {
        return typename TPort::NameT{} == std::string_view(Name.data(), size);
    }

    template<typename TPort>
    struct matches : std::bool_constant<matcherImpl<TPort>()> {};
};

} // namespace detail

namespace graph {
inline static constexpr std::size_t  defaultMinBufferSize(bool isArithmeticLike) { return isArithmeticLike ? 65536UZ : 64UZ; }
inline static constexpr std::int32_t defaultWeight   = 0;
inline static const std::string      defaultEdgeName = "unnamed edge"; // Emscripten doesn't want constexpr strings

// the tag ring of an edge of the default size keeps one slot per requested sample
static_assert(PortOut<float>::kMaxTagBufferSize >= defaultMinBufferSize(true));

inline constexpr double      kDefaultEdgeBufferSeconds = 0.05;
inline constexpr std::size_t kMinEdgeBufferSize        = 1UZ << 12; // see edgeBufferSizeFor()
inline constexpr std::size_t kMaxEdgeBufferSize        = 1UZ << 22;
static_assert(kMinEdgeBufferSize == PortOut<float>::kDefaultBufferSize, "the edge-duration floor is the default size of a port's buffer");

/**
 * @brief Samples an edge carrying @p sampleRate should hold to buffer @p seconds of stream.
 *
 * defaultMinBufferSize()'s fixed 65536 samples is 27 ms at 2.4 MS/s and under 3 ms at 24 MS/s, so a
 * ring long enough to ride out the scheduler's wake-up jitter at one rate is short at a higher one.
 * Here the duration is fixed and the count follows the rate, rounded up to a power of two and clamped
 * at both ends.
 *
 * The floor matters when a block at either end of the edge declares a chunk size. A block that declares no chunk size
 * needs one sample of room to make progress. For a block that declares a chunk, computeSampleLimits() caps the call at
 * the room left in the output ring. computeResampling() then yields zero chunks while that room is under one
 * output_chunk_size. The work call consumes and publishes nothing, and the scheduler spins. A ring of exactly one chunk
 * runs but drains completely between calls. Two chunks is the smallest depth that lets one chunk be written while the
 * other is read. kMinEdgeBufferSize holds two chunks of up to 2048 samples. It equals Port.hpp's kDefaultBufferSize. A
 * rate-derived edge is never shallower than a port of the default size. A smaller floor saves little memory:
 * CircularBuffer rounds a double-mapped ring up to a whole page of elements, 1024 float or 512 complex<float> on a
 * 4 KiB page.
 *
 * A consumer that takes more than half the ring in one call, such as a transform over a whole window or a resampler
 * with a long polyphase step, needs an edge size set by the caller. No rate implies that size.
 */
[[nodiscard]] inline constexpr std::size_t edgeBufferSizeFor(double sampleRate, double seconds = kDefaultEdgeBufferSeconds) noexcept {
    const double      wanted = sampleRate > 0.0 && seconds > 0.0 ? sampleRate * seconds : 0.0;
    const std::size_t count  = wanted >= static_cast<double>(kMaxEdgeBufferSize) ? kMaxEdgeBufferSize : static_cast<std::size_t>(wanted);
    return std::bit_ceil(std::clamp(count, kMinEdgeBufferSize, kMaxEdgeBufferSize));
}

inline std::string format(GraphLike auto const& graph) {
    std::ostringstream os;
    for (const auto& block : graph.blocks()) {
        os << std::format("   -block: {} ({})\n", block->name(), block->uniqueName());
    }
    for (const auto& edge : graph.edges()) {
        os << std::format("   -edge: {}\n", edge);
    }
    return os.str();
}

std::expected<std::shared_ptr<BlockModel>, Error> findBlock(GraphLike auto const& graph, BlockLike auto const& what, std::source_location location = std::source_location::current()) noexcept {
    if (auto it = std::ranges::find_if(graph.blocks(), [&](const auto& block) { return block->uniqueName() == what.unique_name; }); it != graph.blocks().end()) {
        return *it;
    }
    return std::unexpected(Error(std::format("Block '{}' ({}) not in this graph:\n{}", what.name, what.unique_name, format(graph)), location));
}

std::expected<std::shared_ptr<BlockModel>, Error> findBlock(const GraphLike auto& graph, const std::shared_ptr<BlockModel>& what, std::source_location location = std::source_location::current()) noexcept {
    if (auto it = std::ranges::find_if(graph.blocks(), [&](const auto& block) { return block.get() == std::addressof(*what); }); it != graph.blocks().end()) {
        return *it;
    }
    return std::unexpected(Error(std::format("Block '{}' ({}) not in this graph:\n{}", what->name(), what->uniqueName(), format(graph)), location));
}

std::expected<std::shared_ptr<BlockModel>, Error> findBlock(const GraphLike auto& graph, std::string_view uniqueBlockName, std::source_location location = std::source_location::current()) noexcept {
    for (const auto& block : graph.blocks()) {
        if (block->uniqueName() == uniqueBlockName) {
            return block;
        }
    }
    return std::unexpected(Error(std::format("Block '{}' not found in:\n{}", uniqueBlockName, format(graph)), location));
}

std::expected<gr::Edge, Error> findEdge(const GraphLike auto& graph, std::string_view edgeName, std::source_location location = std::source_location::current()) noexcept {
    for (const auto& edge : graph.edges()) {
        if (edge.name() == edgeName) {
            return edge;
        }
    }
    return std::unexpected(Error(std::format("Edge '{}' not found in:\n{}", edgeName, format(graph)), location));
}

std::expected<std::size_t, Error> blockIndex(const GraphLike auto& graph, std::string_view uniqueBlockName, std::source_location location = std::source_location::current()) noexcept {
    std::size_t index = 0UZ;
    for (const auto& block : graph.blocks()) {
        if (block->uniqueName() == uniqueBlockName) {
            return index;
        }
        index++;
    }
    return std::unexpected(Error(std::format("Block {} not found in:\n{}", uniqueBlockName, format(graph)), location));
}

std::expected<std::size_t, Error> blockIndex(const GraphLike auto& graph, const std::shared_ptr<BlockModel>& what, std::source_location location = std::source_location::current()) noexcept { return blockIndex(graph, what->uniqueName(), location); }

// forward declaration
template<block::Category traverseCategory, typename Fn>
void forEachEdge(const GraphLike auto& root, Fn&& function, Edge::EdgeState filterCallable = Edge::EdgeState::Unknown);

} // namespace graph

template<typename TSelf, typename TSubGraph = TSelf>
class GraphWrapper : public BlockWrapper<TSelf> {
protected:
    struct PortNameMapper {
        std::string internalName;
        std::string exportedName;
    };
    std::unordered_multimap<std::string, PortNameMapper> _exportedInputPortsForBlock;
    std::unordered_multimap<std::string, PortNameMapper> _exportedOutputPortsForBlock;

    static std::optional<Message> subgraphExportHandler(void* context, Message message) {
        auto*       wrapper             = static_cast<GraphWrapper*>(context);
        const auto& data                = message.data.value();
        const auto  uniqueBlockName     = data.at("uniqueBlockName").value_or(std::string_view{});
        const auto  portDirectionString = data.at("portDirection").value_or(std::string_view{});
        const auto  portName            = data.at("portName").value_or(std::string_view{});
        // checked_access_ptr terminates on a null unless not_null is turned off, so the
        // non-terminating form is what keeps the report below reachable: the message comes over the
        // message plane, so an exportFlag that is not a bool is a sender's input and is refused as one
        const auto exportFlag = checked_access_ptr<const bool, false>{data.at("exportFlag").get_if<bool>()};
        if (uniqueBlockName.data() == nullptr || portDirectionString.data() == nullptr || portName.data() == nullptr || exportFlag == nullptr) {
            message.data = std::unexpected(Error{std::format("Invalid definition for the kSubgraphExportPort message {}", message)});
            return message;
        }

        const auto portDirection = portDirectionString == "input" ? PortDirection::INPUT : PortDirection::OUTPUT;

        if (*exportFlag) {
            const auto exportedName = data.at("exportedName").value_or(std::string_view{});
            if (exportedName.data() == nullptr) {
                message.data = std::unexpected(Error{std::format("Invalid definition for exportName in the kSubgraphExportPort message {}", message)});
                return message;
            }
            if (auto result = wrapper->exportPort(*exportFlag, uniqueBlockName, portDirection, portName, exportedName); !result.has_value()) {
                message.data = std::unexpected(result.error());
            }
        } else {
            if (auto result = wrapper->exportPort(*exportFlag, uniqueBlockName, portDirection, portName, {}); !result.has_value()) {
                message.data = std::unexpected(result.error());
            }
        }

        message.endpoint = graph::property::kSubgraphExportedPort;
        return message;
    }

    void initExportPorts() {
        // We need to make sure nobody touches our dynamic ports
        // as this class will handle them
        this->_dynamicPortsLoader.instance = nullptr;

        // Register the handler for subgraph export port messages on the inner block
        // (works for both Graph and Scheduler wrapped types via BlockBase fields)
        this->_block._subgraphExportHandler                                  = &GraphWrapper::subgraphExportHandler;
        this->_block._subgraphExportContext                                  = this;
        this->_block.propertyCallbacks[graph::property::kSubgraphExportPort] = &BlockBase::propertyCallbackSubgraphExport;
    }

public:
    GraphWrapper(gr::property_map params = gr::property_map{}) : BlockWrapper<TSelf>(std::move(params)) { initExportPorts(); }

    GraphWrapper(TSubGraph&& original) : BlockWrapper<TSelf>(std::move(original)) { initExportPorts(); }

    [[nodiscard]] std::expected<void, Error> exportPort(bool exportFlag, std::string_view uniqueBlockName, PortDirection portDirection, std::string_view portName, std::string_view exportedName, std::source_location location = std::source_location::current()) override {
        // the stream paths through a recipe composite follow its exports, and a worker reads a port's paths without a
        // lock while the run goes on; nothing holds the workers for the export endpoint
        if (_composite != nullptr && lifecycle::isActive(this->state())) {
            return std::unexpected(Error(std::format("recipe composite {}: export of port {} in block {} not allowed while running", this->uniqueName(), portName, uniqueBlockName), location));
        }
        auto [infoIt, infoFound] = findExportedPortInfo(uniqueBlockName, portDirection, portName);
        if (infoFound == exportFlag) {
            return std::unexpected(Error(std::format("Port {} in block {} export status already as desired {}", portName, uniqueBlockName, exportFlag)));
        }

        auto port = findPortInBlock(uniqueBlockName, portDirection, portName, location);
        if (!port.has_value()) {
            return std::unexpected(port.error());
        }

        auto& bookkeepingCollection = portDirection == PortDirection::INPUT ? _exportedInputPortsForBlock : _exportedOutputPortsForBlock;
        auto& portCollection        = portDirection == PortDirection::INPUT ? this->_dynamicInputPorts : this->_dynamicOutputPorts;
        if (exportFlag) {
            if (portDirection == PortDirection::INPUT) { // the input would read either this source or the parent graph's
                const auto feedsPort = [&](const Edge& edge) { return edge.destinationBlock() && edge.destinationBlock()->uniqueName() == uniqueBlockName && edge.destinationBlock()->dynamicInputPort(edge.destinationPortDefinition()).value_or(nullptr) == port.value(); };
                if (const auto feeding = std::ranges::find_if(graph()->_edges, feedsPort); feeding != graph()->_edges.end()) {
                    return std::unexpected(Error(std::format("input {} of block {} cannot be exported: edge {} ends at it", portName, uniqueBlockName, *feeding), location));
                }
            }
            bookkeepingCollection.emplace(uniqueBlockName, PortNameMapper{std::string(portName), std::string(exportedName)});
            graph()->_exportedPorts.push_back({std::string(uniqueBlockName), portDirection, std::string(portName)});
            auto& createdDynamicPort                                    = portCollection.emplace_back(gr::DynamicPort(port.value()->weakRef()));
            std::get<gr::DynamicPort>(createdDynamicPort).metaInfo.name = exportedName;
        } else {
            auto exportedPortName = infoIt->second.exportedName;
            bookkeepingCollection.erase(infoIt);
            std::erase_if(graph()->_exportedPorts, [&](const auto& entry) { return entry.blockName == uniqueBlockName && entry.direction == portDirection && entry.portName == portName; });
            auto portIt = std::ranges::find_if(portCollection, [&exportedPortName](const auto& portOrCollection) { return BlockModel::portName(portOrCollection) == exportedPortName; });
            if (portIt != portCollection.end()) {
                portCollection.erase(portIt);
            } else {
                return std::unexpected(Error("Port was not exported, while it is registered as such"));
            }
        }

        if (_composite != nullptr) { // the stream paths through a recipe composite follow its exports
            attachStreamPaths();
        }
        return {};
    }

    [[nodiscard]] std::span<const std::shared_ptr<BlockModel>> blocks() const noexcept override { return this->blockRef().blocks(); }
    [[nodiscard]] std::span<std::shared_ptr<BlockModel>>       blocks() noexcept override { return this->blockRef().blocks(); }
    [[nodiscard]] std::span<const Edge>                        edges() const noexcept override { return this->blockRef().edges(); }
    [[nodiscard]] std::span<Edge>                              edges() noexcept override { return this->blockRef().edges(); }

    [[nodiscard]] gr::Graph* graph() final {
        if constexpr (requires { this->blockRef().graph(); }) {
            return &(this->blockRef().graph());
        } else {
            return &(this->blockRef());
        }
    };

    [[nodiscard]] gr::property_map exportedPortsFor(const auto& collection) {
        auto fillMetaInformation = [](property_map& dest, auto& bookkeepingCollection) {
            std::string      previousUniqueName;
            gr::property_map collectedPortNames;
            for (const auto& [blockUniqueName, portNameMap] : bookkeepingCollection) {
                if (previousUniqueName != blockUniqueName && !collectedPortNames.empty()) {
                    dest[convert_string_domain(previousUniqueName)] = std::move(collectedPortNames);
                    collectedPortNames.clear();
                }
                collectedPortNames[convert_string_domain(portNameMap.internalName)] = gr::property_map{
                    {"exportedName", portNameMap.exportedName} //
                };
                previousUniqueName = blockUniqueName;
            }
            if (!collectedPortNames.empty()) {
                dest[convert_string_domain(previousUniqueName)] = std::move(collectedPortNames);
                collectedPortNames.clear();
            }
        };

        property_map result;
        fillMetaInformation(result, collection);
        return result;
    }
    [[nodiscard]] gr::property_map exportedInputPorts() final { return exportedPortsFor(_exportedInputPortsForBlock); }
    [[nodiscard]] gr::property_map exportedOutputPorts() final { return exportedPortsFor(_exportedOutputPortsForBlock); }

    /// Attaches a recipe's parameters: a call on the composite's settings that names a parameter re-evaluates the
    /// expressions that read it and sets the derived values on the inner blocks. Every binding target must resolve
    /// now, so a broken recipe refuses at attach rather than at its first live change; each call resolves its targets
    /// again. `given` names the parameters the composite was built with, which its saved graph keeps. A composite with
    /// a `recipeType` saves under that type with its parameters, and one without saves as a subgraph.
    [[nodiscard]] std::expected<void, Error> attachRecipeBindings(recipe::AttachedBindings bindings, const property_map& given, std::string_view recipeType) {
        for (const recipe::Binding& binding : bindings.bindings) {
            if (std::expected<BlockModel*, Error> target = resolveRecipeTarget(binding.namePath); !target.has_value()) {
                return std::unexpected(target.error());
            }
        }
        settings::detail::InnerResolver resolve = [this](std::span<const std::string> namePath) -> std::expected<settings::detail::InnerTarget, std::string> {
            std::expected<BlockModel*, Error> target = resolveRecipeTarget(namePath);
            if (!target.has_value()) {
                return std::unexpected(target.error().message);
            }
            return settings::detail::InnerTarget{.settings = &settings::detail::settingsOf(**target), .blockName = std::string((*target)->name())};
        };
        _composite = std::make_unique<settings::detail::CompositeSettings>(std::move(bindings.declarations), std::move(bindings.bindings), std::move(bindings.values), given, std::move(resolve));
        settings::detail::settingsOf(*this).attachComposite(_composite.get());
        attachStreamPaths();
        _recipeType = std::string(recipeType);
        return {};
    }

    // the type of the recipe the composite was built from, which a saved graph names it by; empty for a plain subgraph
    [[nodiscard]] std::string_view recipeType() const override { return _recipeType; }

private:
    std::unique_ptr<settings::detail::CompositeSettings> _composite;
    std::string                                          _recipeType;
    struct InnerPort {
        std::string blockName;
        std::string portName;
    };
    std::vector<InnerPort> _droppingOutputs; // the exported outputs whose ports drop the inner tag keys

    // each exported input's block with the inner blocks its stream reaches over the inner edges, and the ports of the
    // exported outputs, which drop the composite's inner tag keys. An output port that leaves also shares its tags with
    // the inner blocks it feeds, so the stream reaches no block through it: such a block takes a tag's value when
    // the tag enters
    template<typename TGraph = gr::Graph>
    void attachStreamPaths() {
        TGraph*    inner   = this->graph();
        const auto blockOf = [inner](std::string_view uniqueName) -> BlockModel* {
            const auto found = std::ranges::find_if(inner->blocks(), [uniqueName](const std::shared_ptr<BlockModel>& block) { return block->uniqueName() == uniqueName; });
            return found != inner->blocks().end() ? found->get() : nullptr;
        };
        const auto outputOf = [](BlockModel* block, std::string_view portName) -> DynamicPort* {
            if (block == nullptr) {
                return nullptr;
            }
            std::expected<DynamicPort*, Error> port = block->dynamicOutputPort(portName);
            return port.has_value() ? *port : nullptr;
        };
        const std::string prefix = settings::detail::innerTagKeyPrefix(this->uniqueName());
        for (const InnerPort& dropping : std::exchange(_droppingOutputs, {})) {
            BlockModel* block = blockOf(dropping.blockName);
            if (DynamicPort* port = outputOf(block, dropping.portName); port != nullptr) {
                std::ignore = block->dropTagKeysAtOutput(*port, prefix, false);
            }
        }
        std::vector<DynamicPort*> leaving;
        for (const auto& [uniqueName, mapper] : _exportedOutputPortsForBlock) {
            BlockModel* block = blockOf(uniqueName);
            if (DynamicPort* port = outputOf(block, mapper.internalName); port != nullptr && block->dropTagKeysAtOutput(*port, prefix, true)) {
                leaving.push_back(port);
                _droppingOutputs.push_back(InnerPort{.blockName = uniqueName, .portName = mapper.internalName});
            }
        }
        const auto leaves = [&leaving](const Edge& edge) {
            std::expected<DynamicPort*, Error> port = edge.sourceBlock()->dynamicOutputPort(edge.sourcePortDefinition());
            return port.has_value() && std::ranges::any_of(leaving, [&port](const DynamicPort* exported) { return *exported == **port; });
        };
        std::vector<settings::detail::StreamEntry> entries;
        for (const auto& [uniqueName, _] : _exportedInputPortsForBlock) {
            BlockModel* entry = blockOf(uniqueName);
            if (entry == nullptr || std::ranges::any_of(entries, [entry](const settings::detail::StreamEntry& known) { return known.entry == &settings::detail::settingsOf(*entry); })) {
                continue;
            }
            std::vector<BlockModel*> reached{entry};
            for (std::size_t next = 0UZ; next < reached.size(); ++next) {
                for (const Edge& edge : inner->edges()) {
                    BlockModel* destination = edge.destinationBlock().get();
                    if (edge.sourceBlock().get() == reached[next] && std::ranges::find(reached, destination) == reached.end() && !leaves(edge)) {
                        reached.push_back(destination);
                    }
                }
            }
            settings::detail::StreamEntry path{.entry = &settings::detail::settingsOf(*entry), .reached = {}};
            for (BlockModel* block : reached) {
                path.reached.push_back(&settings::detail::settingsOf(*block));
            }
            entries.push_back(std::move(path));
        }
        std::vector<SettingsBase*> innerBlocks;
        for (const std::shared_ptr<BlockModel>& block : inner->blocks()) {
            innerBlocks.push_back(&settings::detail::settingsOf(*block));
        }
        _composite->setStreamPaths(this->uniqueName(), std::move(entries), innerBlocks);
    }

    // templated on the graph type so the body is checked at instantiation, where gr::Graph is
    // complete; this header defines GraphWrapper ahead of Graph
    template<typename TGraph = gr::Graph>
    [[nodiscard]] std::expected<BlockModel*, Error> resolveRecipeTarget(std::span<const std::string> namePath) {
        if (namePath.empty()) {
            return std::unexpected(Error("a recipe binding needs a target name path"));
        }
        TGraph*     level = this->graph();
        BlockModel* found = nullptr;
        for (std::size_t depth = 0; depth < namePath.size(); ++depth) {
            found = nullptr;
            for (const auto& candidate : level->blocks()) {
                if (std::string_view(candidate->name()) != std::string_view(namePath[depth])) {
                    continue;
                }
                if (found != nullptr) {
                    return std::unexpected(Error(std::format("recipe binding target '{}' is ambiguous", recipe::detail::printableEcho(namePath[depth]))));
                }
                found = candidate.get();
            }
            if (found == nullptr) {
                return std::unexpected(Error(std::format("recipe binding target '{}' not found", recipe::detail::printableEcho(namePath[depth]))));
            }
            if (depth + 1 < namePath.size()) {
                level = found->graph();
                if (level == nullptr) {
                    return std::unexpected(Error(std::format("recipe binding target '{}' is not a subgraph", recipe::detail::printableEcho(namePath[depth]))));
                }
            }
        }
        return found;
    }

    std::expected<DynamicPort*, Error> findPortInBlock(std::string_view uniqueBlockName, PortDirection portDirection, std::string_view portName, std::source_location location = std::source_location::current()) {
        const auto& asGraph = [this] -> const auto& {
            if constexpr (requires { this->blockRef().graph(); }) {
                return this->blockRef().graph();
            } else {
                return this->blockRef();
            }
        }();
        std::expected<std::shared_ptr<BlockModel>, Error> block = graph::findBlock(asGraph, uniqueBlockName, location);
        if (!block.has_value()) {
            return std::unexpected(Error(block.error().message, location));
        }

        return portDirection == PortDirection::INPUT ? block.value()->dynamicInputPort(portName) : block.value()->dynamicOutputPort(portName);
    }

    auto findExportedPortInfo(std::string_view uniqueBlockName, PortDirection portDirection, std::string_view portName) const {
        auto& bookkeepingCollection = portDirection == PortDirection::INPUT ? _exportedInputPortsForBlock : _exportedOutputPortsForBlock;
        const auto& [from, to]      = bookkeepingCollection.equal_range(std::string(uniqueBlockName));
        for (auto it = from; it != to; it++) {
            if (it->second.internalName == portName) {
                return std::make_pair(it, true);
            }
        }
        return std::make_pair(bookkeepingCollection.end(), false);
    }
};

// One thread at a time edits a stopped graph and sets the port keys of its blocks: a port key's check reads the
// graph's edges, and its refresh rebinds them, with no lock of the graph taken. A running graph is edited through its
// scheduler.
struct Graph : Block<Graph> {
    std::vector<Edge>                        _edges;
    std::vector<std::shared_ptr<BlockModel>> _blocks;

    std::shared_ptr<gr::Sequence> _progress = std::make_shared<gr::Sequence>();

    gr::PluginLoader* _pluginLoader = nullptr;

    // a block port that the graph's wrapper exports to the parent graph
    struct ExportedPort {
        std::string   blockName;
        PortDirection direction;
        std::string   portName;
    };
    std::vector<ExportedPort> _exportedPorts;

    // the link from the settings of a block this graph holds: the edges on its ports, and the port refresh after a port
    // key resized a collection
    struct SettingsLink final : settings::detail::GraphLink {
        Graph*      graph;
        BlockModel* block;

        SettingsLink(Graph& owner, BlockModel& held) : graph(&owner), block(&held) {}
        [[nodiscard]] std::optional<std::string> edgeAtOrPast(std::string_view collection, std::size_t count) const override;
        void                                     refreshPorts() override;
    };
    std::vector<std::unique_ptr<SettingsLink>> _settingsLinks;

    // _subgraphExportHandler and _subgraphExportContext are on BlockBase

    void        linkSettings(BlockModel& block);
    void        unlinkSettings(BlockModel& block); // the block leaves this graph, and the scheduler that ran it
    void        unlinkAllSettings();
    static void leaveScheduler(BlockModel& block); // with the blocks of its subgraphs

public:
    GR_MAKE_REFLECTABLE(Graph);

    constexpr static block::Category blockCategory = block::Category::TransparentBlockGroup;

    Graph(property_map settings = property_map{});

    Graph(gr::PluginLoader& pluginLoader, property_map settings = property_map{}) : Graph(std::move(settings)) { _pluginLoader = std::addressof(pluginLoader); }

    Graph(Graph&& other) noexcept
        : gr::Block<gr::Graph>(std::move(other)),                             //
          _edges(std::move(other._edges)), _blocks(std::move(other._blocks)), //
          _progress(std::move(other._progress)),                              //
          _pluginLoader(std::exchange(other._pluginLoader, nullptr)), _exportedPorts(std::move(other._exportedPorts)), _settingsLinks(std::move(other._settingsLinks)) {
        for (const std::unique_ptr<SettingsLink>& link : _settingsLinks) {
            link->graph = this;
        }
    }

    Graph(Graph&)                   = delete; // there can be only one owner of Graph
    Graph& operator=(Graph&)        = delete; // there can be only one owner of Graph
    Graph& operator=(Graph&& other) = delete;
    ~Graph() { unlinkAllSettings(); }

    [[nodiscard]] std::span<const std::shared_ptr<BlockModel>> blocks() const noexcept { return _blocks; }
    [[nodiscard]] std::span<std::shared_ptr<BlockModel>>       blocks() noexcept { return _blocks; }
    [[nodiscard]] std::span<const Edge>                        edges() const noexcept { return _edges; }
    [[nodiscard]] std::span<Edge>                              edges() noexcept { return _edges; }

    void clear() {
        unlinkAllSettings();
        std::ranges::for_each(_blocks, [](const std::shared_ptr<BlockModel>& block) {
            if (block->blockCategory() == block::Category::ScheduledBlockGroup) {
                leaveScheduler(*block);
            }
        });
        _blocks.clear();
        _edges.clear();
    }

    /**
     * @return atomic sequence counter that indicates if any block could process some data or messages
     */
    [[nodiscard]] const Sequence& progress() const noexcept { return *_progress.get(); }

    /**
     * A graph added to another graph adopts that graph's progress sequence for its own blocks.
     *
     * A transparent subgraph is flattened into its parent's execution order, so the scheduler drives its
     * children but waits on the top-level sequence. Without this the children publish to a sequence nobody
     * watches: the scheduler observes no progress while they work, and a worker under a blocking execution
     * policy parks on a sequence their work cannot move.
     */
    void init(std::shared_ptr<gr::Sequence> parentProgress, std::string_view computeDomain = gr::thread_pool::kDefaultIoPoolId) {
        std::shared_ptr<gr::Sequence> adopted = parentProgress;
        gr::Block<Graph>::init(std::move(parentProgress), computeDomain);
        if (_progress == adopted) {
            return;
        }
        _progress = std::move(adopted);
        for (const std::shared_ptr<BlockModel>& block : _blocks) { // blocks added before this graph joined its parent
            block->init(_progress, this->compute_domain);
        }
    }

    // addBlock() and emplaceBlock<TBlock>() initialize a block before it joins the graph: init() throws for a setting
    // the block does not declare or a value it refuses, and the graph then holds the blocks it held before the call. A
    // block initialized here holds its changes while the graph is stopped; a scheduler refuses to start a graph that
    // holds a block added without init()
    std::shared_ptr<BlockModel> addBlock(std::shared_ptr<BlockModel> block, bool initBlock = true) {
        if (initBlock) {
            block->init(_progress, this->compute_domain);
        }
        const std::shared_ptr<BlockModel>& added = _blocks.emplace_back(std::move(block));
        if (initBlock) {
            linkSettings(*added);
        }
        return added;
    }

    template<BlockLike TBlock>
    TBlock& emplaceBlock(gr::property_map initialSettings = gr::property_map()) {
        static_assert(std::is_same_v<TBlock, std::remove_reference_t<TBlock>>);
        std::shared_ptr<BlockModel> newBlock{new BlockWrapper<TBlock>(std::move(initialSettings))};
        TBlock*                     rawBlockRef = static_cast<TBlock*>(newBlock->raw());
        rawBlockRef->init(_progress);
        linkSettings(*_blocks.emplace_back(std::move(newBlock)));
        return *rawBlockRef;
    }

    // Builds a block of the named type and adds it. An unknown type, a recipe that cannot be built and a setting the
    // block refuses each return an error, and the graph then holds the blocks it held before the call. An exception
    // from the constructor of a registered block or scheduler passes, except settings::RefusedSettings, and so does
    // std::bad_alloc. While a recipe is built, every standard exception returns as an error
    [[nodiscard]] std::expected<std::shared_ptr<BlockModel>, Error> emplaceBlock(std::string_view type, property_map initialSettings);

    bool containsEdge(const Edge& edge) const {
        return std::ranges::any_of(_edges, [&](const Edge& e) { return e == edge; });
    }

    // appends the edge as given, or returns an error when the graph lists an equal edge. connect() and emplaceEdge() also
    // check an input that an edge takes
    template<typename T>
    requires std::same_as<std::remove_cvref_t<T>, Edge>
    [[nodiscard]] std::expected<void, Error> addEdge(T&& edge, std::source_location location = std::source_location::current()) {
        if (containsEdge(edge)) {
            return std::unexpected(Error(std::format("Edge already exists in graph:\n{}", edge), location));
        }
        _edges.emplace_back(std::forward<T>(edge));
        return {};
    }

    [[maybe_unused]] bool removeEdge(const Edge& edge) {
        return std::erase_if(_edges, [&edge](const Edge& e) { return e == edge; });
    }

    std::optional<Message> propertyCallbackInspectBlock([[maybe_unused]] std::string_view propertyName, Message message);

    // Removes the block and the edges that this graph lists at its ports, and returns the block.
    // The block's own inputs and the inputs that its outputs feed are disconnected: the samples, tags and messages queued
    // there are dropped, as at the input of an edge that removeEdgeBySourcePort() removes. A source of the block then waits
    // on its other readers alone, also while the caller holds the block. addEdge() can list an edge of the block into an
    // input that reads another source. That input keeps its source. An edge at a port that this graph exports belongs to
    // the parent graph, and its input keeps its ring and its samples
    std::expected<std::shared_ptr<BlockModel>, Error> removeBlockByName(std::string_view uniqueName) {
        auto it = std::ranges::find_if(_blocks, [&uniqueName](const auto& block) { return block->uniqueName() == uniqueName; });

        if (it == _blocks.end()) {
            return std::unexpected(Error(std::format("Block {} was not found in {}", uniqueName, this->unique_name)));
        }

        for (const Edge& edge : _edges) {
            if (edge.sourceBlock() != *it && edge.destinationBlock() != *it) {
                continue;
            }
            const auto output = edge.sourceBlock()->dynamicOutputPort(edge.sourcePortDefinition());
            const auto input  = edge.destinationBlock()->dynamicInputPort(edge.destinationPortDefinition());
            if (output.has_value() && input.has_value() && input.value()->readsFrom(*output.value())) {
                std::ignore = input.value()->disconnect();
            }
        }
        std::erase_if(_edges, [&it](const Edge& edge) { //
            return edge.sourceBlock() == *it || edge.destinationBlock() == *it;
        });

        std::shared_ptr<BlockModel> removedBlock = *it;
        unlinkSettings(*removedBlock);
        _blocks.erase(it);

        return removedBlock;
    }

    // Puts a new block of the given type in the place of the named block and returns the named block and the new one.
    // The new block's ports take over the edges and the buffers of the named block's ports: the samples and tags queued
    // there stay queued, and every reader keeps its position. The new block needs a port of the same definition, type
    // and domain for each port that an edge names, and no span may be outstanding on those ports. A refused replacement
    // returns an error and leaves the graph as it was. A block whose port the graph exports cannot be replaced. The
    // exceptions that pass are those of emplaceBlock().
    [[nodiscard]] std::expected<std::pair<std::shared_ptr<BlockModel>, std::shared_ptr<BlockModel>>, Error> replaceBlock(std::string_view uniqueName, std::string_view type, const property_map& properties);

    // returns the edges the new one displaced from its stream input. An edge into a message input that an edge already
    // takes is refused before the ports are connected, and the error names both edges. An edge into an
    // input that this graph exports is refused too. After the connection, the unconnected optional outputs of both blocks
    // are sized as connectPendingEdges() sizes them
    [[nodiscard]] std::expected<std::vector<Edge>, Error> emplaceEdge(std::string_view sourceBlock, std::string sourcePort, std::string_view destinationBlock, //
        std::string destinationPort, [[maybe_unused]] const std::size_t minBufferSize, [[maybe_unused]] const std::int32_t weight, std::string_view edgeName) {
        auto sourceBlockIt = std::ranges::find_if(_blocks, [&sourceBlock](const auto& block) { return block->uniqueName() == sourceBlock; });
        if (sourceBlockIt == _blocks.end()) {
            return std::unexpected(Error(std::format("Block {} was not found in {}", sourceBlock, this->unique_name)));
        }

        auto destinationBlockIt = std::ranges::find_if(_blocks, [&destinationBlock](const auto& block) { return block->uniqueName() == destinationBlock; });
        if (destinationBlockIt == _blocks.end()) {
            return std::unexpected(Error(std::format("Block {} was not found in {}", destinationBlock, this->unique_name)));
        }

        auto srcPortResult = (*sourceBlockIt)->dynamicOutputPort(std::string_view(sourcePort));
        if (!srcPortResult) {
            return std::unexpected(srcPortResult.error());
        }
        auto dstPortResult = (*destinationBlockIt)->dynamicInputPort(std::string_view(destinationPort));
        if (!dstPortResult) {
            return std::unexpected(dstPortResult.error());
        }
        auto& sourcePortRef      = *srcPortResult.value();
        auto& destinationPortRef = *dstPortResult.value();

        if (sourcePortRef.typeName() != destinationPortRef.typeName()) {
            return std::unexpected(Error(std::format("{}.{} can not be connected to {}.{} -- different types", sourceBlock, sourcePort, destinationBlock, destinationPort)));
        }
        if (sourcePortRef.domain() != destinationPortRef.domain()) {
            return std::unexpected(Error(std::format("{}.{} can not be connected to {}.{} -- different domains {} and {}", sourceBlock, sourcePort, destinationBlock, destinationPort, sourcePortRef.domain(), destinationPortRef.domain())));
        }

        Edge newEdge(*sourceBlockIt, sourcePort, *destinationBlockIt, destinationPort, minBufferSize, weight, std::string(edgeName));
        if (auto free = checkInputFree(newEdge, PortType::MESSAGE); !free) {
            return std::unexpected(free.error());
        }

        auto connectionResult = sourcePortRef.connect(destinationPortRef);

        if (!connectionResult) {
            return std::unexpected(Error(std::format("{}.{} can not be connected to {}.{}: {}", sourceBlock, sourcePort, destinationBlock, destinationPort, connectionResult.error().message)));
        }

        std::vector<Edge> displaced = removeEdgesDisplacedBy(newEdge);
        _edges.push_back(std::move(newEdge));
        sizeUnconnectedOptionalOutputs(**sourceBlockIt);
        sizeUnconnectedOptionalOutputs(**destinationBlockIt);
        return displaced;
    }

    // An empty destination removes every edge fanning out from the source port. The input of a removed edge is
    // disconnected: the samples, tags and messages queued there are dropped. The kept edges keep the port's ring and what
    // their inputs hold.
    std::expected<std::size_t, Error> removeEdgeBySourcePort(std::string_view sourceBlock, std::string_view sourcePort, std::string_view destinationBlock = {}, std::string_view destinationPort = {}) {
        auto sourceBlockIt = std::ranges::find_if(_blocks, [&sourceBlock](const auto& block) { return block->uniqueName() == sourceBlock; });
        if (sourceBlockIt == _blocks.end()) {
            return std::unexpected(Error(std::format("Block {} was not found in {}", sourceBlock, this->unique_name)));
        }

        auto srcPortResult = (*sourceBlockIt)->dynamicOutputPort(sourcePort);
        if (!srcPortResult) {
            return std::unexpected(srcPortResult.error());
        }
        auto& sourcePortRef = *srcPortResult.value();

        // resolve both sides to port objects: an edge may name its ports by index or by name
        const auto resolvedOutput = [](const Edge& edge) {
            auto port = edge.sourceBlock()->dynamicOutputPort(edge.sourcePortDefinition());
            return port ? port.value() : nullptr;
        };
        const auto resolvedInput = [](const Edge& edge) {
            auto port = edge.destinationBlock()->dynamicInputPort(edge.destinationPortDefinition());
            return port ? port.value() : nullptr;
        };
        const auto sharesSourcePort = [&](const Edge& edge) { return resolvedOutput(edge) == std::addressof(sourcePortRef); };
        const auto isRequestedEdge  = [&](const Edge& edge) {
            if (!sharesSourcePort(edge)) {
                return false;
            }
            if (destinationBlock.empty() || edge.destinationBlock()->uniqueName() != destinationBlock) {
                return destinationBlock.empty();
            }
            if (destinationPort.empty()) {
                return true;
            }
            auto requestedPort = edge.destinationBlock()->dynamicInputPort(destinationPort);
            return requestedPort && requestedPort.value() == resolvedInput(edge);
        };

        if (std::ranges::none_of(_edges, isRequestedEdge)) {
            return std::unexpected(Error(std::format("No edge from {}.{} in {}", sourceBlock, sourcePort, this->unique_name)));
        }

        // addEdge() can list an edge into an input that reads another source. That input keeps its source
        bool released = false;
        for (const Edge& edge : _edges) {
            auto* input = isRequestedEdge(edge) ? resolvedInput(edge) : nullptr;
            if (input != nullptr && input->readsFrom(sourcePortRef)) {
                std::ignore = input->disconnect();
                released    = true;
            }
        }

        const auto [first, last] = std::ranges::remove_if(_edges, isRequestedEdge);
        const auto nRemoved      = static_cast<std::size_t>(std::ranges::distance(first, last));
        _edges.erase(first, last);

        if (released) {
            sizeUnconnectedOptionalOutputs(**sourceBlockIt);
        }

        return nRemoved;
    }

    std::optional<Message> propertyCallbackGraphInspect([[maybe_unused]] std::string_view propertyName, Message message);
    std::optional<Message> propertyCallbackRegistryBlockTypes([[maybe_unused]] std::string_view propertyName, Message message);
    std::optional<Message> propertyCallbackRegistrySchedulerTypes([[maybe_unused]] std::string_view propertyName, Message message);

    // an edge into an input that a listed edge already takes is refused, and the error names both edges. An input that
    // this graph exports takes its source from the parent graph, and an edge into it is refused too. An index of an
    // exported port of a subgraph is stored as the port's exported name
    [[nodiscard]] std::expected<void, Error> connect(std::shared_ptr<BlockModel> sourceBlock, PortDefinition sourcePort, //
        std::shared_ptr<BlockModel> destinationBlock, PortDefinition destinationPort,                                    //
        EdgeParameters       parameters = {},                                                                            //
        std::source_location location   = std::source_location::current()) {

        // an unexport moves the later ports of a subgraph down one index, and an edge must stay with its port
        auto nameExportedPort = [](BlockModel* block, PortDefinition& definition, bool isInput) {
            if (block == nullptr || block->graph() == nullptr || !std::holds_alternative<PortDefinition::IndexBased>(definition.definition)) {
                return;
            }
            auto resolve = [&](const PortDefinition& wanted) { return (isInput ? block->dynamicInputPort(wanted) : block->dynamicOutputPort(wanted)).value_or(nullptr); };
            if (const DynamicPort* port = resolve(definition); port != nullptr) {
                if (PortDefinition byName{std::string(port->metaInfo.name)}; resolve(byName) == port) {
                    definition = std::move(byName);
                }
            }
        };
        nameExportedPort(sourceBlock.get(), sourcePort, false);
        nameExportedPort(destinationBlock.get(), destinationPort, true);

        Edge newEdge(sourceBlock, std::move(sourcePort),  //
            destinationBlock, std::move(destinationPort), //
            std::move(parameters));
        if (auto free = checkInputFree(newEdge, PortType::ANY, location); !free) {
            return free;
        }
        _edges.push_back(std::move(newEdge));

        return {};
    }

    template<gr::BlockLike SourceBlock, gr::BlockLike DestinationBlock>
    [[nodiscard]] std::expected<void, Error> connect(SourceBlock& sourceBlock, PortDefinition sourcePort, //
        DestinationBlock& destinationBlock, PortDefinition destinationPort,                               //
        EdgeParameters       parameters = {},                                                             //
        std::source_location location   = std::source_location::current()) {

        std::expected<std::shared_ptr<BlockModel>, Error> sourceBlockModel      = graph::findBlock(*this, sourceBlock, location);
        std::expected<std::shared_ptr<BlockModel>, Error> destinationBlockModel = graph::findBlock(*this, destinationBlock, location);

        if (!sourceBlockModel.has_value() || !destinationBlockModel.has_value()) {
            return std::unexpected(Error(std::format("Source {} and/or destination {} do not belong to this graph", sourceBlock.name, destinationBlock.name), location));
        }

        return connect(*sourceBlockModel, std::move(sourcePort), *destinationBlockModel, std::move(destinationPort), std::move(parameters), location);
    }

    template<fixed_string SourcePort, fixed_string DestinationPort, gr::BlockLike SourceBlock, gr::BlockLike DestinationBlock>
    [[nodiscard]] std::expected<void, Error> connect(SourceBlock& sourceBlock,      //
        DestinationBlock&                                         destinationBlock, //
        EdgeParameters                                            parameters = {},  //
        std::source_location                                      location   = std::source_location::current()) {

        std::expected<std::shared_ptr<BlockModel>, Error> sourceBlockModel      = graph::findBlock(*this, sourceBlock, location);
        std::expected<std::shared_ptr<BlockModel>, Error> destinationBlockModel = graph::findBlock(*this, destinationBlock, location);

        if (!sourceBlockModel.has_value() || !destinationBlockModel.has_value()) {
            return std::unexpected(Error(std::format("Source {} and/or destination {} do not belong to this graph", sourceBlock.name, destinationBlock.name), location));
        }

        using SourcePortDescriptor      = typename traits::block::all_output_ports<SourceBlock>::template find_or_default<detail::for_name<SourcePort>::template matches, void>;
        using DestinationPortDescriptor = typename traits::block::all_input_ports<DestinationBlock>::template find_or_default<detail::for_name<DestinationPort>::template matches, void>;

        static_assert(!std::is_same_v<void, SourcePortDescriptor>);
        static_assert(!std::is_same_v<void, DestinationPortDescriptor>);
        static_assert(std::is_same_v<typename SourcePortDescriptor::inner_value_type, typename DestinationPortDescriptor::inner_value_type>);

        auto getPortDefinition = [&](const auto& ports, std::string_view portString) -> std::expected<PortDefinition, Error> {
            auto info = detail::parsePort(portString);

            std::size_t                          currentIndex = 0UZ;
            std::expected<PortDefinition, Error> result       = std::unexpected(Error("Not found"));

            gr::meta::tuple_for_each(
                [&currentIndex, &result, &info]<typename PortOrCollection>(const PortOrCollection& portOrCollection) {
                    if constexpr (traits::port::is_port_v<PortOrCollection>) {
                        if (portOrCollection.metaInfo.name == info.portName) {
                            if (info.portIndex != meta::invalid_index) {
                                result = std::unexpected(Error("This is a port, not a collection of ports"));

                            } else {
                                result = PortDefinition(currentIndex, meta::invalid_index);
                            }
                        }
                    } else if constexpr (traits::block::detail::array_traits<PortOrCollection>::is_array) {
                        constexpr std::size_t arraySize = traits::block::detail::array_traits<PortOrCollection>::size;
                        if constexpr (arraySize > 0) {
                            assert(!portOrCollection[0].metaInfo.name.value.empty());
                            if (portOrCollection[0].metaInfo.name == info.portName) {
                                if (info.portIndex < arraySize) {
                                    result = PortDefinition(currentIndex, info.portIndex);
                                } else {
                                    result = std::unexpected(Error("Index out of range"));
                                }
                            }
                        }

                    } else if constexpr (meta::is_instantiation_of<PortOrCollection, std::vector>) {
                        meta::print_types<meta::message_type<"Vector size is not known at compile-time, you need to use the dynamic connect function variant">, PortOrCollection>{};

                    } else {
                        meta::print_types<meta::message_type<"This is not a port or a collection of ports">, PortOrCollection>{};
                    }
                    currentIndex++;
                },
                ports);

            return result;
        };

        const auto sourcePortDefinition      = getPortDefinition(outputPorts<PortType::ANY>(&sourceBlock), SourcePort);
        const auto destinationPortDefinition = getPortDefinition(inputPorts<PortType::ANY>(&destinationBlock), DestinationPort);

        if (!sourcePortDefinition) {
            return std::unexpected(sourcePortDefinition.error());
        }
        if (!destinationPortDefinition) {
            return std::unexpected(destinationPortDefinition.error());
        }

        Edge newEdge(sourceBlockModel.value(), *sourcePortDefinition,  //
            destinationBlockModel.value(), *destinationPortDefinition, //
            std::move(parameters));
        if (auto free = checkInputFree(newEdge, PortType::ANY, location); !free) {
            return free;
        }
        _edges.push_back(std::move(newEdge));

        return {};
    }

    using Block<Graph>::processMessages;

    template<typename Anything>
    void processMessages(MsgPortInFromChildren& /*port*/, std::span<const Anything> /*input*/) {
        static_assert(meta::always_false<Anything>, "This is not called, children are processed in processScheduledMessages");
    }

    Edge::EdgeState applyEdgeConnection(Edge& edge) {
        auto srcPortResult = edge._sourceBlock->dynamicOutputPort(edge._sourcePortDefinition);
        auto dstPortResult = edge._destinationBlock->dynamicInputPort(edge._destinationPortDefinition);

        if (!srcPortResult || !dstPortResult) {
            const auto& err = !srcPortResult ? srcPortResult.error() : dstPortResult.error();
            std::println("applyEdgeConnection({}): {}", edge, err.message);
            edge._state = Edge::EdgeState::PortNotFound;
            return edge._state;
        }

        // auto-populate edge domain from block compute_domain if edge domain is still host (default) and either resource is unnamed (nullptr)
        if (edge._domain.kind == "host" && (edge._dataResource == nullptr || edge._tagResource == nullptr)) {
            auto tryResolveFromBlock = [&edge](const BlockModel& block) -> bool {
                // a stopped block reads the value waiting to apply
                std::string domainStr = block.get<std::string>("compute_domain").value_or(std::string{});
                if (!domainStr.empty() && domainStr != gr::thread_pool::kDefaultIoPoolId && domainStr != gr::thread_pool::kDefaultCpuPoolId && domainStr != "host") {
                    edge._domainStr = std::move(domainStr);
                    edge._domain    = ComputeDomain::parse(edge._domainStr);
                    return true;
                }
                return false;
            };
            if (!tryResolveFromBlock(*edge._sourceBlock)) {
                tryResolveFromBlock(*edge._destinationBlock);
            }
        }
        if (!edge._domainStr.empty()) {
            edge._domain = ComputeDomain::parse(edge._domainStr); // an edge that moved holds _domainStr at a new address
        }
        // resolve domain → PMR resource into each resource still unnamed (nullptr); a named one, get_default_resource() included, keeps its value
        if (edge._domain.kind != "host" && (edge._dataResource == nullptr || edge._tagResource == nullptr)) {
            if (auto* mr = ComputeRegistry::instance().tryResolve(edge._domain, edge._domain.user)) {
                const auto* mirrored     = dynamic_cast<const MirroredMemoryResource*>(mr);
                const bool  hasHostPorts = srcPortResult.value()->domain() == std::string_view(CPU::Name) && dstPortResult.value()->domain() == std::string_view(CPU::Name);
                // two host ports, message ports included, cannot reach a resource that is not host-accessible; their ring keeps its default
                if (edge._dataResource == nullptr && !(hasHostPorts && mirrored != nullptr && !mirrored->isHostAccessible())) {
                    edge._dataResource = mr;
                }
                // a mirrored resource serves stream rings only; the tag ring keeps its default
                if (edge._tagResource == nullptr && mirrored == nullptr) {
                    edge._tagResource = mr;
                }
            }
        }

        auto& sourcePort      = *srcPortResult.value();
        auto& destinationPort = *dstPortResult.value();

        // a port's domain is the memory its block's work takes a span to be: host for CPU, device for GPU. The edge's
        // compute domain chooses the ring's memory. Two ports of different domains connect only through a block that
        // converts the data: each would take the ring's memory for a different kind
        if (sourcePort.typeName() != destinationPort.typeName() || sourcePort.domain() != destinationPort.domain()) {
            edge._state = Edge::EdgeState::IncompatiblePorts;
        } else {
            // the source port may already carry readers wired by another graph — a subgraph's
            // exported port is connected from both sides of the boundary — and replacing its
            // buffer would orphan them, so the port's own state decides, not this graph's edge
            // list
            const bool hasConnectedEdges = sourcePort.isConnected();
            bool       resizeResult      = true;
            if (!hasConnectedEdges) {
                const std::size_t bufferSize = calculateStreamBufferSize(edge);
                resizeResult                 = sourcePort.resizeBuffer(bufferSize, edge._dataResource, edge._tagResource).has_value();
            }

            const auto connected = sourcePort.connect(destinationPort);
            if (!connected) {
                std::println("applyEdgeConnection({}): {}", edge, connected.error().message);
            }
            const bool connectionResult = connected.has_value();
            edge._state                 = connectionResult && resizeResult ? Edge::EdgeState::Connected : Edge::EdgeState::ErrorConnecting;
            edge._actualBufferSize      = sourcePort.bufferSize();
            edge._edgeType              = port::decodePortType(sourcePort.portMaskInfo());
        }

        return edge._state;
    }

    std::size_t calculateStreamBufferSize(const Edge& refEdge) const {
        // if one of the edge with the same source port is already connected -> use already existing buffer size
        for (const Edge& e : _edges) {
            if (refEdge.hasSameSourcePort(e) && e._state == Edge::EdgeState::Connected) {
                return e.bufferSize();
            }
        }

        const auto        sourcePort  = refEdge._sourceBlock->dynamicOutputPort(refEdge._sourcePortDefinition);
        const std::size_t defaultSize = graph::defaultMinBufferSize(!sourcePort || sourcePort.value()->isArithmeticLikeValueType());

        std::size_t maxSize = 0UZ;
        graph::forEachEdge<block::Category::All>(*this, [&refEdge, &maxSize, defaultSize](const Edge& e) {
            if (refEdge.hasSameSourcePort(e)) {
                maxSize = std::max(maxSize, e.minBufferSize() == undefined_size ? defaultSize : e.minBufferSize());
            }
        });
        return maxSize;
    }

    // A port that the wrapper of this graph exports keeps its connection. The edge on that port belongs to the parent
    // graph, and the parent graph connects it.
    void disconnectAllEdges() {
        for (auto& block : _blocks) {
            block->initDynamicPorts();

            std::vector<const DynamicPort*> exported;
            for (const ExportedPort& entry : _exportedPorts) {
                if (entry.blockName == block->uniqueName()) {
                    auto port = entry.direction == PortDirection::INPUT ? block->dynamicInputPort(std::string_view(entry.portName)) : block->dynamicOutputPort(std::string_view(entry.portName));
                    if (port.has_value()) {
                        exported.push_back(port.value());
                    }
                }
            }
            auto disconnectUnlessExported = [&exported](gr::DynamicPort& port) {
                if (std::ranges::find(exported, std::addressof(port)) == exported.end()) {
                    std::ignore = port.disconnect();
                }
            };
            auto disconnectAll = [&disconnectUnlessExported](auto& ports) {
                for (auto& port : ports) {
                    if (auto* p = std::get_if<gr::DynamicPort>(&port)) {
                        disconnectUnlessExported(*p);
                    } else {
                        for (gr::DynamicPort& collectionPort : std::get<BlockModel::NamedPortCollection>(port).ports) {
                            disconnectUnlessExported(collectionPort);
                        }
                    }
                }
            };

            disconnectAll(block->dynamicInputPorts());
            disconnectAll(block->dynamicOutputPorts());
        }

        for (auto& edge : _edges) {
            edge._state = Edge::EdgeState::WaitingToBeConnected;
        }
    }

    bool reconnectAllEdges() {
        disconnectAllEdges();
        return connectPendingEdges();
    }

    bool connectPendingEdges() {
        bool allConnected = true;
        for (auto& edge : _edges) {
            if (edge.state() == Edge::EdgeState::WaitingToBeConnected) {
                applyEdgeConnection(edge);
                const bool wasConnected = edge.state() == Edge::EdgeState::Connected;
                if (!wasConnected) {
                    std::print("Edge could not be connected {}\n", edge);
                }
                allConnected = allConnected && wasConnected;
            }
        }

        for (auto& block : _blocks) {
            sizeUnconnectedOptionalOutputs(*block);
        }
        return allConnected;
    }

    // an unconnected optional synchronous output is still written by processBulk, whose
    // item sizing may include it, yet only connected ports are resized to their edge
    // size: left at the default capacity, a span request beyond that capacity returns an
    // empty span in a release build with nothing signaled, silently throttling the block
    // to zero — so it is sized with the block's largest connected synchronous stream output.
    // With no such output connected, the block's input alone sets its chunk, and the port
    // holds that chunk
    static void sizeUnconnectedOptionalOutputs(BlockModel& block) {
        auto forEachOutputPort = [&block](auto&& fn) {
            for (auto& portOrCollection : block.dynamicOutputPorts()) {
                if (auto* port = std::get_if<gr::DynamicPort>(&portOrCollection)) {
                    fn(*port);
                } else {
                    for (auto& collectionPort : std::get<BlockModel::NamedPortCollection>(portOrCollection).ports) {
                        fn(collectionPort);
                    }
                }
            }
        };
        std::size_t maxConnectedSize = 0UZ;
        forEachOutputPort([&maxConnectedSize](gr::DynamicPort& port) {
            if (port.isConnected() && port.isSynchronous() && port::decodePortType(port.portMaskInfo()) == PortType::STREAM) {
                maxConnectedSize = std::max(maxConnectedSize, port.bufferSize());
            }
        });
        const std::size_t targetSize = maxConnectedSize > 0UZ ? maxConnectedSize : largestOutputChunk(block);
        forEachOutputPort([targetSize](gr::DynamicPort& port) {
            if (!port.isConnected() && port.isSynchronous() && port.isOptional() && port.bufferSize() < targetSize) {
                std::ignore = port.resizeBuffer(targetSize);
            }
        });
    }

private:
    // the most output samples one work() call of a block can ask for when no output limits it: the largest buffer of a
    // connected synchronous input, scaled by output_chunk_size / input_chunk_size, or one output_chunk_size, whichever is
    // larger
    [[nodiscard]] static std::size_t largestOutputChunk(BlockModel& block) {
        const gr::Ratio   ratio        = block.resamplingRatio();
        const std::size_t inputChunk   = static_cast<std::size_t>(std::max(ratio.numerator, std::int32_t{1}));
        const std::size_t outputChunk  = static_cast<std::size_t>(std::max(ratio.denominator, std::int32_t{1}));
        std::size_t       largestInput = 0UZ;
        for (auto& portOrCollection : block.dynamicInputPorts()) {
            auto consider = [&largestInput](gr::DynamicPort& port) {
                if (port.isConnected() && port.isSynchronous()) {
                    largestInput = std::max(largestInput, port.bufferSize());
                }
            };
            if (auto* port = std::get_if<gr::DynamicPort>(&portOrCollection)) {
                consider(*port);
            } else {
                std::ranges::for_each(std::get<BlockModel::NamedPortCollection>(portOrCollection).ports, consider);
            }
        }
        const std::size_t inputChunks = (largestInput + inputChunk - 1UZ) / inputChunk;
        return std::max(inputChunks * outputChunk, outputChunk);
    }

    // an input reads only the ring it was connected to last: a second edge into it leaves the first one listed with no
    // reader. An edge into an input that this graph exports is refused
    [[nodiscard]] std::expected<void, Error> checkInputFree(const Edge& newEdge, PortType type, std::source_location location = std::source_location::current()) const {
        const auto taken = std::ranges::find_if(_edges, [&newEdge, type](const Edge& edge) { return edge.hasSameInput(newEdge, type); });
        if (taken != _edges.end()) {
            return std::unexpected(Error(std::format("edge {} is refused: edge {} ends at the same input", newEdge, *taken), location));
        }
        if (const std::shared_ptr<BlockModel> block = newEdge.destinationBlock(); block != nullptr) {
            const DynamicPort* input      = block->dynamicInputPort(newEdge.destinationPortDefinition()).value_or(nullptr);
            const auto         isExported = [&](const ExportedPort& exported) { return exported.direction == PortDirection::INPUT && exported.blockName == block->uniqueName() && block->dynamicInputPort(exported.portName).value_or(nullptr) == input; };
            if (input != nullptr && std::ranges::any_of(_exportedPorts, isExported)) {
                return std::unexpected(Error(std::format("edge {} is refused: the graph exports that input, and its source is in the parent graph", newEdge), location));
            }
        }
        return {};
    }

    // removes and returns the listed edges into the new edge's stream input, whose connection the new edge has replaced
    [[nodiscard]] std::vector<Edge> removeEdgesDisplacedBy(const Edge& newEdge) {
        std::vector<Edge> displaced;
        std::erase_if(_edges, [&newEdge, &displaced](const Edge& edge) {
            if (!edge.hasSameInput(newEdge, PortType::STREAM)) {
                return false;
            }
            displaced.push_back(edge);
            return true;
        });
        return displaced;
    }

public:
    // the unique name of each block added without init(), here and in each subgraph; a start refuses such a block,
    // whose settings hold no link to its graph
    [[nodiscard]] std::vector<std::string> blocksAddedWithoutInit() const;
};

static_assert(BlockLike<Graph>);

/*******************************************************************************************************/
/**************************** Graph helper functions ***************************************************/
/*******************************************************************************************************/

namespace graph {
namespace detail {
template<block::Category traverseCategory, typename Fn>
void traverseSubgraphs(GraphLike auto const& root, Fn&& visitGraph) {
    using enum block::Category;

    auto recurse = [&visitGraph](const GraphLike auto& graph, auto& self) -> void {
        visitGraph(graph);

        for (const auto& block : graph.blocks()) {
            const auto cat = block->blockCategory();
            if constexpr (traverseCategory == All) {
                if (cat == TransparentBlockGroup || cat == ScheduledBlockGroup) { // block is a sub-graph
                    self(*block, self);
                }
            } else if (cat == traverseCategory) {
                self(*block, self);
            }
        }
    };
    recurse(root, recurse);
}

} // namespace detail

template<block::Category traverseCategory, typename Fn>
void forEachBlock(GraphLike auto const& root, Fn&& function, block::Category filter = block::Category::All) {
    using enum block::Category;

    detail::traverseSubgraphs<traverseCategory>(root, [&function, filter](const GraphLike auto& graph) {
        for (auto& block : graph.blocks()) {
            const block::Category cat = block->blockCategory();
            if (filter == All || cat == filter) {
                function(block);
            }
        }
    });
}

template<block::Category traverseCategory>
[[nodiscard]] std::size_t countBlocks(GraphLike auto const& root, block::Category filter = block::Category::All) {
    std::size_t n = 0;
    forEachBlock<traverseCategory>(root, [&n](auto const&) { n++; }, filter);
    return n;
}

template<block::Category traverseCategory, typename Fn>
void forEachEdge(GraphLike auto const& root, Fn&& function, Edge::EdgeState filter) {
    using enum Edge::EdgeState;

    detail::traverseSubgraphs<traverseCategory>(root, [&function, filter](const GraphLike auto& graph) {
        for (auto& edge : graph.edges()) {
            if (filter == Unknown || edge._state == filter) {
                function(edge);
            }
        }
    });
}

template<block::Category traverseCategory>
[[nodiscard]] std::size_t countEdges(GraphLike auto const& root, Edge::EdgeState filter = Edge::EdgeState::Unknown) {
    std::size_t n = 0;
    forEachEdge<traverseCategory>(root, [&n](auto const&) { n++; }, filter);
    return n;
}

// lists the blocks of root and of every traverseCategory group inside it, with each edge whose two blocks are both
// listed. A group of another category, such as a sub-scheduler, is one listed block, and the edges of its own graph
// stay out.
template<gr::block::Category traverseCategory = gr::block::Category::TransparentBlockGroup>
gr::Graph flatten(GraphLike auto const& root, std::source_location location = std::source_location::current()) {
    using enum block::Category;

    gr::Graph flattenedGraph;
    gr::graph::forEachBlock<traverseCategory>(root, [&flattenedGraph](const std::shared_ptr<BlockModel>& block) { flattenedGraph.addBlock(block, false); });
    std::unordered_set<const BlockModel*> listed;
    for (const auto& block : flattenedGraph.blocks()) {
        listed.insert(block.get());
    }
    auto addListedEdge = [&flattenedGraph, &listed, &location](const Edge& edge) {
        if (listed.contains(edge.sourceBlock().get()) && listed.contains(edge.destinationBlock().get())) {
            std::ignore = flattenedGraph.addEdge(edge, location);
        }
    };
    std::ranges::for_each(root.edges(), addListedEdge); // add edges from root graph

    // add edges related to blocks in flattened Graph
    gr::graph::forEachBlock<traverseCategory>(root, [&addListedEdge](const std::shared_ptr<BlockModel>& block) { std::ranges::for_each(block->edges(), addListedEdge); });

    return flattenedGraph;
}

// keyed on the resolved port, because one port named by index and by name is two PortDefinitions
using AdjacencyList = std::unordered_map<std::shared_ptr<gr::BlockModel>, //
    std::unordered_map<const gr::DynamicPort*, std::vector<const gr::Edge*>>>;

AdjacencyList computeAdjacencyList(const GraphLike auto& root) {
    AdjacencyList result;
    for (const gr::Edge& edge : root.edges()) {
        std::vector<const gr::Edge*>& srcMapPort = result[edge.sourceBlock()][edge.sourceBlock()->dynamicOutputPort(edge.sourcePortDefinition()).value_or(nullptr)];
        srcMapPort.push_back(std::addressof(edge));
    }
    return result;
}

std::vector<gr::Graph> weaklyConnectedComponents(const GraphLike auto& graph) {
    const auto        blocksSpan = graph.blocks();
    const std::size_t N          = blocksSpan.size();

    std::unordered_map<const gr::BlockModel*, std::size_t> indexOf;
    indexOf.reserve(N);
    for (std::size_t i = 0; i < N; ++i) {
        indexOf.emplace(blocksSpan[i].get(), i);
    }

    std::vector<std::vector<std::size_t>> adjacencyList(N);
    adjacencyList.reserve(N);
    for (const gr::Edge& e : graph.edges()) {
        const auto* sb  = e.sourceBlock().get();
        const auto* db  = e.destinationBlock().get();
        auto        sit = indexOf.find(sb);
        auto        dit = indexOf.find(db);
        if (sit != indexOf.end() && dit != indexOf.end()) {
            const auto s = sit->second;
            const auto d = dit->second;
            adjacencyList[s].push_back(d);
            adjacencyList[d].push_back(s);
        }
    }

    // BFS component labelling and collecting node lists
    std::vector<int>                      compId(N, -1);
    std::vector<std::vector<std::size_t>> comps;
    comps.reserve(N);

    for (std::size_t s = 0; s < N; ++s) {
        if (compId[s] != -1) {
            continue;
        }

        std::vector<std::size_t> comp;
        comp.reserve(8);
        std::deque<std::size_t> q;
        q.push_back(s);
        compId[s] = static_cast<int>(comps.size());

        while (!q.empty()) {
            const auto v = q.front();
            q.pop_front();
            comp.push_back(v);

            for (auto u : adjacencyList[v]) {
                if (compId[u] == -1) {
                    compId[u] = compId[v];
                    q.push_back(u);
                }
            }
        }
        comps.push_back(std::move(comp));
    }

    // sort components according to size (i.e. number of blocks)
    std::vector<std::size_t> order(comps.size());
    std::iota(order.begin(), order.end(), 0UZ);
    std::ranges::sort(order, [&](std::size_t a, std::size_t b) { return comps[a].size() > comps[b].size(); });

    std::vector<std::size_t> compRank(comps.size());
    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        compRank[order[rank]] = rank;
    }

    std::vector<gr::Graph> result(order.size());
    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        const auto cid = order[rank];
        auto&      g   = result[rank];
        g.clear();
        for (auto idx : comps[cid]) {
            g.addBlock(blocksSpan[idx], /*initBlock=*/false);
        }
    }

    // add only edges that are exclusively in the same component
    for (const gr::Edge& e : graph.edges()) {
        const auto itS = indexOf.find(e.sourceBlock().get());
        const auto itD = indexOf.find(e.destinationBlock().get());
        if (itS == indexOf.end() || itD == indexOf.end()) {
            continue;
        }

        const auto cidS = compId[itS->second];
        const auto cidD = compId[itD->second];
        if (cidS >= 0 && cidS == cidD) {
            const auto rank = compRank[static_cast<std::size_t>(cidS)];
            std::ignore     = result[rank].addEdge(e); // shallow edge copy: same blocks/ports
        }
    }

    return result;
}

inline std::span<const gr::Edge* const> outgoingEdges(const AdjacencyList& adj, const std::shared_ptr<gr::BlockModel>& block, const gr::PortDefinition& port) {
    if (auto it = adj.find(block); it != adj.end()) {
        if (auto pit = it->second.find(block->dynamicOutputPort(port).value_or(nullptr)); pit != it->second.end()) {
            return std::span(pit->second);
        }
    }
    return {};
}

inline std::vector<std::shared_ptr<BlockModel>> findSourceBlocks(const AdjacencyList& adj) {
    std::vector<std::shared_ptr<BlockModel>> sources;
    std::set<std::shared_ptr<BlockModel>>    destinations;

    for (const auto& [src, ports] : adj) {
        sources.push_back(src);
        for (const auto& [_, edges] : ports) {
            for (const auto* edge : edges) {
                destinations.insert(edge->destinationBlock());
            }
        }
    }

    sources.erase(std::remove_if(sources.begin(), sources.end(), [&](const auto& b) { return destinations.contains(b); }), sources.end());
    std::sort(sources.begin(), sources.end(), [](const auto& a, const auto& b) { return a->name() < b->name(); });
    return sources;
}

struct FeedbackLoop {
    std::vector<Edge> edges;
};

std::vector<FeedbackLoop> detectFeedbackLoops(const GraphLike auto& graph) {
    enum class VisitState { Unvisited, Gray, Black };

    std::unordered_map<std::shared_ptr<BlockModel>, VisitState> visited;
    std::vector<FeedbackLoop>                                   loops;
    std::vector<std::shared_ptr<BlockModel>>                    path;
    std::vector<Edge>                                           pathEdges;

    const AdjacencyList adjList = computeAdjacencyList(graph);

    forEachBlock<block::Category::All>(graph, [&visited](const auto& block) { visited[block] = VisitState::Unvisited; });

    auto dfs = [&](this auto&& self, auto& current) -> void {
        visited[current] = VisitState::Gray;
        path.push_back(current);

        if (auto it = adjList.find(current); it != adjList.end()) {
            for (const auto& [_, edges] : it->second) {
                for (const Edge* edge : edges) {
                    auto next = edge->destinationBlock();
                    pathEdges.push_back(*edge);

                    if (visited[next] == VisitState::Gray) { // back-edge found - extract cycle
                        auto cycleStart = std::ranges::find(path, next);
                        if (cycleStart != path.end()) {
                            FeedbackLoop loop;
                            auto         startIdx = std::distance(path.begin(), cycleStart);

                            // copy cycle edges in order
                            std::ranges::copy(pathEdges | std::views::drop(startIdx), std::back_inserter(loop.edges));
                            loops.push_back(std::move(loop));
                        }
                    } else if (visited[next] == VisitState::Unvisited) {
                        self(next);
                    }

                    pathEdges.pop_back();
                }
            }
        }

        path.pop_back();
        visited[current] = VisitState::Black;
    };

    forEachBlock<block::Category::All>(graph, [&visited, &dfs](auto& block) {
        if (visited[block] == VisitState::Unvisited) {
            dfs(block);
        }
    });

    return loops;
}

[[nodiscard]] inline std::expected<std::size_t, Error> calculateLoopPrimingSize(const FeedbackLoop& loop, std::source_location location = std::source_location::current()) {
    if (loop.edges.empty()) {
        return 0UZ;
    }

    // step 1: check for feedback loop rate consistency
    std::int32_t cumulativeNumerator{1};
    std::int32_t cumulativeDenominator{1};
    for (const auto& edge : loop.edges) {
        auto ratio = edge.destinationBlock()->resamplingRatio();
        cumulativeNumerator *= ratio.numerator;
        cumulativeDenominator *= ratio.denominator;
    }
    if (cumulativeNumerator != cumulativeDenominator) { // stable feedback, net transformation must be 1:1
        return std::unexpected(Error(std::format("feedback loop has unstable rate transformation: {}:{} (net gain: {:.3f})", cumulativeNumerator, cumulativeDenominator, static_cast<double>(cumulativeDenominator) / cumulativeNumerator), location));
    }

    // step 2: calculate minimum samples needed
    std::size_t samplesNeeded = 1UZ;

    std::size_t edgeIdx = 0UZ;
    for (const auto& edge : loop.edges) {
        auto destBlock   = edge.destinationBlock();
        auto destPortDef = edge.destinationPortDefinition();

        std::size_t destPortIdx;
        if (auto* idx = std::get_if<PortDefinition::IndexBased>(&destPortDef.definition)) {
            destPortIdx = idx->topLevel;
        } else {
            auto& str    = std::get<PortDefinition::StringBased>(destPortDef.definition);
            auto  parsed = gr::detail::parsePort(str.name);
            destPortIdx  = destBlock->dynamicInputPortIndex(std::string(parsed.portName)).value_or(meta::invalid_index);
        }

        // known invariant at this stage: loop is rate-stable
        if (edgeIdx == 0UZ) {
            auto sourceRatio = edge.sourceBlock()->resamplingRatio();
            if (sourceRatio.denominator > 0) {
                std::size_t sourceInputNeeded = (samplesNeeded * static_cast<std::size_t>(sourceRatio.numerator)) / static_cast<std::size_t>(sourceRatio.denominator);
                samplesNeeded                 = std::max(samplesNeeded, sourceInputNeeded);
            }

            if (edge.sourceBlock()->stride() > 0) {
                samplesNeeded = std::max(samplesNeeded, static_cast<std::size_t>(edge.sourceBlock()->stride()));
            }
        }
        edgeIdx++;

        auto destRatio = destBlock->resamplingRatio();
        auto destMinIn = destBlock->minInputRequirements();

        if (destPortIdx < destMinIn.size() && destMinIn[destPortIdx] > 0) {
            samplesNeeded = std::max(samplesNeeded, destMinIn[destPortIdx]);
        }

        if (destRatio.numerator > 0) {
            samplesNeeded = std::max(samplesNeeded, static_cast<std::size_t>(destRatio.numerator));
        }

        if (destBlock->stride() > 0) {
            samplesNeeded = std::max(samplesNeeded, static_cast<std::size_t>(destBlock->stride()));
        }
    }

    return samplesNeeded;
}

[[nodiscard]] inline std::expected<std::size_t, Error> primeLoop(const FeedbackLoop& loop, std::size_t nSamples, std::source_location location = std::source_location::current()) {
    if (loop.edges.empty()) {
        return std::unexpected(Error("empty feedback loop cannot be primed", location));
    }
    // need to inject in the last edge where the feedback loop is closed
    const auto& closingEdge   = loop.edges.back();
    auto        portIdxResult = gr::absolutePortIndex<gr::PortDirection::INPUT>(closingEdge.destinationBlock(), closingEdge.destinationPortDefinition());
    if (!portIdxResult) {
        return std::unexpected(Error(std::format("failed to prime loop: {}", portIdxResult.error().message), location));
    }
    return closingEdge.destinationBlock()->primeInputPort(portIdxResult.value(), nSamples, location);
}

inline void printFeedbackLoop(const FeedbackLoop& loop, std::size_t loopIdx = 0UZ, std::source_location location = std::source_location::current()) {
    std::println("Feedback Loop #{} ({} edges):", loopIdx, loop.edges.size());

    std::size_t edgeIdx = 0UZ;
    for (const auto& edge : loop.edges) {
        const std::string size = edge.state() == Edge::EdgeState::Connected ? std::format("{}", edge.bufferSize()) : "not connected";
        std::println("  [{}] {} -> {} (buffer: {}, weight: {})", edgeIdx++, edge.sourceBlock()->name(), edge.destinationBlock()->name(), size, edge.weight());
    }

    std::println("  Recommended priming: {} samples\n", calculateLoopPrimingSize(loop, location));
}

} // namespace graph
} // namespace gr

template<>
struct std::formatter<gr::graph::AdjacencyList> {
    char formatSpecifier = 's'; // 's' = short name, 'l' = long (unique) name

    constexpr auto parse(std::format_parse_context& ctx) {
        auto it = ctx.begin();
        if (it != ctx.end() && (*it == 's' || *it == 'l')) {
            formatSpecifier = *it++;
        } else if (it != ctx.end() && *it != '}') {
            throw std::format_error("invalid format specifier for AdjacencyList: must be 's' or 'l'");
        }
        return it;
    }

    template<typename FormatContext>
    auto format(const gr::graph::AdjacencyList& adj, FormatContext& ctx) const {
        auto       out     = ctx.out();
        const auto getName = [this](const std::shared_ptr<gr::BlockModel>& block) { return (formatSpecifier == 'l') ? block->uniqueName() : block->name(); };

        for (const auto& [srcBlock, portMap] : adj) {
            for (const auto& [srcPort, edges] : portMap) {
                out = std::format_to(out, "{}:{}\n", getName(srcBlock), srcPort == nullptr ? std::string_view{"<unresolved>"} : std::string_view{srcPort->metaInfo.name});
                for (const gr::Edge* edge : edges) {
                    if (formatSpecifier == 'l') {
                        out = std::format_to(out, "    → {:l}\n", *edge);
                    } else {
                        out = std::format_to(out, "    → {:s}\n", *edge);
                    }
                }
            }
        }
        return out;
    }
};

namespace gr {

inline std::ostream& operator<<(std::ostream& os, const PortType& value) { return os << static_cast<int>(value); }

inline std::ostream& operator<<(std::ostream& os, const PortDirection& value) { return os << static_cast<int>(value); }

template<PortDomainLike T>
inline std::ostream& operator<<(std::ostream& os, const T& value) {
    return os << value.Name;
}
} // namespace gr

#endif // GNURADIO_GRAPH_HPP
