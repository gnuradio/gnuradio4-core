#ifndef GNURADIO_CIRCULARBUFFER_HPP
#define GNURADIO_CIRCULARBUFFER_HPP

#if defined(_LIBCPP_VERSION) and _LIBCPP_VERSION < 16000
#include <experimental/memory_resource>

namespace std::pmr {
using memory_resource = std::experimental::pmr::memory_resource;
template<typename T>
using polymorphic_allocator = std::experimental::pmr::polymorphic_allocator<T>;
} // namespace std::pmr
#else
#include <memory_resource>
#endif
#include <algorithm>
#include <bit>
#include <cassert> // to assert if compiled for debugging
#include <cstring>
#include <functional>
#include <numeric>
#include <ranges>
#include <span>
#include <stdexcept>
#include <system_error>

#include <format>

// header for creating/opening or POSIX shared memory objects
#include <cerrno>
#include <fcntl.h>
#if defined __has_include && not __EMSCRIPTEN__
#if __has_include(<sys/mman.h>) && __has_include(<sys/stat.h>) && __has_include(<unistd.h>) && __has_include(<sys/syscall.h>)
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#ifdef __NR_memfd_create
namespace gr {
inline constexpr bool has_posix_mmap_interface = true;
}

#define HAS_POSIX_MAP_INTERFACE
#else
namespace gr {
inline constexpr bool has_posix_mmap_interface = false;
}
#endif
#else // #if defined __has_include -- required for portability
namespace gr {
inline constexpr bool has_posix_mmap_interface = false;
}
#endif

#include "Buffer.hpp"
#include "ClaimStrategy.hpp"
#include "Sequence.hpp"
#include "SharedState.hpp"
#include "WaitStrategy.hpp"

namespace gr {

namespace util {
constexpr std::size_t round_up(std::size_t num_to_round, std::size_t multiple) noexcept {
    if (multiple == 0) {
        return num_to_round;
    }
    const auto remainder = num_to_round % multiple;
    if (remainder == 0) {
        return num_to_round;
    }
    return num_to_round + multiple - remainder;
}
} // namespace util

/**
 * @brief a memory resource for the storage of a CircularBuffer: an allocation of n bytes maps 2n bytes of address
 * space, and byte n + i is byte i
 *
 * A ring of trivially copyable elements on such a resource copies no sample at its end. Any other element, such as a
 * std::string or a Message, can hold its own address and is not sound at two addresses: on a host-accessible resource
 * its ring allocates twice its size and copies at its end, as on any other resource. Each ring makes one allocation of
 * n bytes, n a multiple of granularity() and of the element size, and deallocates it with the same n. Its size is
 * rounded up to that multiple.
 *
 * When isHostAccessible() returns false, the 2n bytes need only be addresses: the ring constructs, reads, writes and
 * destroys no element, and its spans carry the addresses for code that can reach the memory, such as a device's
 * kernels. The blocks at both ends of such a ring reach the memory themselves. A compute domain gives such a
 * resource only to an edge between two ports of another domain, such as PortIn<float, GPU>. One between two ports of the
 * CPU domain keeps its default. A resource that the edge itself names is used as named: the author of the graph keeps
 * host blocks off that edge, and core does not check them. The scheduler primes a feedback loop by writing default
 * samples on the host into the ring that closes it. When that ring is not host-accessible, the start fails with an
 * error. The resource serves rings only and is not a general allocator. Examples are shared memory, huge pages and the
 * memory of a device.
 *
 * The resource outlives every ring on it. A static object can hold a ring until the program ends, and a resource for
 * such a ring is never destroyed.
 *
 * The destructor is defined in the library gnuradio-shared-state, which emits the type information of the class once
 * for the whole program. A ring recognizes a resource that another shared object defines, a loaded plugin included.
 */
struct GNURADIO_EXPORT MirroredMemoryResource : std::pmr::memory_resource {
    ~MirroredMemoryResource() override;

    [[nodiscard]] virtual std::size_t granularity() const noexcept = 0; // bytes
    [[nodiscard]] virtual bool        isHostAccessible() const noexcept { return true; }
};

class double_mapped_memory_resource : public MirroredMemoryResource {
    [[nodiscard]] void* do_allocate(const std::size_t required_size, std::size_t alignment) override {
        // the 2nd double mapped memory call mmap may fail and/or return an unsuitable return address which is unavoidable
        // this workaround retries to get a more favourable allocation up to three times before it throws the regular exception
        for (int retry_attempt = 0; retry_attempt < 3; retry_attempt++) {
            try {
                return do_allocate_internal(required_size, alignment);
            } catch (const std::system_error& e) { // explicitly caught for retry
                std::print("system-error: allocation failed (VERY RARE) '{}' - will retry, attempt: {}\n", e.what(), retry_attempt);
            } catch (const std::invalid_argument& e) { // explicitly caught for retry
                std::print("invalid_argument: allocation failed (VERY RARE) '{}' - will retry, attempt: {}\n", e.what(), retry_attempt);
            }
        }
        return do_allocate_internal(required_size, alignment);
    }
#ifdef HAS_POSIX_MAP_INTERFACE
    [[nodiscard]] static void* do_allocate_internal(const std::size_t required_size, std::size_t alignment) { // NOSONAR

        const std::size_t size = 2 * required_size;
        if (size % static_cast<std::size_t>(getpagesize()) != 0LU) {
            throw std::invalid_argument(std::format("incompatible buffer-byte-size: {} -> {} alignment: {} vs. page size: {}", required_size, size, alignment, getpagesize()));
        }
        const std::size_t size_half = size / 2;

        const auto buffer_name  = std::format("/double_mapped_memory_resource-{}-{}-{}", getpid(), size, detail::doubleMappedBufferCount().fetch_add(1UZ));
        const auto memfd_create = [name = buffer_name.c_str()](unsigned int flags) { return syscall(__NR_memfd_create, name, flags); };
        auto       shm_fd       = static_cast<int>(memfd_create(0));
        if (shm_fd < 0) {
            throw std::system_error(errno, std::system_category(), std::format("{} - memfd_create error {}: {}", buffer_name, errno, strerror(errno)));
        }

        if (ftruncate(shm_fd, static_cast<off_t>(size)) == -1) {
            std::error_code errorCode(errno, std::system_category());
            close(shm_fd);
            throw std::system_error(errorCode, std::format("{} - ftruncate {}: {}", buffer_name, errno, strerror(errno)));
        }

        void* first_copy = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, static_cast<off_t>(0));
        if (first_copy == MAP_FAILED) {
            std::error_code errorCode(errno, std::system_category());
            close(shm_fd);
            throw std::system_error(errorCode, std::format("{} - failed munmap for first half {}: {}", buffer_name, errno, strerror(errno)));
        }

