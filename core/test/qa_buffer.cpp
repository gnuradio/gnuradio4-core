#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <complex>
#include <fstream>
#include <numeric>
#include <ranges>
#include <string>
#include <thread>
#include <tuple>

#include <boost/ut.hpp>

#include <gnuradio-4.0/meta/formatter.hpp>

#include <gnuradio-4.0/Buffer.hpp>
#include <gnuradio-4.0/BufferSkeleton.hpp>
#include <gnuradio-4.0/CircularBuffer.hpp>
#include <gnuradio-4.0/HistoryBuffer.hpp>
#include <gnuradio-4.0/Sequence.hpp>
#include <gnuradio-4.0/thread/thread_affinity.hpp>

struct AllocatorPortable {};
struct AllocatorPosix {};
using CircularBufferSingle = gr::CircularBuffer<int32_t, std::dynamic_extent, gr::ProducerType::Single>;
using CircularBufferMulti  = gr::CircularBuffer<int32_t, std::dynamic_extent, gr::ProducerType::Multi>;

template<typename TCircularBuffer, typename TAllocator>
struct CircularBufferTestTypes {
    using CircularBuffer = TCircularBuffer;
    using Allocator      = TAllocator;

    constexpr static bool isMulti = std::is_same_v<TCircularBuffer, CircularBufferMulti>;
    constexpr static bool isPosix = std::is_same_v<TAllocator, AllocatorPosix>;
};

using CircularBufferTypesToTest = std::tuple< //
#ifdef HAS_POSIX_MAP_INTERFACE
    CircularBufferTestTypes<CircularBufferSingle, AllocatorPosix>, //
    CircularBufferTestTypes<CircularBufferMulti, AllocatorPosix>,  //
#endif
    CircularBufferTestTypes<CircularBufferSingle, AllocatorPortable>, //
    CircularBufferTestTypes<CircularBufferMulti, AllocatorPortable>>;

const boost::ut::suite BasicConceptsTests = [] {
    using namespace boost::ut;

    "BasicConcepts"_test = []<typename T> {
        using namespace gr;

        const auto      allocator = (std::is_same_v<typename T::Allocator, AllocatorPosix>) ? gr::double_mapped_memory_resource::allocator<int32_t>() : std::pmr::polymorphic_allocator<int32_t>();
        BufferLike auto buffer    = typename T::CircularBuffer(1024, allocator);

        auto typeName = std::format("test({}-{})", reflection::type_name<typename T::CircularBuffer>(), reflection::type_name<typename T::Allocator>());
        std::println("BasicConcepts: {}", typeName);

        // N.B. GE because some buffers need to intrinsically allocate more to meet e.g. page-size requirements
        expect(ge(buffer.size(), 1024UZ)) << "for " << typeName << "\n";

        // compile-time interface tests
        BufferReaderLike auto reader = buffer.new_reader(); // tests matching read concept
        BufferWriterLike auto writer = buffer.new_writer(); // tests matching write concept

        static_assert(std::is_same_v<decltype(reader.buffer().new_reader()), decltype(reader)>);
        static_assert(std::is_same_v<decltype(reader.buffer().new_writer()), decltype(writer)>);
        static_assert(std::is_same_v<decltype(writer.buffer().new_writer()), decltype(writer)>);
        static_assert(std::is_same_v<decltype(writer.buffer().new_reader()), decltype(reader)>);

        // runtime interface tests
        expect(eq(reader.available(), 0UZ));
        expect(eq(reader.position(), kInitialCursorValue));
        ReaderSpanLike auto cSpan = reader.get(0UZ);
        expect(nothrow([&cSpan] { expect(eq(cSpan.size(), 0UZ)); })) << typeName << "throws" << "\n";
        expect(nothrow([&cSpan] { expect(cSpan.consume(0UZ)); }));

        expect(writer.available() >= buffer.size());

        {
            WriterSpanLike auto value = writer.tryReserve(1);
            expect(eq(1LU, value.size())) << "for " << typeName << "\n";
            value.publish(1);
        }

        { // publish remaining slots
            WriterSpanLike auto value = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(1023);
            expect(eq(1023UZ, value.size())) << "for " << typeName << "\n";
        }

        if constexpr (!T::isPosix) { // no more available slots, some buffers intrinsically allocate more to meet e.g. page-size requirements
            WriterSpanLike auto value = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(10);
            expect(eq(0UZ, value.size())) << "for " << typeName << "\n";
        }
    } | CircularBufferTypesToTest();
};

const boost::ut::suite SequenceTests = [] {
    using namespace boost::ut;

    "Sequence"_test = [] {
        using namespace gr;
        expect(eq(alignof(Sequence), gr::kCacheLine));
        expect(eq(0UZ, kInitialCursorValue));
        expect(nothrow([] { Sequence(); }));
        expect(nothrow([] { Sequence(2); }));

        auto s1 = Sequence();
        expect(eq(s1.value(), kInitialCursorValue));

        const auto s2 = Sequence(2);
        expect(eq(s2.value(), 2UZ));

        expect(nothrow([&s1] { s1.setValue(3); }));
        expect(eq(s1.value(), 3UZ));

        expect(nothrow([&s1] { expect(s1.compareAndSet(3, 4)); }));
        expect(nothrow([&s1] { expect(eq(s1.value(), 4UZ)); }));
        expect(nothrow([&s1] { expect(!s1.compareAndSet(3, 5)); }));
        expect(eq(s1.value(), 4UZ));

        expect(eq(s1.incrementAndGet(), 5UZ));
        expect(eq(s1.value(), 5UZ));
        expect(eq(s1.addAndGet(2), 7UZ));
        expect(eq(s1.value(), 7UZ));

        std::shared_ptr<std::vector<std::shared_ptr<Sequence>>> sequences{std::make_shared<std::vector<std::shared_ptr<Sequence>>>()};
        expect(eq(gr::detail::getMinimumSequence(*sequences), std::numeric_limits<std::size_t>::max()));
        expect(eq(gr::detail::getMinimumSequence(*sequences, 2), 2UZ));
        sequences->emplace_back(std::make_shared<Sequence>(4));
        expect(eq(gr::detail::getMinimumSequence(*sequences), 4UZ));
        expect(eq(gr::detail::getMinimumSequence(*sequences, 5), 4UZ));
        expect(eq(gr::detail::getMinimumSequence(*sequences, 2), 2UZ));

        auto cursor = std::make_shared<Sequence>(10);
        auto s3     = std::make_shared<Sequence>(1);
        expect(eq(sequences->size(), 1UZ));
        expect(eq(gr::detail::getMinimumSequence(*sequences), 4UZ));
        expect(nothrow([&sequences, &cursor, &s3] { gr::detail::addSequences(sequences, *cursor, {s3}); }));
        expect(eq(sequences->size(), 2UZ));
        // newly added sequences are set automatically to the cursor/write position
        expect(eq(s3->value(), 10UZ));
        expect(eq(gr::detail::getMinimumSequence(*sequences), 4UZ));

        expect(nothrow([&sequences, &cursor] { gr::detail::removeSequence(sequences, cursor); }));
        expect(eq(sequences->size(), 2UZ));
        expect(nothrow([&sequences, &s3] { gr::detail::removeSequence(sequences, s3); }));
        expect(eq(sequences->size(), 1UZ));

        std::stringstream ss;
        expect(eq(ss.str().size(), 0UZ));
        expect(nothrow([&ss, &s3] { ss << std::format("{}", *s3); }));
        expect(not ss.str().empty());
    };

    "a timed wait returns on a moved value and at its deadline"_test = [] {
        using namespace gr;
        using Clock = std::chrono::steady_clock;

        const Sequence moved(3);
        expect(moved.waitUntil(2UZ, Clock::now() + std::chrono::seconds(2))) << "a value that already left oldValue";

        const Sequence still(2);
        const auto     deadline = Clock::now() + std::chrono::milliseconds(2);
        expect(!still.waitUntil(2UZ, deadline));
        expect(Clock::now() >= deadline) << "the wait ended before its deadline";
    };
};

