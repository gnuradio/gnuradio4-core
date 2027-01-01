#ifndef GNURADIO_BLOCK_REGISTRATION_HPP
#define GNURADIO_BLOCK_REGISTRATION_HPP

/**
 * @brief The narrow face of block registration: everything needed to add an entry, nothing that
 * names a block type.
 *
 * A registry entry is a key, an alias and a factory pointer, so producing one must not instantiate
 * the block. The generated registration units include this header alone -- `BlockRegistration` stays
 * incomplete here and is only ever passed on by reference -- so they instantiate no `Block<T>`,
 * `BlockWrapper<T>`, `settings::BlockSettingsOf<T>` or `Port<T, ...>`. The materialization lives in the generated
 * definition unit that defines the factory, one per registered (block, type), which is the only
 * place `BlockRegistry.hpp` and the block header are parsed.
 *
 * `BlockRegistry.hpp` defines `BlockRegistration` and `makeBlockRegistration<TBlock>()`, which the
 * definition unit uses to derive the key and the alias exactly as the `insert<TBlock>()` path does.
 */

#include <gnuradio-4.0/config.hpp>

#include <gnuradio-4.0/Export.hpp>

#include <cstdint>
#include <source_location>

// The version of the plugin interface, raised by every change to the layout of a type that crosses the plugin
// boundary: `gr_plugin_base` itself, the `BlockModel` and `SchedulerModel` interfaces whose objects a plugin or a
// registry factory hands back, and a block's settings: the `SettingsBase` interface and the `settings::BlockDescriptor`
// table behind it. A plugin records the version it was compiled against. A registry entry records the version of the
// code that registers it: `insert()` and `insertBlockFactory()` take the version as a default argument, which the
// calling translation unit evaluates. An entry added through the two-argument `insertBlockFactory()` that older
// libraries call records no version. A host loads only a plugin whose version equals its own. The host also reads the
// version of each block and scheduler a shared object registers while it loads, and refuses the shared object when
// one of them has another version or none. A virtual call through another version's interface reaches the wrong
// function. A plugin's port also shares its stream ring and its tag store with a
// port of the host, and the layout of `gr::Tag`, the tag store's element, crosses the boundary with them. The host's
// scheduler reads the `msgIn` and `msgOut` ports of a plugin's block through typed pointers, and the layout of a port
// crosses the boundary too. `SchedulerModel::start()` returns the refusal of a start as a `std::expected`, and a host
// reads it from a plugin's scheduler. BlockModel::requestFinish() adds a virtual
// entry and Block stores its cooperative finish flag. The scheduler drain virtual
// interface requires matching plugins to be rebuilt.
// Composition appends two scheduler virtual entries beyond cooperative finish. The layout of `gr::Edge` is
// part of the plugin ABI: `BlockModel::edges()` returns a block group's `gr::Edge` records across the boundary.
// The layout of `InternalPortBuffers` and the `DynamicPort` model's entries are part of the plugin ABI: a connection
// passes the output's writers through the model to the input port.
// The layout of `CircularBuffer`'s shared state crosses the boundary with the stream ring. The host asks a plugin's
// port through virtual calls whether that ring is host-accessible and for the identity that tells one ring from another.
// ABI 20 adds plugin declaration lookup and separates type declarations from instance metadata in BlockModel.
// ABI 21 holds a port's sample rate as a double in PortMetaInfo.
// ABI 22 adds to DynamicPort the mark of an exported port and to Graph's list of exports the exported name.
#define GR_PLUGIN_CURRENT_ABI_VERSION 22

namespace gr {

class BlockRegistry;
struct BlockRegistration;

GNURADIO_EXPORT
BlockRegistry& globalBlockRegistry(std::source_location location = std::source_location::current());

/// Adds `registration` under its key and, when it has one, its alias, both at `abiVersion`. Returns whether a key was
/// added.
GNURADIO_EXPORT
bool insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration, std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION);

} // namespace gr

/// Defined by GR_PLUGIN in each plugin: that plugin's own block registry, reachable without the plugin's type.
/// Hidden so that each plugin calls its own definition: under `-flat_namespace` an exported symbol binds to the
/// first loaded plugin's definition, and a plugin built with default visibility would export it.
#if defined(__GNUC__) && !defined(_WIN32) && !defined(__CYGWIN__)
__attribute__((visibility("hidden"))) gr::BlockRegistry& grPluginBlockRegistry();
#else
gr::BlockRegistry& grPluginBlockRegistry();
#endif

#endif // GNURADIO_BLOCK_REGISTRATION_HPP