        // unmap the 2nd half
        if (munmap(static_cast<char*>(first_copy) + size_half, size_half) == -1) {
            std::error_code errorCode(errno, std::system_category());
            close(shm_fd);
            throw std::system_error(errorCode, std::format("{} - failed munmap for second half {}: {}", buffer_name, errno, strerror(errno)));
        }

        // Map the first half into the now available hole.
        // Note that the second_copy_addr mmap argument is only a hint and mmap might place the
        // mapping somewhere else: "If addr is not NULL, then the kernel takes it as  a hint about
        // where to place the mapping". The returned pointer therefore must equal second_copy_addr
        // for our contiguous mapping to work as intended.
        void* second_copy_addr = static_cast<char*>(first_copy) + size_half;
        if (const void* result = mmap(second_copy_addr, size_half, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, static_cast<off_t>(0)); result != second_copy_addr) {
            std::error_code errorCode(errno, std::system_category());
            close(shm_fd);
            if (result == MAP_FAILED) {
                throw std::system_error(errorCode, std::format("{} - failed mmap for second copy {}: {}", buffer_name, errno, strerror(errno)));
            } else {
                ptrdiff_t diff2 = static_cast<const char*>(result) - static_cast<char*>(second_copy_addr);
                ptrdiff_t diff1 = static_cast<const char*>(result) - static_cast<char*>(first_copy);
                throw std::system_error(errorCode, std::format("{} - failed mmap for second copy: mismatching address -- result {} first_copy {} second_copy_addr {} - diff result-2nd {} diff result-1st {} size {}", buffer_name, gr::ptr(result), gr::ptr(first_copy), gr::ptr(second_copy_addr), diff2, diff1, 2 * size_half));
            }
        }

        close(shm_fd); // file-descriptor is no longer needed. The mapping is retained.
        return first_copy;
    }
#else
    [[nodiscard]] static void* do_allocate_internal(const std::size_t, std::size_t) { // NOSONAR
        throw std::invalid_argument("OS does not provide POSIX interface for mmap(...) and munmao(...)");
        // static_assert(false, "OS does not provide POSIX interface for mmap(...) and munmao(...)");
    }
#endif

#ifdef HAS_POSIX_MAP_INTERFACE
    void do_deallocate(void* p, std::size_t size, std::size_t alignment) override { // NOSONAR

        const std::size_t mapped_size = 2 * size; // do_allocate_internal maps the requested size twice: the buffer and the mirror behind it
        if (munmap(p, mapped_size) == -1) {
            throw std::system_error(errno, std::system_category(), std::format("double_mapped_memory_resource::do_deallocate(void*, {}, {}) - munmap(..) failed", size, alignment));
        }
    }
#else
    void do_deallocate(void*, std::size_t, size_t) override {}
#endif

    [[nodiscard]] bool do_is_equal(const memory_resource& other) const noexcept override { return this == &other; }

public:
#ifdef HAS_POSIX_MAP_INTERFACE
    [[nodiscard]] std::size_t granularity() const noexcept override { return static_cast<std::size_t>(getpagesize()); }
#else
    [[nodiscard]] std::size_t granularity() const noexcept override { return 1UZ; }
#endif

    static inline double_mapped_memory_resource* defaultAllocator() { return detail::defaultDoubleMappedResource(); }

    template<typename T>
    static inline std::pmr::polymorphic_allocator<T> allocator() {
        return std::pmr::polymorphic_allocator<T>(gr::double_mapped_memory_resource::defaultAllocator());
    }
};

/*
 * The enum determines how to handle samples if consume() or publish() was not called by the user in `processBulk` function.
 */
enum class SpanReleasePolicy {
    Terminate,  //  terminates the program
    ProcessAll, // consume/publish all samples
    ProcessNone // consume/publish zero samples
};

/*
 * The enum specifies whether to use the blocking reserve() method or the non-blocking tryReserve() method
 */
enum class WriterSpanReservePolicy {
    Reserve,    // use blocking reserve() method
    TryReserve, // use non-blocking tryReserve() method
};

/**
 * @brief circular buffer implementation using double-mapped memory allocations
 * where the first SIZE-ed buffer is mirrored directly its end to mimic wrap-around
 * free bulk memory access. The buffer keeps a list of indices (using 'Sequence')
 * to keep track of which parts can be tread-safely read and/or written
 *
 *                          wrap-around point
 *                                 |
 *                                 v
 *  | buffer segment #1 (original) | buffer segment #2 (copy of #1) |
 *  0                            SIZE                            2*SIZE
 *                      writeIndex
 *                          v
 *  wrap-free write access  |<-  N_1 < SIZE   ->|
 *
 *  readIndex < writeIndex-N_2
 *      v
 *      |<- N_2 < SIZE ->|
 *
 * N.B N_AVAILABLE := (SIZE + writeIndex - readIndex ) % SIZE
 *
 * citation: <find appropriate first and educational reference>
 *
 * This implementation provides single- as well as multi-producer/consumer buffer
 * combinations for thread-safe CPU-to-CPU data transfer (optionally) using either
 * a) the POSIX mmaped(..)/munmapped(..) MMU interface, if available, and/or
 * b) the guaranteed portable standard C/C++ (de-)allocators as a fall-back.
 *
 * for more details see
 */
