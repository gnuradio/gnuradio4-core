#ifndef GNURADIO_PLUGIN_LOADER_HPP
#define GNURADIO_PLUGIN_LOADER_HPP

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BlockRegistry.hpp"

#include <gnuradio-4.0/DeviceListing.hpp>
#include <gnuradio-4.0/PluginMetadata.hpp>
#include <gnuradio-4.0/YamlPmt.hpp>

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "Plugin.hpp"

#include <gnuradio-4.0/SharedState.hpp>
#endif

#include <gnuradio-4.0/Profiler.hpp>

namespace gr {

using namespace std::string_literals;
using namespace std::string_view_literals;

// Forward declaration needed for instantiateBlockFromYamlDefinition before PluginLoader is fully defined.
class PluginLoader;

/// The data cache directory in use, its origin, and the reason the user's cache cannot be used when it was passed over.
struct DataCacheDirectory {
    enum class Origin : std::uint8_t { Environment, User, None };

    std::string path; ///< the directory in use, empty with Origin::None
    Origin      origin = Origin::None;
    std::string user;       ///< the user's cache directory, empty when it was not tried
    std::string whyNotUser; ///< why the user's cache directory cannot be used, empty when it was not passed over
};

/**
 * @brief The data cache directory the plugin loader keeps remote assets in.
 *
 * The GR_DATA_CACHE_DIR environment variable names it when set and not empty. Otherwise it is the user's cache
 * directory when that can be made: `gnuradio4/cache` under `$XDG_CACHE_HOME` when that is an absolute path, else under
 * `$HOME/.cache`. With neither, caching is off. A missing directory can be made when its nearest existing ancestor is
 * a directory the process may write to. A path through a broken symbolic link cannot be made. The call makes nothing;
 * the loader makes the directory on first use.
 */
[[nodiscard]] DataCacheDirectory dataCacheDirectory();

namespace detail {

using gr::pmt::yaml::ParseError;

template<typename R>
R optionalMapAt(const auto& map, std::string_view key, auto defaultResult) {
    if (auto it = map.find(std::string(key)); it != map.cend()) {
        return it->second;
    } else {
        return defaultResult;
    }
}

inline std::string joinUri(const std::string& base, const std::string& file) {
    return base.empty()          ? file        //
           : base.ends_with('/') ? base + file //
                                 : base + '/' + file;
}

inline bool isRemoteUri(std::string_view uri) noexcept { return uri.starts_with("http://") || uri.starts_with("https://"); }

inline std::expected<std::string, ParseError> readUriToString(std::string_view uri) {
    const auto uriString = std::string(uri);
    if (isRemoteUri(uriString)) {
        return std::unexpected(ParseError{.message = "HTTP(S) asset loading is not available in gnuradio4-core"});
    }

    const auto    path = uriString.starts_with("file://") ? uriString.substr(7) : uriString;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::unexpected(ParseError{.message = std::format("Failed to read URI {}", uriString)});
    }
    std::ostringstream content;
    content << input.rdbuf();
    return content.str();
}

inline std::string uriToCacheFilename(std::string_view uri) {
    // FNV-1a 64-bit: deterministic across runs, collision-resistant, NAME_MAX-safe.
    constexpr std::uint64_t fnvOffset = 0xcbf29ce484222325ULL;
    constexpr std::uint64_t fnvPrime  = 0x100000001b3ULL;
    std::uint64_t           hash      = fnvOffset;
    for (char c : uri) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= fnvPrime;
    }
    return std::format("{:016x}", hash);
}

struct YamlDefinitionsLoader {
    struct Definition {
        gr::property_map   definition;
        gr_plugin_metadata metadata;
    };

    /// the data cache directory in use, as dataCacheDirectory() chooses it; empty when caching is off
    static std::string assetsCacheDir() { return dataCacheDirectory().path; }

    std::unordered_map<std::string, Definition> _definitionForBlockName;

