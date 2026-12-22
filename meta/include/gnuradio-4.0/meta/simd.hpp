#ifndef GNURADIO_META_SIMD_HPP
#define GNURADIO_META_SIMD_HPP

#include <algorithm>
#include <cmath>
#include <complex>
#include <concepts>
#include <cstring>
#include <limits>
#include <tuple>
#include <type_traits>
#include <utility>

#include <gnuradio-4.0/meta/Attributes.hpp>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#endif
#include <vir/simd.h>
#include <vir/simdize.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace gr::meta {

namespace stdx = vir::stdx;

template<typename V, typename T = void>
concept any_simd = stdx::is_simd_v<V> && (std::same_as<T, void> || std::same_as<T, typename V::value_type>);

// a processOne constrained by t_or_simd<std::complex<T>> takes one sample a call: the concept does not admit complex_simd
template<typename V, typename T>
concept t_or_simd = std::same_as<V, T> || any_simd<V, T>;

template<typename T, typename U = void>
concept constexpr_value = vir::constexpr_value<T, U>;

template<auto V>
inline constexpr vir::constexpr_wrapper<V> cw{};

#if defined(__clang__) && defined(VIR_HAVE_VIR_SIMD)
// Clang does not inline the operators of vir-simd's own types into a large caller; complex_simd computes on Clang's
// builtin vectors there
#define GR_COMPLEX_SIMD_BUILTIN_VECTORS 1
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpsabi" // a part vector wider than the target's registers passes in memory
#endif

/**
 * @brief complex samples a vector at a time, for a processOne written for std::complex<T>.
 *
 * It holds a vector of real parts and one of imaginary parts, and loads from and stores to interleaved samples, as a
 * span of std::complex holds them. It has the operators of std::complex, with a complex or a real operand, `==` and
 * `!=` giving a mask, the members real() and imag(), and real, imag, conj, norm and abs found by argument-dependent
 * lookup. A quotient or magnitude outside the range of its vector formula is std::complex's. A product with an infinite
 * or NaN operand can give NaN where std::complex gives infinity.
 *
 * A processOne whose template parameter has no constraint receives it. Its body calls these functions unqualified
 * (`abs(x)`, never `std::abs(x)`). A comparison gives a mask, and an `if` cannot test a mask. The type has no `arg` and
 * no `exp`. A body that needs any of these constrains its parameter with t_or_simd<std::complex<T>>.
 */
template<std::floating_point T, int N>
struct complex_simd {
    using value_type = std::complex<T>;
    using part_type  = vir::simdize<T, N>;
    using mask_type  = typename part_type::mask_type;
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
    typedef T parts_type __attribute__((vector_size(N * sizeof(T))));
    typedef T samples_type __attribute__((vector_size(2 * N * sizeof(T))));
    using lanes_type = decltype(parts_type{} != parts_type{}); // all bits set in a lane that holds, none in the others
#else
    using parts_type = part_type;
    using lanes_type = mask_type;
#endif

    parts_type re{};
    parts_type im{};

    static constexpr std::size_t size() noexcept { return static_cast<std::size_t>(N); }

    constexpr complex_simd() = default;
    complex_simd(const part_type& realParts, const part_type& imaginaryParts) : re(partsOf(realParts)), im(partsOf(imaginaryParts)) {}
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
    constexpr complex_simd(const value_type& c) : re(parts_type{} + c.real()), im(parts_type{} + c.imag()) {} // every lane holds c
#else
    constexpr complex_simd(const value_type& c) : re(c.real()), im(c.imag()) {} // every lane holds c
#endif

