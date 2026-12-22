#include <boost/ut.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/meta/simd.hpp>

namespace qa_simd {

// The eligibility surface, pinned shape by shape. gr::meta::simdize<T> resolves either to a vir
// simd type, when the shape was vectorized, or to T itself, when it was not, so std::is_same_v
// reports the decision. These are compile-time assertions so that a future vir-simd version, or a
// change to the predicate, cannot move a shape between the two outcomes without failing here.

struct ArithmeticAggregate {
    double a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p;
};

struct ComplexAggregate {
    std::complex<float> c;
    float               f;
};

// The predicate below admits this shape, and it is deliberately not instantiated here: vir
// decomposes the aggregate and then fails inside vir::struct_get on the std::array member, which is
// a compile error rather than a declined vectorization. That behavior belongs to vir-simd and
// predates the predicate; before it, this header passed every type to vir::simdize unconditionally
// and the same shape failed the same way.
struct ArrayMemberAggregate {
    std::uint32_t             id;
    std::array<std::byte, 64> payload;
};

template<typename T>
inline constexpr bool isSimdized = !std::is_same_v<gr::meta::simdize<T>, T>;

static_assert(isSimdized<float>, "an arithmetic scalar must still vectorize");
static_assert(isSimdized<double>, "an arithmetic scalar must still vectorize");
static_assert(isSimdized<std::tuple<float, float>>, "a tuple of arithmetic members must still vectorize");
static_assert(isSimdized<std::pair<float, float>>, "a pair of arithmetic members must still vectorize");
static_assert(isSimdized<ArithmeticAggregate>, "an aggregate of arithmetic members must still vectorize");

static_assert(!isSimdized<ComplexAggregate>, "an aggregate containing std::complex must stay scalar");

// The prefilter admits this shape and vir rejects it by failing to compile. Narrowing the predicate
// to exclude it would also exclude ArithmeticAggregate above, which vectorizes today, so the gap is
// recorded here rather than closed at that cost.
static_assert(gr::meta::detail::vectorizable_shape<ArrayMemberAggregate>::value, "the prefilter's reach is wider than vir's");

} // namespace qa_simd

const boost::ut::suite<"simdize eligibility"> simdEligibilityTests = [] {
    using namespace boost::ut;

    "the eligibility surface is fixed at compile time"_test = [] {
        expect(qa_simd::isSimdized<float>);
        expect(qa_simd::isSimdized<qa_simd::ArithmeticAggregate>);
        expect(not qa_simd::isSimdized<qa_simd::ComplexAggregate>);
    };
};