template<typename T, std::size_t SIZE = std::dynamic_extent, ProducerType producerType = ProducerType::Single, WaitStrategyLike TWaitStrategy = SleepingWaitStrategy>
class CircularBuffer {
public:
    using value_type = T;
    using Allocator  = std::pmr::polymorphic_allocator<T>;
    using BufferType = CircularBuffer<T, SIZE, producerType, TWaitStrategy>;
    using ClaimType  = detail::producer_type_v<SIZE, producerType, TWaitStrategy>;

private:
    struct BufferImpl {
        Allocator                 _allocator{};
        const bool                _isMmapAllocated;
        const bool                _isHostAccessible;
        const std::size_t         _size;
        const std::size_t         _mask;
        const bool                _is_power_of_two;
        std::vector<T, Allocator> _data; // empty on a resource that is not host-accessible
        ClaimType                 _claimStrategy;
        T* const                  _slots; // the ring's storage: _data's, or raw slots of a resource that is not host-accessible. No member initialized after it can throw, and the slots cannot leak
        std::size_t               _reader_count{0UZ};
        std::size_t               _writer_count{0UZ};

        BufferImpl() = delete;
        BufferImpl(const std::size_t min_size, Allocator allocator) : BufferImpl(min_size, allocator, dynamic_cast<const MirroredMemoryResource*>(allocator.resource())) {}
        BufferImpl(const std::size_t min_size, Allocator allocator, const MirroredMemoryResource* mirror)
            : _allocator(allocator),                                                                           //
              _isMmapAllocated(needsNoCopy(mirror)),                                                           //
              _isHostAccessible(mirror == nullptr || mirror->isHostAccessible()),                              //
              _size(align_with_granularity(min_size, mirror ? mirror->granularity() : 0UZ)), _mask(_size - 1), //
              _is_power_of_two(std::has_single_bit(_size)),                                                    //
              _data(_isHostAccessible ? buffer_size(_size, _isMmapAllocated) : 0UZ, _allocator),               //
              _claimStrategy(ClaimType(_size)),                                                                //
              _slots(_isHostAccessible ? _data.data() : _allocator.allocate(_size)) {}

        ~BufferImpl() {
            if (!_isHostAccessible) {
                _allocator.deallocate(_slots, _size);
            }
        }

        BufferImpl(const BufferImpl&)            = delete;
        BufferImpl(BufferImpl&&)                 = delete;
        BufferImpl& operator=(const BufferImpl&) = delete;
        BufferImpl& operator=(BufferImpl&&)      = delete;

        [[nodiscard]] std::size_t calculateIndex(std::size_t cursor) const noexcept {
            if (_is_power_of_two) { // fast path: use bitwise AND for power-of-2 sizes
                return cursor & _mask;
            } else { // general case: use modulo for arbitrary sizes
                return cursor % _size;
            }
        }

        // on the host, an element that is not trivially copyable is not sound at two addresses, and its ring copies at the end
        static bool needsNoCopy(const MirroredMemoryResource* mirror) { return mirror != nullptr && (std::is_trivially_copyable_v<T> || !mirror->isHostAccessible()); }

        // granularity 0: any size
        constexpr static std::size_t align_with_granularity(std::size_t min_elems, std::size_t granularity) {
            if (granularity == 0UZ) {
                return min_elems;
            }
            // pick N elems so (N*sizeof(T)) % granularity == 0.
            const std::size_t element_size = sizeof(T);

            // use LCM to ensure both granularity alignment AND integral number of elements
            const std::size_t gcd_value        = std::gcd(granularity, element_size);
            const std::size_t lcm              = (granularity / gcd_value) * element_size;
            const std::size_t elements_per_lcm = lcm / element_size;

            // round up to nearest multiple of elements_per_lcm
            const std::size_t num_blocks = (min_elems + elements_per_lcm - 1) / elements_per_lcm;
            const std::size_t result     = num_blocks * elements_per_lcm;

            // Verify our constraints are met (for debugging)
            assert((result * element_size) % granularity == 0);

            return result;
        }

        static std::size_t buffer_size(const std::size_t size, bool isMmapAllocated) {
            // double-mmaped behaviour requires the different size/alloc strategy
            // i.e. the second buffer half may not default-constructed as it's identical to the first one
            // and would result in a double dealloc during the default destruction
            return isMmapAllocated ? size : 2 * size;
        }
    }; // struct BufferImpl

    template<typename U = T>
    class Writer;

    struct RefusedReservation {};

    template<typename U = T, SpanReleasePolicy policy = SpanReleasePolicy::ProcessNone>
    class WriterSpan {
        Writer<U>*           _parent    = nullptr;
        bool                 _isRefused = false;
        mutable std::span<T> _noSlots{};

        // the claim lives in the Writer and is shared by every span that holds it; a refused reservation holds none of it
        [[nodiscard]] constexpr std::span<T>& view() const noexcept { return _isRefused ? _noSlots : _parent->_internalSpan; }

    public:
        using element_type     = T;
        using value_type       = typename std::remove_cv_t<T>;
        using iterator         = typename std::span<T>::iterator;
        using reverse_iterator = typename std::span<T>::reverse_iterator;
        using pointer          = typename std::span<T>::reverse_iterator;

        explicit WriterSpan(Writer<U>* parent) noexcept : _parent(parent) { _parent->incInstanceCount(); };
        explicit WriterSpan(Writer<U>* parent, RefusedReservation) noexcept : _parent(parent), _isRefused(true) { _parent->incInstanceCount(); };
        explicit constexpr WriterSpan(Writer<U>* parent, std::size_t index, std::size_t sequence, std::size_t nSlotsToClaim) noexcept : _parent(parent) {
            _parent->_index        = index;
            _parent->_offset       = sequence - nSlotsToClaim;
            _parent->_internalSpan = std::span<T>(&_parent->_buffer->_slots[index], nSlotsToClaim);
            _parent->incInstanceCount();
        }
        WriterSpan(const WriterSpan& other) : _parent(other._parent), _isRefused(other._isRefused) { _parent->incInstanceCount(); }
        // no assignment: releasing the overwritten span's share of the claim is the destructor's job
        WriterSpan& operator=(const WriterSpan&) = delete;