#if defined(HAS_POSIX_MAP_INTERFACE) && !defined(_GLIBCXX_DEBUG)
const boost::ut::suite DoubleMappedAllocatorTests = [] {
    using namespace boost::ut;

    "DoubleMappedAllocator"_test = [] {
        using Allocator                                       = std::pmr::polymorphic_allocator<int32_t>;
        std::size_t                     size                  = static_cast<std::size_t>(getpagesize()) / sizeof(int32_t);
        auto                            doubleMappedAllocator = gr::double_mapped_memory_resource::allocator<int32_t>();
        std::vector<int32_t, Allocator> vec(size, doubleMappedAllocator);
        expect(eq(vec.size(), size));
        std::iota(vec.begin(), vec.end(), 1);
        for (std::size_t i = 0UZ; i < vec.size(); ++i) {
            expect(eq(vec[i], static_cast<std::int32_t>(i + 1)));
            // the mirror lies beyond the vector's size, and operator[] of a debug build aborts there
            expect(eq(vec.data()[size + i], vec[i])); // identical to mirrored copy
        }
    };

    // the mirror is a mapping of its own, and /proc/self/maps names every mapping after the memfd it was made from
    "DoubleMappedAllocator - deallocation releases the mirror"_test = [] {
        const auto countMappings = [] {
            std::ifstream maps("/proc/self/maps");
            std::size_t   nMappings = 0UZ;
            for (std::string line; std::getline(maps, line);) {
                nMappings += line.contains("double_mapped_memory_resource") ? 1UZ : 0UZ;
            }
            return nMappings;
        };

        if (!std::ifstream("/proc/self/maps").good()) {
            return; // the mappings of a process are not observable without /proc
        }

        using Allocator           = std::pmr::polymorphic_allocator<int32_t>;
        const std::size_t size    = static_cast<std::size_t>(getpagesize()) / sizeof(int32_t);
        const std::size_t nBefore = countMappings();

        for (std::size_t round = 0UZ; round < 8UZ; ++round) {
            std::vector<int32_t, Allocator> vec(size, gr::double_mapped_memory_resource::allocator<int32_t>());
            vec[0] = static_cast<std::int32_t>(round);
            expect(eq(vec.data()[size], vec[0])) << "the mirror must follow the first half";
        }

        expect(eq(countMappings(), nBefore)) << "each buffer must give back both halves of its mapping";
    };
};
#endif

#ifdef HAS_POSIX_MAP_INTERFACE
// Stands for device memory. The ring gets 2n bytes of address space the host may not access, and the device reaches
// the n bytes behind them through at(), which takes an address in either half.
class DeviceMemoryResource final : public gr::MirroredMemoryResource {
    std::byte*  _ringAddresses = nullptr;
    std::byte*  _deviceMemory  = nullptr;
    std::size_t _bytes         = 0UZ;