    /// assets an index named that did not register; each was reported as it was skipped
    std::size_t _nSkippedAssets = 0UZ;

    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _nSkippedAssets; }

    explicit YamlDefinitionsLoader(std::span<const std::string> uris) { loadBlockDefinitions(uris); }

    void loadBlockDefinitions(std::span<const std::string> uris) {
        // the directory is chosen and made on first use, so a run that reaches no remote asset makes none and
        // says nothing about a cache it never needed
        std::filesystem::path cacheDir;
        std::optional<bool>   cacheReady;
        auto                  cacheAvailable = [&] {
            if (!cacheReady.has_value()) {
                const DataCacheDirectory chosen = dataCacheDirectory();
                if (chosen.path.empty()) {
                    cacheReady = false;
                    std::println(stderr, "warning: no plugin cache directory can be used ({}); caching disabled; set GR_DATA_CACHE_DIR to a writable directory", chosen.user.empty() ? chosen.whyNotUser : std::format("{} cannot be used: {}", chosen.user, chosen.whyNotUser));
                    return false;
                }
                cacheDir = std::filesystem::path(chosen.path) / "asset_cache";
                std::error_code createEc;
                std::filesystem::create_directories(cacheDir, createEc);
                cacheReady = !createEc && std::filesystem::is_directory(cacheDir);
                if (!*cacheReady) {
                    std::println(stderr, "warning: plugin cache directory {} cannot be made ({}); caching disabled; set GR_DATA_CACHE_DIR to a writable directory", cacheDir.string(), createEc ? createEc.message() : "not a directory");
                }
            }
            return *cacheReady;
        };

        auto getMapField = []<typename R>(const auto& map, const auto& key, const R& defaultValue) {
            auto it = map.find(key);
            if (it == map.cend()) {
                return defaultValue;

            } else {
                return it->second.value_or(defaultValue);
            }
        };

        for (const auto& uriBase : uris) {
            // Note: If all this was expected-based, this could have been a chain of and_then calls
            const auto indexContent = readUriToString(joinUri(uriBase, "index.yaml"));
            if (!indexContent) {
                continue;
            }
            const auto indexMap = gr::pmt::yaml::deserialize(*indexContent);
            if (!indexMap) {
                continue;
            }
            const auto assetsList = getMapField(*indexMap, "assets", gr::Tensor<gr::pmt::Value>{});
            for (const gr::pmt::Value& assetEntry : assetsList) {
                const auto* assetMap = assetEntry.get_if<pmt::Value::Map>();
                if (!assetMap) {
                    continue;
                }
                const auto file = getMapField(*assetMap, "file", std::string());
                if (file.empty()) {
                    continue;
                }

                const auto blockUri = joinUri(uriBase, file);

                std::expected<std::string, ParseError> blockContent;
                // Only a remote asset is cached, and its copy is valid for exactly the `modified` stamp it was
                // taken at: that stamp is written to a sidecar and compared as text, so the decision is between
                // two versions of the same thing. A local asset is read straight from disk — copying a file that
                // is already there buys nothing, and the copy is the only thing that can fall behind it.
                if (isRemoteUri(blockUri) && cacheAvailable()) {
                    const auto modified      = getMapField(*assetMap, "modified", "undefined"s);
                    const auto cachePath     = cacheDir / uriToCacheFilename(blockUri);
                    const auto versionPath   = std::filesystem::path(cachePath).replace_extension(".version");
                    const auto cachedVersion = readUriToString(versionPath.string());
                    if (cachedVersion && *cachedVersion == modified) {
                        blockContent = readUriToString(cachePath.string());
                    } else {
                        blockContent = readUriToString(blockUri);
                        if (blockContent) {
                            // the stamp is written last, so an interrupted write leaves a miss rather than a
                            // fresh stamp over stale content
                            if (std::ofstream body(cachePath, std::ios::binary); body) {
                                body << *blockContent;
                                body.close();
                                if (std::ofstream version(versionPath); version) {
                                    version << modified;
                                }
                            }
                        }
                    }
                } else {
                    blockContent = readUriToString(blockUri);
                }
                // a skip is reported and counted where it happens: a definition that fails to
                // register is otherwise indistinguishable from one nobody listed, and the first
                // sign of it is a registry miss somewhere else entirely
                if (!blockContent) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: could not be read ({})", blockUri, blockContent.error().message);
                    continue;
                }

                auto blockMap = gr::pmt::yaml::deserialize(*blockContent);
                if (!blockMap) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: not valid YAML ({}, line {})", blockUri, blockMap.error().message, blockMap.error().line);
                    continue;
                }

                const auto meta  = getMapField(*blockMap, "definition_metadata", gr::property_map{});
                auto       field = [&](const auto& key) {
                    const auto it = meta.find(std::string(key));
                    return it != meta.end() ? it->second.value_or(std::string{}) : std::string{};
                };
                gr_plugin_metadata metadata{
                    .plugin_name    = field("plugin_name"),    //
                    .plugin_author  = field("plugin_author"),  //
                    .plugin_license = field("plugin_license"), //
                    .plugin_version = field("plugin_version"),
                    .block_type     = field("block_type"), //
                };

                if (metadata.block_type.empty()) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: definition_metadata carries no block_type", blockUri);
                    continue;
                }

                auto blockType = metadata.block_type;
                _definitionForBlockName.insert_or_assign(std::move(blockType), Definition{std::move(*blockMap), std::move(metadata)});
            }
        }
    }

    std::optional<Definition> definitionForBlockName(std::string_view name) const { //
        return detail::optionalMapAt<std::optional<Definition>>(_definitionForBlockName, name, std::nullopt);
    }
};

std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateBlockFromYamlDefinition(gr::PluginLoader& loader, const YamlDefinitionsLoader::Definition& def, const property_map& parameters = {}) noexcept;

} // namespace detail

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
// Plugins are not supported on WASM

