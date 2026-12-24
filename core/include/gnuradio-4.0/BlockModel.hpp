#ifndef GNURADIO_BLOCK_MODEL_HPP
#define GNURADIO_BLOCK_MODEL_HPP

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/ComputeDomain.hpp>
#include <gnuradio-4.0/LifeCycle.hpp>
#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/Settings.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include <charconv>
#include <chrono>
#include <concepts>
#include <memory_resource>
#include <mutex>

namespace gr {
class BlockModel;
struct Graph;

struct PortDefinition {
    struct IndexBased {
        std::size_t topLevel;
        std::size_t subIndex;

        bool operator==(const IndexBased& other) const { return (topLevel == other.topLevel) && (subIndex == other.subIndex); }
    };

    struct StringBased {
        std::string name;

        bool operator==(const StringBased& other) const { return (name == other.name); }
    };

    std::variant<IndexBased, StringBased> definition;

    constexpr PortDefinition(std::size_t _topLevel, std::size_t _subIndex = meta::invalid_index) : definition(IndexBased{_topLevel, _subIndex}) {}

    constexpr PortDefinition(std::string name) : definition(StringBased(std::move(name))) {}

    template<std::convertible_to<std::string_view> StringLike>
    constexpr PortDefinition(const StringLike& name) : definition(StringBased(std::string(name))) {}

    bool operator==(const PortDefinition& other) const { return (definition == other.definition); }
};
} // namespace gr

namespace std { // needs to be defined in std namespace to be used e.g. in std::unordered_map
template<>
struct hash<gr::PortDefinition> {
    std::size_t operator()(const gr::PortDefinition& p) const noexcept {
        if (auto* idx = std::get_if<gr::PortDefinition::IndexBased>(&p.definition)) {
            std::size_t h1 = std::hash<std::size_t>{}(idx->topLevel);
            std::size_t h2 = std::hash<std::size_t>{}(idx->subIndex);
            return h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2)); // hash_combine
        } else {
            return std::hash<std::string>{}(std::get<gr::PortDefinition::StringBased>(p.definition).name);
        }
    }
};
} // namespace std

namespace gr {

struct EdgeParameters {
    std::size_t                minBufferSize = undefined_size; // in samples; undefined_size: 65536, or 64 items of a type that is no sample
    std::int32_t               weight        = 0;
    std::string                name          = "unnamed edge";
    std::pmr::memory_resource* dataResource  = nullptr; // nullptr: the buffer's default, double-mapped where the platform and the sample type allow it; a MirroredMemoryResource gives a trivially copyable sample type a ring with no copy at its end
    std::pmr::memory_resource* tagResource   = nullptr; // nullptr: the heap; a double-mapped ring needs a trivially copyable type, and Tag is not

    ComputeDomain domain = ComputeDomain::host(); // resolution: explicit domain > block compute_domain > host; resolved in applyEdgeConnection()
};

struct Edge {
    enum class EdgeState { WaitingToBeConnected, Connected, Overridden, ErrorConnecting, PortNotFound, IncompatiblePorts, Unknown };

    // Member variables that are controlled by the graph and scheduler
    std::shared_ptr<BlockModel> _sourceBlock;
    std::shared_ptr<BlockModel> _destinationBlock;
    PortDefinition              _sourcePortDefinition;
    PortDefinition              _destinationPortDefinition;
    EdgeState                   _state            = EdgeState::WaitingToBeConnected;
    std::size_t                 _actualBufferSize = -1UZ;
    PortType                    _edgeType         = PortType::ANY;

    // User-controlled member variables
    std::size_t                _minBufferSize;
    std::int32_t               _weight       = 0;
    std::string                _name         = "unnamed edge"; // custom edge name
    std::pmr::memory_resource* _dataResource = nullptr;        // nullptr until named by the caller or a domain resolution
    std::pmr::memory_resource* _tagResource  = nullptr;
    ComputeDomain              _domain       = ComputeDomain::host();
    std::string                _domainStr; // owns the string that _domain.backend may point into

    std::shared_ptr<property_map> _uiConstraints{std::make_shared<property_map>()}; // used to store UI and other non-dsp related meta-information

    Edge() = delete;

    Edge(const Edge& other) : _sourceBlock(other._sourceBlock), _destinationBlock(other._destinationBlock), _sourcePortDefinition(other._sourcePortDefinition), _destinationPortDefinition(other._destinationPortDefinition), _state(other._state), _actualBufferSize(other._actualBufferSize), _edgeType(other._edgeType), _minBufferSize(other._minBufferSize), _weight(other._weight), _name(other._name), _dataResource(other._dataResource), _tagResource(other._tagResource), _domain(other._domain), _domainStr(other._domainStr), _uiConstraints(other._uiConstraints) {
        if (!_domainStr.empty()) {
            _domain = ComputeDomain::parse(_domainStr); // re-parse so string_views point into our _domainStr
        }
    }
    Edge& operator=(const Edge& other) {
        if (this != &other) {
            Edge tmp(other);
            *this = std::move(tmp);
        }
        return *this;
    }
    Edge(Edge&&) noexcept            = default;
    Edge& operator=(Edge&&) noexcept = default;
    ~Edge()                          = default;

    explicit Edge(std::shared_ptr<BlockModel> sourceBlock, PortDefinition sourcePortDefinition,               //
        std::shared_ptr<BlockModel> destinationBlock, PortDefinition destinationPortDefinition,               //
        std::size_t minBufferSize, std::int32_t weight, std::string name) noexcept                            //
        : _sourceBlock(sourceBlock), _destinationBlock(destinationBlock),                                     //
          _sourcePortDefinition(sourcePortDefinition), _destinationPortDefinition(destinationPortDefinition), //
          _minBufferSize(minBufferSize), _weight(weight), _name(std::move(name)) {}

    explicit Edge(std::shared_ptr<BlockModel> sourceBlock, PortDefinition sourcePortDefinition,               //
        std::shared_ptr<BlockModel> destinationBlock, PortDefinition destinationPortDefinition,               //
        EdgeParameters parameters) noexcept                                                                   //
        : _sourceBlock(sourceBlock), _destinationBlock(destinationBlock),                                     //
          _sourcePortDefinition(sourcePortDefinition), _destinationPortDefinition(destinationPortDefinition), //
          _minBufferSize(parameters.minBufferSize), _weight(parameters.weight), _name(std::move(parameters.name)), _dataResource(parameters.dataResource), _tagResource(parameters.tagResource), _domain(parameters.domain) {}

    [[nodiscard]] constexpr const std::shared_ptr<BlockModel>& sourceBlock() const noexcept { return _sourceBlock; }
    [[nodiscard]] constexpr const std::shared_ptr<BlockModel>& destinationBlock() const noexcept { return _destinationBlock; }
    [[nodiscard]] PortDefinition                               sourcePortDefinition() const noexcept { return _sourcePortDefinition; }
    [[nodiscard]] PortDefinition                               destinationPortDefinition() const noexcept { return _destinationPortDefinition; }
    [[nodiscard]] constexpr EdgeState                          state() const noexcept { return _state; }

    // the size in samples that the caller asked for, or undefined_size when it named none
    [[nodiscard]] constexpr std::size_t      minBufferSize() const noexcept { return _minBufferSize; }
    [[nodiscard]] constexpr std::int32_t     weight() const noexcept { return _weight; }
    [[nodiscard]] constexpr std::string_view name() const noexcept { return _name; }