    // the load and the store are forced inline: GCC otherwise emits calls to them for small N
    template<typename Flag>
    GR_ALWAYS_INLINE complex_simd(const value_type* samples, Flag) {
        const T* parts = reinterpret_cast<const T*>(samples); // std::complex<T> is an array of two T
#if defined(GR_COMPLEX_SIMD_BUILTIN_VECTORS)
        samples_type interleaved;
        std::memcpy(&interleaved, parts, sizeof(interleaved));
        [&]<int... Is>(std::integer_sequence<int, Is...>) {
            re = __builtin_shufflevector(interleaved, interleaved, (2 * Is)...);
            im = __builtin_shufflevector(interleaved, interleaved, (2 * Is + 1)...);
        }(std::make_integer_sequence<int, N>());
#elif defined(__GNUC__)
        if constexpr (N == 1) {
            re[0] = parts[0];
            im[0] = parts[1];
        } else {
            alignas(64) T realParts[size()];
            alignas(64) T imaginaryParts[size()];
            for (int c = 0; c < N; c += kChunk) {
                gnu_vector low;
                gnu_vector high;
                std::memcpy(&low, parts + 2 * c, sizeof(low));
                std::memcpy(&high, parts + 2 * c + kChunk, sizeof(high));
                [&]<int... Is>(std::integer_sequence<int, Is...>) {
                    const gnu_vector evens = __builtin_shufflevector(low, high, (2 * Is)...);
                    const gnu_vector odds  = __builtin_shufflevector(low, high, (2 * Is + 1)...);
                    std::memcpy(realParts + c, &evens, sizeof(evens));
                    std::memcpy(imaginaryParts + c, &odds, sizeof(odds));
                }(std::make_integer_sequence<int, kChunk>());
            }
            load(re, realParts);
            load(im, imaginaryParts);
        }
#else
        for (std::size_t k = 0; k < size(); ++k) {
            re[k] = parts[2 * k];
            im[k] = parts[2 * k + 1];
        }
#endif
    }

    template<typename Flag>
    GR_ALWAYS_INLINE void copy_to(value_type* samples, Flag) const {
        T* parts = reinterpret_cast<T*>(samples);
#if defined(GR_COMPLEX_SIMD_BUILTIN_VECTORS)
        const samples_type interleaved = [&]<int... Is>(std::integer_sequence<int, Is...>) { return __builtin_shufflevector(re, im, (Is % 2 == 0 ? Is / 2 : N + Is / 2)...); }(std::make_integer_sequence<int, 2 * N>());
        std::memcpy(parts, &interleaved, sizeof(interleaved));
#elif defined(__GNUC__)
        if constexpr (N == 1) {
            parts[0] = re[0];
            parts[1] = im[0];
        } else {
            alignas(64) T realParts[size()];
            alignas(64) T imaginaryParts[size()];
            store(re, realParts);
            store(im, imaginaryParts);
            for (int c = 0; c < N; c += kChunk) {
                gnu_vector evens;
                gnu_vector odds;
                std::memcpy(&evens, realParts + c, sizeof(evens));
                std::memcpy(&odds, imaginaryParts + c, sizeof(odds));
                [&]<int... Is>(std::integer_sequence<int, Is...>) {
                    const gnu_vector low  = __builtin_shufflevector(evens, odds, (Is % 2 == 0 ? Is / 2 : kChunk + Is / 2)...);
                    const gnu_vector high = __builtin_shufflevector(evens, odds, (Is % 2 == 0 ? kChunk / 2 + Is / 2 : kChunk + kChunk / 2 + Is / 2)...);
                    std::memcpy(parts + 2 * c, &low, sizeof(low));
                    std::memcpy(parts + 2 * c + kChunk, &high, sizeof(high));
                }(std::make_integer_sequence<int, kChunk>());
            }
        }
#else
        for (std::size_t k = 0; k < size(); ++k) {
            parts[2 * k]     = re[k];
            parts[2 * k + 1] = im[k];
        }
#endif
    }

    [[nodiscard]] value_type operator[](std::size_t k) const { return value_type(re[k], im[k]); }
    [[nodiscard]] part_type  real() const { return toPart(re); }
    [[nodiscard]] part_type  imag() const { return toPart(im); }

    [[nodiscard]] friend complex_simd operator+(const complex_simd& a, const complex_simd& b) { return {a.re + b.re, a.im + b.im}; }
    [[nodiscard]] friend complex_simd operator-(const complex_simd& a, const complex_simd& b) { return {a.re - b.re, a.im - b.im}; }
    [[nodiscard]] friend complex_simd operator-(const complex_simd& a) { return {-a.re, -a.im}; }