namespace detail {
// Minimal shared-library shim, so that PluginHandler itself stays free of platform #ifdefs.
#ifdef _WIN32
// The libraries a plugin loads are looked for first in its own directory, the running program's directory and
// System32. An installed plugin's dependencies sit beside it or beside the programs in bin, and PATH need name neither:
// LOAD_WITH_ALTERED_SEARCH_PATH alone does not search the program's directory. Failing that, the plugin's directory,
// the system directories and PATH are searched, which a build tree relies on. Both need an absolute path.
[[nodiscard]] inline void* openSharedLibrary(const char* path) noexcept {
    std::error_code             error;
    const std::filesystem::path absolutePath = std::filesystem::absolute(path, error);
    if (error) {
        return ::LoadLibraryA(path);
    }
    if (HMODULE module = ::LoadLibraryExW(absolutePath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS); module != nullptr) {
        return module;
    }
    return ::LoadLibraryExW(absolutePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
[[nodiscard]] inline void*       findSharedLibrarySymbol(void* handle, const char* name) noexcept { return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(handle), name)); }
inline void                      closeSharedLibrary(void* handle) noexcept { ::FreeLibrary(static_cast<HMODULE>(handle)); }
[[nodiscard]] inline std::string lastSharedLibraryError() {
    const DWORD code = ::GetLastError();
    if (code == 0UL) {
        return {};
    }
    char*       text   = nullptr;
    const DWORD nText  = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0UL, reinterpret_cast<char*>(&text), 0UL, nullptr);
    std::string reason = (nText != 0UL && text != nullptr) ? std::string(text, nText) : std::format("error {}", code);
    if (text != nullptr) {
        ::LocalFree(text);
    }
    while (!reason.empty() && (reason.back() == '\n' || reason.back() == '\r')) {
        reason.pop_back();
    }
    return reason;
}
#else
[[nodiscard]] inline void* openSharedLibrary(const char* path) noexcept {
#ifdef __APPLE__
    return ::dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
#else
    return ::dlopen(path, RTLD_LAZY | RTLD_LOCAL);
#endif
}
[[nodiscard]] inline void*       findSharedLibrarySymbol(void* handle, const char* name) noexcept { return ::dlsym(handle, name); }
inline void                      closeSharedLibrary(void* handle) noexcept { ::dlclose(handle); }
[[nodiscard]] inline std::string lastSharedLibraryError() {
    const char* reason = ::dlerror();
    return reason == nullptr ? std::string{} : std::string(reason);
}
#endif
} // namespace detail

using plugin_create_function_t  = void (*)(gr_plugin_base**);
using plugin_destroy_function_t = void (*)(gr_plugin_base*);

/// the file extensions a plugin directory scan opens; a name that only contains one, `libfoo.so.1`, is reported instead
#if defined(_WIN32)
inline constexpr std::array<std::string_view, 1> kLibraryExtensions{".dll"};
#elif defined(__APPLE__)
inline constexpr std::array<std::string_view, 2> kLibraryExtensions{".so", ".dylib"};
#else
inline constexpr std::array<std::string_view, 1> kLibraryExtensions{".so"};
#endif

class PluginHandler {
private:
    void*                     _dl_handle  = nullptr;
    plugin_create_function_t  _create_fn  = nullptr;
    plugin_destroy_function_t _destroy_fn = nullptr;
    gr_plugin_base*           _instance   = nullptr;
    bool                      _keepMapped = false;

    std::string _status;

    /// destroys the plugin instance, leaving the library mapped
    void releaseInstance() {
        if (_instance && _destroy_fn) {
            _destroy_fn(_instance);
            _instance = nullptr;
        }
    }

    void release() {
        releaseInstance();

        if (_dl_handle && !_keepMapped) {
            detail::closeSharedLibrary(_dl_handle);
            _dl_handle = nullptr;
        }
    }

public:
    PluginHandler() = default;