    constexpr void setMinBufferSize(std::size_t minBufferSize) { _minBufferSize = minBufferSize; }
    constexpr void setWeight(std::int32_t weight) { _weight = weight; }
    constexpr void setName(std::string name) { _name = std::move(name); }

    constexpr std::size_t             bufferSize() const { return _actualBufferSize; }
    [[nodiscard]] std::size_t         nReaders() const;
    [[nodiscard]] std::size_t         nWriters() const;
    constexpr PortType                edgeType() const { return _edgeType; }
    [[nodiscard]] property_map&       uiConstraints() noexcept { return *_uiConstraints; }
    [[nodiscard]] const property_map& uiConstraints() const { return *_uiConstraints; }

    [[nodiscard]] bool hasSameSourcePort(const Edge& other) const;
    [[nodiscard]] bool hasSameInput(const Edge& other, PortType type) const;
    [[nodiscard]] bool hasSameStreamInput(const Edge& other) const { return hasSameInput(other, PortType::STREAM); }

    bool operator==(const Edge& other) const noexcept {
        return sourceBlock() == other.sourceBlock()                                                       //
               && destinationBlock() == other.destinationBlock()                                          //
               && sourcePortDefinition().definition == other.sourcePortDefinition().definition            //
               && destinationPortDefinition().definition == other.destinationPortDefinition().definition; //
    }
};
static_assert(std::is_copy_constructible_v<Edge>);
static_assert(std::is_move_constructible_v<Edge>);
} // namespace gr

namespace std {
template<>
struct hash<gr::Edge> {
#if SIZE_MAX > 0xFFFFFFFF
    static constexpr std::size_t kPhi = 0x9e3779b97f4a7c15ULL;
#else
    static constexpr std::size_t kPhi = 0x9e3779b9UL;
#endif

    static void combine(std::size_t& seed, std::size_t v) noexcept { seed ^= v + kPhi + (seed << 6) + (seed >> 2); }

    static constexpr std::size_t forbid_zero_max(std::size_t x) noexcept {
        if (x == 0) {
            return kPhi;
        }
        if (x == std::numeric_limits<std::size_t>::max()) {
            return std::numeric_limits<std::size_t>::max() - kPhi;
        }
        return x;
    }

    std::size_t operator()(const gr::Edge& e) const noexcept {
        std::size_t seed = 0;
        combine(seed, std::hash<std::shared_ptr<gr::BlockModel>>{}(e.sourceBlock()));
        combine(seed, std::hash<gr::PortDefinition>{}(e.sourcePortDefinition()));
        combine(seed, std::hash<std::shared_ptr<gr::BlockModel>>{}(e.destinationBlock()));
        combine(seed, std::hash<gr::PortDefinition>{}(e.destinationPortDefinition()));
        combine(seed, kPhi); // one more stir
        return forbid_zero_max(seed);
    }
};
} // namespace std

namespace gr {

namespace settings::detail {
struct ModelAccess;
}

class BlockModel {
public:
    struct NamedPortCollection {
        std::string_view             name;
        std::vector<gr::DynamicPort> ports;

        [[nodiscard]] std::expected<void, Error> disconnect() {
            for (auto& port : ports) {
                auto result = port.disconnect();
                if (!result) {
                    return result;
                }
            }
            return {};
        }
    };

    using DynamicPortOrCollection = std::variant<gr::DynamicPort, NamedPortCollection>;
    using DynamicPorts            = std::vector<DynamicPortOrCollection>;

protected:
    struct DynamicPortsLoader {
        using LoaderFn = void (*)(BlockModel*);

        LoaderFn    fn       = nullptr;
        BlockModel* instance = nullptr;

        void operator()() const {
            if (instance) {
                fn(instance);
            }
        }
    };

    mutable std::once_flag _dynamicPortsInitFlag;
    DynamicPortsLoader     _dynamicPortsLoader;
    DynamicPorts           _dynamicInputPorts;
    DynamicPorts           _dynamicOutputPorts;
    std::string            _typeName;

    BlockModel() = default;

    explicit BlockModel(std::string typeName) noexcept : _typeName(std::move(typeName)) {}

    [[nodiscard]] std::expected<gr::DynamicPort*, Error> dynamicPortFromName(DynamicPorts& what, std::string_view name, std::source_location location = std::source_location::current()) {
        initDynamicPorts();

        if (auto separatorIt = std::ranges::find(name, '#'); separatorIt == name.end()) {
            auto it = std::ranges::find_if(what, [name](const DynamicPortOrCollection& portOrCollection) {
                const auto* port = std::get_if<gr::DynamicPort>(&portOrCollection);
                return port && port->metaInfo.name == name;
            });

            if (it == what.end()) {
                return std::unexpected(Error(std::format("dynamicPortFromName([{}]) - Port {} not found in {}", what.size(), name, uniqueName()), location));
            }

            return &std::get<gr::DynamicPort>(*it);
        } else {
            const std::string_view base(name.begin(), separatorIt);
            const std::string_view indexString(separatorIt + 1, name.end());
            std::size_t            index = -1UZ;
            auto [_, ec]                 = std::from_chars(indexString.data(), indexString.data() + indexString.size(), index);
            if (ec != std::errc()) {
                return std::unexpected(Error(std::format("dynamicPortFromName([{}]) - Invalid index {} specified, needs to be an integer", what.size(), indexString), location));
            }

            auto collectionIt = std::ranges::find_if(what, [&base](const DynamicPortOrCollection& portOrCollection) {
                const auto* collection = std::get_if<NamedPortCollection>(&portOrCollection);
                return collection && collection->name == base;
            });

            if (collectionIt == what.cend()) {
                return std::unexpected(Error(std::format("dynamicPortFromName([{}]) - Invalid name specified name={}, base={}", what.size(), name, base), location));
            }

            auto& collection = std::get<NamedPortCollection>(*collectionIt);

            if (index >= collection.ports.size()) {
                return std::unexpected(Error(std::format("dynamicPortFromName([{}]) - Invalid index {} specified, out of range. Number of ports is {}", what.size(), index, collection.ports.size()), location));
            }

            return &collection.ports[index];
        }
    }

    template<PortDirection direction, typename PortsVec>
    std::expected<DynamicPort*, Error> dynamicPortByIndexImpl(PortsVec& portsVec, std::size_t topIndex, std::size_t subIndex, std::source_location loc) {
        using namespace std::string_view_literals;
        constexpr std::string_view which = (direction == PortDirection::INPUT ? "Input"sv : "Output"sv);
        initDynamicPorts();

        if (topIndex >= portsVec.size()) {
            return std::unexpected(Error(std::format("dynamic{}Port(index: {}, subIndex: {}) - specified topIndex {} is out of range [0, {}]", which, topIndex, subIndex, topIndex, portsVec.size()), loc));
        }
        auto& entry = portsVec.at(topIndex);

        if (auto* collection = std::get_if<NamedPortCollection>(&entry)) {
            if (subIndex == meta::invalid_index) {
                return std::unexpected(Error(std::format("invalid_argument: dynamic{}Port(index: {}, subIndex: {}) - Need to specify the index in the port collection for {} in {}", which, topIndex, subIndex, collection->name, uniqueName()), loc));
            }
            if (subIndex >= collection->ports.size()) {
                return std::unexpected(Error(std::format("out_of_range: dynamic{}Port(index: {}, subIndex: {}) - sub-index out of range for {} (size={})", which, topIndex, subIndex, collection->name, collection->ports.size()), loc));
            }
            return &collection->ports[subIndex];
        }

        auto* single = std::get_if<gr::DynamicPort>(&entry);
        if (!single) {
            return std::unexpected(Error("variant construction failed", loc));
        }

        if (subIndex != meta::invalid_index) {
            return std::unexpected(Error(std::format("invalid_argument: dynamic{}Port(index: {}, subIndex: {}) - specified sub-index for a normal port {}", which, topIndex, subIndex, single->metaInfo.name), loc));
        }
        return single;
    }

public:
    BlockModel(const BlockModel&)             = delete;
    BlockModel& operator=(const BlockModel&)  = delete;
    BlockModel(BlockModel&& other)            = delete;
    BlockModel& operator=(BlockModel&& other) = delete;