    complex_simd& operator+=(const complex_simd& b) { return *this = *this + b; }
    complex_simd& operator-=(const complex_simd& b) { return *this = *this - b; }
    complex_simd& operator*=(const complex_simd& b) { return *this = *this * b; }
    complex_simd& operator/=(const complex_simd& b) { return *this = *this / b; }
    complex_simd& operator+=(const part_type& x) { return *this = *this + x; }
    complex_simd& operator-=(const part_type& x) { return *this = *this - x; }
    complex_simd& operator*=(const part_type& x) { return *this = *this * x; }
    complex_simd& operator/=(const part_type& x) { return *this = *this / x; }
    template<std::convertible_to<T> U>
    complex_simd& operator+=(const U& x) {
        return *this += part_type(static_cast<T>(x));
    }
    template<std::convertible_to<T> U>
    complex_simd& operator-=(const U& x) {
        return *this -= part_type(static_cast<T>(x));
    }
    template<std::convertible_to<T> U>
    complex_simd& operator*=(const U& x) {
        return *this *= part_type(static_cast<T>(x));
    }
    template<std::convertible_to<T> U>
    complex_simd& operator/=(const U& x) {
        return *this /= part_type(static_cast<T>(x));
    }

    // by parts, without the recovery of an infinite product (C Annex G): an operand that is infinite or NaN can give two
    // NaN parts where std::complex gives infinity. Where the target has fused multiply-adds, GCC fuses the
    // first product of each part of std::complex's product and rounds the second. It fuses the product it meets first,
    // so each product is its own statement here, in that order.
    [[nodiscard]] friend complex_simd operator*(const complex_simd& a, const complex_simd& b) {
        const parts_type realByReal           = a.re * b.re;
        const parts_type imaginaryByImaginary = a.im * b.im;
        const parts_type realByImaginary      = a.re * b.im;
        const parts_type imaginaryByReal      = a.im * b.re;
        return {realByReal - imaginaryByImaginary, realByImaginary + imaginaryByReal};
    }

    // by parts, where the sum of the squared parts of each operand lies within 1 / kLargestQuotientSquares and
    // kLargestQuotientSquares, or the dividend is zero: nothing then overflows, and what underflows is far below a step of
    // the quotient's larger part. Every other lane, an infinite or NaN operand among them, takes std::complex's quotient.
    [[nodiscard]] friend complex_simd operator/(const complex_simd& a, const complex_simd& b) {
        constexpr T      kSmallest       = T(1) / kLargestQuotientSquares;
        const parts_type dividendSquares = a.re * a.re + a.im * a.im;
        const parts_type divisorSquares  = b.re * b.re + b.im * b.im;
        const lanes_type ordinary        = (divisorSquares >= kSmallest) & (divisorSquares <= kLargestQuotientSquares) & (dividendSquares <= kLargestQuotientSquares) & ((dividendSquares >= kSmallest) | ((a.re == T(0)) & (a.im == T(0))));
        complex_simd     quotient{(a.re * b.re + a.im * b.im) / divisorSquares, (a.im * b.re - a.re * b.im) / divisorSquares};
        if (!all(ordinary)) [[unlikely]] {
            quotient.takeLibraryQuotients(ordinary, a, b);
        }
        return quotient;
    }

    // a real operand: a part vector, or a T that every lane holds
    [[nodiscard]] friend complex_simd operator+(const complex_simd& a, const part_type& x) { return {a.re + partsOf(x), a.im}; }
    [[nodiscard]] friend complex_simd operator+(const part_type& x, const complex_simd& a) { return {partsOf(x) + a.re, a.im}; }
    [[nodiscard]] friend complex_simd operator-(const complex_simd& a, const part_type& x) { return {a.re - partsOf(x), a.im}; }
    [[nodiscard]] friend complex_simd operator-(const part_type& x, const complex_simd& a) { return {partsOf(x) - a.re, -a.im}; }
    [[nodiscard]] friend complex_simd operator*(const complex_simd& a, const part_type& x) { return {a.re * partsOf(x), a.im * partsOf(x)}; }
    [[nodiscard]] friend complex_simd operator*(const part_type& x, const complex_simd& a) { return {partsOf(x) * a.re, partsOf(x) * a.im}; }
    [[nodiscard]] friend complex_simd operator/(const complex_simd& a, const part_type& x) { return {a.re / partsOf(x), a.im / partsOf(x)}; }
    [[nodiscard]] friend complex_simd operator/(const part_type& x, const complex_simd& a) { return complex_simd(partsOf(x), parts_type{}) / a; }