    explicit PluginHandler(const std::string& plugin_file) {
        _dl_handle = detail::openSharedLibrary(plugin_file.c_str());
        if (!_dl_handle) {
            // the linker's reason: a missing library, a versioned name the installation lacks, an undefined symbol
            const std::string reason = detail::lastSharedLibraryError();
            _status                  = reason.empty() ? "Failed to load the plugin file" : std::format("Failed to load the plugin file: {}", reason);
            return;
        }

        // A library in the process's record of refusals is refused with the recorded reason, and the handler prints the
        // recorded warning again. Its static initializers ran at its first load and do not run again.
        if (std::optional<detail::RefusedLibrary> refusal = detail::refusedLibrary(_dl_handle); refusal.has_value()) {
            if (!refusal->warning.empty()) {
                std::println(stderr, "{}", refusal->warning);
            }
            _status    = std::move(refusal->reason);
            _dl_handle = nullptr;
            return;
        }

        // FIXME: Casting a void* to function-pointer is UB in C++. Yes "… 'dlsym' is not C++ and therefore we can do
        // whateever …". But we don't need to. Simply have a single 'extern "C"' symbol in the plugin which is an object
        // storing two function pointers. Then we need a single cast from the 'dlsym' result to an aggregate type and
        // can then extract the two function pointers from it. That's simpler and more likely to be conforming C++.
        _create_fn = reinterpret_cast<plugin_create_function_t>(detail::findSharedLibrarySymbol(_dl_handle, "gr_plugin_make"));
        if (!_create_fn) {
            _status = "Failed to load symbol gr_plugin_make";
            return;
        }

        _destroy_fn = reinterpret_cast<plugin_destroy_function_t>(detail::findSharedLibrarySymbol(_dl_handle, "gr_plugin_free"));
        if (!_destroy_fn) {
            _status = "Failed to load symbol gr_plugin_free";
            return;
        }

        _create_fn(&_instance);
        if (!_instance) {
            _status = "Failed to create an instance of the plugin";
            return;
        }

        if (const std::uint8_t pluginAbiVersion = _instance->abiVersion(); pluginAbiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
            // A refused plugin gives up its handle here rather than at the end of the load. The load then cannot take
            // it for one of the shared objects that register blocks without carrying a plugin interface.
            std::string reason  = std::format("plugin ABI version {} does not match the host's plugin ABI version {}", pluginAbiVersion, GR_PLUGIN_CURRENT_ABI_VERSION);
            std::string warning = std::format("warning: plugin {} not loaded: {}", plugin_file, reason);
            std::println(stderr, "{}", warning);
            refuse(std::move(reason), std::move(warning));
            return;
        }
    }

    PluginHandler(const PluginHandler& other)            = delete;
    PluginHandler& operator=(const PluginHandler& other) = delete;

    PluginHandler(PluginHandler&& other) noexcept : _dl_handle(std::exchange(other._dl_handle, nullptr)), _create_fn(std::exchange(other._create_fn, nullptr)), _destroy_fn(std::exchange(other._destroy_fn, nullptr)), _instance(std::exchange(other._instance, nullptr)), _keepMapped(std::exchange(other._keepMapped, false)) {}

    PluginHandler& operator=(PluginHandler&& other) noexcept {
        auto tmp = std::move(other);
        std::swap(_dl_handle, tmp._dl_handle);
        std::swap(_create_fn, tmp._create_fn);
        std::swap(_destroy_fn, tmp._destroy_fn);
        std::swap(_instance, tmp._instance);
        std::swap(_keepMapped, tmp._keepMapped);
        return *this;
    }

    ~PluginHandler() { release(); }

    explicit operator bool() const { return _instance; }

    /// whether this handler holds the library's handle
    [[nodiscard]] bool isLoaded() const noexcept { return _dl_handle != nullptr; }

    /// whether the handler found `gr_plugin_make` in the library it holds; false when it holds none
    [[nodiscard]] bool hasPluginEntryPoint() const noexcept { return _dl_handle != nullptr && _create_fn != nullptr; }

    /**
     * @brief Gives up the unload: the library stays mapped for the lifetime of the process.
     *
     * A library whose static initializers registered blocks or schedulers leaves factory pointers into its own
     * code in the registries, and those outlive every handle to it. A plugin that a loader admits is kept the same way:
     * the blocks, schedulers, pools, tasks and compute providers that its code builds can outlive the loader.
     * A shared object that is neither, and registered no block, scheduler or device listing, is kept as well: its
     * static initializers may have registered a pool or a compute provider, and no registry removes those.
     */
    void keepMapped() noexcept { _keepMapped = true; }

    /**
     * @brief Refuses the library for the whole process: the handle is given up without the unload, the library stays
     * mapped for the lifetime of the process, and isLoaded() is false.
     *
     * Every file that the loader opens and does not keep is left this way. The static initializers of such a file may
     * have registered a pool or a compute provider that points into its code, and neither the pool manager nor the
     * compute registry removes an entry. A later dlopen of the file returns the same handle, and the file's static
     * initializers do not run again. The process records the handle with the reason and the warning the caller
     * printed, which is empty when it printed none. Every later handler of that handle refuses it with the same reason
     * and prints the same warning.
     */
    void refuse(std::string reason, std::string warning = {}) {
        _status = std::move(reason);
        releaseInstance();
        if (_dl_handle) {
            detail::recordRefusedLibrary(_dl_handle, {.reason = _status, .warning = std::move(warning)});
            _dl_handle = nullptr;
        }
    }

    [[nodiscard]] const std::string& status() const { return _status; }

    auto* operator->() const { return _instance; }
};

class PluginLoader {
public:
    /**
     * @brief A shared object that is not a plugin but registered blocks or schedulers, or offered a device listing, when
     * it loaded.
     *
     * It carries no `gr_plugin_make`; its entries reach the registries from static initializers, and it is kept
     * mapped for the lifetime of the process because those entries point into its code. A shared object that
     * registered a scheduler at another plugin ABI version, or at none, is refused instead. The loader drops its
     * entries and its handle and reports it among the failed plugins, and the file stays mapped. A plugin whose load
     * registered such a scheduler is refused the same way.
     */
    struct BlockLibrary {
        std::string file;
        std::size_t nBlockRegistrations     = 0UZ;
        std::size_t nSchedulerRegistrations = 0UZ;
    };

private:
    detail::YamlDefinitionsLoader                _yamlRegistry;
    std::vector<PluginHandler>                   _pluginHandlers;
    std::vector<BlockLibrary>                    _blockLibraries;
    std::vector<std::string>                     _skippedFiles;
    std::vector<std::string>                     _ordinaryLibraries;
    std::unordered_map<std::string, std::string> _failedPlugins;
    std::unordered_set<std::string>              _loadedPluginFiles;