    void initDynamicPorts() const { std::call_once(_dynamicPortsInitFlag, _dynamicPortsLoader); }

    MsgPortInBuiltin*  msgIn;
    MsgPortOutBuiltin* msgOut;

    static std::string portName(const DynamicPortOrCollection& portOrCollection) {
        if (auto* port = std::get_if<gr::DynamicPort>(&portOrCollection)) {
            return std::string(port->metaInfo.name);
        } else {
            return std::string(std::get<NamedPortCollection>(portOrCollection).name);
        }
    }

    [[nodiscard]] virtual std::span<std::shared_ptr<BlockModel>>       blocks() noexcept       = 0;
    [[nodiscard]] virtual std::span<const std::shared_ptr<BlockModel>> blocks() const noexcept = 0;
    [[nodiscard]] virtual std::span<Edge>                              edges() noexcept        = 0;
    [[nodiscard]] virtual std::span<const Edge>                        edges() const noexcept  = 0;

    DynamicPorts& dynamicInputPorts() {
        initDynamicPorts();
        return _dynamicInputPorts;
    }
    DynamicPorts& dynamicOutputPorts() {
        initDynamicPorts();
        return _dynamicOutputPorts;
    }

    [[nodiscard]] std::expected<gr::DynamicPort*, Error> dynamicInputPort(std::size_t index, std::size_t subIndex = meta::invalid_index, std::source_location loc = std::source_location::current()) { return dynamicPortByIndexImpl<PortDirection::INPUT>(_dynamicInputPorts, index, subIndex, std::move(loc)); }
    [[nodiscard]] std::expected<gr::DynamicPort*, Error> dynamicOutputPort(std::size_t index, std::size_t subIndex = meta::invalid_index, std::source_location loc = std::source_location::current()) { return dynamicPortByIndexImpl<PortDirection::OUTPUT>(_dynamicOutputPorts, index, subIndex, std::move(loc)); }

    [[nodiscard]] std::expected<gr::DynamicPort*, Error> dynamicInputPort(PortDefinition definition, std::source_location location = std::source_location::current()) {
        if (auto* idx = std::get_if<PortDefinition::IndexBased>(&definition.definition)) {
            return dynamicInputPort(idx->topLevel, idx->subIndex, location);
        } else {
            auto& str = std::get<PortDefinition::StringBased>(definition.definition);
            return dynamicPortFromName(_dynamicInputPorts, std::string_view(str.name), location);
        }
    }

    [[nodiscard]] std::expected<gr::DynamicPort*, Error> dynamicOutputPort(PortDefinition definition, std::source_location location = std::source_location::current()) {
        if (auto* idx = std::get_if<PortDefinition::IndexBased>(&definition.definition)) {
            return dynamicOutputPort(idx->topLevel, idx->subIndex, location);
        } else {
            auto& str = std::get<PortDefinition::StringBased>(definition.definition);
            return dynamicPortFromName(_dynamicOutputPorts, std::string_view(str.name), location);
        }
    }

    [[nodiscard]] std::size_t dynamicInputPortsSize(std::size_t parentIndex = meta::invalid_index) const {
        initDynamicPorts();
        if (parentIndex == meta::invalid_index) {
            return _dynamicInputPorts.size();
        } else {
            if (auto* portCollection = std::get_if<NamedPortCollection>(&_dynamicInputPorts.at(parentIndex))) {
                return portCollection->ports.size();
            } else {
                return meta::invalid_index;
            }
        }
    }

    [[nodiscard]] std::size_t dynamicOutputPortsSize(std::size_t parentIndex = meta::invalid_index) const {
        initDynamicPorts();
        if (parentIndex == meta::invalid_index) {
            return _dynamicOutputPorts.size();
        } else {
            if (auto* portCollection = std::get_if<NamedPortCollection>(&_dynamicOutputPorts.at(parentIndex))) {
                return portCollection->ports.size();
            } else {
                return meta::invalid_index;
            }
        }
    }

    std::expected<std::size_t, Error> dynamicInputPortIndex(const std::string& name, std::source_location location = std::source_location::current()) const {
        initDynamicPorts();
        for (std::size_t i = 0UZ; i < _dynamicInputPorts.size(); ++i) {
            if (auto* portCollection = std::get_if<NamedPortCollection>(&_dynamicInputPorts.at(i))) {
                if (portCollection->name == name) {
                    return i;
                }
            } else if (auto* port = std::get_if<gr::DynamicPort>(&_dynamicInputPorts.at(i))) {
                if (port->metaInfo.name == name) {
                    return i;
                }
            }
        }

        return std::unexpected(Error(std::format("Port {} does not exist", name), location));
    }

    std::expected<std::size_t, Error> dynamicOutputPortIndex(const std::string& name, std::source_location location = std::source_location::current()) const {
        initDynamicPorts();
        for (std::size_t i = 0UZ; i < _dynamicOutputPorts.size(); ++i) {
            if (auto* portCollection = std::get_if<NamedPortCollection>(&_dynamicOutputPorts.at(i))) {
                if (portCollection->name == name) {
                    return i;
                }
            } else if (auto* port = std::get_if<gr::DynamicPort>(&_dynamicOutputPorts.at(i))) {
                if (port->metaInfo.name == name) {
                    return i;
                }
            }
        }

        return std::unexpected(Error(std::format("Port {} does not exist", name), location));
    }

    virtual ~BlockModel() = default;

    /**
     * @brief to be called by scheduler->graph to initialise block
     */
    virtual void init(std::shared_ptr<gr::Sequence> progress, std::string_view ioThreadPool) = 0;

    /**
     * @brief returns scheduling hint that invoking the work(...) function may block on IO or system-calls
     */
    [[nodiscard]] virtual constexpr bool isBlocking() const noexcept = 0;

    /**
     * @brief change Block state (N.B. IDLE, INITIALISED, RUNNING, REQUESTED_STOP, REQUESTED_PAUSE, STOPPED, PAUSED, ERROR)
     * See enum description for details.
     */
    [[nodiscard]] virtual std::expected<void, Error> changeStateTo(lifecycle::State newState) noexcept = 0;

    /**
     * @brief Block state (N.B. IDLE, INITIALISED, RUNNING, REQUESTED_STOP, REQUESTED_PAUSE, STOPPED, PAUSED, ERROR)
     * See enum description for details.
     */
    [[nodiscard]] virtual lifecycle::State state() const noexcept = 0;

    /**
     * @brief user defined name
     */
    [[nodiscard]] virtual std::string_view name() const = 0;

    /**
     * @brief the type of the node as a string, as the derived type named it on construction
     */
    [[nodiscard]] virtual std::string_view typeName() const;
    [[nodiscard]] virtual std::string_view recipeType() const { return {}; } // a recipe composite's recipe, which a saved graph names it by

