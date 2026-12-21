#include <cstddef>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/CircularBuffer.hpp>
#include <gnuradio-4.0/ComputeDomain.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>

#include "cross_object_probe.hpp"
#include "cross_object_scheduler.hpp"

/**
 * @brief A shared object whose blocks and schedulers run beside the code of the program that loads it.
 *
 * Its blocks handle messages and publish on a scheduler's worker with code from this object. Its two schedulers run
 * workers with code from this object, the single-threaded one on the calling thread and the multi-threaded one on a
 * thread pool. Its probe block holds the program-wide values that this object's code reads.
 */
namespace gr::testing {

struct LibrarySilentSource : gr::Block<LibrarySilentSource> {
    using Description = gr::Doc<"publishes nothing and never finishes, from a shared object that carries no plugin interface">;

    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(LibrarySilentSource, out);

    explicit LibrarySilentSource(gr::property_map init = {}) : gr::Block<LibrarySilentSource>(std::move(init)) {}

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }
};

struct LibraryQuietSink : gr::Block<LibraryQuietSink> {
    using Description = gr::Doc<"consumes its input, from a shared object that carries no plugin interface">;

    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(LibraryQuietSink, in);

    explicit LibraryQuietSink(gr::property_map init = {}) : gr::Block<LibraryQuietSink>(std::move(init)) {}

    void processOne(float) {}
};

const bool registeredSource [[maybe_unused]] = gr::globalBlockRegistry().insert<LibrarySilentSource>("=test::library_silent_source");
const bool registeredSink [[maybe_unused]]   = gr::globalBlockRegistry().insert<LibraryQuietSink>("=test::library_quiet_sink");
const bool registeredProbe [[maybe_unused]]  = gr::globalBlockRegistry().insert<CrossObjectProbe>("=test::cross_object_probe");

std::unique_ptr<gr::SchedulerModel> makeCrossObjectScheduler(gr::property_map parameters) { return std::make_unique<gr::SchedulerWrapper<CrossObjectScheduler>>(std::move(parameters)); }

const bool registeredScheduler [[maybe_unused]] = gr::globalSchedulerRegistry().insert("test::cross_object_scheduler", "", makeCrossObjectScheduler);

std::unique_ptr<gr::SchedulerModel> makeMultiThreadedScheduler(gr::property_map parameters) { return std::make_unique<gr::SchedulerWrapper<gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>>>(std::move(parameters)); }

const bool registeredMultiThreaded [[maybe_unused]] = gr::globalSchedulerRegistry().insert("test::cross_object_multi_threaded", "", makeMultiThreadedScheduler);

// Stands for a device's memory, which the host may not touch: a ring gets 2n bytes of addresses and touches none of
// them. The type is this object's own, and the provider this object registers hands it out.
struct LibraryDeviceResource final : gr::MirroredMemoryResource {
    void* do_allocate(std::size_t bytes, std::size_t) override { return ::operator new(2UZ * bytes); }
    void  do_deallocate(void* pointer, std::size_t, std::size_t) override { ::operator delete(pointer); }
    bool  do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }

    [[nodiscard]] std::size_t granularity() const noexcept override { return kCrossObjectDeviceGranularity; }
    [[nodiscard]] bool        isHostAccessible() const noexcept override { return false; }
};

std::pmr::memory_resource* libraryDeviceProvider(const gr::ComputeDomain&, void*) {
    static LibraryDeviceResource resource;
    return &resource;
}

const bool registeredDeviceProvider [[maybe_unused]] = [] {
    gr::ComputeRegistry::instance().register_provider(kCrossObjectDeviceDomain.backend, &libraryDeviceProvider);
    return true;
}();

} // namespace gr::testing