    std::unordered_map<std::string, gr_plugin_base*> _pluginForBlockName;
    std::unordered_map<std::string, gr_plugin_base*> _pluginForSchedulerName;

    BlockRegistry*     _registry;
    SchedulerRegistry* _schedulerRegistry;

    gr_plugin_base* pluginForBlockName(std::string_view name) const { //
        return detail::optionalMapAt<gr_plugin_base*>(_pluginForBlockName, name, nullptr);
    }

    gr_plugin_base* pluginForSchedulerName(std::string_view name) const { //
        return detail::optionalMapAt<gr_plugin_base*>(_pluginForSchedulerName, name, nullptr);
    }

    /**
     * @brief Sets the entries of the registries a load can reach aside while one file loads, and puts them back after.
     *
     * The registries then hold exactly what the file registered, a replaced key included, whichever copy of the
     * registry code inserted it. `restore(false)` drops those entries, and a file the loader refuses offers none of
     * them. The device listings stay in place, because an earlier listing holds its family word against the file's.
     * `restore(false)` drops the listings the file added.
     */
    class SetAsideRegistrations {
        std::vector<std::pair<BlockRegistry*, BlockRegistry::Entries>>         _blocks;
        std::vector<std::pair<SchedulerRegistry*, SchedulerRegistry::Entries>> _schedulers;
        DeviceListingRegistry&                                                 _deviceListings;
        std::size_t                                                            _nListingsBefore;
        std::size_t                                                            _nOfferedBefore;
        bool                                                                   _restored = false;

    public:
        SetAsideRegistrations(const std::vector<BlockRegistry*>& blockRegistries, const std::vector<SchedulerRegistry*>& schedulerRegistries, DeviceListingRegistry& deviceListings) : _deviceListings(deviceListings), _nListingsBefore(deviceListings._listings.size()), _nOfferedBefore(deviceListings._nOffered) {
            for (BlockRegistry* registry : blockRegistries) {
                _blocks.emplace_back(registry, registry->takeEntries());
            }
            for (SchedulerRegistry* registry : schedulerRegistries) {
                _schedulers.emplace_back(registry, registry->takeEntries());
            }
        }

        SetAsideRegistrations(const SetAsideRegistrations&)            = delete;
        SetAsideRegistrations& operator=(const SetAsideRegistrations&) = delete;
        SetAsideRegistrations(SetAsideRegistrations&&)                 = delete;
        SetAsideRegistrations& operator=(SetAsideRegistrations&&)      = delete;

        ~SetAsideRegistrations() { restore(false); }

        /// the reason to refuse the file, when it registered a scheduler at another plugin ABI version or at none
        [[nodiscard]] std::optional<std::string> schedulerAbiMismatch() const {
            for (const auto& [registry, taken] : _schedulers) {
                for (const std::string& key : registry->keys()) {
                    const std::optional<std::uint8_t> abiVersion = registry->abiVersion(key);
                    if (!abiVersion.has_value()) {
                        return std::format("scheduler {} carries no plugin ABI version; the host's plugin ABI version is {}", key, GR_PLUGIN_CURRENT_ABI_VERSION);
                    }
                    if (*abiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
                        return std::format("scheduler {} has plugin ABI version {}, which does not match the host's plugin ABI version {}", key, *abiVersion, GR_PLUGIN_CURRENT_ABI_VERSION);
                    }
                }
            }
            return std::nullopt;
        }

        /// whether the file offered a device listing, held or not
        [[nodiscard]] bool offeredDeviceListing() const noexcept { return _deviceListings._nOffered != _nOfferedBefore; }

        void restore(bool keepRegistered) {
            if (std::exchange(_restored, true)) {
                return;
            }
            for (auto& [registry, taken] : _blocks) {
                registry->restoreEntries(std::move(taken), keepRegistered);
            }
            for (auto& [registry, taken] : _schedulers) {
                registry->restoreEntries(std::move(taken), keepRegistered);
            }
            if (!keepRegistered && _deviceListings._listings.size() > _nListingsBefore) {
                _deviceListings._listings.resize(_nListingsBefore);
            }
        }
    };

    /// The registries a load can reach. A library registers into the process-wide registries rather than the pair
    /// this loader was handed, so both are reached when they differ.
    template<typename TRegistry>
    [[nodiscard]] static std::vector<TRegistry*> reachableRegistries(TRegistry* handed, TRegistry& global) {
        if (&global == handed) {
            return {handed};
        }
        return {handed, &global};
    }