    /**
     * @brief user-defined name
     * N.B. may not be unique -> ::uniqueName
     */
    virtual std::expected<settings::Values, settings::Rejected> setName(std::string name) noexcept = 0;

    /**
     * @brief used to store static non-graph-processing information like Annotated<> info etc.
     */
    [[nodiscard]] virtual property_map& metaInformation() noexcept = 0;

    [[nodiscard]] virtual const property_map& metaInformation() const = 0;

    /**
     * @brief used to store non-graph-processing information like UI block position etc.
     * N.B. a host writes it with set("ui_constraints", ...), which keeps it in force and saves it
     */
    [[nodiscard]] virtual const property_map& uiConstraints() const = 0;

    /**
     * @brief process-wide unique name
     * N.B. can be used to disambiguate in case user provided the same 'name()' for several blocks.
     */
    [[nodiscard]] virtual std::string_view uniqueName() const = 0;

    // the block's settings calls, with the signatures and results of a typed block's
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> set(const property_map& changes, settings::Timeout timeout = std::nullopt) { return settingsObject().set(changes, timeout); }
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> set(std::string_view key, pmt::Value value, settings::Timeout timeout = std::nullopt) { return settingsObject().set(key, std::move(value), timeout); }
    [[nodiscard]] std::expected<void, settings::Rejected>             check(const property_map& changes) { return settingsObject().check(changes); }
    [[nodiscard]] std::expected<settings::Value, settings::Rejected>  get(std::string_view key) const { return settingsObject().get(key); }
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> get(std::span<const std::string> keys = {}) const { return settingsObject().get(keys); }
    template<typename T>
    [[nodiscard]] std::expected<T, settings::Rejected> get(std::string_view key) const {
        return settingsObject().template get<T>(key);
    }
    [[nodiscard]] std::set<std::string>                   writableMembers() const { return settingsObject().writableMembers(); }
    std::expected<settings::Values, settings::Rejected>   resetDefaults(settings::Timeout timeout = std::nullopt) { return settingsObject().resetDefaults(timeout); }
    [[nodiscard]] std::expected<void, settings::Rejected> setTagCouplings(const property_map& couplings) { return settingsObject().setTagCouplings(couplings); }
    [[nodiscard]] property_map                            tagCouplings() const { return settingsObject().tagCouplings(); }

    [[nodiscard]] virtual work::Result work(std::size_t requested_work) = 0;

    // Requests worker-owned DONE finalization without changing lifecycle state.
    // A custom source may define requestFinish() to stop its I/O producer and
    // publish EOS after the last queued sample. Otherwise Block::requestFinish()
    // falls back to REQUESTED_STOP for custom work(), invoking its stop hook.
    // Scheduler forwarding must honor the shared deadline when taking guards.
    virtual void requestFinish(std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) = 0;

    [[nodiscard]] virtual work::Status draw(const property_map& config = {}) = 0;

    [[nodiscard]] virtual block::Category blockCategory() const { return block::Category::NormalBlock; }

    virtual void processScheduledMessages() = 0;

private:
    friend struct Graph;
    template<typename TSelf, typename TSubGraph>
    friend class GraphWrapper;
    template<BlockLike T, typename Ownership>
    friend class BlockWrapper;
    friend struct settings::detail::ModelAccess;

    [[nodiscard]] virtual SettingsBase&       settingsObject()       = 0;
    [[nodiscard]] virtual const SettingsBase& settingsObject() const = 0;

    // lists the block's ports again after a setting resized a port collection; a model with no port loader keeps its list
    void reloadDynamicPorts() {
        initDynamicPorts();
        if (_dynamicPortsLoader.instance == nullptr) {
            return;
        }
        _dynamicInputPorts.clear();
        _dynamicOutputPorts.clear();
        _dynamicPortsLoader();
    }

    // adds `prefix` to the prefixes whose tag keys the output `port` drops, or removes it; a subgraph passes the call to
    // the block inside it that holds the port. Returns whether this block or one inside it holds the port
    virtual bool dropTagKeysAtOutput(const DynamicPort& port, std::string_view prefix, bool drops) {
        return std::ranges::any_of(blocks(), [&port, prefix, drops](const std::shared_ptr<BlockModel>& inner) { return inner->dropTagKeysAtOutput(port, prefix, drops); });
    }

public:
    [[nodiscard]] virtual UICategory uiCategory() const { return UICategory::None; }

    // port and sample information
    /**
     * @brief returns the input_chunk_size to output_chunk_size ratio for the block
     */
    [[nodiscard]] virtual gr::Ratio resamplingRatio() const noexcept = 0;

    /**
     * @brief returns the input stride
     */
    [[nodiscard]] virtual gr::Size_t stride() const noexcept = 0;

    /**
     * @brief Bit-mask description of each *input* stream port.
     * @see gr::port::BitMask -> enum class : uint8_t { None = 0U, Input = 1, Stream = 2, Synchronous = 4, Optional = 8, Connected = 16 };
     */
    [[nodiscard]] virtual std::span<const gr::port::BitMask> blockInputTypes() noexcept = 0;

    /**
     * @brief Bit-mask description of each *output* stream port.
     * @see gr::port::BitMask -> enum class : uint8_t { None = 0U, Input = 1, Stream = 2, Synchronous = 4, Optional = 8, Connected = 16 };
     */
    [[nodiscard]] virtual std::span<const gr::port::BitMask> blockOutputTypes() noexcept = 0;

    /**
     * @brief currently available/readable samples per input port.
     * @param reset  if true, forces a fresh read from the ports.
     */
    [[nodiscard]] virtual std::span<const std::size_t> availableInputSamples(bool reset = false) noexcept = 0;

    /**
     * @brief currently available/writeable samples per output port.
     * @param reset  if true, forces a fresh read from the ports.
     */
    [[nodiscard]] virtual std::span<const std::size_t> availableOutputSamples(bool reset = false) noexcept = 0;

    [[nodiscard]] virtual std::span<const std::size_t> minInputRequirements() noexcept  = 0;
    [[nodiscard]] virtual std::span<const std::size_t> maxInputRequirements() noexcept  = 0;
    [[nodiscard]] virtual std::span<const std::size_t> minOutputRequirements() noexcept = 0;
    [[nodiscard]] virtual std::span<const std::size_t> maxOutputRequirements() noexcept = 0;

    [[nodiscard]] virtual bool hasAsyncInputPorts() noexcept  = 0;
    [[nodiscard]] virtual bool hasAsyncOutputPorts() noexcept = 0;

    [[nodiscard]] virtual std::vector<gr::PortMetaInfo> inputMetaInfos(bool reset = true) noexcept  = 0;
    [[nodiscard]] virtual std::vector<gr::PortMetaInfo> outputMetaInfos(bool reset = true) noexcept = 0;

    /**
     * @brief primes/injects dedicated number of samples into input port
     * @param portIdx port index [0, blockInputTypes().size()[
     * @param nSamples number of samples to be primed/injected
     * @return number of samples actually primed (may be < count) or an Error, such as for a buffer in memory that the host may not access.
     */
    [[nodiscard]] virtual std::expected<std::size_t, gr::Error> primeInputPort(std::size_t portIdx, std::size_t nSamples, std::source_location loc = std::source_location::current()) noexcept = 0;

    [[nodiscard]] virtual void* raw() = 0;