        ~WriterSpan() {
            _parent->decInstanceCount();
            if (_isRefused) {
                return;
            }
            if (_parent->isLastInstance()) {
                if (!_parent->isPublishRequested()) {
                    if constexpr (spanReleasePolicy() == SpanReleasePolicy::Terminate) {
                        assert(false && "CircularBuffer::WriterSpan() - omitted publish() call for SpanReleasePolicy::Terminate");
                        std::abort();
                    } else if constexpr (spanReleasePolicy() == SpanReleasePolicy::ProcessAll) {
                        publish(_parent->_internalSpan.size()); // nothing published yet → publish all
                    } else if constexpr (spanReleasePolicy() == SpanReleasePolicy::ProcessNone) {
                        publish(0UZ);
                    }
                }

                if (!_parent->_buffer->_isMmapAllocated) {
                    const std::size_t size = _parent->_buffer->_size;

                    // mirror samples below/above the wrap point
                    const std::size_t nFirstHalf  = std::min(size - _parent->_index, _parent->_nRequestedSamplesToPublish);
                    const std::size_t nSecondHalf = _parent->_nRequestedSamplesToPublish - nFirstHalf;

                    auto* base = _parent->_buffer->_slots;

                    // A) copy the contiguous tail (in first half) to second half
                    //    [index, index+nFirstHalf) -> [index+size, index+size+nFirstHalf)
                    if constexpr (std::is_trivially_copyable_v<T>) {
                        std::memcpy(base + (_parent->_index + size), base + _parent->_index, nFirstHalf * sizeof(T));
                    } else {
                        std::copy_n(base + _parent->_index, nFirstHalf, base + (_parent->_index + size));
                    }

                    // B) mirror back the wrapped head we just wrote contiguously at
                    //    [size, size + nSecondHalf) down to [0, nSecondHalf)
                    if (nSecondHalf) {
                        if constexpr (std::is_trivially_copyable_v<T>) {
                            std::memcpy(base, base + size, nSecondHalf * sizeof(T));
                        } else {
                            std::copy_n(base + size, nSecondHalf, base);
                        }
                    }
                    gr::atomicThreadFence();
                }
                _parent->_buffer->_claimStrategy.publish(_parent->_offset, _parent->_nRequestedSamplesToPublish);
                _parent->_offset += _parent->_nRequestedSamplesToPublish;
#ifndef NDEBUG
                if constexpr (isMultiProducerStrategy()) {
                    if (!isFullyPublished()) {
                        std::print(stderr, "CircularBuffer::MultiWriter::WriterSpan() - did not publish {} samples\n", _parent->_internalSpan.size() - _parent->_nRequestedSamplesToPublish);
                        std::abort();
                    }

                } else {
                    if (!_parent->_internalSpan.empty() && !isPublishRequested()) {
                        std::print(stderr, "CircularBuffer::SingleWriter::WriterSpan() - omitted publish call for {} reserved samples\n", _parent->_internalSpan.size());
                        std::abort();
                    }
                }
#endif
                _parent->_nRequestedSamplesToPublish = 0;
                _parent->_internalSpan               = {};
            }
        }

        [[nodiscard]] constexpr static SpanReleasePolicy spanReleasePolicy() noexcept { return policy; }
        [[nodiscard]] constexpr std::size_t              nRequestedSamplesToPublish() const noexcept { return _parent->nRequestedSamplesToPublish(); }
        [[nodiscard]] constexpr bool                     isPublishRequested() const noexcept { return _parent->isPublishRequested(); }
        [[nodiscard]] constexpr bool                     isFullyPublished() const noexcept { return _parent->_internalSpan.size() == _parent->_nRequestedSamplesToPublish; }
        [[nodiscard]] constexpr static bool              isMultiProducerStrategy() noexcept { return std::is_base_of_v<MultiProducerStrategy<SIZE, TWaitStrategy>, ClaimType>; }
        [[nodiscard]] constexpr std::size_t              instanceCount() const noexcept { return _parent->instanceCount(); }

        [[nodiscard]] constexpr std::size_t      size() const noexcept { return view().size(); };
        [[nodiscard]] constexpr std::size_t      size_bytes() const noexcept { return size() * sizeof(T); };
        [[nodiscard]] constexpr bool             empty() const noexcept { return view().empty(); }
        [[nodiscard]] constexpr iterator         cbegin() const noexcept { return view().begin(); }
        [[nodiscard]] constexpr iterator         begin() const noexcept { return view().begin(); }
        [[nodiscard]] constexpr iterator         cend() const noexcept { return view().end(); }
        [[nodiscard]] constexpr iterator         end() const noexcept { return view().end(); }
        [[nodiscard]] constexpr reverse_iterator rbegin() const noexcept { return view().rbegin(); }
        [[nodiscard]] constexpr reverse_iterator rend() const noexcept { return view().rend(); }
        [[nodiscard]] constexpr T*               data() const noexcept { return view().data(); }
        T&                                       operator[](std::size_t i) const noexcept { return view()[i]; }
        T&                                       operator[](std::size_t i) noexcept { return view()[i]; }
        explicit(false) operator std::span<T>&() const noexcept { return view(); }
        explicit(false) operator std::span<T>&() noexcept { return view(); }

        // publishing fewer samples than reserved is allowed: the remainder is released back to the buffer.
        // publishing more would move the publish cursor past the claim and hand readers slots that were never
        // written, so an over-publish is clamped and reported.
        constexpr void publish(std::size_t nSamplesToPublish) noexcept {
            if (_isRefused) {
                return;
            }
            auto&             requested        = _parent->_nRequestedSamplesToPublish;
            const std::size_t alreadyRequested = (requested == Writer<U>::kNotPublished) ? 0UZ : requested;
            const std::size_t unpublished      = _parent->_internalSpan.size() - alreadyRequested;
            if (nSamplesToPublish > unpublished) [[unlikely]] {
                std::print(stderr, "CircularBuffer::WriterSpan::publish({}) exceeds the {} unpublished samples of a {}-sample reservation - clamped\n", nSamplesToPublish, unpublished, _parent->_internalSpan.size());
                nSamplesToPublish = unpublished;
            }
            requested = alreadyRequested + nSamplesToPublish;
        }
    }; // class WriterSpan

