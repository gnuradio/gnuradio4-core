#ifndef GNURADIO_BLOCK_REGISTRY_HPP
#define GNURADIO_BLOCK_REGISTRY_HPP

#include <gnuradio-4.0/meta/simd.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <gnuradio-4.0/config.hpp>
#include <gnuradio-4.0/meta/utils.hpp>

#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>

#include <gnuradio-4.0/BlockRegistration.hpp>
#include <gnuradio-4.0/Export.hpp>

/**
 *  namespace gr {
 *  template<typename T> struct AlgoImpl1 {};
 *  template<typename T> struct AlgoImpl2 {};
 *
 *  // register block with arbitrary NTTPs (here: 3UZ) and expand T in [float,double], U in [short, int, long, long long]
 *  GR_REGISTER_BLOCK(gr::basic::BlockN, ([T], [U], 3UZ), [ float, double ], [ short, int, long, long long ])
 *  // register block with arbitrary NTTPs (here: 4UZ) and expand T for [short], U for [short] only
 *  GR_REGISTER_BLOCK("CustomBlockNameN", gr::basic::BlockN, ([T], [U], 4UZ, gr::basic::AlgoImpl2<[T]>), [ short ], [ short ])
 *
 *  template<typename T, typename U, std::size_t N, typename Alog = AlgoImpl1<T>>
 *  struct BlockN : public gr::IBlock { ... };
 *
 *  } // namespace gr::basic
 *
 * other macro variants options:
 * GR_REGISTER_BLOCK("MyBlockName", gr::basic::Block1, ([T], [U]), [ float, double ], [int])
 * GR_REGISTER_BLOCK(gr::basic::Block0)
 * GR_REGISTER_BLOCK("blockN.hpp", gr::basic::BlockN, ([T],[U],3UZ,SomeAlgo<[T]>), [ short, int], [double])
 */
#define GR_REGISTER_BLOCK(...) /* Marker macro for parse_registrations */

namespace gr {

using namespace std::string_literals;
using namespace std::string_view_literals;

using BlockFactory            = std::unique_ptr<BlockModel> (*)(property_map);
using TypeDeclarationAccessor = const std::shared_ptr<const settings::detail::DeclarationTable>& (*)();

/// An owning description that can be retained independently of the registry.
struct RegisteredTypeDescription {
    std::string                         canonicalName;
    std::shared_ptr<const property_map> declarations;
    block::Category                     category;
    const void*                         moduleAnchor = nullptr; ///< Static address for native library attribution only.
};

/**
 * @brief What a generated definition unit exports beside its factory.
 *
 * `name` and `alias` are the strings the typed `insert<TBlock>()` path would have derived for the
 * same block, so a declaration-only registration unit can hand them to `insertBlockFactory()`
 * without naming the type.
 */
struct BlockRegistration {
    std::string             name;
    std::string             alias;
    BlockFactory            factory  = nullptr;
    TypeDeclarationAccessor describe = nullptr;
};

/// The registry alias for a block registered as `alias` with template parameters `aliasParameters`.
[[nodiscard]] inline std::string makeRegistryAlias(std::string_view alias, std::string_view aliasParameters) {
    if (alias.empty()) {
        return std::string{};
    }
    if (alias[0] == '=') {
        return std::string(alias.substr(1));
    }
    if (aliasParameters.empty()) {
        return meta::detail::makePortableTypeName(alias);
    }
    return meta::detail::makePortableTypeName(std::string{alias} + "<" + std::string{aliasParameters} + ">");
}

template<typename TModel, template<typename...> typename TWrapper>
class GeneralRegistry {
    using this_t = GeneralRegistry<TModel, TWrapper>;
    static std::unique_ptr<TModel> factoryProto(property_map params);

    template<typename TBlock>
    static std::unique_ptr<TModel> defaultFactory(property_map params) { //
        return std::make_unique<TWrapper<TBlock>>(std::move(params));
    }

    struct TTypeHandler {
        std::string                     alias;
        decltype(this_t::factoryProto)* createFunction = nullptr;
    };