    // Common interface between managed and unmanaged graphs. A block that owns no sub-graph
    // exports nothing and has no graph to hand out, which is the answer for every block but a
    // GraphWrapper -- so it is given here once rather than stamped into every wrapper.
    [[nodiscard]] virtual gr::Graph*       graph();
    [[nodiscard]] virtual gr::property_map exportedInputPorts();
    [[nodiscard]] virtual gr::property_map exportedOutputPorts();

    // Unexporting a port moves each later exported port down one index. An edge that names a later exported port by
    // index then resolves to the port now at that index. Connect to an exported port by its exported name.
    [[nodiscard]] virtual std::expected<void, Error> exportPort(bool exportFlag, std::string_view uniqueBlockName, PortDirection portDirection, std::string_view portName, std::string_view exportedName, std::source_location location = std::source_location::current());
};

// two edges may name one and the same output port by index, by name, or — across a subgraph
// boundary — through the subgraph's exported alias of an interior port, so differing
// PortDefinitions have to be resolved and compared by the port they reference: an exported
// port is a distinct DynamicPort wrapping the same underlying port, which is what
// DynamicPort's equality compares
inline bool Edge::hasSameSourcePort(const Edge& other) const {
    if (!_sourceBlock || !other._sourceBlock) {
        return false;
    }
    if (_sourceBlock == other._sourceBlock && _sourcePortDefinition.definition == other._sourcePortDefinition.definition) {
        return true;
    }

    const auto port      = _sourceBlock->dynamicOutputPort(_sourcePortDefinition);
    const auto otherPort = other._sourceBlock->dynamicOutputPort(other._sourcePortDefinition);
    return port.has_value() && otherPort.has_value() && *port.value() == *otherPort.value();
}

// nReaders() and nWriters() find the edge's port from its block and port definition on every call. An export or an
// unexport on a subgraph moves the ports in its list. Every edge on one port reports that port's count, connected or not.
// A port that does not resolve counts as -1UZ.
inline std::size_t Edge::nReaders() const {
    if (!_sourceBlock) {
        return -1UZ;
    }
    const auto port = _sourceBlock->dynamicOutputPort(_sourcePortDefinition);
    return port.has_value() ? port.value()->nReaders() : -1UZ;
}

inline std::size_t Edge::nWriters() const {
    if (!_destinationBlock) {
        return -1UZ;
    }
    const auto port = _destinationBlock->dynamicInputPort(_destinationPortDefinition);
    return port.has_value() ? port.value()->nWriters() : -1UZ;
}

// true when both edges end at one input of one block and the input is of the given port type, which PortType::ANY
// matches always. The input may be named by index in one edge and by name in the other. Both definitions are
// resolved. Edges in two graphs are not compared: an edge into a subgraph's exported input and an edge into the
// interior port it wraps both stay listed
inline bool Edge::hasSameInput(const Edge& other, PortType type) const {
    if (!_destinationBlock || _destinationBlock != other._destinationBlock) {
        return false;
    }
    const auto input      = _destinationBlock->dynamicInputPort(_destinationPortDefinition);
    const auto otherInput = _destinationBlock->dynamicInputPort(other._destinationPortDefinition);
    if (!input.has_value() || !otherInput.has_value() || input.value() != otherInput.value()) {
        return false;
    }
    return type == PortType::ANY || port::decodePortType(input.value()->portMaskInfo()) == type;
}

namespace settings::detail {

struct ModelAccess {
    [[nodiscard]] static SettingsBase&       of(BlockModel& model) noexcept { return model.settingsObject(); }
    [[nodiscard]] static const SettingsBase& of(const BlockModel& model) noexcept { return model.settingsObject(); }
};

// the settings object of a type-erased block, for core's own use; a holder of the block calls `set`, `get` and the
// others on the block
[[nodiscard]] inline SettingsBase&       settingsOf(BlockModel& model) noexcept { return ModelAccess::of(model); }
[[nodiscard]] inline const SettingsBase& settingsOf(const BlockModel& model) noexcept { return ModelAccess::of(model); }

} // namespace settings::detail

namespace serialization_fields {
using namespace std::string_view_literals;
using namespace std::string_literals;

// Serialization block fields for which we don't use reflection
constexpr auto BLOCK_ID               = "id"sv;
constexpr auto BLOCK_NAME             = "name"sv;
constexpr auto BLOCK_UNIQUE_NAME      = "unique_name"sv;
constexpr auto BLOCK_META_INFORMATION = "meta_information"sv;
constexpr auto BLOCK_PARAMETERS       = "parameters"sv;
constexpr auto BLOCK_CATEGORY         = "block_category"sv;
constexpr auto BLOCK_TAG_COUPLINGS    = "tag_couplings"sv;

constexpr auto BLOCK_INPUT_PORTS  = "input_ports"sv;
constexpr auto BLOCK_OUTPUT_PORTS = "output_ports"sv;
constexpr auto BLOCK_CHILDREN     = "children"sv;
constexpr auto BLOCK_EDGES        = "edges"sv;

// Edges are not simple reflectable structures
constexpr auto EDGE_PORT_TOP_LEVEL = ".top_level"sv;
constexpr auto EDGE_PORT_SUB_INDEX = ".sub_index"sv;

constexpr auto EDGE_SOURCE_BLOCK      = "source_block"sv;
constexpr auto EDGE_SOURCE_PORT       = "source_port"sv;
constexpr auto EDGE_DESTINATION_BLOCK = "destination_block"sv;
constexpr auto EDGE_DESTINATION_PORT  = "destination_port"sv;

constexpr auto EDGE_WEIGHT          = "weight"sv;
constexpr auto EDGE_MIN_BUFFER_SIZE = "min_buffer_size"sv;
constexpr auto EDGE_NAME            = "edge_name"sv;

constexpr auto EDGE_BUFFER_SIZE = "buffer_size"sv;
constexpr auto EDGE_EDGE_STATE  = "edge_state"sv;
constexpr auto EDGE_N_READERS   = "n_readers"sv;
constexpr auto EDGE_N_WRITERS   = "n_writers"sv;
constexpr auto EDGE_TYPE        = "type"sv;
} // namespace serialization_fields

property_map serializeEdge(const auto& edge) {
    using namespace std::string_literals;
    property_map result;
    auto         serializePortDefinition = [&](std::string_view key, const PortDefinition& portDefinition) {
        if (const auto* _definition = std::get_if<PortDefinition::IndexBased>(&portDefinition.definition)) {
            const auto& definition = *_definition;
            result.emplace(std::string(key) + std::string(serialization_fields::EDGE_PORT_TOP_LEVEL), static_cast<gr::Size_t>(definition.topLevel));
            result.emplace(std::string(key) + std::string(serialization_fields::EDGE_PORT_SUB_INDEX), static_cast<gr::Size_t>(definition.subIndex));

        } else {
            const auto& definition = std::get<PortDefinition::StringBased>(portDefinition.definition);
            result.emplace(key, definition.name);
        }
    };

    result.emplace(serialization_fields::EDGE_SOURCE_BLOCK, std::string(edge.sourceBlock()->uniqueName()));
    serializePortDefinition(serialization_fields::EDGE_SOURCE_PORT, edge.sourcePortDefinition());
    result.emplace(serialization_fields::EDGE_DESTINATION_BLOCK, std::string(edge.destinationBlock()->uniqueName()));
    serializePortDefinition(serialization_fields::EDGE_DESTINATION_PORT, edge.destinationPortDefinition());

    result.emplace(serialization_fields::EDGE_WEIGHT, edge.weight());
    result.emplace(serialization_fields::EDGE_MIN_BUFFER_SIZE, static_cast<gr::Size_t>(edge.minBufferSize()));
    result.emplace(serialization_fields::EDGE_NAME, std::string(edge.name()));

    result.emplace(serialization_fields::EDGE_BUFFER_SIZE, static_cast<gr::Size_t>(edge.bufferSize()));
    result.emplace(serialization_fields::EDGE_EDGE_STATE, std::string(gr::meta::enumName(edge.state()).value_or("")));
    result.emplace(serialization_fields::EDGE_N_READERS, static_cast<gr::Size_t>(edge.nReaders()));
    result.emplace(serialization_fields::EDGE_N_WRITERS, static_cast<gr::Size_t>(edge.nWriters()));
    result.emplace(serialization_fields::EDGE_TYPE, std::string(gr::meta::enumName(edge.edgeType()).value_or("")));

    return result;
}

namespace BlockSerializationFlags {
enum Flags : int {
    Data       = 1,  //
    StaticData = 2,  //
    Ports      = 4,  //
    Settings   = 8,  //
    Children   = 16, //
    All        = 0xFF
};
}

class PluginLoader;
property_map serializeBlockImpl(PluginLoader& pluginLoader, const std::shared_ptr<BlockModel>& block, int flags);
property_map serializeBlock(PluginLoader& pluginLoader, const std::shared_ptr<BlockModel>& block, int flags);

namespace detail {
template<typename T, typename... Ts>
constexpr bool contains_type = (std::is_same_v<T, Ts> || ...);
}

template<BlockLike T, typename Ownership = std::true_type>
class BlockWrapper : public BlockModel {
    static constexpr bool kOwning = Ownership::value;

protected:
    static_assert(std::is_same_v<T, std::remove_reference_t<T>>);
    std::conditional_t<kOwning, T, T*> _block;