    static_assert(WriterSpanLike<WriterSpan<T>>);

    template<typename U>
    class Writer {
        friend class WriterSpan<U, SpanReleasePolicy::Terminate>;
        friend class WriterSpan<U, SpanReleasePolicy::ProcessAll>;
        friend class WriterSpan<U, SpanReleasePolicy::ProcessNone>;

        using BufferTypeLocal = std::shared_ptr<BufferImpl>;

        static constexpr std::size_t kNotPublished = std::numeric_limits<std::size_t>::max(); // sentinel: publish() not yet called

        BufferTypeLocal _buffer; // controls buffer life-cycle, the rest are cache optimisations

        // doesn't have to be atomic because this writer is accessed (by design) always by the same thread.
        // These are the parameters for WriterSpan, only one WriterSpan can be reserved per writer
        std::size_t                         _nRequestedSamplesToPublish{0UZ}; // kNotPublished = not yet called; else accumulated count
        std::size_t                         _index{0UZ};
        std::size_t                         _offset{0UZ};
        std::span<T>                        _internalSpan{};     // internal span is managed by Writer and is shared across all WriterSpans reserved by this Writer
        std::size_t                         _instanceCount{0UZ}; // tracks live WriterSpan copies (needed by invokeProcessBulk)
        constexpr void                      incInstanceCount() noexcept { _instanceCount++; }
        constexpr void                      decInstanceCount() noexcept { _instanceCount--; }
        [[nodiscard]] constexpr bool        isLastInstance() const noexcept { return _instanceCount == 0; }
        [[nodiscard]] constexpr std::size_t instanceCount() const noexcept { return _instanceCount; }

    public:
        Writer() = delete;
        explicit Writer(std::shared_ptr<BufferImpl> buffer) noexcept : _buffer(std::move(buffer)) { atomic_ref(_buffer->_writer_count).fetch_add(1UZ); };

        Writer(Writer&& other) noexcept
            : _buffer(std::move(other._buffer)),                                                  //
              _nRequestedSamplesToPublish(std::exchange(other._nRequestedSamplesToPublish, 0UZ)), //
              _index(std::exchange(other._index, 0UZ)),                                           //
              _offset(std::exchange(other._offset, 0)),                                           //
              _internalSpan(std::exchange(other._internalSpan, std::span<T>{})) {};

        Writer(const Writer&)            = delete;
        Writer& operator=(const Writer&) = delete;

        Writer& operator=(Writer&& tmp) noexcept {
            std::swap(_buffer, tmp._buffer);
            std::swap(_nRequestedSamplesToPublish, tmp._nRequestedSamplesToPublish);
            std::swap(_index, tmp._index);
            std::swap(_offset, tmp._offset);
            std::swap(_internalSpan, tmp._internalSpan);

            return *this;
        }

        ~Writer() {
            if (_buffer) {
                gr::atomic_ref(_buffer->_writer_count).fetch_sub(1UZ);
            }
        }

        [[nodiscard]] constexpr BufferType buffer() const noexcept { return CircularBuffer(_buffer); };

        [[nodiscard]] std::size_t nReaders() const noexcept { return gr::atomic_ref(_buffer->_reader_count).load_acquire(); }
        [[nodiscard]] std::size_t nWriters() const noexcept { return gr::atomic_ref(_buffer->_writer_count).load_acquire(); }

        [[nodiscard]] std::size_t bufferIndex() const noexcept { return _buffer->calculateIndex(_buffer->_claimStrategy._publishCursor.value()); }

        template<SpanReleasePolicy policy = SpanReleasePolicy::ProcessNone>
        [[nodiscard]] constexpr auto tryReserve(std::size_t nSamples) noexcept -> WriterSpan<U, policy> {
            checkIfCanReserveAndAbortIfNeeded();
            if (_instanceCount > 0UZ) [[unlikely]] {
                std::print(stderr, "CircularBuffer::Writer::tryReserve({}) nested inside a live {}-sample reservation - refused\n", nSamples, _internalSpan.size());
                return WriterSpan<U, policy>(this, RefusedReservation{});
            }
            _nRequestedSamplesToPublish = kNotPublished;

            if (nSamples == 0) {
                return WriterSpan<U, policy>(this);
            }

            const std::optional<std::size_t> sequence = _buffer->_claimStrategy.tryNext(nSamples);
            if (sequence.has_value()) {
                const std::size_t index = _buffer->calculateIndex(sequence.value() + _buffer->_size - nSamples);
                return WriterSpan<U, policy>(this, index, sequence.value(), nSamples);
            } else {
                return WriterSpan<U, policy>(this);
            }
        }

        template<SpanReleasePolicy policy = SpanReleasePolicy::ProcessNone>
        [[nodiscard]] constexpr auto reserve(std::size_t nSamples) noexcept -> WriterSpan<U, policy> {
            checkIfCanReserveAndAbortIfNeeded();
            if (_instanceCount > 0UZ) [[unlikely]] {
                std::print(stderr, "CircularBuffer::Writer::reserve({}) nested inside a live {}-sample reservation - refused\n", nSamples, _internalSpan.size());
                return WriterSpan<U, policy>(this, RefusedReservation{});
            }
            _nRequestedSamplesToPublish = kNotPublished;

            if (nSamples == 0) {
                return WriterSpan<U, policy>(this);
            }

            const auto        sequence = _buffer->_claimStrategy.next(nSamples);
            const std::size_t index    = _buffer->calculateIndex(sequence + _buffer->_size - nSamples);
            return WriterSpan<U, policy>(this, index, sequence, nSamples);
        }

