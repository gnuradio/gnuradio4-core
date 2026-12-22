#include <boost/ut.hpp>

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/meta/simd.hpp>

namespace gr::qa_processone_simd {

struct Int16Source : gr::Block<Int16Source> {
    gr::PortOut<std::int16_t> out;

    GR_MAKE_REFLECTABLE(Int16Source, out);

    std::size_t _nTotal  = 0UZ;
    std::size_t _emitted = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t n = std::min(outSpan.size(), _nTotal - _emitted);
        std::fill_n(outSpan.begin(), n, std::int16_t{1});
        _emitted += n;
        outSpan.publish(n);
        return _emitted == _nTotal ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

struct LaneProbe : gr::Block<LaneProbe> {
    gr::PortIn<std::int16_t>  in;
    gr::PortOut<std::int16_t> out;

    GR_MAKE_REFLECTABLE(LaneProbe, in, out);

    mutable std::size_t _widestCall = 0UZ;

    template<gr::meta::t_or_simd<std::int16_t> V>
    [[nodiscard]] V processOne(V x) const noexcept {
        if constexpr (gr::meta::any_simd<V>) {
            _widestCall = std::max(_widestCall, static_cast<std::size_t>(V::size()));
        }
        return x;
    }
};

struct Int16Sink : gr::Block<Int16Sink> {
    gr::PortIn<std::int16_t> in;

    GR_MAKE_REFLECTABLE(Int16Sink, in);

    std::size_t _nReceived = 0UZ;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        _nReceived += inSpan.size();
        std::ignore = inSpan.consume(inSpan.size());
        return gr::work::Status::OK;
    }
};

static_assert(gr::traits::block::can_processOne_simd<LaneProbe>);

struct ComplexSource : gr::Block<ComplexSource> {
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexSource, out);

    std::size_t _nTotal  = 0UZ;
    std::size_t _emitted = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t n = std::min(outSpan.size(), _nTotal - _emitted);
        for (std::size_t i = 0UZ; i < n; ++i) {
            outSpan[i] = {static_cast<float>(_emitted + i), -0.5f * static_cast<float>(_emitted + i)};
        }
        _emitted += n;
        outSpan.publish(n);
        return _emitted == _nTotal ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

/// a body written for std::complex<float> alone, generic in its type and its return
struct ComplexProbe : gr::Block<ComplexProbe> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexProbe, in, out);

    mutable std::size_t _widestCall = 0UZ;

    template<typename V>
    [[nodiscard]] auto processOne(const V& x) const noexcept {
        if constexpr (gr::meta::any_complex_simd<V>) {
            _widestCall = std::max(_widestCall, V::size());
        }
        return conj(x) * 2.f;
    }
};

/// a body that names std::complex<float>
struct ComplexNamed : gr::Block<ComplexNamed> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexNamed, in, out);

    [[nodiscard]] std::complex<float> processOne(std::complex<float> x) const noexcept { return std::conj(x) * 2.f; }
};

/// a body whose parameter is constrained by t_or_simd, with a function by qualified name and a branch on the sample
struct ComplexConstrained : gr::Block<ComplexConstrained> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexConstrained, in, out);

    template<gr::meta::t_or_simd<std::complex<float>> V>
    [[nodiscard]] V processOne(const V& x) const noexcept {
        if (x.real() < 0.f && std::abs(x) > 0.f) {
            return -x;
        }
        return x;
    }
};

/// a body that scales its sample by compound assignment
struct ComplexCompound : gr::Block<ComplexCompound> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexCompound, in, out);

    template<typename V>
    [[nodiscard]] auto processOne(const V& x) const noexcept {
        auto y = x;
        y *= 2.f;
        y += x;
        y *= 0.5;
        return y;
    }
};

/// a body that builds its result from two parts
struct ComplexSwap : gr::Block<ComplexSwap> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexSwap, in, out);

    template<typename V>
    [[nodiscard]] auto processOne(const V& x) const noexcept {
        return V(x.imag(), x.real());
    }
};

/// a non-const body, which counts its calls
struct ComplexCounted : gr::Block<ComplexCounted> {
    gr::PortIn<std::complex<float>>  in;
    gr::PortOut<std::complex<float>> out;

    GR_MAKE_REFLECTABLE(ComplexCounted, in, out);

    std::size_t _calls = 0UZ;

    template<typename V>
    [[nodiscard]] auto processOne(const V& x) noexcept {
        ++_calls;
        auto y = x;
        y *= 2.f;
        return y;
    }
};

struct ComplexSink : gr::Block<ComplexSink> {
    gr::PortIn<std::complex<float>> in;

    GR_MAKE_REFLECTABLE(ComplexSink, in);

    std::vector<std::complex<float>> _received;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        _received.insert(_received.end(), inSpan.begin(), inSpan.end());
        std::ignore = inSpan.consume(inSpan.size());
        return gr::work::Status::OK;
    }
};

} // namespace gr::qa_processone_simd

