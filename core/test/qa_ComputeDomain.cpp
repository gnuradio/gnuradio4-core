#include <algorithm>
#include <atomic>
#include <boost/ut.hpp>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include <gnuradio-4.0/CircularBuffer.hpp>
#include <gnuradio-4.0/ComputeDomain.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

using namespace boost::ut;

namespace {

struct CountingMR : std::pmr::memory_resource {
    std::atomic<std::size_t> allocs{0}, frees{0}, bytes{0};
    void*                    do_allocate(std::size_t n, std::size_t) override {
        if (n == 0) {
            n = 1;
        }
        allocs.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(n, std::memory_order_relaxed);
        return ::operator new(n);
    }
    void do_deallocate(void* p, std::size_t, std::size_t) override {
        frees.fetch_add(1, std::memory_order_relaxed);
        ::operator delete(p);
    }
    bool do_is_equal(const std::pmr::memory_resource& o) const noexcept override { return this == &o; }
};

// toy provider: ctx is CountingMR*
std::pmr::memory_resource* toy_provider(const gr::ComputeDomain& d, void* ctx) {
    (void)d; // inspect d if you want to branch on kind/access/tag
    return static_cast<std::pmr::memory_resource*>(ctx);
}
std::pmr::memory_resource* null_provider(const gr::ComputeDomain&, void*) { return nullptr; }

} // namespace

const suite<"ComputeDomain"> _0 = [] {
    "host default binds new_delete_resource"_test = [] {
        auto                  bd    = gr::bind(); // host
        auto                  alloc = bd.allocator<int>();
        std::pmr::vector<int> v(0UZ, alloc);
        v.resize(128UZ);
        expect(eq(v.size(), 128UZ));
    };

    "register + resolve custom backend"_test = [] {
        CountingMR mr;
        gr::ComputeRegistry::instance().register_provider("toy", &toy_provider);

        gr::ComputeDomain dom;
        dom.kind        = "gpu";
        dom.access      = gr::Access::Shared;
        dom.backend     = "toy";
        dom.deviceIndex = 0;

        auto                        bd    = gr::bind(dom, &mr);
        auto                        alloc = bd.allocator<std::byte>();
        std::pmr::vector<std::byte> buf(4096UZ, alloc);

        expect(buf.size() == 4096UZ);
        expect(mr.allocs.load() >= 1UZ);
        expect(mr.bytes.load() >= 4096UZ);
    };

    "heterogenous lookup (string_view key)"_test = [] {
        CountingMR mr;
        // register using std::string, lookup via string_view
        gr::ComputeRegistry::instance().register_provider(std::string{"toy2"}, &toy_provider);

        gr::ComputeDomain dom;
        dom.kind    = "gpu";
        dom.backend = std::string_view{"toy2"};
        dom.access  = gr::Access::DeviceOnly;

        auto                  bd    = gr::bind(dom, &mr);
        auto                  alloc = bd.allocator<int>();
        std::pmr::vector<int> v(256, alloc);
        expect(eq(v.size(), 256UZ));
        expect(mr.allocs.load() >= 1UZ);
    };

    "re-register overrides provider"_test = [] {
        gr::ComputeRegistry::instance().register_provider("toy3", &null_provider);
        // override
        gr::ComputeRegistry::instance().register_provider("toy3", &toy_provider);

        CountingMR        mr;
        gr::ComputeDomain dom;
        dom.kind                  = "gpu";
        dom.backend               = "toy3";
        auto                   bd = gr::bind(dom, &mr); // would throw if null_provider still active
        auto                   a  = bd.allocator<char>();
        std::pmr::vector<char> x(8, a);
        expect(eq(x.size(), 8UZ));
    };

    "unknown backend returns error"_test = [] {
        gr::ComputeDomain dom;
        dom.kind    = "gpu";
        dom.backend = "does-not-exist";
        auto result = gr::ComputeRegistry::instance().resolve(dom, nullptr);
        expect(!result.has_value());
        // bind() falls back to new_delete_resource
        auto bd = gr::bind(dom);
        expect(bd.mr == std::pmr::new_delete_resource());
    };

    "provider returned null returns error"_test = [] {
        gr::ComputeRegistry::instance().register_provider("null", &null_provider);
        gr::ComputeDomain dom;
        dom.kind    = "gpu";
        dom.backend = "null";
        auto result = gr::ComputeRegistry::instance().resolve(dom, nullptr);
        expect(!result.has_value());
    };

    "mini example: gpu-shared (toy) alloc"_test = [] {
        CountingMR mr;
        gr::ComputeRegistry::instance().register_provider("toy-shared", &toy_provider);
        auto                    dom = gr::ComputeDomain::gpu_shared("toy-shared", /*idx*/ 0);
        auto                    bd  = gr::bind(dom, &mr);
        std::pmr::vector<float> vf(1024, bd.allocator<float>());
        expect(eq(vf.size(), 1024UZ));
    };

    "basic thread smoke (bind+alloc)"_test = [] {
        CountingMR mr;
        gr::ComputeRegistry::instance().register_provider("toy-thread", &toy_provider);
        gr::ComputeDomain dom;
        dom.kind    = "gpu";
        dom.backend = "toy-thread";

        std::vector<std::thread> th;
        for (std::size_t i = 0UZ; i < 8UZ; ++i) {
            th.emplace_back([&] {
                auto                  bd = gr::bind(dom, &mr);
                auto                  a  = bd.allocator<int>();
                std::pmr::vector<int> v(512, a);
                expect(eq(v.size(), 512UZ));
            });
        }
        for (auto& t : th) {
            t.join();
        }
        expect(mr.allocs.load() >= 8UZ);
    };
};

