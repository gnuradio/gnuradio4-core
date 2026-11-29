#include <boost/ut.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockMerging.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/meta/simd.hpp>

/**
 * @brief A merged block's processOne resolves for both a scalar and a SIMD argument pack.
 *
 * The merged return type is `meta::simdize<ReturnType, detail::simdWidth<Ts...>()>`, so naming it is what instantiates
 * the width helper. Nothing else in this repository instantiates the helper's SIMD branch: the example in
 * `core/src/main.cpp` merges scalar blocks, and that file is not built. A fault confined to that branch therefore
 * reaches no compiler until a downstream project merges SIMD-capable blocks.
 *
 * The checks are compile-time only. The blocks are defined here because gnuradio4-core carries no standard block
 * library, so a core test may not depend on one.
 */

namespace qa_block_merging {

using namespace gr;

template<typename T, T kScale, typename R = decltype(std::declval<T>() * std::declval<T>())>
struct Scale : Block<Scale<T, kScale, R>> {
    PortIn<T>  original;
    PortOut<R> scaled;

    GR_MAKE_REFLECTABLE(Scale, original, scaled);

    template<meta::t_or_simd<T> V>
    [[nodiscard]] constexpr auto processOne(V value) const noexcept {
        return value * kScale;
    }
};

template<typename T, typename R = decltype(std::declval<T>() + std::declval<T>())>
struct Adder : Block<Adder<T>> {
    PortIn<T>  addend0;
    PortIn<T>  addend1;
    PortOut<R> sum;

    GR_MAKE_REFLECTABLE(Adder, addend0, addend1, sum);

    template<meta::t_or_simd<T> V>
    [[nodiscard]] constexpr auto processOne(V lhs, V rhs) const noexcept {
        return lhs + rhs;
    }
};

using Merged = decltype(MergeByIndex<Scale<int, -1>, 0, MergeByIndex<Scale<int, 2>, 0, Adder<int>, 0>, 0>());
using Simd   = meta::simdize<int>;

using SimdResult = decltype(std::declval<const Merged&>().processOne(std::declval<Simd>(), std::declval<Simd>()));
static_assert(meta::any_simd<SimdResult>, "a SIMD argument pack keeps the result a SIMD vector");
static_assert(SimdResult::size() == Simd::size(), "the merged width is the width the inputs share");

using ScalarResult = decltype(std::declval<const Merged&>().processOne(0, 0));
static_assert(std::is_same_v<ScalarResult, int>, "a scalar argument pack keeps the result scalar");

/// scales its input; its settings hook fails a name `kTakenName`
struct NamedPass : Block<NamedPass> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        float scale = 1.f;

        GR_MAKE_REFLECTABLE(Settings, scale);
    } settings;

    GR_MAKE_REFLECTABLE(NamedPass, in, out, settings);

    static constexpr std::string_view kTakenName = "taken";

    void applySettings([[maybe_unused]] const Settings& s) {
        if (this->name.value == kTakenName) {
            throw std::runtime_error("the name is taken");
        }
    }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.scale; }
};

struct EndlessSource : Block<EndlessSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndlessSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.f; }
};

/// passes its input; its rule keeps `lower` not above `upper`
struct OrderedRange : Block<OrderedRange> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        float lower = 0.f;
        float upper = 10.f;

        GR_MAKE_REFLECTABLE(Settings, lower, upper);
    } settings;

    GR_MAKE_REFLECTABLE(OrderedRange, in, out, settings);

    std::optional<gr::Refused> checkSettings(const Settings& s) const { return s.lower > s.upper ? std::optional(gr::Refused(s.lower, "above upper")) : std::nullopt; }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

inline std::atomic<std::size_t> gReceived{0UZ}; // the samples CountingSink took, read from the test's thread

struct CountingSink : Block<CountingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    void processOne(float /*value*/) { gReceived.fetch_add(1UZ, std::memory_order_relaxed); }
};

} // namespace qa_block_merging

const boost::ut::suite<"a merged block's settings"> mergedSettingsTests = [] {
    using namespace boost::ut;
    using namespace qa_block_merging;

    "a running merged block applies a set key on its members within its own work call"_test = [] {
        using PassTwice = Merge<NamedPass, "out", NamedPass, "in">;
        gReceived.store(0UZ);
        scheduler::Simple<> sched;
        PassTwice*          merged = nullptr;
        {
            Graph flow;
            auto& source = flow.emplaceBlock<EndlessSource>();
            merged       = &flow.emplaceBlock<PassTwice>();
            auto& sink   = flow.emplaceBlock<CountingSink>();
            expect(fatal(flow.connect<"out", "in">(source, *merged).has_value()));
            expect(fatal(flow.connect<"out", "in">(*merged, sink).has_value()));
            expect(fatal(sched.exchange(std::move(flow)).has_value()));
        }
        std::thread runner([&sched] { std::ignore = sched.runAndWait(); });
        const auto  startedBy = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (gReceived.load(std::memory_order_relaxed) == 0UZ && std::chrono::steady_clock::now() < startedBy) {
            std::this_thread::yield();
        }
        expect(gt(gReceived.load(std::memory_order_relaxed), 0UZ)) << "the graph does not run";

        // the call waits the default timeout for the merged block's apply; a member that waited for a work call of
        // its own would hold that apply past it, and the key would come back pending
        const std::expected<settings::Values, settings::Rejected> renamed = merged->set({{"name", std::string("renamed")}});
        expect(renamed.has_value() && renamed->empty()) << "the merged block's apply outlasts the call's timeout: a member waits";
        const std::expected<settings::Values, settings::Rejected> taken = merged->set({{"name", std::string(NamedPass::kTakenName)}});
        expect(taken.has_value() && taken->size() == 1UZ && taken->contains("name") && taken->at("name").isFailed() && taken->at("name").reason.contains("the name is taken")) << "a member's failed key does not fail the merged block's key";

        std::ignore = sched.changeStateTo(lifecycle::State::REQUESTED_STOP);
        runner.join();
        expect(eq(merged->_leftBlock.name.value, std::string("renamed")) && eq(merged->_rightBlock.name.value, std::string("renamed"))) << "a member's field does not take the value";
        expect(eq(merged->name.value, std::string("renamed"))) << "the merged block keeps a name a member failed";
    };

    "a merged block constructed with a pair its member's rule judges together gives the member both values"_test = [] {
        using RangeThenPass = Merge<OrderedRange, "out", NamedPass, "in">;
        // the map's order of the two keys is the library's, so each order of insertion is given
        std::string failed; // each order of insertion the member refuses or does not hold, with what it did
        for (const auto& [order, moved] : {std::pair{"lower first", property_map{{"lower", 15.f}, {"upper", 20.f}}}, std::pair{"upper first", property_map{{"upper", 20.f}, {"lower", 15.f}}}}) {
            try {
                const RangeThenPass merged{moved}; // the member holds (0, 10)
                if (merged._leftBlock.settings.lower != 15.f || merged._leftBlock.settings.upper != 20.f) {
                    failed += std::format("{}: the member holds ({}, {}); ", order, merged._leftBlock.settings.lower, merged._leftBlock.settings.upper);
                }
            } catch (const gr::exception& e) {
                failed += std::format("{}: refused: {}; ", order, e.message);
            }
        }
        expect(failed.empty()) << "the member does not take the pair: " << failed;
    };
};