    /// How many registrations the registries a load can reach have taken. A registration that replaces a key an
    /// earlier library registered leaves the entry count where it was.
    [[nodiscard]] std::pair<std::size_t, std::size_t> registryGenerations() const {
        std::size_t blockGeneration = 0UZ;
        for (const BlockRegistry* registry : reachableRegistries(_registry, gr::globalBlockRegistry())) {
            blockGeneration += registry->generation();
        }
        std::size_t schedulerGeneration = 0UZ;
        for (const SchedulerRegistry* registry : reachableRegistries(_schedulerRegistry, gr::globalSchedulerRegistry())) {
            schedulerGeneration += registry->generation();
        }
        return {blockGeneration, schedulerGeneration};
    }

public:
    PluginLoader(BlockRegistry& registry, SchedulerRegistry& scheduler_registry, std::span<const std::string> paths) : _yamlRegistry(paths), _registry(&registry), _schedulerRegistry(&scheduler_registry) {
        for (const auto& pathStr : paths) {
            const std::filesystem::path directory(pathStr);
            if (!std::filesystem::is_directory(directory)) {
                continue;
            }

            for (const auto& file : std::filesystem::directory_iterator{directory}) {
                const std::filesystem::path& path     = file.path();
                const std::string            fileName = path.filename().string();

                if (!file.is_regular_file() || !std::ranges::contains(kLibraryExtensions, path.extension().string())) {
                    if (std::ranges::any_of(kLibraryExtensions, [&fileName](std::string_view extension) { return fileName.contains(extension); })) {
                        _skippedFiles.push_back(path.string());
                    }
                    continue;
                }

                auto fileString = path.string();
                if (_loadedPluginFiles.contains(fileString)) {
                    continue;
                }
                _loadedPluginFiles.insert(fileString);

                const auto [blockGenerationBefore, schedulerGenerationBefore] = registryGenerations();
                SetAsideRegistrations registrations(reachableRegistries(_registry, gr::globalBlockRegistry()), reachableRegistries(_schedulerRegistry, gr::globalSchedulerRegistry()), gr::globalDeviceListingRegistry());

                if (PluginHandler handler(fileString); handler) {
                    if (std::optional<std::string> mismatch = registrations.schedulerAbiMismatch(); mismatch.has_value()) {
                        registrations.restore(false);
                        std::string warning = std::format("warning: plugin {} not loaded: {}", fileString, *mismatch);
                        std::println(stderr, "{}", warning);
                        handler.refuse(std::move(*mismatch), std::move(warning));
                        _failedPlugins[fileString] = handler.status();
                        continue;
                    }
                    handler.keepMapped();

                    for (std::string_view blockName : handler->availableBlocks()) {
                        _pluginForBlockName.emplace(std::string(blockName), handler.operator->());
                    }

                    for (std::string_view schedulerName : handler->availableSchedulers()) {
                        _pluginForSchedulerName.emplace(std::string(schedulerName), handler.operator->());
                    }

                    registrations.restore(true);
                    _pluginHandlers.push_back(std::move(handler));

                } else {
                    const auto [blockGenerationAfter, schedulerGenerationAfter] = registryGenerations();
                    const std::size_t blockRegistrations                        = blockGenerationAfter - blockGenerationBefore;
                    const std::size_t schedulerRegistrations                    = schedulerGenerationAfter - schedulerGenerationBefore;

                    if (handler.isLoaded() && (blockRegistrations != 0UZ || schedulerRegistrations != 0UZ || registrations.offeredDeviceListing())) {
                        if (std::optional<std::string> mismatch = registrations.schedulerAbiMismatch(); mismatch.has_value()) {
                            registrations.restore(false);
                            std::string warning = std::format("warning: library {} not loaded: {}", fileString, *mismatch);
                            std::println(stderr, "{}", warning);
                            handler.refuse(std::move(*mismatch), std::move(warning));
                            _failedPlugins[fileString] = handler.status();
                        } else {
                            registrations.restore(true);
                            handler.keepMapped();
                            _blockLibraries.push_back({.file = fileString, .nBlockRegistrations = blockRegistrations, .nSchedulerRegistrations = schedulerRegistrations});
                        }
                    } else if (handler.isLoaded() && !handler.hasPluginEntryPoint()) {
                        handler.keepMapped();
                        _ordinaryLibraries.push_back(fileString);
                    } else {
                        handler.refuse(handler.status());
                        _failedPlugins[fileString] = handler.status();
                    }
                }
            }
        }
    }

    BlockRegistry&     registry() { return *_registry; }
    SchedulerRegistry& schedulerRegistry() { return *_schedulerRegistry; }

    const auto& plugins() const { return _pluginHandlers; }

    /// the shared objects that registered blocks or schedulers, or offered a device listing, without being plugins
    const std::vector<BlockLibrary>& blockLibraries() const { return _blockLibraries; }