const boost::ut::suite<"processOne SIMD width"> processOneSimdWidthTests = [] {
    using namespace boost::ut;
    using namespace gr::qa_processone_simd;

    "a const processOne receives four times the native lanes, capped"_test = [] {
#if defined(__clang__) && defined(VIR_HAVE_VIR_SIMD)
        constexpr std::size_t kMaxLanes = 16UZ; // Block.hpp's cap for vir-simd's own SIMD types under Clang
#else
        constexpr std::size_t kMaxLanes = vir::stdx::simd_abi::max_fixed_size<double>;
#endif
        constexpr std::size_t kExpectedLanes = std::min(kMaxLanes, gr::meta::simdize<std::int16_t>::size() * 4UZ);
        constexpr std::size_t kSamples       = 64UZ * kExpectedLanes;

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<Int16Source>(gr::property_map{{"name", std::string("src")}});
        auto&     probe  = flow.emplaceBlock<LaneProbe>(gr::property_map{{"name", std::string("probe")}});
        auto&     sink   = flow.emplaceBlock<Int16Sink>(gr::property_map{{"name", std::string("snk")}});
        source._nTotal   = kSamples;
        expect(flow.connect<"out", "in">(source, probe).has_value());
        expect(flow.connect<"out", "in">(probe, sink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(sink._nReceived, kSamples));
        expect(eq(probe._widestCall, kExpectedLanes));
    };

    "a generic processOne on complex samples runs on vectors, also over the samples that fill no vector"_test = [] {
        constexpr bool kVectors = vir::stdx::native_simd<float>::size() * sizeof(float) >= 32UZ; // else one sample a call
        static_assert(gr::traits::block::can_processOne_simd<ComplexProbe> == kVectors);
        static_assert(not gr::traits::block::can_processOne_simd<ComplexNamed>);
        static_assert(not gr::traits::block::can_processOne_simd<ComplexConstrained>);

        constexpr std::size_t kSamples = 64UZ * 32UZ + 31UZ; // the vector loop, then every width of the epilogue

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<ComplexSource>(gr::property_map{{"name", std::string("src")}});
        auto&     probe  = flow.emplaceBlock<ComplexProbe>(gr::property_map{{"name", std::string("probe")}});
        auto&     sink   = flow.emplaceBlock<ComplexSink>(gr::property_map{{"name", std::string("snk")}});
        source._nTotal   = kSamples;
        expect(flow.connect<"out", "in">(source, probe).has_value());
        expect(flow.connect<"out", "in">(probe, sink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(probe._widestCall > 1UZ, kVectors));
        expect(eq(sink._received.size(), kSamples));
        std::size_t wrong = 0UZ;
        for (std::size_t i = 0UZ; i < sink._received.size(); ++i) {
            const auto x = static_cast<float>(i);
            wrong += sink._received[i] == std::complex<float>(2.f * x, x) ? 0UZ : 1UZ;
        }
        expect(eq(wrong, 0UZ));
    };

    "a generic body on complex samples takes compound assignment, two parts, a non-const call, and under t_or_simd std::abs and a branch"_test = [] {
        constexpr std::size_t kSamples = 64UZ * 32UZ + 31UZ;

        gr::Graph flow;
        auto&     source        = flow.emplaceBlock<ComplexSource>(gr::property_map{{"name", std::string("src")}});
        auto&     compoundBlock = flow.emplaceBlock<ComplexCompound>(gr::property_map{{"name", std::string("compound")}});
        auto&     swapBlock     = flow.emplaceBlock<ComplexSwap>(gr::property_map{{"name", std::string("swap")}});
        auto&     countedBlock  = flow.emplaceBlock<ComplexCounted>(gr::property_map{{"name", std::string("counted")}});
        auto&     constrained   = flow.emplaceBlock<ComplexConstrained>(gr::property_map{{"name", std::string("constrained")}});
        auto&     sink          = flow.emplaceBlock<ComplexSink>(gr::property_map{{"name", std::string("snk")}});
        source._nTotal          = kSamples;
        expect(flow.connect<"out", "in">(source, compoundBlock).has_value());
        expect(flow.connect<"out", "in">(compoundBlock, swapBlock).has_value());
        expect(flow.connect<"out", "in">(swapBlock, countedBlock).has_value());
        expect(flow.connect<"out", "in">(countedBlock, constrained).has_value());
        expect(flow.connect<"out", "in">(constrained, sink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler;
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(scheduler.runAndWait().has_value());

        expect(eq(countedBlock._calls, kSamples)); // one sample a call
        expect(eq(sink._received.size(), kSamples));
        std::size_t wrong = 0UZ;
        for (std::size_t i = 0UZ; i < sink._received.size(); ++i) {
            const auto x = static_cast<float>(i);
            wrong += sink._received[i] == std::complex<float>(1.5f * x, -3.f * x) ? 0UZ : 1UZ;
        }
        expect(eq(wrong, 0UZ));
    };
};