const suite<"ComputeDomain::parse"> _parseTests = [] {
    using namespace std::string_view_literals;

    "parse host variants"_test = [] {
        for (auto s : {"host"sv, "default_cpu"sv, "default_io"sv, ""sv}) {
            auto d = gr::ComputeDomain::parse(s);
            expect(eq(d.kind, "host"sv)) << s;
            expect(d.access == gr::Access::HostOnly) << s;
            expect(eq(d.backend, "none"sv)) << s;
            expect(eq(d.deviceIndex, -1)) << s;
        }
    };

    "parse gpu default backend"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu");
        expect(eq(d.kind, "gpu"sv));
        expect(d.access == gr::Access::Shared);
        expect(eq(d.backend, "sycl"sv));
        expect(eq(d.deviceIndex, -1));
    };

    "parse gpu:sycl"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:sycl");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "sycl"sv));
        expect(eq(d.deviceIndex, -1));
    };

    "parse gpu:sycl:0"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:sycl:0");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "sycl"sv));
        expect(eq(d.deviceIndex, 0));
    };

    "parse gpu:cuda:3"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:cuda:3");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "cuda"sv));
        expect(eq(d.deviceIndex, 3));
    };

    "parse gpu:gl"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:gl");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "gl"sv));
        expect(eq(d.deviceIndex, -1));
    };

    "parse gpu:hip:1"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:hip:1");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "hip"sv));
        expect(eq(d.deviceIndex, 1));
    };

    "parse fpga"_test = [] {
        auto d = gr::ComputeDomain::parse("fpga");
        expect(eq(d.kind, "fpga"sv));
        expect(d.access == gr::Access::Shared);
        expect(eq(d.backend, "none"sv));
        expect(eq(d.deviceIndex, -1));
    };

    "parse tpu"_test = [] {
        auto d = gr::ComputeDomain::parse("tpu");
        expect(eq(d.kind, "tpu"sv));
        expect(d.access == gr::Access::Shared);
        expect(eq(d.backend, "none"sv));
    };

    "parse unknown falls back to host"_test = [] {
        for (auto s : {"custom_pool"sv, "my_thread"sv, "unknown:stuff"sv}) {
            auto d = gr::ComputeDomain::parse(s);
            expect(eq(d.kind, "host"sv)) << s;
            expect(d.access == gr::Access::HostOnly) << s;
        }
    };

    "parse gpu with SYCL-reported backend passes through"_test = [] {
        auto d = gr::ComputeDomain::parse("gpu:vulkan");
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "vulkan"sv)) << "unknown backends are passed through for SYCL device names";
    };

    "parse gpu with vendor-specific backend"_test = [] {
        std::string input = "gpu:Intel(R) UHD Graphics:0";
        auto        d     = gr::ComputeDomain::parse(input);
        expect(eq(d.kind, "gpu"sv));
        expect(eq(d.backend, "Intel(R) UHD Graphics"sv));
        expect(eq(d.deviceIndex, 0));
    };
};