    // a version belongs to the factory it was recorded with, so an entry a later insertion replaced without recording
    // one reads as unversioned
    struct RecordedAbiVersion {
        decltype(this_t::factoryProto)* createFunction = nullptr;
        std::uint8_t                    abiVersion     = 0;
    };

    // `_blockTypeHandlers` and `_generation` keep the layout of a registry that records no version. A shared object
    // built against that older layout inserts into them through its own inline copy of `insert()`, which does not
    // write `_abiVersions`. A host built against the older layout cannot load a shared object built against this one.
    // The shared object's static initializers write `_abiVersions` past the end of the older registry object.
    std::map<std::string, TTypeHandler, std::less<>>       _blockTypeHandlers;
    std::size_t                                            _generation = 0UZ;
    std::map<std::string, RecordedAbiVersion, std::less<>> _abiVersions;

    struct RegisteredAccessor {
        decltype(this_t::factoryProto)* factory;
        TypeDeclarationAccessor         describe;
    };
    // Append registration bookkeeping; legacy initializers can still write the two original maps.
    std::map<std::string, RegisteredAccessor, std::less<>> _accessors;

public:
    /// the version an entry records when the code that registered it named none; `abiVersion()` reads it as empty
    static constexpr std::uint8_t kNoAbiVersion = 0U;

    /// every entry of a registry, as `takeEntries()` moves them out and `restoreEntries()` puts them back
    struct Entries {
        std::map<std::string, TTypeHandler, std::less<>>       handlers;
        std::map<std::string, RecordedAbiVersion, std::less<>> abiVersions;
        std::map<std::string, RegisteredAccessor, std::less<>> accessors;
    };

    GeneralRegistry()                               = default;
    GeneralRegistry(const this_t& other)            = delete;
    GeneralRegistry& operator=(const this_t& other) = delete;

    GeneralRegistry(this_t&& other) noexcept : _blockTypeHandlers(std::exchange(other._blockTypeHandlers, {})), _abiVersions(std::exchange(other._abiVersions, {})), _accessors(std::exchange(other._accessors, {})) {}
    GeneralRegistry& operator=(this_t&& other) noexcept {
        auto tmp = std::move(other);
        std::swap(_blockTypeHandlers, tmp._blockTypeHandlers);
        std::swap(_abiVersions, tmp._abiVersions);
        std::swap(_accessors, tmp._accessors);
        return *this;
    }
    ~GeneralRegistry() = default;

#ifdef GR_ENABLE_BLOCK_REGISTRY
    /// Adds an entry a generated definition unit already produced: nothing here names the block type. The entry
    /// records `abiVersion`. Its default argument is evaluated at the call site. The entry therefore records the
    /// `GR_PLUGIN_CURRENT_ABI_VERSION` of the translation unit that registers, whichever copy of this function runs.
    bool insert(std::string_view name, std::string_view alias, decltype(this_t::factoryProto)* factory, std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        if (abiVersion == GR_PLUGIN_CURRENT_ABI_VERSION) {
            _accessors.erase(std::string(name));
            if (!alias.empty()) {
                _accessors.erase(std::string(alias));
            }
        }
        auto handler = TTypeHandler{.alias = std::string(alias), .createFunction = factory};

        auto resName = _blockTypeHandlers.insert_or_assign(std::string(name), handler);
        _abiVersions.insert_or_assign(std::string(name), RecordedAbiVersion{.createFunction = factory, .abiVersion = abiVersion});
        ++_generation;

        bool aliasInserted = false;
        if (!alias.empty()) {
            handler.alias.clear();
            auto resAlias = _blockTypeHandlers.insert_or_assign(std::string(alias), handler);
            _abiVersions.insert_or_assign(std::string(alias), RecordedAbiVersion{.createFunction = factory, .abiVersion = abiVersion});
            aliasInserted = resAlias.second;
            ++_generation;
        }

        return resName.second || aliasInserted;
    }

    bool insert(std::string_view name, std::string_view alias, decltype(this_t::factoryProto)* factory, TypeDeclarationAccessor accessor, std::uint8_t abiVersion) {
        const bool added = insert(name, alias, factory, abiVersion);
        _accessors.insert_or_assign(std::string(name), RegisteredAccessor{factory, accessor});
        if (!alias.empty()) {
            _accessors.insert_or_assign(std::string(alias), RegisteredAccessor{factory, accessor});
        }
        return added;
    }