    [[nodiscard]] friend mask_type operator==(const complex_simd& a, const complex_simd& b) { return (a.real() == b.real()) && (a.imag() == b.imag()); }
    [[nodiscard]] friend mask_type operator!=(const complex_simd& a, const complex_simd& b) { return (a.real() != b.real()) || (a.imag() != b.imag()); }

    [[nodiscard]] friend part_type    real(const complex_simd& a) { return a.real(); }
    [[nodiscard]] friend part_type    imag(const complex_simd& a) { return a.imag(); }
    [[nodiscard]] friend complex_simd conj(const complex_simd& a) { return {a.re, -a.im}; }
    [[nodiscard]] friend part_type    norm(const complex_simd& a) {
        part_type sumOfSquares = toPart(a.re * a.re + a.im * a.im);
#ifdef _LIBCPP_VERSION
        // libc++'s std::norm gives infinity for an infinite part beside a NaN; each lane with a part that is not finite
        // takes std::norm
        const lanes_type finite = (a.re - a.re == T(0)) & (a.im - a.im == T(0)); // the difference is NaN for infinity and NaN
        if (!all(finite)) [[unlikely]] {
            for (std::size_t k = 0; k < size(); ++k) {
                if (!static_cast<bool>(finite[k])) {
                    sumOfSquares[k] = std::norm(a[k]);
                }
            }
        }
#endif
        return sumOfSquares;
    }

    // the root of the sum of the squares where that sum neither overflows nor falls below 2^-103 (float) or 2^-970
    // (double), or both parts are zero: a square that rounds to a subnormal then moves the sum by less than a step.
    // Every other lane, an infinite or NaN part among them, takes std::abs.
    [[nodiscard]] friend part_type abs(const complex_simd& a) {
        const parts_type sumOfSquares = a.re * a.re + a.im * a.im;
        const lanes_type ordinary     = (sumOfSquares <= std::numeric_limits<T>::max()) & ((sumOfSquares >= kSmallestSumOfSquares) | ((a.re == T(0)) & (a.im == T(0))));
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
        parts_type magnitude = __builtin_elementwise_sqrt(sumOfSquares);
#else
        parts_type magnitude = stdx::sqrt(sumOfSquares);
#endif
        if (!all(ordinary)) [[unlikely]] {
            magnitude = withLibraryMagnitudes(magnitude, ordinary, a);
        }
        return toPart(magnitude);
    }

private:
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
    complex_simd(const parts_type& realParts, const parts_type& imaginaryParts) : re(realParts), im(imaginaryParts) {}
#endif

    static constexpr T kSmallestSumOfSquares   = std::numeric_limits<T>::min() / std::numeric_limits<T>::epsilon();
    static constexpr T kLargestQuotientSquares = static_cast<T>(sizeof(T) == sizeof(float) ? 0x1p100 : 0x1p500);
#if !defined(GR_COMPLEX_SIMD_BUILTIN_VECTORS) && defined(__GNUC__)
    static constexpr int kChunk = std::min(N, int(stdx::native_simd<T>::size())); // the elements of one shuffle
    typedef T            gnu_vector __attribute__((vector_size(kChunk * sizeof(T))));
#endif

#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
    [[nodiscard]] static bool all(const lanes_type& lanes) { return __builtin_reduce_and(lanes) != 0; }

    static void load(parts_type& v, const T* values) { std::memcpy(&v, values, sizeof(v)); }
    static void store(const parts_type& v, T* values) { std::memcpy(values, &v, sizeof(v)); }
    static void store(const lanes_type& lanes, bool* holds) {
        for (std::size_t k = 0; k < size(); ++k) {
            holds[k] = lanes[k] != 0;
        }
    }