    [[nodiscard]] void* do_allocate(std::size_t bytes, std::size_t) override {
        _bytes         = bytes;
        _ringAddresses = static_cast<std::byte*>(mmap(nullptr, 2UZ * bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        _deviceMemory  = static_cast<std::byte*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (_ringAddresses == MAP_FAILED || _deviceMemory == MAP_FAILED) {
            throw std::bad_alloc();
        }
        return _ringAddresses;
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t) override {
        munmap(pointer, 2UZ * bytes);
        munmap(_deviceMemory, bytes);
        _ringAddresses = nullptr;
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }

public:
    [[nodiscard]] std::size_t granularity() const noexcept override { return 4UZ * static_cast<std::size_t>(getpagesize()); }
    [[nodiscard]] bool        isHostAccessible() const noexcept override { return false; }
    [[nodiscard]] bool        isAllocated() const noexcept { return _ringAddresses != nullptr; }

    [[nodiscard]] std::int32_t& at(const std::int32_t* slot) const noexcept {
        const std::size_t offset = static_cast<std::size_t>(reinterpret_cast<const std::byte*>(slot) - _ringAddresses) % _bytes;
        return *reinterpret_cast<std::int32_t*>(_deviceMemory + offset);
    }
};

const boost::ut::suite MirroredMemoryResourceTests = [] {
    using namespace boost::ut;

    "a ring on a resource that is not host-accessible hands out contiguous spans and touches no sample"_test = [] {
        DeviceMemoryResource device;
        {
            gr::CircularBuffer<std::int32_t> buffer(1000UZ, std::pmr::polymorphic_allocator<std::int32_t>(&device));
            expect(buffer.isMmapAllocated());
            expect(ge(buffer.size(), 1000UZ));
            expect(eq((buffer.size() * sizeof(std::int32_t)) % device.granularity(), 0UZ)) << "the ring's size follows the resource's granularity";

            auto              writer = buffer.new_writer();
            auto              reader = buffer.new_reader();
            const std::size_t nChunk = buffer.size() * 3UZ / 4UZ; // the second and third chunk cross the ring's end
            std::int32_t      nextWritten{0};
            std::int32_t      nextRead{0};
            for (std::size_t round = 0UZ; round < 3UZ; ++round) {
                {
                    auto out = writer.reserve(nChunk);
                    expect(eq(out.size(), nChunk));
                    for (std::size_t i = 0UZ; i < out.size(); ++i) {
                        device.at(out.data() + i) = nextWritten++;
                    }
                    out.publish(nChunk);
                }
                auto in = reader.get(nChunk);
                expect(eq(in.size(), nChunk));
                bool inOrder = true;
                for (std::size_t i = 0UZ; i < in.size(); ++i) {
                    inOrder = inOrder && device.at(in.data() + i) == nextRead++;
                }
                expect(inOrder) << "the device reads each chunk in one piece at the span's addresses";
                expect(in.consume(nChunk));
            }
        }
        expect(!device.isAllocated()) << "the ring gives its memory back";
    };

    "strings of any length cross the ring's end in batches on a mirrored resource"_test = [] {
        gr::CircularBuffer<std::string> buffer(64UZ, gr::double_mapped_memory_resource::allocator<std::string>());
        auto                            writer = buffer.new_writer();
        auto                            reader = buffer.new_reader();

        constexpr std::size_t kBatch = 5UZ;
        const std::size_t     nTexts = 4UZ * buffer.size() * kBatch;
        const auto            text   = [](std::size_t i) { return std::string(1UZ + (i * 7UZ) % 60UZ, static_cast<char>('a' + i % 26UZ)); };
        std::size_t           nEqual = 0UZ;
        for (std::size_t first = 0UZ; first < nTexts; first += kBatch) {
            {
                auto out = writer.reserve(kBatch);
                for (std::size_t i = 0UZ; i < kBatch; ++i) {
                    out[i] = text(first + i);
                }
                out.publish(kBatch);
            }
            auto in = reader.get(kBatch);
            for (std::size_t i = 0UZ; i < in.size(); ++i) {
                nEqual += in[i] == text(first + i) ? 1UZ : 0UZ;
            }
            std::ignore = in.consume(in.size());
        }
        expect(eq(nEqual, nTexts));
    };
};
#endif

template<typename Writer, std::size_t N>
void writeVaryingChunkSizes(Writer& writer, std::size_t writerID, std::size_t& errors) {
    gr::thread_pool::thread::setThreadName(std::format("writer#{}", writerID));
    std::size_t pos    = 0;
    std::size_t iWrite = 0;
    while (pos < N) {
        constexpr auto          kChunkSizes = std::array{1UZ, 2UZ, 3UZ, 5UZ, 7UZ, 42UZ};
        const auto              chunkSize   = std::min(kChunkSizes[iWrite % kChunkSizes.size()], N - pos);
        gr::WriterSpanLike auto out         = writer.tryReserve(chunkSize);
        if (out.size() != 0) {
            errors += (writer.nRequestedSamplesToPublish() != 0UZ) ? 1UZ : 0UZ;
            for (std::size_t i = 0UZ; i < out.size(); i++) {
                out[i] = {{0, static_cast<int>(pos + i)}};
            }
            out.publish(out.size());
            errors += (writer.nRequestedSamplesToPublish() != chunkSize) ? 1UZ : 0UZ;
            pos += chunkSize;
            ++iWrite;
        }
    }
}

const boost::ut::suite UserApiExamples = [] {
    using namespace boost::ut;

    "UserApi"_test = [] {
        using namespace gr;
        BufferLike auto buffer = CircularBuffer<int32_t>(1024);

        BufferWriterLike auto writer = buffer.new_writer();
        { // source only write example
            BufferReaderLike auto localReader = buffer.new_reader();
            expect(eq(localReader.available(), 0UZ));

            expect(ge(writer.available(), buffer.size()));
            {
                WriterSpanLike auto pSpan = writer.tryReserve(10);
                expect(eq(pSpan.size(), 10UZ));
                pSpan.publish(10);
            }
            expect(eq(writer.available(), buffer.size() - 10UZ));
            expect(eq(localReader.available(), 10UZ));
            expect(eq(buffer.n_readers(), 1UZ)); // N.B. circular_buffer<..> specific
        }
        expect(eq(buffer.n_readers(), 0UZ)); // reader not in scope release atomic reader index

        BufferReaderLike auto reader = buffer.new_reader();
        // reader does not know about previous submitted data as it joined only after
        // data has been written <-> needed for thread-safe joining of readers while writing
        expect(eq(reader.available(), 0UZ));
        // populate with some more data
        for (std::size_t i = 0; i < 3; i++) {
            {
                WriterSpanLike auto pSpan = writer.tryReserve(5);
                expect(eq(pSpan.size(), 5UZ));
                pSpan.publish(5);
            }
            expect(eq(reader.available(), (i + 1) * 5)) << std::format("iteration: {}", i);
        }

        // N.B. here using a simple read-only (sink) example:
        for (int i = 0; reader.available() != 0; i++) {
            ReaderSpanLike auto fixedLength = reader.get(3); // 'std::span<const int32_t> fixedLength' is not allowed explicitly
            ReaderSpanLike auto available   = reader.get();
            std::print("iteration {} - fixed-size data[{:2}]: [{}]\n", i, fixedLength.size(), gr::join(fixedLength, ", "));
            std::print("iteration {} - full-size  data[{:2}]: [{}]\n", i, available.size(), gr::join(available, ", "));

            // consume data -> allows corresponding buffer to be overwritten by writer
            // if there are no other reader claiming that buffer segment
            if (fixedLength.consume(fixedLength.size())) {
                // for info-only - since available() can change in parallel
                // N.B. lock-free buffer and other writer may add while processing
                std::print("iteration {} - consumed {} elements - still available: {}\n", i, fixedLength.size(), reader.available());
            } else {
                throw std::runtime_error("could not consume data");
            }
        }
    };
};

const boost::ut::suite<"CircularBuffer<T>"> _circ0 = [] {
    using namespace boost::ut;
    using namespace gr;

    "CircularBuffer"_test = []<typename T>() {
        const auto      allocator = (std::is_same_v<typename T::Allocator, AllocatorPosix>) ? gr::double_mapped_memory_resource::allocator<int32_t>() : std::pmr::polymorphic_allocator<int32_t>();
        BufferLike auto buffer    = typename T::CircularBuffer(1024, allocator);

        std::println("CircularBufferTest: {}", std::format("test({}-{})", gr::meta::type_name<typename T::CircularBuffer>(), gr::meta::type_name<typename T::Allocator>()));

        expect(ge(buffer.size(), 1024u));

        BufferWriterLike auto writer = buffer.new_writer();
        expect(nothrow([&writer] { expect(eq(writer.buffer().n_readers(), 0UZ)); })); // no reader, just writer
        BufferReaderLike auto reader = buffer.new_reader();
        expect(nothrow([&reader] { expect(eq(reader.buffer().n_readers(), 1UZ)); })); // created one reader

        expect(eq(reader.available(), 0UZ));
        expect(eq(reader.get().size(), 0UZ));
#if not defined(__EMSCRIPTEN__) && not defined(NDEBUG) && not defined(_WIN32)
        expect(aborts([&reader] { std::ignore = reader.get(1); }));
#endif
        expect(eq(writer.available(), buffer.size()));
        expect(nothrow([&writer, &buffer] {
            WriterSpanLike auto pSpan = writer.tryReserve(buffer.size());
            pSpan.publish(buffer.size());
        })); // fully fill buffer
        expect(eq(writer.available(), 0UZ));
        expect(eq(reader.available(), buffer.size()));
        expect(eq(reader.get().size(), buffer.size()));
        {
            ReaderSpanLike auto inSpan = reader.get(2);
            expect(eq(inSpan.size(), 2UZ));
            expect(eq(reader.nSamplesConsumed(), 0UZ));
            {
                // Subsequent calls to get(), without calling consume() again, will return maximum of _nSamplesFirstGet (2)
                ReaderSpanLike auto inSpan2 = reader.get(3);
                expect(eq(inSpan2.size(), 2UZ));
                expect(eq(reader.nSamplesConsumed(), 0UZ));
                {
                    ReaderSpanLike auto inSpan3 = reader.get(1);
                    expect(eq(inSpan3.size(), 1UZ));
                    expect(eq(reader.nSamplesConsumed(), 0UZ));
                }
            }
            expect(eq(reader.nSamplesConsumed(), 0UZ));
            expect(!inSpan.isConsumeRequested());

            expect(inSpan.consume(0UZ));
            expect(inSpan.isConsumeRequested());
            expect(eq(reader.nSamplesConsumed(), 0UZ));
        }
        expect(eq(reader.nSamplesConsumed(), 0UZ));
        expect(!reader.isConsumeRequested());
        expect(eq(reader.available(), buffer.size()));

#if not defined(__EMSCRIPTEN__) && not defined(NDEBUG) && not defined(_WIN32)
        expect(aborts([&reader] {
            {
                ReaderSpanLike auto inSpan4 = reader.template get<SpanReleasePolicy::Terminate>(3);
                expect(eq(inSpan4.size(), 3UZ));
                expect(!inSpan4.isConsumeRequested());
            }
        }));
#endif
        {
            ReaderSpanLike auto inSpan5 = reader.template get<SpanReleasePolicy::ProcessNone>(3);
            expect(eq(inSpan5.size(), 3UZ));
            expect(!inSpan5.isConsumeRequested());
        }
        expect(eq(reader.nSamplesConsumed(), 0UZ));
        expect(!reader.isConsumeRequested());
        expect(eq(reader.available(), buffer.size()));
        std::size_t inSpan6Size{0UZ};
        {
            ReaderSpanLike auto inSpan6 = reader.template get<SpanReleasePolicy::ProcessAll>();
            inSpan6Size                 = inSpan6.size();
            expect(eq(inSpan6.size(), reader.available()));
            expect(!inSpan6.isConsumeRequested());
        }
        expect(eq(reader.nSamplesConsumed(), inSpan6Size));
        expect(!reader.isConsumeRequested());
        expect(eq(reader.available(), 0UZ));

        expect(eq(writer.available(), buffer.size()));

        // test buffer wrap around twice
        std::size_t counter = 1;
        for (const int _blockSize : {1, 2, 3, 5, 7, 42}) {
            auto blockSize = static_cast<std::size_t>(_blockSize);
            for (std::size_t i = 0; i < buffer.size(); i++) {
                if (i != 0) {
                    expect(eq(reader.nSamplesConsumed(), blockSize));
                }
                {
                    WriterSpanLike auto pSpan = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(blockSize);
                    expect(eq(pSpan.size(), blockSize));
                    std::iota(pSpan.begin(), pSpan.end(), static_cast<std::ranges::range_value_t<decltype(pSpan)>>(counter += pSpan.size()));
                }
                ReaderSpanLike auto cSpan = reader.get(blockSize);
                expect(eq(cSpan.size(), blockSize));
                expect(eq(cSpan.front(), static_cast<int>(counter)));
                expect(eq(cSpan.back(), static_cast<int>(counter + blockSize - 1)));
                expect(cSpan.consume(blockSize));
                expect(eq(reader.nSamplesConsumed(), 0UZ));
            }
        }
        // basic expert writer api
        for (int k = 0; k < 3; k++) {
            // case 0: write fully reserved data
            {
                WriterSpanLike auto pSpan = writer.tryReserve(4);
                expect(eq(pSpan.size(), 4UZ));
                expect(eq(writer.nRequestedSamplesToPublish(), 0UZ));
                for (std::size_t i = 0; i < pSpan.size(); i++) {
                    pSpan[i] = static_cast<int>(i + 1);
                }
                pSpan.publish(4);
                expect(eq(writer.nRequestedSamplesToPublish(), 4UZ));
            }
            ReaderSpanLike auto cSpan = reader.get();
            expect(eq(cSpan.size(), 4UZ));
            for (std::size_t i = 0; i < cSpan.size(); i++) {
                expect(eq(static_cast<int>(i + 1), cSpan[i])) << "case 0: read index " << i;
            }
            expect(cSpan.consume(4));
        }

        if constexpr (!T::isMulti) { // MultiThreaded does not allow to publish less than reserved
            for (int k = 0; k < 3; k++) {
                // case 1: reserve more than actually written
                const auto cursor_initial = buffer.cursor_sequence().value();
                {
                    WriterSpanLike auto pSpan = writer.tryReserve(4);
                    expect(eq(pSpan.size(), 4UZ));
                    expect(eq(writer.nRequestedSamplesToPublish(), 0UZ));
                    for (std::size_t i = 0; i < pSpan.size(); i++) {
                        pSpan[i] = static_cast<int>(i + 1);
                    }
                    pSpan.publish(2);
                    expect(eq(writer.nRequestedSamplesToPublish(), 2UZ));
                }
                const auto cursor_after = buffer.cursor_sequence().value();
                expect(eq(cursor_initial + 2, cursor_after)) << std::format("cursor sequence moving by two: {} -> {}", cursor_initial, cursor_after);
                ReaderSpanLike auto cSpan = reader.get();
                expect(eq(2UZ, cSpan.size())) << std::format("received {} samples instead of expected 2", cSpan.size());
                for (std::size_t i = 0; i < cSpan.size(); i++) {
                    expect(eq(static_cast<int>(i + 1), cSpan[i])) << "read 1: index " << i;
                }
                expect(cSpan.consume(2));
            }

            for (int k = 0; k < 3; k++) {
                // case 2: reserve using RAII token
                const auto cursor_initial = buffer.cursor_sequence().value();
                {
                    WriterSpanLike auto pSpan = writer.tryReserve(4);
                    expect(eq(pSpan.size(), 4UZ));
                    expect(eq(writer.nRequestedSamplesToPublish(), 0UZ));
                    std::span<int32_t> span = pSpan; // tests conversion operator
                    for (std::size_t i = 0; i < pSpan.size(); i++) {
                        pSpan[i] = static_cast<int>(i + 1);
                        expect(eq(pSpan[i], span[i]));
                    }
                    pSpan.publish(2);
                    expect(eq(writer.nRequestedSamplesToPublish(), 2UZ));
                }
                const auto cursor_after = buffer.cursor_sequence().value();
                expect(eq(cursor_initial + 2, cursor_after)) << std::format("cursor sequence moving by two: {} -> {}", cursor_initial, cursor_after);
                ReaderSpanLike auto cSpan = reader.get();
                expect(eq(2UZ, cSpan.size())) << std::format("received {} samples instead of expected 2", cSpan.size());
                for (std::size_t i = 0; i < cSpan.size(); i++) {
                    expect(eq(static_cast<int>(i + 1), cSpan[i])) << "read 1: index " << i;
                }
                expect(cSpan.consume(2));
            }
        }
    } | CircularBufferTypesToTest();

    "MultiProducerStdMapMultipleWriters"_test = [] {
        // now actually use multiple writers, and ensure we see all expected values, in a valid order.
        constexpr auto kNWriters = 5UZ;
        constexpr auto kWrites   = 20000UZ;

        gr::CircularBuffer<std::map<int, int>, std::dynamic_extent, gr::ProducerType::Multi> buffer(1024);
        using WriterType                  = decltype(buffer.new_writer());
        gr::BufferReaderLike auto reader1 = buffer.new_reader();
        gr::BufferReaderLike auto reader2 = buffer.new_reader();

        std::vector<WriterType> writers;
        for (std::size_t i = 0UZ; i < kNWriters; i++) {
            writers.push_back(buffer.new_writer());
        }

        std::array<std::size_t, kNWriters> writerErrors{};
        std::array<std::thread, kNWriters> writerThreads;
        for (std::size_t i = 0UZ; i < kNWriters; i++) {
            writerThreads[i] = std::thread(&writeVaryingChunkSizes<decltype(writers[i]), kWrites>, std::ref(writers[i]), i, std::ref(writerErrors[i]));
        }

        auto readerFnc = [](auto reader, std::size_t& errors) {
            std::array<int, kNWriters> next;
            std::ranges::fill(next, 0);
            std::size_t read = 0UZ;
            while (read < kWrites * kNWriters) {
                auto in = reader.get().get();
                for (const auto& map : in) {
                    auto vIt = map.find(0);
                    errors += (vIt == map.end()) ? 1UZ : 0UZ;
                    if (vIt == map.end()) {
                        continue;
                    }
                    const auto value = vIt->second;
                    errors += (value < 0) ? 1UZ : 0UZ;
                    errors += (value > static_cast<int>(kWrites)) ? 1UZ : 0UZ;
                    const auto nextIt = std::ranges::find(next, value);
                    errors += (nextIt == next.end()) ? 1UZ : 0UZ;
                    if (nextIt == next.end()) {
                        continue;
                    }
                    *nextIt = value + 1;
                }
                read += in.size();
                errors += !in.consume(in.size()) ? 1UZ : 0UZ;
            }
        };

        std::size_t reader1Errors = 0, reader2Errors = 0;
        auto        reader1Thread = std::thread(readerFnc, std::ref(reader1), std::ref(reader1Errors));
        auto        reader2Thread = std::thread(readerFnc, std::ref(reader2), std::ref(reader2Errors));
        for (std::size_t i = 0; i < kNWriters; i++) {
            writerThreads[i].join();
        }
        reader1Thread.join();
        reader2Thread.join();
        const auto totalWriterErrors = std::accumulate(writerErrors.begin(), writerErrors.end(), 0UZ);
        expect(eq(totalWriterErrors, 0UZ)) << "writer errors";
        expect(eq(reader1Errors, 0UZ)) << "reader1 errors";
        expect(eq(reader2Errors, 0UZ)) << "reader2 errors";
    };
};

const boost::ut::suite UserDefinedTypeCasting = [] {
    using namespace boost::ut;
    "UserDefinedTypeCasting"_test = [] {
        using namespace gr;
        BufferLike auto buffer = CircularBuffer<std::complex<float>>(1024);
        expect(ge(buffer.size(), 1024u));

        BufferWriterLike auto writer = buffer.new_writer();
        BufferReaderLike auto reader = buffer.new_reader();
        {
            WriterSpanLike auto pSpan = writer.tryReserve<SpanReleasePolicy::ProcessAll>(2);
            expect(eq(pSpan.size(), 2UZ));
            pSpan[0] = std::complex(1.0f, -1.0f);
            pSpan[1] = std::complex(2.0f, -2.0f);
        }
        expect(eq(reader.available(), 2UZ));
        {
            ReaderSpanLike auto cSpan = reader.get(reader.available());
            expect(eq(cSpan.size(), 2UZ));

            auto const const_bytes = std::as_bytes(static_cast<std::span<const std::complex<float>>>(cSpan));
            expect(eq(const_bytes.size(), cSpan.size() * sizeof(std::complex<float>)));

            auto convertToFloatSpan = [](std::span<const std::complex<float>>& c) -> std::span<const float> {
                return {reinterpret_cast<const float*>(c.data()), c.size() * 2}; // NOSONAR(cpp:S3630) //NOPMD needed
            };
            auto floatArray = convertToFloatSpan(cSpan);
            expect(eq(floatArray[0], +1.0f));
            expect(eq(floatArray[1], -1.0f));
            expect(eq(floatArray[2], +2.0f));
            expect(eq(floatArray[3], -2.0f));

            expect(cSpan.consume(cSpan.size()));
            expect(eq(reader.available(), cSpan.size()));
        }
        expect(eq(reader.available(), 0UZ)); // needed otherwise buffer write will not be called
    };
};

const boost::ut::suite NonPowerTwoTests = [] {
    using namespace boost::ut;
    using namespace gr;

    "std::vector<T>"_test = [] {
        using Type = std::vector<int>;
        // what this suite exercises is a composite element type, which forces the STL-allocator path instead
        // of the power-of-two mmap fast path. sizeof(std::vector) itself is an ABI detail -- 24 bytes on
        // libstdc++, 32 with MSVC's debug iterators -- so it is not something to assert on.
        static_assert(not std::is_trivially_copyable_v<Type>);
        BufferLike auto buffer = CircularBuffer<Type>(1024);
        expect(ge(buffer.size(), 1024u));

        BufferWriterLike auto writer = buffer.new_writer();
        BufferReaderLike auto reader = buffer.new_reader();

        const auto genSamples = [&buffer, &writer] {
            for (std::size_t i = 0UZ; i < buffer.size() - 10UZ; i++) { // write-only worker (source) mock-up
                WriterSpanLike auto pSpan = writer.tryReserve<SpanReleasePolicy::ProcessAll>(1);
                expect(eq(pSpan.size(), 1UZ));
                static int offset = 0;
                for (auto& vector : pSpan) {
                    vector.resize(1);
                    vector[0] = offset++;
                }
            }
        };

        const auto readSamples = [&reader] {
            while (reader.available()) {
                ReaderSpanLike auto cSpan = reader.get(reader.available());
                for (auto& vector : cSpan) {
                    static int offset = -1;
                    expect(eq(vector.size(), 1u)) << "vector size == 1";
                    expect(eq(vector[0] - offset, 1)) << "vector offset == 1";
                    offset = vector[0];
                }
                expect(cSpan.consume(cSpan.size()));
            }
        };

        // write-read twice to test wrap-around
        genSamples();
        readSamples();
        genSamples();
        readSamples();
    };
};

const boost::ut::suite<"Small Buffers"> _smallBufferTests = [] {
    using namespace boost::ut;
    using namespace gr;

    // N.B. small buffers are needed for composite types that themselves can store large amount of data (>1 MB)
    // the default mmap posix buffer size is typically multiple of the memory page size (e.g. 4096) which would
    // make those buffers quite expensive. Thus, if there are composite types (i.e. other than fundamental or
    // std::complex<> types, the buffer implementation should default to the non-posix/STL C++ allocator
    std::println("start small buffer test");
    "std::vector<T>"_test = [] {
        using Type = std::vector<int>;
        static_assert(not std::is_trivially_copyable_v<Type>);
        BufferLike auto buffer = CircularBuffer<Type>(4UZ);
        expect(eq(buffer.size(), 4UZ));
    };
};

const boost::ut::suite HistoryBufferTest = [] {
    using namespace boost::ut;
    using namespace gr;

    "HistoryBuffer<double>"_test = [](const std::size_t& capacity) {
        HistoryBuffer<int> hb(capacity);
        const auto&        const_hb = hb; // tests const access
        expect(eq(hb.capacity(), capacity));
        expect(eq(hb.size(), 0UZ));

        for (std::size_t i = 1; i <= capacity + 1; ++i) {
            hb.push_front(static_cast<int>(i));
        }
        expect(eq(hb.capacity(), capacity));
        expect(eq(hb.size(), capacity));

        expect(eq(hb[0], static_cast<int>(capacity + 1))) << "access the last/actual sample";
        expect(eq(hb[1], static_cast<int>(capacity))) << "access the previous sample";
        expect(eq(const_hb[0], static_cast<int>(capacity + 1))) << "const access the last/actual sample";
        expect(eq(const_hb[1], static_cast<int>(capacity))) << "const access the previous sample";

        expect(eq(hb.at(0), static_cast<int>(capacity + 1))) << "checked access the last/actual sample";
        expect(eq(hb.at(1), static_cast<int>(capacity))) << "checked access the previous sample";
        expect(eq(const_hb.at(0), static_cast<int>(capacity + 1))) << "checked const access the last/actual sample";
        expect(eq(const_hb.at(1), static_cast<int>(capacity))) << "checked const access the previous sample";
    } | std::vector<std::size_t>{5, 3, 10};

    "HistoryBuffer - range tests"_test = [] {
        HistoryBuffer<int> hb(5);
        hb.push_front(std::array{1, 2, 3});
        hb.push_front(std::vector{4, 5, 6});
        expect(eq(hb.capacity(), 5UZ));
        expect(eq(hb.size(), 5UZ));

        auto equal = [](const auto& range1, const auto& range2) { // N.B. TODO replacement until libc++ fully supports ranges
            return std::equal(range1.begin(), range1.end(), range2.begin(), range2.end());
        };

        expect(equal(hb.get_span(0, 3), std::vector{6, 5, 4})) << std::format("failed - got [{}]", gr::join(hb.get_span(0, 3), ", "));
        expect(equal(hb.get_span(1, 3), std::vector{5, 4, 3})) << std::format("failed - got [{}]", gr::join(hb.get_span(1, 3), ", "));

        expect(equal(hb.get_span(0), std::vector{6, 5, 4, 3, 2})) << std::format("failed - got [{}]", gr::join(hb.get_span(0), ", "));
        expect(equal(hb.get_span(1), std::vector{5, 4, 3, 2})) << std::format("failed - got [{}]", gr::join(hb.get_span(1), ", "));

        std::vector<int> forward_bracket;
        for (std::size_t i = 0; i < hb.size(); i++) {
            forward_bracket.push_back(hb[i]);
        }
        expect(equal(forward_bracket, std::vector{6, 5, 4, 3, 2})) << std::format("failed - got [{}]", gr::join(forward_bracket, ", "));

        std::vector<int> forward(hb.begin(), hb.end());
        expect(equal(forward, std::vector{6, 5, 4, 3, 2})) << std::format("failed - got [{}]", gr::join(forward, ", "));

        std::vector<int> reverse(hb.rbegin(), hb.rend());
        expect(equal(reverse, std::vector{2, 3, 4, 5, 6})) << std::format("failed - got [{}]", gr::join(reverse, ", "));

        expect(equal(std::vector(hb.cbegin(), hb.cend()), std::vector(hb.begin(), hb.end()))) << "const non-const iterator equivalency";
        expect(equal(std::vector(hb.crbegin(), hb.crend()), std::vector(hb.rbegin(), hb.rend()))) << "const non-const iterator equivalency";
    };

    "HistoryBuffer - windowed read after every push_front"_test = [] {
        constexpr std::size_t capacity = 5UZ; // ring is bit_ceil(5) == 8, so the window wraps at a different offset each push

        HistoryBuffer<int> hb(capacity);
        const auto&        const_hb = hb;
        std::vector<int>   expected;

        for (int i = 1; i <= 40; ++i) {
            hb.push_front(i);
            expected.insert(expected.begin(), i);
            if (expected.size() > capacity) {
                expected.pop_back();
            }

            const auto window = const_hb.get_span(0);
            expect(eq(window.size(), expected.size()));
            expect(std::equal(window.begin(), window.end(), expected.begin(), expected.end())) << std::format("push {}: got [{}], expected [{}]", i, gr::join(window, ", "), gr::join(expected, ", "));
        }
    };

    "HistoryBuffer - interleaved push_front and push_back"_test = [] {
        auto equal = [](const auto& range1, const auto& range2) { return std::equal(range1.begin(), range1.end(), range2.begin(), range2.end()); };

        HistoryBuffer<int> hb(5);

        // push_front writes lazily, push_back syncs mirror eagerly
        hb.push_front(1); // [1]
        hb.push_front(2); // [2, 1]
        hb.push_back(10); // triggers syncMirror, appends => [2, 1, 10]

        expect(eq(hb.size(), 3UZ));
        expect(eq(hb[0], 2));
        expect(eq(hb[1], 1));
        expect(eq(hb[2], 10));

        // verify span and iterator access after interleaving
        expect(equal(hb.get_span(0), std::vector{2, 1, 10}));
        expect(equal(std::vector(hb.begin(), hb.end()), std::vector{2, 1, 10}));

        // fill to capacity and overflow
        hb.push_front(3); // [3, 2, 1, 10]
        hb.push_front(4); // [4, 3, 2, 1, 10]
        hb.push_back(20); // syncs mirror, discards oldest front => [3, 2, 1, 10, 20]

        expect(eq(hb.size(), 5UZ));
        expect(eq(hb[0], 3));
        expect(eq(hb[4], 20));
        expect(equal(std::vector(hb.begin(), hb.end()), std::vector{3, 2, 1, 10, 20}));
    };

    "HistoryBuffer<T> constexpr sized"_test = [] {
        HistoryBuffer<int, 5UZ> buffer5;
        HistoryBuffer<int, 8UZ> buffer8;

        for (std::size_t i = 0UZ; i <= buffer8.capacity(); ++i) {
            buffer5.push_front(static_cast<int>(i));
            buffer8.push_front(static_cast<int>(i));
        }

        expect(eq(buffer5[0], 8));
        expect(eq(buffer8[0], 8));
    };

    "HistoryBuffer<T> edge cases"_test = [] {
        std::print("\n\ntesting edge cases:\n");
        expect(throws<std::out_of_range>([] { HistoryBuffer<int>(0); })) << "throws for 0 capacity";

        // Create a history buffer of size 1
        HistoryBuffer<int> hb_one(1);
        const auto&        const_hb_one = hb_one; // tests const access
        expect(eq(hb_one.capacity(), 1UZ));
        expect(eq(hb_one.size(), 0UZ));
        hb_one.push_front(41);
        hb_one.push_front(42);
        expect(eq(hb_one.capacity(), 1UZ));
        expect(eq(hb_one.size(), 1UZ));
        expect(eq(hb_one[0], 42));

        expect(throws<std::out_of_range>([&hb_one] { [[maybe_unused]] auto a = hb_one.at(2); })) << "throws for index > size";
        expect(throws<std::out_of_range>([&const_hb_one] { [[maybe_unused]] auto a = const_hb_one.at(2); })) << "throws for index > size";

        // Push more elements than buffer size
        HistoryBuffer<int> hb_overflow(5);
        auto               in = std::vector{1, 2, 3, 4, 5, 6};
        hb_overflow.push_front(in.begin(), in.end());
        expect(eq(hb_overflow[0], 6));
        hb_overflow.push_front(std::vector{7, 8, 9, 10, 11, 12, 13, 14});
        expect(eq(hb_overflow[0], 14));
        hb_overflow.push_front(std::array{15, 16, 17});
        expect(eq(hb_overflow[0], 17));

        // Test with different types, e.g., double
        HistoryBuffer<double> hb_double(5);
        for (int i = 0; i < 10; ++i) {
            hb_double.push_front(i * 0.1);
        }
        expect(eq(hb_double.capacity(), 5UZ));
        expect(eq(hb_double.size(), 5UZ));

        expect(nothrow([&hb_double] { hb_double.reset(); })) << "reset (default) does not throw";
        expect(eq(hb_double.size(), 0UZ));
        expect(std::all_of(hb_double.begin(), hb_double.end(), [](const auto& elem) { return elem == 0.0; }));
        expect(nothrow([&hb_double] { hb_double.reset(2.0); })) << "reset (2.0) does not throw";
        const auto& const_hb_double = hb_double; // tests const access
        expect(std::all_of(const_hb_double.begin(), const_hb_double.end(), [](const auto& elem) { return elem == 2.0; }));

        for (std::size_t i = 0UZ; i < hb_double.capacity(); ++i) {
            expect(eq(2.0, hb_double.data()[i]));
            expect(eq(2.0, const_hb_double.data()[i]));
        }

        static_assert(!std::is_const_v<std::remove_pointer_t<decltype(hb_double.data())>>, "is non-const");
        [[maybe_unused]] const auto& const_buffer = hb_double;
        static_assert(std::is_const_v<std::remove_pointer_t<decltype(const_buffer.data())>>, "is const");
    };

    "HistoryBuffer - forward/reversed usage"_test = [] {
        HistoryBuffer<int> forward(5);  // stores push_front(..) with forward[0] being newest sample
        HistoryBuffer<int> backward(5); // stores push_back(..) with backward[0] being the oldest sample

        // push {1,2,3,4,5,6} individually to both
        for (int i = 1; i <= 6; ++i) {
            forward.push_front(i);
            backward.push_back(i);
        }

        // expected content of forward:  [6,5,4,3,2]
        expect(eq(forward.size(), 5UZ));
        expect(eq(forward[0], 6));
        expect(eq(forward[1], 5));
        expect(eq(forward[4], 2));

        // expected content of backward: [2,3,4,5,6]
        expect(eq(backward.size(), 5UZ));
        expect(eq(backward[0], 2));
        expect(eq(backward[1], 3));
        expect(eq(backward[2], 4));
        expect(eq(backward[3], 5));
        expect(eq(backward[4], 6));

        // Bulk test:
        backward.reset();
        backward.push_back(std::vector<int>{10, 11, 12, 13, 14, 15, 16}); // push more than capacity:
        expect(eq(backward[0], 12));
        expect(eq(backward[4], 16));

        expect(throws<std::out_of_range>([&] { (void)backward.at(5); }));
    };

    "HistoryBuffer - resize test"_test = [] {
        using namespace boost::ut;
        using namespace gr;

        // Only for dynamic-extent
        HistoryBuffer<int> hb(5);
        for (int i = 1; i <= 5; ++i) {
            hb.push_front(i);
        }
        // now: [5,4,3,2,1]
        expect(eq(hb.size(), 5UZ));

        // resize to bigger capacity
        hb.resize(8);
        expect(eq(hb.capacity(), 8UZ));
        expect(eq(hb.size(), 5UZ));
        // index[0] should still be '5'
        expect(eq(hb[0], 5));

        // push more data
        for (int i = 6; i <= 10; ++i) {
            hb.push_front(i); // if we keep pushing
        }
        expect(eq(hb.size(), 8UZ)); // now full at 8
        expect(eq(hb[0], 10));      // newest => 10

        // shrink
        hb.resize(3);
        expect(eq(hb.capacity(), 3UZ));
        expect(eq(hb.size(), 3UZ));
        // we keep the "most recent" 3 => new index[0] should be 10 still, if it fits
        expect(eq(hb[0], 10));
    };

    "HistoryBuffer - resize with dirty mirror"_test = [] {
        auto equal = [](const auto& range1, const auto& range2) { return std::equal(range1.begin(), range1.end(), range2.begin(), range2.end()); };

        HistoryBuffer<int> hb(5);
        for (int i = 1; i <= 5; ++i) {
            hb.push_front(i); // lazy mirror: primary half only
        }
        // [5,4,3,2,1] — mirror is dirty

        // resize must sync mirror before copying
        hb.resize(8);
        expect(eq(hb.capacity(), 8UZ));
        expect(eq(hb.size(), 5UZ));

        // verify data survived the resize via iteration (which reads from mirror)
        expect(equal(std::vector(hb.begin(), hb.end()), std::vector{5, 4, 3, 2, 1}));

        // verify push_front still works after resize
        hb.push_front(6);
        expect(eq(hb[0], 6));
        expect(equal(std::vector(hb.begin(), hb.end()), std::vector{6, 5, 4, 3, 2, 1}));
    };

    "HistoryBuffer - front/back test"_test = [] {
        HistoryBuffer<int> hb(5);
        expect(eq(hb.empty(), true));

        for (int i = 1; i <= 6; ++i) {
            hb.push_front(i);
        }
        // final ring => [6,5,4,3,2]
        expect(eq(hb.front(), 6)) << "front == [0] => newest sample in push_back orientation";
        expect(eq(hb.back(), 2)) << "back == [size-1] => oldest sample";

        hb.reset();
        for (int i = 1; i <= 6; ++i) {
            hb.push_back(i);
        }
        // final ring => [2,3,4,5,6] in logical terms
        expect(eq(hb.front(), 2)) << "front == [0] => oldest sample in push_front orientation";
        expect(eq(hb.back(), 6)) << "back == [size-1] => newest sample";
    };

    "HistoryBuffer - pop_front/pop_back"_test = [] {
        using namespace boost::ut;
        using namespace gr;

        HistoryBuffer<int> hb(5);
        for (int i = 1; i <= 5; ++i) { // push_back => newest @ [0]
            hb.push_front(i);          // final ring => [5,4,3,2,1]
        }
        expect(eq(hb.size(), 5UZ));
        expect(eq(hb[0], 5));
        expect(eq(hb[4], 1));

        // pop_front => removes [0] => was '5'
        hb.pop_front();
        expect(eq(hb.size(), 4UZ));
        expect(eq(hb[0], 4)); // now ring => [4,3,2,1]

        // pop_back => removes [size()-1] => was '1'
        hb.pop_back();
        expect(eq(hb.size(), 3UZ));
        expect(eq(hb[0], 4)); // ring => [4,3,2]
        expect(eq(hb[2], 2));

        // test emptiness
        hb.pop_front(); // remove '4' => size=2
        hb.pop_front(); // remove '3' => size=1
        hb.pop_back();  // remove '2' => size=0
        expect(eq(hb.size(), 0UZ));
        expect(throws<std::out_of_range>([&] { hb.pop_back(); }));
        expect(throws<std::out_of_range>([&] { hb.pop_front(); }));

        // test push_front orientation
        HistoryBuffer<int> hb2(5);
        for (int i = 1; i <= 5; ++i) {
            hb2.push_back(i); // final ring => [1,2,3,4,5] logically
        }
        expect(eq(hb2[0], 1));
        hb2.pop_front(); // remove '1'
        expect(eq(hb2[0], 2));
        hb2.pop_back(); // remove '5'
        expect(eq(hb2[hb2.size() - 1], 4));
    };
};

template<std::size_t N = 46UZ>
struct NonPowerOfTwoStruct {
    static_assert(!std::has_single_bit(N));
    std::array<std::uint8_t, N> data;

    bool operator==(const NonPowerOfTwoStruct& other) const { return data == other.data; }

    static NonPowerOfTwoStruct make(int value) {
        NonPowerOfTwoStruct result;
        std::uint8_t        byte_value = static_cast<uint8_t>(value % 256);
        std::fill(result.data.begin(), result.data.end(), byte_value);
        return result;
    }

    int getValue() const { return static_cast<int>(data[0]); }
};

const boost::ut::suite<"non power of two"> _nonPo2 = [] {
    using namespace boost::ut;

    "non-power-of-2 buffer size bug with mmap alignment"_test = [] {
        // test with a 46-byte struct that will cause mmap page alignment issues
        using value_type = NonPowerOfTwoStruct<46UZ>;
        using TestBuffer = gr::CircularBuffer<value_type>;

        // Request 256 elements (power of 2)
        // 251 * 46 = 11'546 bytes (NOT power of 2)
        // after page alignment (4096-byte pages): 94'208 bytes (or 2048 elements of T)
        // 94'208 bytes / 4096 = 23 (x2) pages
        constexpr std::size_t requested_elements = 251UZ;

        auto buffer = TestBuffer(requested_elements);
        auto writer = buffer.new_writer();
        auto reader = buffer.new_reader();

        expect(!std::has_single_bit(requested_elements * sizeof(TestBuffer::value_type))) << std::format("requested_elements = {} should not be power-of-two", requested_elements);
        expect(ge(buffer.size(), requested_elements)) << std::format("requested {} elements, got {}", requested_elements, buffer.size());
#ifdef HAS_POSIX_MAP_INTERFACE
        expect(std::has_single_bit(buffer.size())) << std::format("requested {} elements, got {} (not power of two)", requested_elements, buffer.size());
#endif

        // test wraparound behavior - this will fail with incorrect index calculation
        const std::size_t test_count = buffer.size() * 2; // Test wraparound

        // write data in chunks
        std::size_t written = 0UZ;
        while (written < test_count) {
            const std::size_t chunk_size = std::min(32UZ, test_count - written);

            auto write_span = writer.tryReserve(chunk_size);
            if (write_span.size() == 0) {
                // read some data to make space
                auto read_span = reader.get();
                if (read_span.size() > 0) {
                    // verify data integrity
                    for (std::size_t i = 0; i < read_span.size(); ++i) {
                        int expected_value = static_cast<int>((written - reader.available() + i) % 256);
                        int actual_value   = read_span[i].getValue();
                        expect(eq(actual_value, expected_value)) << std::format("Data corruption at read index {}: expected {}, got {}", i, expected_value, actual_value);
                        if (actual_value != expected_value) {
                            break;
                        }
                    }
                    std::ignore = read_span.consume(read_span.size());
                }
                continue;
            }

            // write test pattern
            for (std::size_t i = 0; i < write_span.size(); ++i) {
                write_span[i] = value_type::make(static_cast<int>((written + i) % 256));
            }
            write_span.publish(write_span.size());
            written += write_span.size();
        }

        // read remaining data and verify
        while (reader.available() > 0) {
            auto read_span = reader.get();
            for (std::size_t i = 0; i < read_span.size(); ++i) {
                int expected_value = static_cast<int>((written - reader.available() + i) % 256);
                int actual_value   = read_span[i].getValue();
                expect(eq(actual_value, expected_value)) << std::format("Final read - data corruption at index {}: expected {}, got {}", i, expected_value, actual_value);
                if (actual_value != expected_value) {
                    break;
                }
            }
            std::ignore = read_span.consume(read_span.size());
        }
    };
};

namespace {
using boost::ut::eq;
using boost::ut::expect;
using boost::ut::ge;

template<typename Writer>
void writerJob(Writer& w, std::size_t wid, std::size_t total, std::span<const std::size_t> quanta) {
    std::size_t produced = 0, q = 0;
    while (produced < total) {
        const auto want = std::min(quanta[q % quanta.size()], total - produced);
        auto       span = w.template tryReserve<gr::SpanReleasePolicy::ProcessAll>(want);
        if (span.size() == 0) {
            ++q;
            continue;
        }
        constexpr unsigned kSeqBits = 48u;
        for (std::size_t i = 0; i < span.size(); ++i) {
            const std::uint64_t packed = (std::uint64_t{wid} << kSeqBits) | (produced + i);
            span[i]                    = static_cast<std::int64_t>(packed);
        }
        span.publish(span.size());
        produced += span.size();
        ++q;
    }
}

void checkReader(auto& r, std::size_t writers, std::size_t per_writer) {
    std::vector<std::size_t> next(writers, 0);
    const std::size_t        total = writers * per_writer;
    std::size_t              read  = 0;
    while (read < total) {
        auto in = r.get(r.available());
        for (auto v : in) {
            const auto u = static_cast<std::uint64_t>(v);

            constexpr std::uint64_t kSeqBits = 48u;
            constexpr std::uint64_t kSeqMask = (std::uint64_t{1} << kSeqBits) - 1;
            const std::uint64_t     u64      = u;
            const std::uint64_t     seq64    = (u64 & kSeqMask);
            const std::size_t       wid32    = (u64 >> kSeqBits);
            expect(ge(wid32, 0UZ) and ge(writers, wid32 + 1));
            expect(eq(seq64, next[wid32]));
            ++next[wid32];
            ++read;
        }
        expect(in.consume(in.size()));
    }
    for (std::size_t i = 0; i < writers; ++i) {
        expect(eq(next[i], per_writer));
    }
}
} // anonymous namespace

const boost::ut::suite<"MultiProducerStrategy"> _multiProducerStrategy1 = [] {
    using namespace boost::ut;
    using gr::CircularBuffer;
    using gr::ProducerType;

    "MultiProducerStrategy - non-power_of-two wrap"_test = [] {
        using Buffer                    = CircularBuffer<std::int64_t, std::dynamic_extent, ProducerType::Multi>;
        constexpr std::size_t kWriters  = 4UZ;
        constexpr std::size_t perWriter = 4000UZ;
        constexpr std::size_t cap       = 1500UZ; // deliberately non-power-of-two
        Buffer                buf(cap);
        auto                  reader = buf.new_reader();

        using Writer = decltype(buf.new_writer());
        std::vector<Writer> writers;
        writers.reserve(kWriters);
        for (std::size_t i = 0UZ; i < kWriters; ++i) {
            writers.emplace_back(buf.new_writer()); // moves
        }

        const std::array<std::size_t, 6UZ> quanta{1UZ, 2UZ, 3UZ, 5UZ, 7UZ, 11UZ};

        std::vector<std::thread> threads;
        for (std::size_t wid = 0UZ; wid < kWriters; ++wid) {
            threads.emplace_back(writerJob<decltype(writers[wid])>, std::ref(writers[wid]), wid, perWriter, std::span(quanta));
        }

        checkReader(reader, kWriters, perWriter);

        for (auto& t : threads) {
            t.join();
        }
    };
};

const boost::ut::suite<"SingleProducerStrategy"> _singleProducerStrategy = [] {
    using namespace boost::ut;
    using gr::CircularBuffer;
    using gr::ProducerType;

    "single - non-power-of-two wrap + partial publish + monotonic cursor"_test = [] {
        using namespace boost::ut;
        using gr::ProducerType;
        using Buffer                 = gr::CircularBuffer<int, std::dynamic_extent, ProducerType::Single>;
        constexpr std::size_t reqCap = 750; // non-power-of two
        Buffer                buf(reqCap, std::pmr::polymorphic_allocator<int>{});

        expect(ge(buf.size(), reqCap));
        expect(!std::has_single_bit(buf.size()));

        auto writer = buf.new_writer();
        auto reader = buf.new_reader();

        const auto c0 = buf.cursor_sequence().value();

        { // partial publish is allowed for Single
            auto s = writer.tryReserve(16);
            expect(eq(s.size(), 16UZ));
            for (std::size_t i = 0; i < 10; ++i) {
                s[i] = int(i);
            }
            s.publish(10);
        }
        const auto c1 = buf.cursor_sequence().value();
        expect(eq(c0 + 10, c1));

        // Produce past one wrap; drain when full
        std::size_t       produced = 0, consumed_total = 0;
        bool              backpressured = false;
        const std::size_t target        = buf.size() + 32;

        while (produced < target) {
            auto s = writer.template tryReserve<gr::SpanReleasePolicy::ProcessAll>(8);
            if (s.empty()) {
                backpressured = true;
                auto n        = std::min<std::size_t>(reader.available(), 64);
                if (n) {
                    auto in = reader.get(n);
                    consumed_total += in.size();
                    expect(in.consume(in.size()));
                }
                continue;
            }
            std::iota(s.begin(), s.end(), int(produced));
            s.publish(s.size());
            produced += s.size();
        }

        // final drain
        while (reader.available()) {
            auto in = reader.get(reader.available());
            consumed_total += in.size();
            expect(in.consume(in.size()));
        }

        const auto        c2              = buf.cursor_sequence().value();
        const std::size_t published_total = (c2 - c0); // exactly what we made visible

        expect(backpressured) << "writer should have hit a full ring at least once";
        expect(ge(c2 - c1, buf.size())) << "writer advanced by >= capacity → crossed wrap";
        expect(eq(consumed_total, published_total)) << "reader consumed everything published";
    };
};

const boost::ut::suite<"CursorCacheStaleness"> _cursorCacheTests = [] {
    using namespace boost::ut;
    using gr::CircularBuffer;
    using gr::ProducerType;
    using gr::SpanReleasePolicy;

    auto writeAndPublish = [](auto& writer, std::size_t n, int fillValue = 0) {
        auto span = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(n);
        if (!span.empty()) {
            std::iota(span.begin(), span.end(), fillValue);
            span.publish(n);
        }
        return !span.empty();
    };

    "reader removed mid-stream - producer must recover capacity"_test = [&] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Single>;
        Buffer buf(1024);
        auto   writer  = buf.new_writer();
        auto   reader1 = buf.new_reader();

        const std::size_t cap = buf.size();

        expect(writeAndPublish(writer, cap));

        // reader1 consumes half
        {
            auto in = reader1.get(cap / 2);
            expect(in.consume(cap / 2));
        }

        {
            // add reader2 at publish cursor (past all published data), then immediately remove
            auto reader2 = buf.new_reader();
            expect(eq(reader2.available(), 0UZ));
        }

        // capacity should reflect only reader1 (half consumed)
        expect(eq(writer.available(), cap / 2)) << "stale cache after reader removal";

        // reader1 consumes the rest
        {
            auto in = reader1.get(cap / 2);
            expect(in.consume(cap / 2));
        }

        expect(eq(writer.available(), cap)) << "full capacity not restored after drain";
    };

    // the multi-producer claim keeps the reader minimum in a cache that available() recomputes, so neither test
    // below may ask for the capacity between the change of the reader set and the claim it must gate
    "multi producer - a reader added mid-stream must keep the lagging reader's samples"_test = [] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Multi>;
        Buffer buf(1024);
        auto   writer     = buf.new_writer();
        auto   readerSlow = buf.new_reader();
        auto   readerFast = buf.new_reader();

        const std::size_t cap  = buf.size();
        const std::size_t nLag = 8UZ;

        {
            auto span = writer.tryReserve<SpanReleasePolicy::ProcessAll>(nLag);
            expect(eq(span.size(), nLag)) << "the first claim must fit";
            std::iota(span.begin(), span.end(), 0);
            span.publish(span.size());
        }
        {
            auto in = readerFast.get(nLag);
            expect(in.consume(nLag));
        }

        auto readerNew = buf.new_reader(); // attaches at the publish cursor, nLag ahead of the lagging reader

        bool overClaimed = false;
        {
            auto span   = writer.tryReserve<SpanReleasePolicy::ProcessAll>(cap - nLag + 1UZ);
            overClaimed = !span.empty();
            if (overClaimed) {
                std::fill(span.begin(), span.end(), -1);
                span.publish(span.size());
            }
        }
        expect(!overClaimed) << "claimed into the lagging reader's unread samples";

        {
            auto span = writer.tryReserve<SpanReleasePolicy::ProcessAll>(cap - nLag);
            expect(eq(span.size(), cap - nLag)) << "the slots the lagging reader does not hold must stay claimable";
            std::fill(span.begin(), span.end(), -2);
            span.publish(span.size());
        }

        auto in = readerSlow.get(nLag);
        expect(eq(in.size(), nLag));
        for (std::size_t i = 0UZ; i < in.size(); ++i) {
            expect(eq(in[i], static_cast<int>(i))) << "unread sample " << i << " was overwritten";
        }
        expect(in.consume(in.size()));
    };