    template<BlockLike TBlock>
    bool insert(std::string_view alias = "", std::string_view aliasParameters = "", std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        return insert(gr::meta::type_name<TBlock>(), makeRegistryAlias(alias, aliasParameters), defaultFactory<TBlock>, &settings::detail::sharedDeclarationTable<TBlock>, abiVersion);
    }
#else
    bool insert(std::string_view, std::string_view, decltype(this_t::factoryProto)*, TypeDeclarationAccessor, std::uint8_t) { return false; }
    bool insert([[maybe_unused]] std::string_view name, [[maybe_unused]] std::string_view alias, [[maybe_unused]] decltype(this_t::factoryProto)* factory, [[maybe_unused]] std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) { return false; }

    template<BlockLike TBlock>
    requires std::is_constructible_v<TBlock, property_map>
    bool insert([[maybe_unused]] std::string_view alias = "", [[maybe_unused]] std::string_view aliasParameters = "", [[maybe_unused]] std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        return false;
        // disables plugin system in favour of faster compile-times and when runtime or Python wrapping APIs are not requrired
        // e.g. for compile-time only flow-graphs or for CI runners
    }
#endif

    /// Discover the type without running its factory. Like keys(), call after registration has finished.
    [[nodiscard]] std::optional<RegisteredTypeDescription> describe(std::string_view key) const {
        const auto accessor = _accessors.find(key);
        const auto handler  = _blockTypeHandlers.find(key);
        if (accessor == _accessors.end() || handler == _blockTypeHandlers.end() || accessor->second.factory != handler->second.createFunction || !accessor->second.describe || abiVersion(key) != GR_PLUGIN_CURRENT_ABI_VERSION) {
            return std::nullopt;
        }
        const auto& table = accessor->second.describe();
        if (!table) {
            return std::nullopt;
        }
        const auto category = table->isScheduler ? block::Category::ScheduledBlockGroup : table->isSubgraph ? block::Category::TransparentBlockGroup : block::Category::NormalBlock;
        // Alias the immutable map while retaining the whole table. Only the static owner lives in the module.
        return RegisteredTypeDescription{table->blockType, {table, &table->metadata}, category, std::addressof(table)};
    }

    [[nodiscard]] std::unique_ptr<TModel> create(std::string_view blockName, property_map blockParams) const {
        if (auto blockIt = _blockTypeHandlers.find(blockName); blockIt != _blockTypeHandlers.end()) {
            return blockIt->second.createFunction(std::move(blockParams));
        }

        return nullptr;
    }

    [[nodiscard]] std::vector<std::string> keys() const {
        auto view = _blockTypeHandlers | std::views::keys;
        return {view.begin(), view.end()};
    }

    /// increments once per registered key, whether the key is new or replaces one already held
    [[nodiscard]] std::size_t generation() const noexcept { return _generation; }

    [[nodiscard]] bool contains(std::string_view blockName) const { return _blockTypeHandlers.contains(blockName); }

    /// the plugin ABI version the entry under `key` was registered at. Empty for a key the registry does not hold.
    /// Empty as well for an entry that code built against a registry without versions registered, and for one that
    /// recorded `kNoAbiVersion`.
    [[nodiscard]] std::optional<std::uint8_t> abiVersion(std::string_view key) const {
        const auto handler  = _blockTypeHandlers.find(key);
        const auto recorded = _abiVersions.find(key);
        if (handler == _blockTypeHandlers.end() || recorded == _abiVersions.end() || recorded->second.createFunction != handler->second.createFunction || recorded->second.abiVersion == kNoAbiVersion) {
            return std::nullopt;
        }
        return recorded->second.abiVersion;
    }

    /// Moves every entry out and leaves the generation as it is. Until `restoreEntries()` puts the taken entries back,
    /// the registry holds only what is registered after this call.
    [[nodiscard]] Entries takeEntries() { return {.handlers = std::exchange(_blockTypeHandlers, {}), .abiVersions = std::exchange(_abiVersions, {}), .accessors = std::exchange(_accessors, {})}; }