    /// directory entries whose name reads as a shared object but which the scan did not open, so that a directory of them is not indistinguishable from an empty one
    const std::vector<std::string>& skippedFiles() const { return _skippedFiles; }

    /// the shared objects that loaded without `gr_plugin_make` and neither registered a block or scheduler nor offered a device listing, such as the libraries a plugin links against
    const std::vector<std::string>& ordinaryLibraries() const { return _ordinaryLibraries; }

    const auto& failedPlugins() const { return _failedPlugins; }

    std::vector<std::string> availableBlocks() const {
        auto                     keysView = _pluginForBlockName | std::views::keys;
        std::vector<std::string> result(keysView.begin(), keysView.end());

        const auto& builtin = _registry->keys();
        result.insert(result.end(), builtin.begin(), builtin.end());

        // remove duplicates
        std::ranges::sort(result);
        auto newEnd = std::ranges::unique(result).begin();
        result.erase(newEnd, result.end());
        return result;
    }

    /// Instantiates `name` and keeps the reason a YAML definition refuses. The block is null when no
    /// block, plugin or definition is registered under `name`. An error carries the reason the
    /// definition gave. A block constructor that throws propagates its exception.
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateOrError(std::string_view name, const property_map& params = property_map{}) {
        // Try to create a node from the global registry
        if (auto result = _registry->create(name, params)) {
            return std::shared_ptr<gr::BlockModel>(std::move(result));
        }

        if (auto* plugin = pluginForBlockName(name); plugin != nullptr) {
            return std::shared_ptr<gr::BlockModel>(plugin->createBlock(name, params));
        }

        if (const auto def = _yamlRegistry.definitionForBlockName(name)) {
            return detail::instantiateBlockFromYamlDefinition(*this, *def, params);
        }

        // a miss is an ordinary probe result (block, scheduler and YAML lookups are tried in
        // sequence): the null value is the signal, and the caller that treats it as terminal
        // reports it together with what was requested
        return std::shared_ptr<gr::BlockModel>{};
    }

    /// Calls instantiateOrError(), prints a definition's refusal and returns null for it.
    std::shared_ptr<gr::BlockModel> instantiate(std::string_view name, const property_map& params = property_map{}) {
        auto result = instantiateOrError(name, params);
        if (!result) {
            std::print("Error: YAML block instantiation failed for '{}': {} ({})\n", name, result.error().message, result.error().srcLoc());
            return {};
        }
        return *result;
    }

    std::shared_ptr<gr::SchedulerModel> instantiateScheduler(std::string_view name, const property_map& params = property_map{}) {
        if (auto result = _schedulerRegistry->create(name, params)) {
            return std::shared_ptr<gr::SchedulerModel>(result.release());
        }

        auto* plugin = pluginForSchedulerName(name);

        if (plugin == nullptr) {
            // a miss is an ordinary probe result, as for instantiate() above
            return {};
        }

        auto result = plugin->createScheduler(name, params);
        return std::shared_ptr<gr::SchedulerModel>(result.release());
    }

    std::vector<std::string> availableSchedulers() const {
        auto                     keysView = _pluginForSchedulerName | std::views::keys;
        std::vector<std::string> result(keysView.begin(), keysView.end());

        const auto& builtin = _schedulerRegistry->keys();
        result.insert(result.end(), builtin.begin(), builtin.end());

        // remove duplicates
        std::ranges::sort(result);
        auto newEnd = std::ranges::unique(result).begin();
        result.erase(newEnd, result.end());
        return result;
    }

    bool isBlockAvailable(std::string_view block) const { return _registry->contains(block) || pluginForBlockName(block) != nullptr; }

    bool isSchedulerAvailable(std::string_view scheduler) const { return _schedulerRegistry->contains(scheduler) || pluginForSchedulerName(scheduler) != nullptr; }

    const auto& definitionForBlockName() const { return _yamlRegistry._definitionForBlockName; }

    /// how many assets the definition roots named that did not register: unreadable, not
    /// deserializable, or carrying no block_type. Each was reported as it was skipped.
    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _yamlRegistry.nSkippedAssets(); }

    /// the attached units of every device family registered in the process, and a report of each family; with
    /// Opening::Avoided a family whose listing opens a unit is not asked
    [[nodiscard]] DeviceList listDevices(Opening opening = Opening::Avoided) const { return detail::listDevices(gr::globalDeviceListingRegistry().listings(), opening); }
};
#else
// PluginLoader on WASM is just a wrapper on BlockRegistry to provide the
// same API as proper PluginLoader
class PluginLoader {
public:
    /// see the non-WASM PluginLoader::BlockLibrary
    struct BlockLibrary {
        std::string file;
        std::size_t nBlockRegistrations     = 0UZ;
        std::size_t nSchedulerRegistrations = 0UZ;
    };

private:
    detail::YamlDefinitionsLoader                _yamlRegistry;
    BlockRegistry*                               _registry;
    SchedulerRegistry*                           _schedulerRegistry;
    std::vector<BlockLibrary>                    _blockLibraries;
    std::vector<std::string>                     _skippedFiles;
    std::vector<std::string>                     _ordinaryLibraries;
    std::unordered_map<std::string, std::string> _failedPlugins;

public:
    PluginLoader(BlockRegistry& registry, SchedulerRegistry& scheduler_registry, std::span<const std::string> paths) : _yamlRegistry(paths), _registry(&registry), _schedulerRegistry(&scheduler_registry) {}