    "multi producer - a reader removed mid-stream must keep the lagging reader's samples"_test = [] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Multi>;
        Buffer buf(1024);
        auto   writer     = buf.new_writer();
        auto   readerSlow = buf.new_reader();

        const std::size_t cap  = buf.size();
        const std::size_t nLag = 8UZ;

        {
            auto readerTemp = buf.new_reader();
            {
                auto span = writer.tryReserve<SpanReleasePolicy::ProcessAll>(nLag);
                expect(eq(span.size(), nLag)) << "the first claim must fit";
                std::iota(span.begin(), span.end(), 0);
                span.publish(span.size());
            }
            {
                auto in = readerTemp.get(nLag);
                expect(in.consume(nLag));
            }
        }

        bool overClaimed = false;
        {
            auto span   = writer.tryReserve<SpanReleasePolicy::ProcessAll>(cap - nLag + 1UZ);
            overClaimed = !span.empty();
            if (overClaimed) {
                std::fill(span.begin(), span.end(), -1);
                span.publish(span.size());
            }
        }
        expect(!overClaimed) << "claimed into the lagging reader's unread samples";

        auto in = readerSlow.get(nLag);
        expect(eq(in.size(), nLag));
        for (std::size_t i = 0UZ; i < in.size(); ++i) {
            expect(eq(in[i], static_cast<int>(i))) << "unread sample " << i << " was overwritten";
        }
        expect(in.consume(in.size()));
    };

    "interleaved small writes and partial consumes"_test = [] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Single>;
        Buffer buf(1024);
        auto   writer = buf.new_writer();
        auto   reader = buf.new_reader();

        const std::size_t cap        = buf.size();
        std::size_t       produced   = 0;
        std::size_t       consumed   = 0;
        const std::size_t target     = cap * 100;
        std::size_t       stallCount = 0;

        while (produced < target) {
            // try to produce one sample
            bool wrote = false;
            {
                auto span = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(1);
                if (!span.empty()) {
                    span[0] = static_cast<int>(produced);
                    span.publish(1);
                    ++produced;
                    stallCount = 0;
                    wrote      = true;
                } else {
                    ++stallCount;
                    if (stallCount > cap + 10) {
                        expect(false) << "producer stalled for " << stallCount << " iterations (livelock)";
                        break;
                    }
                }
            } // span destructed — publish committed

            // consume one sample: every 2nd successful write, or always when stalled
            const bool shouldConsume = !wrote || (produced % 2 == 0);
            if (shouldConsume && reader.available() > 0) {
                auto in = reader.get(1);
                expect(eq(in[0], static_cast<int>(consumed)));
                expect(in.consume(1));
                ++consumed;
            }
        }

        // final drain
        while (reader.available() > 0) {
            auto in = reader.get(reader.available());
            consumed += in.size();
            expect(in.consume(in.size()));
        }

        expect(eq(consumed, produced)) << "data lost or duplicated";
    };
};