    [[nodiscard]] static part_type toPart(const parts_type& v) {
        alignas(64) T values[size()];
        store(v, values);
        return part_type(values, stdx::vector_aligned);
    }
    [[nodiscard]] static parts_type partsOf(const part_type& x) {
        alignas(64) T values[size()];
        x.copy_to(values, stdx::vector_aligned);
        parts_type v;
        load(v, values);
        return v;
    }
#else
    [[nodiscard]] static bool all(const lanes_type& lanes) { return stdx::all_of(lanes); }

    static void load(parts_type& v, const T* values) { v.copy_from(values, stdx::vector_aligned); }
    static void store(const parts_type& v, T* values) { v.copy_to(values, stdx::vector_aligned); }
    static void store(const lanes_type& lanes, bool* holds) { lanes.copy_to(holds, stdx::element_aligned); }

    [[nodiscard]] static const part_type&  toPart(const parts_type& v) { return v; }
    [[nodiscard]] static const parts_type& partsOf(const part_type& x) { return x; }
#endif

    // std::complex's quotient in each lane that is not ordinary
    void takeLibraryQuotients(const lanes_type& ordinary, const complex_simd& a, const complex_simd& b) {
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
        *this = withLibraryQuotients(*this, ordinary, a, b);
#else
        for (std::size_t k = 0; k < size(); ++k) {
            if (!static_cast<bool>(ordinary[k])) {
                const value_type sample = a[k] / b[k];
                re[k]                   = sample.real();
                im[k]                   = sample.imag();
            }
        }
#endif
    }

#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
    // out of line and by value: Clang otherwise moves the vectors to memory on the path that never calls this. The lanes
    // are read in arrays: Clang reads a lane of a vector by a variable index slowly.
    [[gnu::cold, gnu::noinline]] static complex_simd withLibraryQuotients(complex_simd quotient, lanes_type ordinary, complex_simd a, complex_simd b) {
        alignas(64) bool       keeps[size()];
        alignas(64) value_type quotients[size()];
        alignas(64) value_type dividends[size()];
        alignas(64) value_type divisors[size()];
        store(ordinary, keeps);
        quotient.copy_to(quotients, stdx::vector_aligned);
        a.copy_to(dividends, stdx::vector_aligned);
        b.copy_to(divisors, stdx::vector_aligned);
        for (std::size_t k = 0; k < size(); ++k) {
            if (!keeps[k]) {
                quotients[k] = dividends[k] / divisors[k];
            }
        }
        return complex_simd(quotients, stdx::vector_aligned);
    }
#endif

    // the magnitude, with std::abs in each lane that is not ordinary. The samples are read from an array: GCC passes a
    // std::complex<float> in one register, and building it there from two lanes is slow.
    [[gnu::cold, gnu::noinline]] static parts_type withLibraryMagnitudes(parts_type magnitude, lanes_type ordinary, complex_simd a) {
        alignas(64) bool       keeps[size()];
        alignas(64) T          magnitudes[size()];
        alignas(64) value_type samples[size()];
        store(ordinary, keeps);
        store(magnitude, magnitudes);
        a.copy_to(samples, stdx::vector_aligned);
        for (std::size_t k = 0; k < size(); ++k) {
            if (!keeps[k]) {
                magnitudes[k] = std::abs(samples[k]);
            }
        }
        load(magnitude, magnitudes);
        return magnitude;
    }
};
#ifdef GR_COMPLEX_SIMD_BUILTIN_VECTORS
#pragma clang diagnostic pop
#undef GR_COMPLEX_SIMD_BUILTIN_VECTORS
#endif

template<typename V>
inline constexpr bool is_complex_simd = false;
template<typename T, int N>
inline constexpr bool is_complex_simd<complex_simd<T, N>> = true;

template<typename V>
concept any_complex_simd = is_complex_simd<V>;

/// a std::complex sample type, for a typelist's any_of
template<typename T>
struct is_complex_sample : std::false_type {};
template<std::floating_point T>
struct is_complex_sample<std::complex<T>> : std::true_type {};