#ifdef HAS_POSIX_MAP_INTERFACE
namespace qa_compute_domain {

// a ring resource of a provider's own, here on core's double-mapped memory
struct SharedRingResource : gr::MirroredMemoryResource {
    gr::double_mapped_memory_resource& mapped = *gr::double_mapped_memory_resource::defaultAllocator();

    void* do_allocate(std::size_t bytes, std::size_t alignment) override { return mapped.allocate(bytes, alignment); }
    void  do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override { mapped.deallocate(pointer, bytes, alignment); }
    bool  do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }

    [[nodiscard]] std::size_t granularity() const noexcept override { return mapped.granularity(); }
};

std::pmr::memory_resource* sharedRingProvider(const gr::ComputeDomain&, void*) {
    static SharedRingResource resource;
    return &resource;
}

struct DeviceRingResource : SharedRingResource {
    [[nodiscard]] bool isHostAccessible() const noexcept override { return false; }
};

// address space that faults at any access of the host
struct UntouchableRingResource final : DeviceRingResource {
    void* do_allocate(std::size_t bytes, std::size_t) override {
        void* addresses = mmap(nullptr, 2UZ * bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (addresses == MAP_FAILED) {
            throw std::bad_alloc();
        }
        return addresses;
    }
    void do_deallocate(void* addresses, std::size_t bytes, std::size_t) override { munmap(addresses, 2UZ * bytes); }
};

std::pmr::memory_resource* deviceRingProvider(const gr::ComputeDomain&, void*) {
    static DeviceRingResource resource;
    return &resource;
}

inline constexpr std::size_t kSamples   = 10000UZ;
inline constexpr std::size_t kTagSample = 4321UZ;

struct TaggingSource : gr::Block<TaggingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(TaggingSource, out);

    std::size_t _produced = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t n = std::min(outSpan.size(), kSamples - _produced);
        for (std::size_t i = 0UZ; i < n; ++i) {
            if (_produced + i == kTagSample) {
                outSpan.publishTag(gr::property_map{{"marker", 1}}, i);
            }
            outSpan[i] = static_cast<float>(_produced + i);
        }
        _produced += n;
        outSpan.publish(n);
        return _produced == kSamples ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

struct RecordingSink : gr::Block<RecordingSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(RecordingSink, in);

    std::size_t              received = 0UZ;
    std::vector<float>       samples;
    std::vector<std::size_t> tagIndices;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        for (const gr::Tag& tag : inSpan.rawTags) {
            tagIndices.push_back(tag.index);
        }
        samples.insert(samples.end(), inSpan.begin(), inSpan.end());
        received += inSpan.size();
        inSpan.consumeTags(inSpan.size());
        std::ignore = inSpan.consume(inSpan.size());
        return gr::work::Status::OK;
    }
};

// a port of the GPU domain stands for a device's side of the copy
template<typename TInputDomain, typename TOutputDomain>
struct DomainCopy : gr::Block<DomainCopy<TInputDomain, TOutputDomain>> {
    gr::PortIn<float, TInputDomain>   in;
    gr::PortOut<float, TOutputDomain> out;

    GR_MAKE_REFLECTABLE(DomainCopy, in, out);

    gr::work::Status processBulk(std::span<const float> input, std::span<float> output) {
        std::ranges::copy(input, output.begin());
        return gr::work::Status::OK;
    }
};

inline constexpr std::size_t kLoopSamples = 100UZ;

// one of the two blocks of a loop on a device's domain. It passes the samples on and ends the run after kLoopSamples
struct LoopStage : gr::Block<LoopStage> {
    gr::PortIn<float, gr::GPU>  in;
    gr::PortOut<float, gr::GPU> out;

    GR_MAKE_REFLECTABLE(LoopStage, in, out);

    std::size_t _passed = 0UZ;