    void initMessagePorts() {
        msgIn  = std::addressof(blockRef().msgIn);
        msgOut = std::addressof(blockRef().msgOut);
    }

    void dynamicPortsLoader() {
        auto processPort = []<typename TPort>(auto& where, TPort& port) -> auto& {
            where.push_back(gr::DynamicPort(port, DynamicPort::non_owned_reference_tag{}));
            return where.back();
        };

        using TBlock = std::remove_cvref_t<decltype(blockRef())>;
        if constexpr (TBlock::blockCategory == block::Category::NormalBlock) {
            auto registerPort = [this, processPort]<gr::detail::PortDescription CurrentPortType>(DynamicPorts& where, auto, CurrentPortType*) noexcept {
                if constexpr (CurrentPortType::kIsDynamicCollection || CurrentPortType::kIsStaticCollection) {
                    auto&               collection = CurrentPortType::getPortObject(blockRef());
                    NamedPortCollection result;
                    result.name = CurrentPortType::Name;
                    for (auto& port : collection) {
                        port.metaInfo.name = CurrentPortType::Name;
                        processPort(result.ports, port);
                    }
                    where.push_back(std::move(result));
                } else {
                    auto& port         = CurrentPortType::getPortObject(blockRef());
                    port.metaInfo.name = CurrentPortType::Name;
                    processPort(where, port);
                }
            };

            traits::block::all_input_ports<TBlock>::for_each(registerPort, _dynamicInputPorts);
            traits::block::all_output_ports<TBlock>::for_each(registerPort, _dynamicOutputPorts);
        }
    }

    // every way of building a block by type (Graph::emplaceBlock, the registry, a plugin's factory) passes here: a block that
    // cannot take its settings stops the build with the line to add, not with an unmatched call deep in the registry
    static T fromSettings(gr::property_map&& settings) {
        static_assert(std::is_constructible_v<T, gr::property_map>, "add 'using gr::Block<Name<T>>::Block;' inside this block (needed when a block has private members or its own constructor)");
        if constexpr (std::is_constructible_v<T, gr::property_map>) {
            return T(std::move(settings));
        }
    }

    static void blockWrapperDynamicPortsLoader(BlockModel* base) {
        auto* wrapper = static_cast<BlockWrapper*>(base);
        wrapper->dynamicPortsLoader();
    }

public:
    explicit BlockWrapper(gr::property_map initParameter = {})
    requires kOwning
        : BlockModel(gr::meta::type_name<T>()), _block(fromSettings(std::move(initParameter))) {
        initMessagePorts();
        _dynamicPortsLoader.fn       = &BlockWrapper::blockWrapperDynamicPortsLoader;
        _dynamicPortsLoader.instance = this;
    }

    explicit BlockWrapper(T&& original)
    requires(kOwning && std::move_constructible<T>)
        : BlockModel(gr::meta::type_name<T>()), _block(std::move(original)) {
        initMessagePorts();
        _dynamicPortsLoader.fn       = &BlockWrapper::blockWrapperDynamicPortsLoader;
        _dynamicPortsLoader.instance = this;
    }

    explicit BlockWrapper(T& ref)
    requires(!kOwning)
        : BlockModel(gr::meta::type_name<T>()), _block(std::addressof(ref)) {
        initMessagePorts();
        _dynamicPortsLoader.fn       = &BlockWrapper::blockWrapperDynamicPortsLoader;
        _dynamicPortsLoader.instance = this;
    }

    BlockWrapper(const BlockWrapper& other)            = delete;
    BlockWrapper(BlockWrapper&& other)                 = delete;
    BlockWrapper& operator=(const BlockWrapper& other) = delete;
    BlockWrapper& operator=(BlockWrapper&& other)      = delete;
    ~BlockWrapper() override                           = default;

    void init(std::shared_ptr<gr::Sequence> progress, std::string_view ioThreadPool = gr::thread_pool::kDefaultIoPoolId) override {
        if constexpr (requires { blockRef().init(progress, ioThreadPool); }) {
            return blockRef().init(progress, ioThreadPool);
        }
    }

    [[nodiscard]] constexpr const auto& blockRef() const noexcept {
        if constexpr (requires { *_block; }) {
            return *_block;
        } else {
            return _block;
        }
    }

    [[nodiscard]] constexpr auto& blockRef() noexcept {
        if constexpr (requires { *_block; }) {
            return *_block;
        } else {
            return _block;
        }
    }

    // a block that defines its own `work()` runs none of the work function `gr::Block` provides, whose end copies the
    // block's `Status` while a host wants it; the call here holds the same scope for it
    [[nodiscard]] constexpr work::Result work(std::size_t requested_work = undefined_size) override {
        if constexpr (requires { &T::work; } && settings::detail::holdsStatusStruct<T>()) {
            [[maybe_unused]] const settings::detail::StatusCopyAfterWork statusCopy(settings::detail::settingsOf(blockRef()));
            return blockRef().work(requested_work);
        }
        return blockRef().work(requested_work);
    }

    void requestFinish(std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) override {
        if constexpr (requires { blockRef().requestFinish(deadline); }) {
            blockRef().requestFinish(deadline);
        } else {
            blockRef().requestFinish();
        }
    }

    constexpr work::Status draw(const property_map& config = {}) override {
        if constexpr (requires { blockRef().draw(config); }) {
            return blockRef().draw(config);
        }
        return work::Status::ERROR;
    }

    [[nodiscard]] block::Category blockCategory() const override { return T::blockCategory; }

