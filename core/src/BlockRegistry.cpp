#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/DeviceListing.hpp>

extern "C" {
GNURADIO_EXPORT
gr::BlockRegistry* grGlobalBlockRegistry([[maybe_unused]] std::source_location location) {
    static gr::BlockRegistry s_instance;
    return std::addressof(s_instance);
}

GNURADIO_EXPORT
gr::SchedulerRegistry* grGlobalSchedulerRegistry([[maybe_unused]] std::source_location location) {
    static gr::SchedulerRegistry s_instance;
    return std::addressof(s_instance);
}
}

namespace gr {
BlockRegistry&     globalBlockRegistry(std::source_location location) { return *grGlobalBlockRegistry(location); }
SchedulerRegistry& globalSchedulerRegistry(std::source_location location) { return *grGlobalSchedulerRegistry(location); }

DeviceListingRegistry& globalDeviceListingRegistry() {
    static DeviceListingRegistry s_instance;
    return s_instance;
}

bool insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration, std::uint8_t abiVersion) {
    if (abiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
        // Older registration records end at factory, and their private registries lack the accessor map.
        return registry.insert(registration.name, registration.alias, registration.factory, abiVersion);
    }
    return registry.insert(registration.name, registration.alias, registration.factory, registration.describe, abiVersion);
}

// Libraries compiled against a header whose insertBlockFactory() takes no version call this overload. On ELF and
// Mach-O a loader opens files with RTLD_LAZY, and without this symbol such a library's static initializer would
// end the process. Its entries record no version, and a loader refuses the library.
GNURADIO_EXPORT bool insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration);
bool                 insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration) { return registry.insert(registration.name, registration.alias, registration.factory, BlockRegistry::kNoAbiVersion); }
} // namespace gr