namespace qa_simd_complex {

template<typename T>
[[nodiscard]] bool finite(std::complex<T> x) {
    return std::isfinite(x.real()) && std::isfinite(x.imag());
}

/// the same class as the reference (finite, an infinite part, a NaN part and no infinite one) and, when finite, each
/// part within `steps` steps of T at the magnitude of the reference's larger part
template<typename T>
[[nodiscard]] bool near(std::complex<T> reference, std::complex<T> tried, int steps) {
    const auto classOf = [](std::complex<T> x) { return (std::isinf(x.real()) || std::isinf(x.imag())) ? 1 : ((std::isnan(x.real()) || std::isnan(x.imag())) ? 2 : 0); };
    if (classOf(reference) != classOf(tried)) {
        return false;
    }
    if (!finite(reference)) {
        return true;
    }
    if (steps == 0) {
        return reference == tried;
    }
    const T largest = std::max(std::abs(reference.real()), std::abs(reference.imag()));
    const T step    = largest == std::numeric_limits<T>::max() ? largest - std::nextafter(largest, T(0)) : std::nextafter(largest, std::numeric_limits<T>::infinity()) - largest;
    return std::abs(reference.real() - tried.real()) <= T(steps) * step && std::abs(reference.imag() - tried.imag()) <= T(steps) * step;
}

template<typename T>
[[nodiscard]] bool near(T reference, T tried, int steps) {
    return near(std::complex<T>(reference), std::complex<T>(tried), steps);
}

/// whether a product of a finite part of a and a finite part of b lies beyond the range of T: there each form of the
/// product holds a different one of the four products exact, and the two can differ in class
template<typename T>
[[nodiscard]] bool productOverflows(std::complex<T> a, std::complex<T> b) {
    const auto over = [](T x, T y) { return std::isfinite(x) && std::isfinite(y) && std::abs(y) > T(1) && std::abs(x) > std::numeric_limits<T>::max() / std::abs(y); };
    return over(a.real(), b.real()) || over(a.imag(), b.imag()) || over(a.real(), b.imag()) || over(a.imag(), b.real());
}

/// zero, the smallest subnormal, the smallest normal, the edges of the ranges complex_simd tests, one, the largest,
/// infinity, each with both signs, and NaN; every sample of two of them
template<typename T>
[[nodiscard]] std::vector<std::complex<T>> edgeSamples() {
    using L                = std::numeric_limits<T>;
    const int      e       = L::max_exponent / 2;
    const int      divides = sizeof(T) == sizeof(float) ? 50 : 250; // the exponent where the vector quotient ends
    std::vector<T> values{L::quiet_NaN()};
    for (T m : {T(0), L::denorm_min(), L::min(), std::ldexp(T(1), -e - 12), std::ldexp(T(1), -e), std::ldexp(T(1), -divides), T(0.75), T(1), T(3), std::ldexp(T(1), divides), std::ldexp(T(1), e - 1), std::ldexp(T(1), e + 12), L::max(), L::infinity()}) {
        values.push_back(m);
        values.push_back(-m);
    }
    std::vector<std::complex<T>> samples;
    for (T re : values) {
        for (T im : values) {
            samples.emplace_back(re, im);
        }
    }
    return samples;
}

template<typename T>
[[nodiscard]] std::vector<std::complex<T>> randomBits(std::size_t n, std::uint64_t seed) {
    using Bits = std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>;
    std::mt19937_64              engine(seed);
    std::vector<std::complex<T>> samples(n);
    for (std::complex<T>& sample : samples) {
        const T re = std::bit_cast<T>(static_cast<Bits>(engine()));
        sample     = {re, std::bit_cast<T>(static_cast<Bits>(engine()))};
    }
    return samples;
}

/// the count of samples where an operation of complex_simd leaves the bound against std::complex, by operation
template<typename T>
[[nodiscard]] std::map<std::string, std::size_t> outsideTheBound(const std::vector<std::complex<T>>& a, const std::vector<std::complex<T>>& b) {
    using C                     = std::complex<T>;
    using Wide                  = std::complex<double>;
    using V                     = gr::meta::complex_simd<T, 8>;
    constexpr std::size_t kSize = V::size();

    std::map<std::string, std::size_t> outside;
    const auto                         check = [&outside](const std::string& operation, bool holds) { outside[operation] += holds ? 0UZ : 1UZ; };

    alignas(64) C results[kSize];
    alignas(64) T parts[kSize];
    const auto    complexOf = [&](const V& v) {
        v.copy_to(results, vir::stdx::vector_aligned);
        return std::span<const C>(results);
    };
    const auto partsOf = [&](const typename V::part_type& v) {
        v.copy_to(parts, vir::stdx::vector_aligned);
        return std::span<const T>(parts);
    };

    for (std::size_t i = 0UZ; i + kSize <= a.size(); i += kSize) {
        const V    x(a.data() + i, vir::stdx::element_aligned);
        const V    y(b.data() + i, vir::stdx::element_aligned);
        const auto each = [&](const std::string& operation, const V& tried, auto reference, int steps) {
            const std::span<const C> lanes = complexOf(tried);
            for (std::size_t k = 0UZ; k < kSize; ++k) {
                check(operation, near(reference(a[i + k], b[i + k]), lanes[k], steps));
            }
        };
        const auto eachPart = [&](const std::string& operation, const typename V::part_type& tried, auto reference, int steps) {
            const std::span<const T> lanes = partsOf(tried);
            for (std::size_t k = 0UZ; k < kSize; ++k) {
                check(operation, near(reference(a[i + k], b[i + k]), lanes[k], steps));
            }
        };
        each("a + b", x + y, [](C p, C q) { return p + q; }, 0);
        each("a - b", x - y, [](C p, C q) { return p - q; }, 0);
        each("-a", -x, [](C p, C) { return -p; }, 0);
        each("conj(a)", conj(x), [](C p, C) { return std::conj(p); }, 0);
        each("a + real(b)", x + real(y), [](C p, C q) { return p + q.real(); }, 0);
        each("imag(b) - a", y.imag() - x, [](C p, C q) { return q.imag() - p; }, 0);
        each("a * real(b)", x * real(y), [](C p, C q) { return p * q.real(); }, 0);
        each("a / imag(b)", x / imag(y), [](C p, C q) { return p / q.imag(); }, 0);
        eachPart("real(a), a.imag()", real(x) + x.imag(), [](C p, C) { return p.real() + p.imag(); }, 0);
        eachPart("norm(a)", norm(x), [](C p, C) { return std::norm(p); }, 1);
        eachPart("abs(a)", abs(x), [](C p, C) { return std::abs(p); }, 1);
        // A quotient passes near the one computed in double, or equal to std::complex's own. Some standard libraries
        // divide complex<float> in float, where very large parts overflow and very small ones lose digits.
        const auto eachQuotient = [&](const std::string& operation, const V& tried, auto operands) {
            const std::span<const C> lanes = complexOf(tried);
            for (std::size_t k = 0UZ; k < kSize; ++k) {
                const auto [dividend, divisor] = operands(a[i + k], b[i + k]);
                check(operation, near(C(Wide(dividend) / Wide(divisor)), lanes[k], 5) || near(dividend / divisor, lanes[k], 0));
            }
        };
        eachQuotient("a / b", x / y, [](C p, C q) { return std::pair(p, q); });
        eachQuotient("real(b) / a", real(y) / x, [](C p, C q) { return std::pair(C(q.real()), p); });

        const V                  product = x * y;
        const std::span<const C> lanes   = complexOf(product);
        for (std::size_t k = 0UZ; k < kSize; ++k) {
            const bool finiteOperands = finite(a[i + k]) && finite(b[i + k]); // std::complex recovers an infinite product of others
            check("a * b", !finiteOperands || productOverflows(a[i + k], b[i + k]) || near(a[i + k] * b[i + k], lanes[k], 1));
        }
        const auto sameLanes = x == y;
        for (std::size_t k = 0UZ; k < kSize; ++k) {
            check("a == b", static_cast<bool>(sameLanes[k]) == (a[i + k] == b[i + k]));
        }
    }
    return outside;
}

/// each operation and input set with samples outside the bound, and their count; empty where none is
template<typename T>
[[nodiscard]] std::string failures() {
    using C                    = std::complex<T>;
    const std::vector<C> edges = edgeSamples<T>();
    std::vector<C>       edgeA;
    std::vector<C>       edgeB;
    for (std::size_t shift = 0UZ; shift < edges.size(); shift += 7UZ) { // each sample against a seventh of the others
        for (std::size_t k = 0UZ; k < edges.size(); ++k) {
            edgeA.push_back(edges[k]);
            edgeB.push_back(edges[(k + shift) % edges.size()]);
        }
    }
    std::string text;
    for (const auto& [inputs, a, b] : {std::tuple{"edge values", edgeA, edgeB}, std::tuple{"random bits", randomBits<T>(1UZ << 16, 1), randomBits<T>(1UZ << 16, 2)}}) {
        for (const auto& [operation, count] : outsideTheBound<T>(a, b)) {
            text += count == 0UZ ? std::string{} : std::format("{} over {} of {}: {}; ", operation, inputs, sizeof(T) == 4 ? "float" : "double", count);
        }
    }
    return text;
}

} // namespace qa_simd_complex

const boost::ut::suite<"complex samples on vectors"> complexSimdTests = [] {
    using namespace boost::ut;

    "each operation gives std::complex's result within its bound, except a product that overflows or has an operand that is not finite"_test = [] {
        const std::string outside = qa_simd_complex::failures<float>() + qa_simd_complex::failures<double>();
        expect(outside.empty()) << outside;
    };
};