    [[nodiscard]] UICategory uiCategory() const override { return T::DrawableControl::kCategory; }

    [[nodiscard]] gr::Ratio  resamplingRatio() const noexcept override { return {static_cast<std::int32_t>(blockRef().input_chunk_size), static_cast<std::int32_t>(blockRef().output_chunk_size)}; }
    [[nodiscard]] gr::Size_t stride() const noexcept override { return blockRef().stride; }

    [[nodiscard]] std::span<const port::BitMask> blockInputTypes() noexcept override { return blockRef().inputStreamCache.types(); }
    [[nodiscard]] std::span<const port::BitMask> blockOutputTypes() noexcept override { return blockRef().outputStreamCache.types(); }
    [[nodiscard]] std::span<const std::size_t>   availableInputSamples(bool reset = false) noexcept override { return blockRef().inputStreamCache.availableSamples(reset); }
    [[nodiscard]] std::span<const std::size_t>   availableOutputSamples(bool reset = false) noexcept override { return blockRef().outputStreamCache.availableSamples(reset); }
    [[nodiscard]] std::span<const std::size_t>   minInputRequirements() noexcept override { return blockRef().inputStreamCache.minSamples(); }
    [[nodiscard]] std::span<const std::size_t>   maxInputRequirements() noexcept override { return blockRef().inputStreamCache.maxSamples(); }
    [[nodiscard]] std::span<const std::size_t>   minOutputRequirements() noexcept override { return blockRef().outputStreamCache.minSamples(); }
    [[nodiscard]] std::span<const std::size_t>   maxOutputRequirements() noexcept override { return blockRef().outputStreamCache.maxSamples(); }
    [[nodiscard]] bool                           hasAsyncInputPorts() noexcept override { return blockRef().inputStreamCache.hasASyncAvailable(); }
    [[nodiscard]] bool                           hasAsyncOutputPorts() noexcept override { return blockRef().outputStreamCache.hasASyncAvailable(); }
    [[nodiscard]] std::vector<gr::PortMetaInfo>  inputMetaInfos(bool reset = true) noexcept override { return blockRef().inputStreamCache.metaInfos(reset); }
    [[nodiscard]] std::vector<gr::PortMetaInfo>  outputMetaInfos(bool reset = true) noexcept override { return blockRef().outputStreamCache.metaInfos(reset); }

    [[nodiscard]] std::expected<std::size_t, gr::Error> primeInputPort(std::size_t portIdx, std::size_t nSamples, std::source_location loc = std::source_location::current()) noexcept override { return blockRef().inputStreamCache.primePort(portIdx, nSamples, loc); }

    void processScheduledMessages() override { return blockRef().processScheduledMessages(); }

private:
    bool dropTagKeysAtOutput(const DynamicPort& port, std::string_view prefix, bool drops) override {
        using TBlock = std::remove_cvref_t<decltype(blockRef())>;
        bool held    = false;
        if constexpr (TBlock::blockCategory == block::Category::NormalBlock) {
            const auto mark = [&held, &port, prefix, drops](auto& candidate) {
                if (held || DynamicPort(candidate, DynamicPort::non_owned_reference_tag{}) != port) {
                    return;
                }
                held = true;
                std::erase(candidate.droppedTagKeyPrefixes, prefix);
                if (drops) {
                    candidate.droppedTagKeyPrefixes.emplace_back(prefix);
                }
            };
            auto visit = [this, &mark]<gr::detail::PortDescription CurrentPortType>(int, auto, CurrentPortType*) {
                if constexpr (CurrentPortType::kIsDynamicCollection || CurrentPortType::kIsStaticCollection) {
                    std::ranges::for_each(CurrentPortType::getPortObject(blockRef()), mark);
                } else {
                    mark(CurrentPortType::getPortObject(blockRef()));
                }
            };
            traits::block::all_output_ports<TBlock>::for_each(visit, 0);
        }
        return held || BlockModel::dropTagKeysAtOutput(port, prefix, drops);
    }

public:
    // For blocks that contain nested blocks (Graphs, Schedulers)
    [[nodiscard]] std::span<std::shared_ptr<BlockModel>> blocks() noexcept override {
        if constexpr (requires { blockRef().blocks(); }) {
            return blockRef().blocks();
        } else {
            return {};
        }
    }

    [[nodiscard]] std::span<const std::shared_ptr<BlockModel>> blocks() const noexcept override {
        if constexpr (requires { blockRef().blocks(); }) {
            return blockRef().blocks();
        } else {
            return {};
        }
    }

    // For blocks that contain nested blocks (Graphs, Schedulers)
    [[nodiscard]] std::span<Edge> edges() noexcept override {
        if constexpr (requires { blockRef().edges(); }) {
            return blockRef().edges();
        } else {
            return {};
        }
    }

    [[nodiscard]] std::span<const Edge> edges() const noexcept override {
        if constexpr (requires { blockRef().edges(); }) {
            return blockRef().edges();
        } else {
            return {};
        }
    }

    [[nodiscard]] constexpr bool isBlocking() const noexcept override { return blockRef().isBlocking(); }

    [[nodiscard]] std::expected<void, Error> changeStateTo(lifecycle::State newState) noexcept override { return blockRef().changeStateTo(newState); }
    [[nodiscard]] lifecycle::State           state() const noexcept override { return blockRef().state(); }
    [[nodiscard]] std::string_view           name() const override { return blockRef().name; }
    [[nodiscard]] property_map&              metaInformation() noexcept override { return blockRef().meta_information; } // TODO: to be removed (read-only)
    [[nodiscard]] const property_map&        metaInformation() const override { return blockRef().meta_information; }
    [[nodiscard]] const property_map&        uiConstraints() const override { return blockRef().ui_constraints; }
    [[nodiscard]] std::string_view           uniqueName() const override { return blockRef().unique_name; }
    [[nodiscard]] void*                      raw() override { return std::addressof(blockRef()); }