    BlockRegistry&     registry() { return *_registry; }
    SchedulerRegistry& schedulerRegistry() { return *_schedulerRegistry; }

    auto availableBlocks() const { return _registry->keys(); }
    auto availableSchedulers() const { return _schedulerRegistry->keys(); }

    /// see the non-WASM PluginLoader::instantiateOrError
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateOrError(std::string_view name, const property_map& params = {}) {
        if (auto result = _registry->create(name, params)) {
            return std::shared_ptr<gr::BlockModel>(std::move(result));
        }

        if (const auto def = _yamlRegistry.definitionForBlockName(name)) {
            return detail::instantiateBlockFromYamlDefinition(*this, *def, params);
        }

        return std::shared_ptr<gr::BlockModel>{};
    }

    /// see the non-WASM PluginLoader::instantiate
    std::shared_ptr<gr::BlockModel> instantiate(std::string_view name, const property_map& params = {}) {
        auto result = instantiateOrError(name, params);
        if (!result) {
            std::print("Error: YAML block instantiation failed for '{}': {} ({})\n", name, result.error().message, result.error().srcLoc());
            return nullptr;
        }
        return *result;
    }

    std::shared_ptr<gr::SchedulerModel> instantiateScheduler(std::string_view name, const property_map& params = {}) {
        auto result = _schedulerRegistry->create(name, params);
        return result ? std::shared_ptr<gr::SchedulerModel>((result.release())) : nullptr;
    }

    bool isBlockAvailable(std::string_view block) const { return _registry->contains(block); }
    bool isSchedulerAvailable(std::string_view scheduler) const { return _schedulerRegistry->contains(scheduler); }

    const auto& definitionForBlockName() const { return _yamlRegistry._definitionForBlockName; }

    /// see the non-WASM PluginLoader::nSkippedAssets
    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _yamlRegistry.nSkippedAssets(); }

    /// empty: no shared object registers blocks through this loader
    const std::vector<BlockLibrary>& blockLibraries() const { return _blockLibraries; }

    /// empty: this loader scans no directory for shared objects
    const std::vector<std::string>& skippedFiles() const { return _skippedFiles; }

    /// empty: this loader opens no shared object
    const std::vector<std::string>& ordinaryLibraries() const { return _ordinaryLibraries; }

    /// empty: this loader loads no plugin
    const std::unordered_map<std::string, std::string>& failedPlugins() const { return _failedPlugins; }

    /// see the non-WASM PluginLoader::listDevices
    [[nodiscard]] DeviceList listDevices(Opening opening = Opening::Avoided) const { return detail::listDevices(gr::globalDeviceListingRegistry().listings(), opening); }
};
#endif

/// The plugin directory of the installation this library was built for: `<libdir>/gnuradio-4/plugins` under the install
/// prefix given when the build was configured. It stays that path when the installed files are moved.
[[nodiscard]] std::string_view installedPluginDirectory() noexcept;

/// The plugin directories the GR 4 installers share between packages, keyed on the plugin ABI version, that exist on this
/// machine: `.gnuradio-4/plugins/v<abi>` under `%LOCALAPPDATA%` and then `%PROGRAMDATA%` on Windows, and under
/// `/Library/Application Support` on macOS. Elsewhere an installation keeps its plugins in installedPluginDirectory().
[[nodiscard]] std::vector<std::string> sharedPluginDirectories();

/// The separator between the directories of GNURADIO4_PLUGIN_DIRECTORIES: the platform's own path-list separator, so a
/// Windows path keeps its drive letter.
#ifdef _WIN32
inline constexpr char kPluginDirectorySeparator = ';';
#else
inline constexpr char kPluginDirectorySeparator = ':';
#endif

/// The directories of a GNURADIO4_PLUGIN_DIRECTORIES value, in order, without the empty ones.
[[nodiscard]] inline std::vector<std::string> splitPluginDirectories(std::string_view list) {
    std::vector<std::string> directories;
    for (const auto directory : list | std::views::split(kPluginDirectorySeparator)) {
        if (!directory.empty()) {
            directories.emplace_back(directory.begin(), directory.end());
        }
    }
    return directories;
}

/// The process's loader. The first call builds it, and every gr::Graph constructor makes a call. Building the loader
/// opens every shared object in the directories of GNURADIO4_PLUGIN_DIRECTORIES, or in installedPluginDirectory() and
/// sharedPluginDirectories() when the variable is not set. A directory that does not exist is skipped.
PluginLoader& globalPluginLoader();

} // namespace gr

#endif // GNURADIO_PLUGIN_LOADER_HPP