        [[nodiscard]] constexpr std::size_t                position() const noexcept { return _buffer->_claimStrategy._publishCursor.value(); }
        [[nodiscard]] constexpr std::size_t                available() const noexcept { return _buffer->_claimStrategy.getRemainingCapacity(); }
        [[nodiscard]] constexpr std::pmr::memory_resource* resource() const noexcept { return _buffer->_allocator.resource(); }
        [[nodiscard]] constexpr bool                       isPublishRequested() const noexcept { return _nRequestedSamplesToPublish != kNotPublished; }
        [[nodiscard]] constexpr std::size_t                nRequestedSamplesToPublish() const noexcept { return _nRequestedSamplesToPublish == kNotPublished ? 0UZ : _nRequestedSamplesToPublish; };
        [[nodiscard]] constexpr bool                       hasOutstandingSpans() const noexcept { return _instanceCount != 0UZ; }

    private:
        constexpr void checkIfCanReserveAndAbortIfNeeded() const noexcept {
#ifndef NDEBUG
            // diagnostic-only: writer-local state checked in single-threaded context
            if constexpr (std::is_base_of_v<MultiProducerStrategy<SIZE, TWaitStrategy>, ClaimType>) {
                if (_internalSpan.size() - nRequestedSamplesToPublish() != 0) {
                    std::print(stderr,
                        "An error occurred: The method CircularBuffer::MultiWriter::reserve() was invoked for the second time in succession, "
                        "a previous WriterSpan was not fully published, {} samples remain unpublished.",
                        _internalSpan.size() - nRequestedSamplesToPublish());
                    std::abort();
                }

            } else {
                if (!_internalSpan.empty() && !isPublishRequested()) {
                    std::print(stderr,
                        "An error occurred: The method CircularBuffer::SingleWriter::reserve() was invoked for the second time in succession "
                        "without calling publish() for a previous WriterSpan, {} samples was reserved.",
                        _internalSpan.size());
                    std::abort();
                }
            }
#endif
        }
    }; // class Writer

    template<typename U = T>
    class Reader;

    template<typename U = T, SpanReleasePolicy policy = SpanReleasePolicy::ProcessNone>
    class ReaderSpan {
        Reader<U>*         _parent = nullptr;
        std::span<const T> _internalSpan{};

    public:
        using element_type     = T;
        using value_type       = typename std::remove_cv_t<T>;
        using iterator         = typename std::span<const T>::iterator;
        using reverse_iterator = typename std::span<const T>::reverse_iterator;
        using pointer          = typename std::span<const T>::reverse_iterator;

        explicit constexpr ReaderSpan(Reader<U>* parent, std::size_t index, std::size_t nRequested) noexcept : _parent(parent), _internalSpan({&_parent->_buffer->_slots[index], nRequested}) { _parent->incInstanceCount(); }

        ReaderSpan(const ReaderSpan& other) : _parent(other._parent), _internalSpan(other._internalSpan) { _parent->incInstanceCount(); }

        // no assignment: releasing the overwritten span's share of the acquisition is the destructor's job
        ReaderSpan& operator=(const ReaderSpan&) = delete;

        ~ReaderSpan() {
            _parent->decInstanceCount();

            if (_parent->isLastInstance()) {
                if (_parent->isConsumeRequested()) {
                    std::ignore = performConsume<false>(_parent->_nRequestedSamplesToConsume); // already validated by consume()/tryConsume()
                } else {
                    if constexpr (spanReleasePolicy() == SpanReleasePolicy::Terminate) {
                        assert(false && "CircularBuffer::ReaderSpan() - omitted consume() call for SpanReleasePolicy::Terminate");
                        std::abort();
                    } else if constexpr (spanReleasePolicy() == SpanReleasePolicy::ProcessAll) {
                        std::ignore = performConsume(_parent->_nSamplesFirstGet);
                    } else if constexpr (spanReleasePolicy() == SpanReleasePolicy::ProcessNone) {
                        std::ignore = performConsume(0UZ);
                    }
                }
            }
        }

        [[nodiscard]] constexpr static SpanReleasePolicy spanReleasePolicy() noexcept { return policy; }
        [[nodiscard]] constexpr bool                     isConsumeRequested() const noexcept { return _parent->isConsumeRequested(); }
        [[nodiscard]] constexpr std::size_t              instanceCount() const noexcept { return _parent->instanceCount(); }
        [[nodiscard]] constexpr std::size_t              nRequestedSamplesToConsume() const { return _parent->nRequestedSamplesToConsume(); }

        [[nodiscard]] constexpr std::size_t      size() const noexcept { return _internalSpan.size(); }
        [[nodiscard]] constexpr std::size_t      size_bytes() const noexcept { return size() * sizeof(T); }
        [[nodiscard]] constexpr bool             empty() const noexcept { return _internalSpan.empty(); }
        [[nodiscard]] constexpr iterator         cbegin() const noexcept { return _internalSpan.begin(); }
        [[nodiscard]] constexpr iterator         begin() const noexcept { return _internalSpan.begin(); }
        [[nodiscard]] constexpr iterator         cend() const noexcept { return _internalSpan.end(); }
        [[nodiscard]] constexpr iterator         end() const noexcept { return _internalSpan.end(); }
        [[nodiscard]] constexpr const T&         front() const noexcept { return _internalSpan.front(); }
        [[nodiscard]] constexpr const T&         back() const noexcept { return _internalSpan.back(); }
        [[nodiscard]] constexpr auto             first(std::size_t count) const noexcept { return _internalSpan.first(count); }
        [[nodiscard]] constexpr auto             last(std::size_t count) const noexcept { return _internalSpan.last(count); }
        [[nodiscard]] constexpr reverse_iterator rbegin() const noexcept { return _internalSpan.rbegin(); }
        [[nodiscard]] constexpr reverse_iterator rend() const noexcept { return _internalSpan.rend(); }
        [[nodiscard]] constexpr const T*         data() const noexcept { return _internalSpan.data(); }
        const T&                                 operator[](std::size_t i) const noexcept { return _internalSpan[i]; }
        const T&                                 operator[](std::size_t i) noexcept { return _internalSpan[i]; }
        explicit(false) operator const std::span<const T>&() const noexcept { return _internalSpan; }
        explicit(false) operator std::span<const T>&() noexcept { return _internalSpan; }

