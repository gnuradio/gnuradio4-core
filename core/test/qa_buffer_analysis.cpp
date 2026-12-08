#include <boost/ut.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <format>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include <gnuradio-4.0/ClaimStrategy.hpp>
#include <gnuradio-4.0/Sequence.hpp>
#include <gnuradio-4.0/WaitStrategy.hpp>

const boost::ut::suite<"claim strategies"> claimStrategyTests = [] {
    using namespace boost::ut;

    // Two producers claim adjacent single slots and publish them at the same moment, round after round. After both
    // publish() calls return, the publish cursor must cover both slots and the consumer must count both. The
    // interleaving under test occurs in a small share of rounds, so the case runs many of them.
    "MultiProducerStrategy - two producers publishing adjacent slots never leave the cursor behind"_test = [] {
        using Strategy = gr::MultiProducerStrategy<std::dynamic_extent, gr::NoWaitStrategy>;

        constexpr std::size_t        kProducers        = 2UZ;
        constexpr std::size_t        cap               = 16UZ;
        constexpr std::size_t        kRounds           = 100'000UZ;
        static constexpr std::size_t kSpinsBeforeYield = 1UZ << 10UZ;

        Strategy strategy(cap);
        auto     reader = std::make_shared<gr::Sequence>();
        gr::detail::addSequences(strategy._readSequences, strategy._publishCursor, {reader});
        strategy.notifyReaderSetChanged();

        std::atomic<std::size_t> nRoundsStarted{0UZ};
        std::atomic<std::size_t> nClaimed{0UZ};
        std::atomic<std::size_t> nPublished{0UZ};
        std::atomic<bool>        stopRequested{false};

        auto producer = [&] {
            std::size_t nRoundsDone = 0UZ;
            while (true) {
                std::size_t round = nRoundsStarted.load(std::memory_order_acquire);
                while (round == nRoundsDone) {
                    if (stopRequested.load(std::memory_order_acquire)) {
                        return;
                    }
                    std::this_thread::yield();
                    round = nRoundsStarted.load(std::memory_order_acquire);
                }
                nRoundsDone                  = round;
                const std::size_t claimedEnd = strategy.next(1UZ);
                nClaimed.fetch_add(1UZ, std::memory_order_acq_rel);
                // both claims complete before either publish starts. A waiting producer yields every kSpinsBeforeYield
                // spins. Where a yield gives up the CPU, the other producer can then claim on a single CPU.
                for (std::size_t nSpins = 1UZ; nClaimed.load(std::memory_order_acquire) < kProducers * round; ++nSpins) {
                    if (nSpins % kSpinsBeforeYield == 0UZ) {
                        std::this_thread::yield();
                    }
                }
                strategy.publish(claimedEnd - 1UZ, 1UZ);
                nPublished.fetch_add(1UZ, std::memory_order_acq_rel);
            }
        };

        std::vector<std::thread> producers;
        for (std::size_t i = 0UZ; i < kProducers; ++i) {
            producers.emplace_back(producer);
        }

        std::size_t nConsumed = 0UZ;
        std::size_t nStalls   = 0UZ;
        for (std::size_t round = 1UZ; round <= kRounds; ++round) {
            nRoundsStarted.store(round, std::memory_order_release);
            while (nPublished.load(std::memory_order_acquire) < kProducers * round) {
                std::this_thread::yield(); // the consumer waits for both publish() calls of this round to return
            }
            const std::size_t publishCursor = strategy._publishCursor.value();
            if (publishCursor != kProducers * round) {
                ++nStalls;
            }
            nConsumed += publishCursor - reader->value();
            reader->setValue(publishCursor);
        }
        stopRequested.store(true, std::memory_order_release);
        for (auto& thread : producers) {
            thread.join();
        }

        expect(eq(nStalls, 0UZ)) << std::format("the publish cursor stayed behind a published slot in {} of {} rounds", nStalls, kRounds);
        expect(eq(nConsumed, kProducers * kRounds)) << "the consumer must count every published slot";
        expect(eq(strategy._reserveCursor.value(), kProducers * kRounds)) << "each producer claims one slot per round";
    };
};
