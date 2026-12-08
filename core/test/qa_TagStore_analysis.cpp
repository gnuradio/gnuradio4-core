#include <boost/ut.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <format>
#include <thread>

#include <gnuradio-4.0/Port.hpp>

namespace qa_tag_store {

using namespace gr;

inline constexpr std::size_t kSlotsPerSegment = SegmentedBuffer<Tag>::kSlotsPerSegment;

} // namespace qa_tag_store

const boost::ut::suite<"segmented tag store"> _tagStoreTests = [] {
    using namespace boost::ut;
    using namespace qa_tag_store;

    "readers that attach while the writer frees segments read only live tags at their positions"_test = [] {
        constexpr std::size_t kSlots = 8UZ * kSlotsPerSegment;
        constexpr std::size_t kTags  = 65536UZ;
        constexpr std::size_t kChunk = kSlotsPerSegment / 2UZ;

        SegmentedBuffer<Tag> store(kSlots);
        auto                 writer = store.new_writer();
        auto                 steady = store.new_reader();

        // every tag carries its own position as its index
        auto countMisplaced = [](const auto& span, std::size_t first) {
            std::size_t misplaced = 0UZ;
            for (std::size_t i = 0UZ; i < span.size(); ++i) {
                misplaced += span[i].index == first + i ? 0UZ : 1UZ;
            }
            return misplaced;
        };

        std::atomic<bool>        writerDone{false};
        std::atomic<std::size_t> attachedMisplaced{0UZ};
        std::atomic<std::size_t> attachedRead{0UZ};
        std::atomic<std::size_t> attachments{0UZ};
        std::thread              attacher([&] {
            while (!writerDone.load(std::memory_order_acquire)) {
                auto              reader = store.new_reader();
                const std::size_t first  = reader.position();
                auto              span   = reader.get();
                attachedMisplaced += countMisplaced(span, first);
                attachedRead += span.size();
                ++attachments;
                std::ignore = span.consume(span.size());
            }
        });
        std::size_t              steadyMisplaced = 0UZ;
        std::size_t              steadyRead      = 0UZ;
        std::thread              consumer([&] {
            while (steadyRead < kTags) {
                const std::size_t first = steady.position();
                auto              span  = steady.get();
                steadyMisplaced += countMisplaced(span, first);
                steadyRead += span.size();
                std::ignore = span.consume(span.size());
                if (span.empty()) {
                    std::this_thread::yield();
                }
            }
        });

        for (std::size_t written = 0UZ; written < kTags;) {
            const std::size_t n    = std::min(kChunk, kTags - written);
            auto              span = writer.tryReserve(n);
            if (span.empty()) {
                std::this_thread::yield();
                continue;
            }
            for (std::size_t i = 0UZ; i < n; ++i) {
                span[i].index = written + i;
            }
            span.publish(n);
            written += n;
        }
        consumer.join();
        writerDone.store(true, std::memory_order_release);
        attacher.join();

        expect(eq(steadyRead, kTags)) << "the steady reader reads every tag";
        expect(eq(steadyMisplaced, 0UZ));
        expect(gt(attachments.load(), 0UZ)) << "readers attached while the writer ran";
        expect(eq(attachedMisplaced.load(), 0UZ)) << std::format("attached readers read {} tags, {} of them not at their position", attachedRead.load(), attachedMisplaced.load());
    };
};