        template<bool strict_check = true>
        [[nodiscard]] bool consume(std::size_t nSamples) noexcept {
            if (isConsumeRequested()) {
                assert(false && "An error occurred: The method CircularBuffer::ReaderSpan::consume() was invoked for the second time in succession, a corresponding ReaderSpan was already consumed.");
            }
            return tryConsume<strict_check>(nSamples);
        }

        template<bool strict_check = true>
        [[nodiscard]] bool tryConsume(std::size_t nSamples) noexcept {
            if (isConsumeRequested()) {
                return false;
            }
            if constexpr (strict_check) {
                const std::size_t nSamplesHandedOut = _parent->_nSamplesFirstGet == std::numeric_limits<std::size_t>::max() ? 0UZ : _parent->_nSamplesFirstGet;
                if (nSamples > nSamplesHandedOut) {
                    std::print(stderr, "CircularBuffer::ReaderSpan::consume({}) exceeds the {}-sample span handed out by get() - refused\n", nSamples, nSamplesHandedOut);
                    return false;
                }
            }
            _parent->_nRequestedSamplesToConsume = nSamples;
            return true;
        }

    private:
        template<bool strict_check = true>
        [[nodiscard]] bool performConsume(std::size_t nSamples) noexcept {
            _parent->_nSamplesFirstGet           = std::numeric_limits<std::size_t>::max();
            _parent->_nRequestedSamplesToConsume = std::numeric_limits<std::size_t>::max();
            if constexpr (strict_check) {
                if (nSamples == 0) {
                    return true;
                }

                if (nSamples > _parent->available()) {
                    return false;
                }
            }
            const std::size_t nextReadIndex = gr::atomic_ref(_parent->_readIndexCached).load_relaxed() + nSamples;
            gr::atomic_ref(_parent->_readIndexCached).store_relaxed(nextReadIndex);
            _parent->_readIndex->setValue(nextReadIndex); // store(release) — each Reader is the sole writer of its _readIndex
            if constexpr (producerType == ProducerType::Single) {
                if (gr::atomic_ref(_parent->_buffer->_reader_count).load_acquire() > 2) {
#if defined(__x86_64__) || defined(__i386__)
                    asm volatile("pause" ::: "memory"); // ~10 cycles: pace consumer to reduce _publishCursor coherence pressure
#elif defined(__aarch64__)
                    asm volatile("yield" ::: "memory");
#endif
                }
            }
            _parent->_nSamplesConsumed = nSamples;
            return true;
        }

    }; // class ReaderSpan
    static_assert(ReaderSpanLike<ReaderSpan<T>>);

    template<typename U>
    class Reader {
        friend class ReaderSpan<U, SpanReleasePolicy::Terminate>;
        friend class ReaderSpan<U, SpanReleasePolicy::ProcessAll>;
        friend class ReaderSpan<U, SpanReleasePolicy::ProcessNone>;

        using BufferTypeLocal = std::shared_ptr<BufferImpl>;

        std::shared_ptr<Sequence> _readIndex = std::make_shared<Sequence>();
        // read position of the sole consuming thread, but observers on other threads poll it through
        // available()/position() -- atomic so those polls are defined rather than a data race
        mutable std::size_t _readIndexCached;
        BufferTypeLocal     _buffer; // controls buffer life-cycle, the rest are cache optimisations
        std::size_t         _nSamplesFirstGet{std::numeric_limits<std::size_t>::max()};
        mutable std::size_t _instanceCount{0UZ}; // tracks live ReaderSpan copies (needed by invokeProcessBulk)
        std::size_t         _nRequestedSamplesToConsume{std::numeric_limits<std::size_t>::max()};
        std::size_t         _nSamplesConsumed{0UZ};

        constexpr void                      incInstanceCount() const noexcept { _instanceCount++; }
        constexpr void                      decInstanceCount() const noexcept { _instanceCount--; }
        [[nodiscard]] constexpr bool        isLastInstance() const noexcept { return _instanceCount == 0; }
        [[nodiscard]] constexpr std::size_t instanceCount() const noexcept { return _instanceCount; }

        std::size_t bufferIndex() const noexcept { return _buffer->calculateIndex(gr::atomic_ref(_readIndexCached).load_relaxed()); }

    public:
        Reader() = delete;
        explicit Reader(std::shared_ptr<BufferImpl> buffer) noexcept : _buffer(buffer) {
            gr::detail::addSequences(_buffer->_claimStrategy._readSequences, _buffer->_claimStrategy._publishCursor, {_readIndex});
            _buffer->_claimStrategy.notifyReaderSetChanged();
            gr::atomic_ref(_buffer->_reader_count).fetch_add(1UZ);
            gr::atomic_ref(_readIndexCached).store_relaxed(_readIndex->value());
        }

        Reader(Reader&& other) noexcept
            : _readIndex(std::move(other._readIndex)),                                      //
              _readIndexCached(std::exchange(other._readIndexCached, _readIndex->value())), //
              _buffer(std::move(other._buffer)),                                            //
              _nSamplesFirstGet(other._nSamplesFirstGet),                                   //
              _instanceCount(other._instanceCount),                                         //
              _nRequestedSamplesToConsume(other._nRequestedSamplesToConsume),               //
              _nSamplesConsumed(other._nSamplesConsumed) {}

        Reader(const Reader&)            = delete;
        Reader& operator=(const Reader&) = delete;

        Reader& operator=(Reader&& tmp) noexcept {
            std::swap(_readIndex, tmp._readIndex);
            std::swap(_readIndexCached, tmp._readIndexCached);
            std::swap(_buffer, tmp._buffer);
            std::swap(_nSamplesFirstGet, tmp._nSamplesFirstGet);
            std::swap(_instanceCount, tmp._instanceCount);
            std::swap(_nRequestedSamplesToConsume, tmp._nRequestedSamplesToConsume);
            std::swap(_nSamplesConsumed, tmp._nSamplesConsumed);
            return *this;
        };
        ~Reader() {
            if (_buffer) {
                gr::detail::removeSequence(_buffer->_claimStrategy._readSequences, _readIndex);
                _buffer->_claimStrategy.notifyReaderSetChanged();
                gr::atomic_ref(_buffer->_reader_count).fetch_sub(1UZ);
            }
        }