    // once the block is set up, a new name is a set() of `name` with noWait: a save returns it at once, a read too unless
    // the block runs, and name() returns it once the block applies it, which a scheduler-managed subgraph that runs does
    // at its scheduler's next start; a refusal of the set() is the result
    std::expected<settings::Values, settings::Rejected> setName(std::string name) noexcept override {
        if (!settingsObject().isSetUp()) {
            blockRef().name = std::move(name);
            return settings::Values{};
        }
        return settingsObject().set("name", pmt::Value(std::move(name)), settings::noWait);
    }

private:
    [[nodiscard]] SettingsBase&       settingsObject() override { return settings::detail::settingsOf(blockRef()); }
    [[nodiscard]] const SettingsBase& settingsObject() const override { return settings::detail::settingsOf(blockRef()); }
};

namespace detail {
[[nodiscard]] constexpr inline std::pair<std::string_view, std::size_t> portBaseNameAndOffset(std::string_view portName, const gr::PortDefinition& portDefinition) noexcept {
    // split "name#n" -> { "name", n }, else { "name", nullopt }
    constexpr auto splitPortNameAtHash = [](std::string_view s) -> std::pair<std::string_view, std::optional<std::size_t>> {
        const auto hash = std::ranges::find(s, '#');
        const auto head = s.substr(0UZ, static_cast<std::size_t>(hash - s.begin()));
        if (hash == s.end()) {
            return {head, std::nullopt};
        }
        const auto tail = s.substr(head.size() + 1UZ);

        std::size_t v{};
        const char* first = std::to_address(tail.cbegin());
        const char* last  = std::to_address(tail.cend());
        if (auto [ptr, ec] = std::from_chars(first, last, v); ec == std::errc{} && ptr == last) {
            return {head, v};
        }
        return {head, std::nullopt};
    };

    auto [baseName, idx]        = splitPortNameAtHash(portName);
    std::size_t localPortOffset = idx.value_or(0UZ);

    if (auto* d = std::get_if<gr::PortDefinition::IndexBased>(&portDefinition.definition)) {
        if (d->subIndex != gr::meta::invalid_index) {
            localPortOffset = d->subIndex;
        }
        return {baseName, localPortOffset};
    }

    if (const auto* d = std::get_if<gr::PortDefinition::StringBased>(&portDefinition.definition)) {
        auto [b2, idx2] = splitPortNameAtHash(d->name);

        if (std::ranges::find(d->name, '#') != d->name.end()) {
            if (idx2.has_value()) { // clean "#n"
                baseName        = b2;
                localPortOffset = *idx2;
            } else {
                baseName        = b2;
                localPortOffset = gr::meta::invalid_index; // found '#' but failed to parse tail (e.g. "in2#1 ", "in2#abc") -> poison offset
            }
            return {baseName, localPortOffset};
        }
        return {baseName, localPortOffset}; // no '#' in portName
    }
    return {baseName, localPortOffset}; // fallback
}
} // namespace detail

template<gr::PortDirection direction>
[[nodiscard]] std::expected<std::size_t, gr::Error> absolutePortIndex(const std::shared_ptr<gr::BlockModel>& block, const gr::PortDefinition& portDefinition, std::source_location loc = std::source_location::current()) {
    constexpr bool        isInput            = direction == gr::PortDirection::INPUT;
    constexpr static auto portCollectionSize = [](const std::shared_ptr<gr::BlockModel>& b, std::size_t idx = gr::meta::invalid_index) -> std::size_t {
        if constexpr (isInput) {
            return b->dynamicInputPortsSize(idx);
        } else {
            return b->dynamicOutputPortsSize(idx);
        }
    };
    constexpr static auto countPortsPrior = [](const std::shared_ptr<gr::BlockModel>& b, std::size_t idx) -> std::expected<std::size_t, gr::Error> {
        const std::size_t nTopLevel = portCollectionSize(b);
        if (idx >= nTopLevel) {
            return std::unexpected(gr::Error(std::format("Block '{}'({}) has no input port at index {} [0, {}]", b->name(), b->uniqueName(), idx, nTopLevel)));
        }
        std::size_t nPortsPrior = 0UZ;
        for (std::size_t i = 0UZ; i < idx; ++i) {
            std::size_t nPortsInCollection = 0UZ;
            if constexpr (isInput) {
                nPortsInCollection = b->dynamicInputPortsSize(i);
            } else {
                nPortsInCollection = b->dynamicOutputPortsSize(i);
            }
            const bool isNonCollectionPort = nPortsInCollection == gr::meta::invalid_index;
            nPortsPrior += isNonCollectionPort ? 1UZ : nPortsInCollection;
        }
        return nPortsPrior;
    };

    if (const auto* idx = std::get_if<gr::PortDefinition::IndexBased>(&portDefinition.definition)) {
        if (idx->subIndex != gr::meta::invalid_index) {
            if (idx->subIndex >= portCollectionSize(block, idx->topLevel)) {
                return std::unexpected(gr::Error(std::format("Block '{}'({}) has no input port at index {} [0, {}]", block->name(), block->uniqueName(), idx->subIndex, portCollectionSize(block, idx->topLevel)), loc));
            }
            auto priorResult = countPortsPrior(block, idx->topLevel);
            if (!priorResult) {
                return std::unexpected(priorResult.error());
            }
            return priorResult.value() + idx->subIndex;
        }
        if (idx->topLevel == 0UZ) {
            return 0UZ;
        }
        return countPortsPrior(block, idx->topLevel);
    }

    if (const auto idx = std::get_if<gr::PortDefinition::StringBased>(&portDefinition.definition); idx) {
        auto portResult = isInput ? block->dynamicInputPort(std::string_view(idx->name), loc) : block->dynamicOutputPort(std::string_view(idx->name), loc);
        if (!portResult) {
            return std::unexpected(portResult.error());
        }
        const auto [baseName, portOffset] = detail::portBaseNameAndOffset(portResult.value()->metaInfo.name, portDefinition);
        auto baseIdxResult                = isInput ? block->dynamicInputPortIndex(std::string(baseName), loc) : block->dynamicOutputPortIndex(std::string(baseName), loc);
        if (!baseIdxResult) {
            return std::unexpected(baseIdxResult.error());
        }
        const std::size_t baseIdx = baseIdxResult.value();
        if (baseIdx == gr::meta::invalid_index) {
            return gr::meta::invalid_index;
        }
        if (portOffset >= portCollectionSize(block, baseIdx)) {
            return std::unexpected(gr::Error(std::format("Block {} port offset {} out of bounds [0, {}]", block->uniqueName(), portOffset, portCollectionSize(block)), loc));
        }
        auto priorResult = countPortsPrior(block, baseIdx);
        if (!priorResult) {
            return std::unexpected(priorResult.error());
        }
        return priorResult.value() + portOffset;
    }

    return gr::meta::invalid_index;
}

} // namespace gr

template<>
struct std::formatter<gr::PortDefinition> {
    constexpr auto parse(std::format_parse_context& ctx) {
        return ctx.begin(); // no format-spec yet
    }

    template<typename FormatContext>
    auto format(const gr::PortDefinition& port, FormatContext& ctx) const {
        if (auto* idx = std::get_if<gr::PortDefinition::IndexBased>(&port.definition)) {
            if (idx->subIndex == gr::meta::invalid_index) {
                return std::format_to(ctx.out(), "{}", idx->topLevel);
            } else {
                return std::format_to(ctx.out(), "{}#{}", idx->topLevel, idx->subIndex);
            }
        } else {
            return std::format_to(ctx.out(), "{}", std::get<gr::PortDefinition::StringBased>(port.definition).name);
        }
    }
};

template<>
struct std::formatter<gr::Edge> {
    char formatSpecifier = 's';

    constexpr auto parse(std::format_parse_context& ctx) {
        auto it = ctx.begin();
        if (it != ctx.end() && (*it == 's' || *it == 'l')) {
            formatSpecifier = *it++;
        } else if (it != ctx.end() && *it != '}') {
            throw std::format_error("invalid format specifier");
        }
        return it;
    }

    template<typename FormatContext>
    auto format(const gr::Edge& e, FormatContext& ctx) const {
        auto getName = [this](const std::shared_ptr<gr::BlockModel>& block) { return (formatSpecifier == 'l') ? block->uniqueName() : block->name(); };

        const std::string size = e._minBufferSize == gr::undefined_size ? std::string("unset") : std::format("{:2}", e._minBufferSize);
        return std::format_to(ctx.out(), "{}/{} ⟶ (name: '{}', size: {}, weight: {:2}, state: {}) ⟶ {}/{}", //
            getName(e._sourceBlock), e._sourcePortDefinition,                                               // src
            e._name, size, e._weight, gr::meta::enumName(e._state).value_or(""),                            // edge
            getName(e._destinationBlock), e._destinationPortDefinition);                                    // dst
    }
};

#endif // GNURADIO_BLOCK_MODEL_HPP