    gr::work::Status processBulk(std::span<const float> input, std::span<float> output) {
        std::ranges::copy(input, output.begin());
        _passed += input.size();
        return _passed >= kLoopSamples ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

struct LoopRun {
    std::expected<void, gr::Error> result;
    gr::lifecycle::State           state;
    std::size_t                    nPassed;
};

[[nodiscard]] LoopRun runLoopOn(std::pmr::memory_resource& resource) {
    gr::Graph                flow;
    auto&                    first  = flow.emplaceBlock<LoopStage>();
    auto&                    second = flow.emplaceBlock<LoopStage>();
    const gr::EdgeParameters onResource{.dataResource = &resource};
    expect(flow.connect<"out", "in">(first, second, onResource).has_value());
    expect(flow.connect<"out", "in">(second, first, onResource).has_value());

    gr::scheduler::Simple<> scheduler{};
    expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
    std::expected<void, gr::Error> result = scheduler.runAndWait();
    return {.result = std::move(result), .state = scheduler.state(), .nPassed = first._passed + second._passed};
}

} // namespace qa_compute_domain

const suite<"ComputeDomain edge"> _edgeTests = [] {
    using namespace qa_compute_domain;

    "an edge whose domain resolves to a mirrored resource puts its samples there and its tags on the host"_test = [] {
        gr::ComputeRegistry::instance().register_provider("qa-shared-ring", &sharedRingProvider);
        auto* resource = sharedRingProvider({}, nullptr);

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<TaggingSource>({{"compute_domain", std::string("gpu:qa-shared-ring")}});
        auto&     sink   = flow.emplaceBlock<RecordingSink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        expect(fatal(flow.connectPendingEdges()));

        expect(source.out.dataResource() == resource) << "the stream ring comes from the domain's resource";
        expect(source.out.buffer().streamBuffer.isMmapAllocated()) << "the stream ring copies nothing at its end";
        expect(source.out.tagResource() != resource) << "the tag ring stays on the host";

        gr::scheduler::Simple<> scheduler{};
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(sink.received, kSamples));
        expect(sink.tagIndices == std::vector{kTagSample}) << "the tag crosses the edge at its sample";
    };

    "a graph on a device's domain runs with host blocks at its ends"_test = [] {
        gr::ComputeRegistry::instance().register_provider("qa-device-ring", &deviceRingProvider);
        auto* resource = deviceRingProvider({}, nullptr);

        gr::Graph flow;
        flow.compute_domain = "gpu:qa-device-ring";
        auto source         = std::make_shared<gr::BlockWrapper<TaggingSource>>();
        auto upload         = std::make_shared<gr::BlockWrapper<DomainCopy<gr::CPU, gr::GPU>>>();
        auto download       = std::make_shared<gr::BlockWrapper<DomainCopy<gr::GPU, gr::CPU>>>();
        auto sink           = std::make_shared<gr::BlockWrapper<RecordingSink>>();
        for (const std::shared_ptr<gr::BlockModel>& block : std::initializer_list<std::shared_ptr<gr::BlockModel>>{source, upload, download, sink}) {
            flow.addBlock(block); // the block takes the graph's compute_domain
        }
        expect(flow.connect(source, {"out"}, upload, {"in"}).has_value());
        expect(flow.connect(upload, {"out"}, download, {"in"}).has_value());
        expect(flow.connect(download, {"out"}, sink, {"in"}).has_value());
        expect(fatal(flow.connectPendingEdges()));

        expect(source->blockRef().out.dataResource() != resource) << "the ring between two host ports is on the host";
        expect(upload->blockRef().out.dataResource() == resource);
        expect(download->blockRef().out.dataResource() != resource) << "the ring between two host ports is on the host";

        gr::scheduler::Simple<> scheduler{};
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        expect(scheduler.runAndWait().has_value());

        std::vector<float> expected(kSamples);
        std::iota(expected.begin(), expected.end(), 0.0f);
        expect(sink->blockRef().samples == expected) << "every sample crosses the device blocks";
    };

    "a loop runs on a mirrored resource of the host, and its start fails on one the host may not access"_test = [] {
        SharedRingResource shared;
        const LoopRun      onHost = runLoopOn(shared);
        expect(onHost.result.has_value());
        expect(ge(onHost.nPassed, kLoopSamples)) << "the primed samples circulate";

        UntouchableRingResource device;
        const LoopRun           onDevice = runLoopOn(device);
        expect(!onDevice.result.has_value()) << "the host cannot write the loop's first samples";
        expect(onDevice.state == gr::lifecycle::State::ERROR);
        expect(eq(onDevice.nPassed, 0UZ)) << "no block of the loop runs";
    };
};
#endif