namespace detail {

// vir::simdize decides whether a class can be vectorized by searching for its aggregate arity:
// it brace-initializes the type at candidate member counts over [0, sizeof(T) * CHAR_BIT] until
// one succeeds. For a type it cannot vectorize the search still runs to completion, and its cost
// grows with the type's size -- a record type of a dozen container-typed fields costs gigabytes
// of compiler memory to report that it cannot. Nothing outside a trivially copyable aggregate, or a
// tuple-like of such types, survives that search, so refusing the rest here costs two type traits
// and saves the search.
//
// This is a cheap prefilter, not a decision about what vir can vectorize. A type that passes is
// still handed to vir, which makes the structural decision and may report a compile error rather
// than declining: an aggregate with a std::array<std::byte, N> member fails inside
// vir::struct_get. That is a property of vir-simd rather than of this predicate. Before the
// prefilter existed, every type reached vir::simdize unconditionally and the same shapes failed
// the same way. meta/test/qa_simd.cpp pins the resolution of each shape.
//
// vectorizable_shape is the customization point, and the only way past this predicate: specializing
// it to std::true_type for a type admits that type to vir, which is what a type needs when it wants
// structural SIMD in a shape the set below does not name, and what any type needs whose shape a
// later vir-simd learns to vectorize before the set below is widened to match. Nothing here decides
// what vir can do; it decides only what is worth asking vir about, so the escape hatch has to stay.
template<typename T>
struct vectorizable_shape : std::bool_constant<std::is_aggregate_v<T> && std::is_trivially_copyable_v<T>> {};

template<typename T>
requires std::is_arithmetic_v<T>
struct vectorizable_shape<T> : std::true_type {};

template<typename... Ts>
struct vectorizable_shape<std::tuple<Ts...>> : std::bool_constant<(vectorizable_shape<std::remove_cvref_t<Ts>>::value && ...)> {};

template<typename TFirst, typename TSecond>
struct vectorizable_shape<std::pair<TFirst, TSecond>> : std::bool_constant<vectorizable_shape<std::remove_cvref_t<TFirst>>::value && vectorizable_shape<std::remove_cvref_t<TSecond>>::value> {};

template<typename T, int N, bool = vectorizable_shape<T>::value>
struct simdize_if_vectorizable {
    using type = T;
};

template<typename T, int N>
struct simdize_if_vectorizable<T, N, true> {
    using type = vir::simdize<T, N>;
};

// a complex sample on a target with registers of 256 bits or more; in narrower ones the shuffles between the samples
// and their parts can cost more than the vectors save, and a processOne takes one sample a call
template<typename T>
inline constexpr bool vector_complex = false;
template<std::floating_point T>
inline constexpr bool vector_complex<std::complex<T>> = stdx::native_simd<T>::size() * sizeof(T) >= 32UZ;

// the samples simdize gives for N = 0; a complex sample fills two lanes of its part type
template<typename T>
inline constexpr int native_samples = int(stdx::native_simd<T>::size());
template<typename T>
inline constexpr int native_samples<std::complex<T>> = native_samples<T> / 2;

template<typename T, int N>
requires vector_complex<T>
struct simdize_if_vectorizable<T, N, false> {
    using type = complex_simd<typename T::value_type, N == 0 ? native_samples<T> : N>;
};

template<typename... Ts, int N>
requires((vector_complex<Ts> || ...) && ((vector_complex<Ts> || std::is_arithmetic_v<Ts>) && ...))
struct simdize_if_vectorizable<std::tuple<Ts...>, N, false> {
    static constexpr int kWidth = N == 0 ? std::min({native_samples<Ts>...}) : N;
    using type                  = std::tuple<typename simdize_if_vectorizable<Ts, kWidth>::type...>;
};

} // namespace detail

template<typename T, int N = 0>
using simdize = typename detail::simdize_if_vectorizable<T, N>::type;

/// the samples of a simdized type, or of a tuple of simdized types
template<typename V>
struct simdize_size;

template<typename V>
requires requires { V::size(); }
struct simdize_size<V> : std::integral_constant<std::size_t, V::size()> {};

template<typename V, typename... Vs>
requires requires { V::size(); }
struct simdize_size<std::tuple<V, Vs...>> : std::integral_constant<std::size_t, V::size()> {};

} // namespace gr::meta

#endif // GNURADIO_META_SIMD_HPP