    /// Puts back the entries `takeEntries()` returned. With `keepRegistered`, an entry registered since then stays and
    /// replaces a taken one under the same key. Without it, every such entry is dropped.
    void restoreEntries(Entries taken, bool keepRegistered) {
        if (keepRegistered) {
            for (auto& [key, handler] : _blockTypeHandlers) {
                taken.handlers.insert_or_assign(key, std::move(handler));
                taken.accessors.erase(key);
            }
            for (const auto& [key, accessor] : _accessors) {
                taken.accessors.insert_or_assign(key, accessor);
            }
            for (const auto& [key, recorded] : _abiVersions) {
                taken.abiVersions.insert_or_assign(key, recorded);
            }
        }
        _blockTypeHandlers = std::move(taken.handlers);
        _abiVersions       = std::move(taken.abiVersions);
        _accessors         = std::move(taken.accessors);
    }

    std::string typeName(const std::shared_ptr<BlockModel>& block) {
        auto name = block->typeName();
        auto it   = _blockTypeHandlers.find(name);
        if (it != _blockTypeHandlers.end() && !it->second.alias.empty()) {
            return it->second.alias;
        }
        return std::string(name);
    }

    void merge(this_t& anotherRegistry) {
        if (this == std::addressof(anotherRegistry)) {
            return;
        }

        // A collision keeps the entire destination registration, even when
        // both entries use the same factory and only one has an accessor.
        for (const auto& [key, handler] : anotherRegistry._blockTypeHandlers) {
            if (!_blockTypeHandlers.emplace(key, handler).second) {
                continue;
            }
            if (auto version = anotherRegistry._abiVersions.find(key); version != anotherRegistry._abiVersions.end()) {
                _abiVersions.emplace(*version);
            }
            if (auto accessor = anotherRegistry._accessors.find(key); accessor != anotherRegistry._accessors.end()) {
                _accessors.emplace(*accessor);
            }
        }
    }
};

class BlockRegistry : public GeneralRegistry<BlockModel, BlockWrapper> {
    friend GNURADIO_EXPORT BlockRegistry& globalBlockRegistry(std::source_location location);
};

class SchedulerRegistry : public GeneralRegistry<SchedulerModel, SchedulerWrapper> {
    friend GNURADIO_EXPORT SchedulerRegistry& globalSchedulerRegistry(std::source_location location);
};

/**
 * @brief The entry `registerBlock<TBlock, OverrideName>()` would produce, for a factory the caller
 * owns.
 *
 * This is what a generated definition unit exports: it derives the key and the alias through the
 * same `meta::type_name<TBlock>()` and `makeRegistryAlias()` the `insert<TBlock>()` path uses, so a
 * registration through `insertBlockFactory()` is indistinguishable from the typed one.
 */
template<typename TBlock, meta::fixed_string OverrideName = "">
[[nodiscard]] BlockRegistration makeBlockRegistration(BlockFactory factory) {
    using namespace vir::literals;
    constexpr auto name     = refl::class_name<TBlock>;
    constexpr auto longname = refl::type_name<TBlock>;
    if constexpr (OverrideName != "") {
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(OverrideName, {}), factory, &settings::detail::sharedDeclarationTable<TBlock>};
    } else if constexpr (name != longname) {
        constexpr auto tmpl = longname.substring(name.size + 1_cw, longname.size - 2_cw - name.size);
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(name, tmpl), factory, &settings::detail::sharedDeclarationTable<TBlock>};
    } else {
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(name, {}), factory, &settings::detail::sharedDeclarationTable<TBlock>};
    }
}

GNURADIO_EXPORT
SchedulerRegistry& globalSchedulerRegistry(std::source_location location = std::source_location::current());

} // namespace gr

extern "C" {
GNURADIO_EXPORT
gr::BlockRegistry* grGlobalBlockRegistry(std::source_location location = std::source_location::current());

GNURADIO_EXPORT
gr::SchedulerRegistry* grGlobalSchedulerRegistry(std::source_location location = std::source_location::current());
}

#endif // GNURADIO_BLOCK_REGISTRY_HPP