        [[nodiscard]] constexpr BufferType buffer() const noexcept { return CircularBuffer(_buffer); };

        [[nodiscard]] std::size_t nReaders() const noexcept { return gr::atomic_ref(_buffer->_reader_count).load_acquire(); }
        [[nodiscard]] std::size_t nWriters() const noexcept { return gr::atomic_ref(_buffer->_writer_count).load_acquire(); }

        [[nodiscard]] constexpr std::size_t nSamplesConsumed() const noexcept { return _nSamplesConsumed; };
        [[nodiscard]] constexpr bool        isConsumeRequested() const noexcept { return _nRequestedSamplesToConsume != std::numeric_limits<std::size_t>::max(); }
        [[nodiscard]] constexpr std::size_t nRequestedSamplesToConsume() const noexcept { return _nRequestedSamplesToConsume; }
        [[nodiscard]] constexpr bool        hasOutstandingSpans() const noexcept { return _instanceCount != 0UZ; }

        template<SpanReleasePolicy policy = SpanReleasePolicy::ProcessNone>
        [[nodiscard]] constexpr auto get(const std::size_t nRequested = std::numeric_limits<std::size_t>::max()) noexcept -> ReaderSpan<U, policy> {
            if (isConsumeRequested()) {
                assert(false && "An error occurred: The method CircularBuffer::Reader::get() was invoked after consume() methods was explicitly invoked.");
            }

            std::size_t nSamples{nRequested};
            if (nSamples == std::numeric_limits<std::size_t>::max()) {
                nSamples = available();
            } else {
                assert(nSamples <= available() && "Number of required samples is more than number of available samples.");
            }
            if (_nSamplesFirstGet == std::numeric_limits<std::size_t>::max()) {
                _nSamplesFirstGet = nSamples;
                _nSamplesConsumed = 0UZ;
            } else {
                nSamples = std::min(nSamples, _nSamplesFirstGet);
            }
            return ReaderSpan<U, policy>(this, bufferIndex(), nSamples);
        }

        [[nodiscard]] std::size_t position() const noexcept { return gr::atomic_ref(_readIndexCached).load_relaxed(); }

        [[nodiscard]] std::size_t available() const noexcept { return _buffer->_claimStrategy._publishCursor.value() - gr::atomic_ref(_readIndexCached).load_relaxed(); }
    }; // class Reader

    [[nodiscard]] constexpr static Allocator DefaultAllocator() {
        if constexpr (has_posix_mmap_interface && std::is_trivially_copyable_v<T>) {
            return double_mapped_memory_resource::allocator<T>();
        } else {
            return Allocator();
        }
    }

    std::shared_ptr<BufferImpl> _sharedBufferPtr;
    explicit CircularBuffer(std::shared_ptr<BufferImpl> sharedBufferPtr) : _sharedBufferPtr(sharedBufferPtr) {}

public:
    CircularBuffer() = delete;
    explicit CircularBuffer(std::size_t minSize, Allocator allocator = DefaultAllocator()) : _sharedBufferPtr(std::make_shared<BufferImpl>(minSize, allocator)) {}
    ~CircularBuffer() = default;

    // CircularBuffer is just a shared pointer over BufferImpl,
    // it is Ok to have copy and move operations.
    CircularBuffer(const CircularBuffer&)                = default;
    CircularBuffer(CircularBuffer&&) noexcept            = default;
    CircularBuffer& operator=(const CircularBuffer&)     = default;
    CircularBuffer& operator=(CircularBuffer&&) noexcept = default;

    [[nodiscard]] std::size_t           size() const noexcept { return _sharedBufferPtr->_size; }
    [[nodiscard]] BufferWriterLike auto new_writer() { return Writer<T>(_sharedBufferPtr); }
    [[nodiscard]] BufferReaderLike auto new_reader() { return Reader<T>(_sharedBufferPtr); }

    // implementation specific interface -- not part of public Buffer / production-code API
    [[nodiscard]] std::size_t n_writers() const { return gr::atomic_ref(_sharedBufferPtr->_writer_count).load_acquire(); }
    [[nodiscard]] std::size_t n_readers() const { return gr::atomic_ref(_sharedBufferPtr->_reader_count).load_acquire(); }
    [[nodiscard]] bool        isMmapAllocated() const noexcept { return _sharedBufferPtr->_isMmapAllocated; }
    [[nodiscard]] bool        isHostAccessible() const noexcept { return _sharedBufferPtr->_isHostAccessible; }
    [[nodiscard]] const auto& claim_strategy() { return _sharedBufferPtr->_claimStrategy; }
    [[nodiscard]] const auto& wait_strategy() { return _sharedBufferPtr->_claimStrategy._wait_strategy; }
    [[nodiscard]] const auto& cursor_sequence() { return _sharedBufferPtr->_claimStrategy._publishCursor; }

    // every publish into this ring advances `advanced` and notifies `notified` until the wake is removed (see
    // MultiProducerStrategy::addWakeSequence())
    void addWakeSequence(std::shared_ptr<Sequence> advanced, std::shared_ptr<Sequence> notified)
    requires(producerType == ProducerType::Multi)
    {
        _sharedBufferPtr->_claimStrategy.addWakeSequence(std::move(advanced), std::move(notified));
    }

    void removeWakeSequence(const std::shared_ptr<Sequence>& advanced)
    requires(producerType == ProducerType::Multi)
    {
        _sharedBufferPtr->_claimStrategy.removeWakeSequence(advanced);
    }
};
static_assert(BufferLike<CircularBuffer<int32_t>>);

} // namespace gr
#endif // GNURADIO_CIRCULARBUFFER_HPP