const boost::ut::suite<"WrapAroundAndEdgeCases"> _wrapAroundTests = [] {
    using namespace boost::ut;
    using gr::CircularBuffer;
    using gr::ProducerType;
    using gr::SpanReleasePolicy;

    auto writeAndPublish = [](auto& writer, std::size_t n, int fillValue = 0) {
        auto span = writer.template tryReserve<SpanReleasePolicy::ProcessAll>(n);
        if (!span.empty()) {
            std::iota(span.begin(), span.end(), fillValue);
            span.publish(n);
        }
        return !span.empty();
    };

    auto consumeAll = [](auto& reader, std::size_t n) {
        auto in = reader.get(n);
        return in.consume(n);
    };

    "single producer - reader added during active streaming does not lose data"_test = [&] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Single>;
        Buffer buf(1024);
        auto   writer  = buf.new_writer();
        auto   reader1 = buf.new_reader();

        const std::size_t cap = buf.size();

        // run 10 cycles with reader1 only
        for (int i = 0; i < 10; ++i) {
            expect(writeAndPublish(writer, cap, i * static_cast<int>(cap)));
            expect(consumeAll(reader1, cap));
        }

        // add reader2 mid-stream
        auto reader2 = buf.new_reader();

        // write another batch — both readers should see it
        expect(writeAndPublish(writer, cap, 9999));

        // reader1 consumes, reader2 does not → writer should be blocked
        expect(consumeAll(reader1, cap));
        expect(eq(writer.available(), 0UZ)) << "writer should be blocked by reader2";

        // now reader2 consumes
        {
            auto in = reader2.get(cap);
            expect(eq(in[0], 9999)) << "reader2 sees wrong data";
            expect(in.consume(cap));
        }

        expect(eq(writer.available(), cap)) << "writer not unblocked after both readers consumed";

        // continue streaming with 2 readers — 10 more cycles
        for (int i = 0; i < 10; ++i) {
            expect(writeAndPublish(writer, cap, i * 100));
            expect(consumeAll(reader1, cap));
            expect(consumeAll(reader2, cap));
        }

        expect(eq(writer.available(), cap));
    };

    "single producer - three readers at different consume rates"_test = [&] {
        using Buffer = CircularBuffer<int, std::dynamic_extent, ProducerType::Single>;
        Buffer buf(1024);
        auto   writer  = buf.new_writer();
        auto   reader1 = buf.new_reader();
        auto   reader2 = buf.new_reader();
        auto   reader3 = buf.new_reader();

        const std::size_t cap   = buf.size();
        const std::size_t chunk = cap / 4;

        // write one chunk
        expect(writeAndPublish(writer, chunk, 0));

        // reader1 consumes all, reader2 consumes half, reader3 consumes nothing
        expect(consumeAll(reader1, chunk));
        expect(consumeAll(reader2, chunk / 2));

        // writer available should be limited by reader3 (consumed 0)
        expect(eq(writer.available(), cap - chunk)) << "writer not blocked by slowest reader";

        // reader3 consumes its chunk
        expect(consumeAll(reader3, chunk));

        // writer available limited by reader2 (consumed only half)
        expect(eq(writer.available(), cap - chunk / 2)) << "writer not tracking reader2 correctly";

        // reader2 catches up
        expect(consumeAll(reader2, chunk / 2));
        expect(eq(writer.available(), cap)) << "capacity not restored after all readers caught up";
    };
};

const boost::ut::suite<"CircularBuffer::Writer::resource"> writerResourceTests = [] {
    using namespace boost::ut;

    "Writer::resource returns custom resource when provided"_test = [] {
        std::array<std::byte, 1 << 20>      arena{};
        std::pmr::monotonic_buffer_resource customResource(arena.data(), arena.size(), std::pmr::null_memory_resource());

        gr::CircularBuffer<float> buffer(1024, std::pmr::polymorphic_allocator<float>(&customResource));
        auto                      writer = buffer.new_writer();
        expect(eq(writer.resource(), static_cast<std::pmr::memory_resource*>(&customResource)));
    };
};
