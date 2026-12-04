#ifndef GNURADIO_GRAPH_UTILS_HPP
#define GNURADIO_GRAPH_UTILS_HPP

#include <cassert>
#include <cctype>
#include <complex>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <map>
#include <memory>
#include <new>
#include <optional>

#include <gnuradio-4.0/meta/Attributes.hpp>
#include <gnuradio-4.0/meta/CacheLineSize.hpp>
#include <numeric>
#include <print>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef _MSC_VER
#include <cxxabi.h>
#endif

#ifdef _MSC_VER
#include <intrin.h> // __debugbreak
#endif

#if __has_include(<stdfloat>) && !defined(__ADAPTIVECPP__)
#include <stdfloat>
#endif
#include <limits>

#if !defined(__STDCPP_FLOAT32_T__) || !defined(__STDCPP_FLOAT64_T__)
// Inject into std only when C++23 stdfloat typedefs are missing.
namespace std {
using float32_t = float;
using float64_t = double;

static_assert(std::numeric_limits<float32_t>::is_iec559 && sizeof(float32_t) * 8 == 32, "float32_t must be a 32-bit IEEE 754 float");
static_assert(std::numeric_limits<float64_t>::is_iec559 && sizeof(float64_t) * 8 == 64, "float64_t must be a 64-bit IEEE 754 double");
} // namespace std
#endif

#ifndef DISABLE_SIMD
#define DISABLE_SIMD 0
#endif

namespace gr {

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push // suppress unavoidable float/int/size_t conversion warnings
#pragma GCC diagnostic ignored "-Wconversion"
#ifdef __clang__
#pragma GCC diagnostic ignored "-Wimplicit-int-float-conversion"
#pragma GCC diagnostic ignored "-Wshorten-64-to-32"
#pragma GCC diagnostic ignored "-Wimplicit-int-float-conversion"
#pragma GCC diagnostic ignored "-Wimplicit-float-conversion"
#endif
#endif

using Size_t                                = std::uint32_t; // strict type definition in view of cross-platform/cross-compiler/cross-network portability similar to 'std::size_t' (N.B. which is not portable)
inline constexpr Size_t      max_Size       = std::numeric_limits<gr::Size_t>::max();
inline constexpr std::size_t max_size       = std::numeric_limits<std::size_t>::max();
inline constexpr Size_t      undefined_Size = std::numeric_limits<gr::Size_t>::max();
inline constexpr std::size_t undefined_size = std::numeric_limits<std::size_t>::max();

template<typename T, typename U>
T cast(U value) { /// gcc/clang warning suppressing cast
    return static_cast<T>(value);
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace meta {

#if defined(NDEBUG)
inline constexpr bool kDebugBuild = false;
#else
inline constexpr bool kDebugBuild = true;
#endif

// Shallow alternative to std::invoke_result_t that avoids the libstdc++
// __invoke_result cascade. No member-function-pointer support — use std::invoke_result_t there.
template<typename F, typename... Args>
using invoke_result_t = decltype(std::declval<F>()(std::declval<Args>()...));

struct null_type {};

template<typename... Ts>
struct print_types;

// break into the debugger, then tell the compiler the path does not return
#if defined(_MSC_VER)
#define GR_TRAP()                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
    do {                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       \
        __debugbreak();                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        \
        __assume(0);                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           \
    } while (0)
#elif defined(__GNUC__) || defined(__clang__)
#define GR_TRAP() __builtin_trap()
#else
#define GR_TRAP() std::abort()
#endif

#if defined(HAVE_SOURCE_LOCATION) && HAVE_SOURCE_LOCATION
GR_ALWAYS_INLINE constexpr void precondition(bool cond, const std::source_location loc = std::source_location::current()) {
    if consteval {
        if (not cond) {
            std::unreachable();
        }
    } else {
        struct handle {
            [[noreturn]] static void failure(std::source_location const& loc) {
                std::clog << "failed precondition in " << loc.file_name() << ':' << loc.line() << ':' << loc.column() << ": `" << loc.function_name() << "`\n";
                GR_TRAP();
            }
        };

        if (not cond) [[unlikely]] {
            handle::failure(loc);
        }
    }
}
#else
GR_ALWAYS_INLINE constexpr void precondition(bool cond) {
    if consteval {
        if (not cond) {
            std::unreachable();
        }
    } else {
        struct handle {
            [[noreturn]] static void failure() {
                std::println(stderr, "failed precondition");
                GR_TRAP();
            }
        };

        if (not cond) [[unlikely]] {
            handle::failure();
        }
    }
}
#endif

template<std::size_t N, typename CharT = char>
struct fixed_string {
    CharT _data[N + 1UZ] = {};

    // types
    using value_type      = CharT;
    using pointer         = value_type*;
    using const_pointer   = const value_type*;
    using reference       = value_type&;
    using const_reference = const value_type&;
    using size_type       = size_t;
    using difference_type = std::ptrdiff_t;

    // construction and assignment
    explicit fixed_string() = default;

    template<std::convertible_to<CharT>... Chars>
    requires(sizeof...(Chars) == N) and (... and not std::is_pointer_v<Chars>)
    constexpr explicit fixed_string(Chars... chars) noexcept //
        : _data{static_cast<CharT>(chars)..., '\0'} {}

    template<size_t... Is>
    requires(sizeof...(Is) == N)
    constexpr fixed_string(std::index_sequence<Is...>, const CharT* txt) noexcept //
        : _data{txt[Is]..., '\0'} {}

    consteval fixed_string(const CharT (&txt)[N + 1]) noexcept //
        : fixed_string(std::make_index_sequence<N>(), txt) {}

    template<typename It, std::sentinel_for<It> S>
    constexpr fixed_string(It begin, S end) //
        : fixed_string(std::make_index_sequence<N>(), std::to_address(begin)) {
        precondition(std::distance(begin, end) == N);
    }

    constexpr fixed_string(const fixed_string&) noexcept = default;

    constexpr fixed_string& operator=(const fixed_string&) noexcept = default;

    // capacity
    static constexpr std::integral_constant<size_type, N> size{};

    static constexpr std::integral_constant<size_type, N> length{};

    static constexpr std::integral_constant<size_type, N> max_size{};

    [[nodiscard]] static constexpr bool empty() noexcept { return N == 0; }

    // element access
    [[nodiscard]] constexpr reference operator[](size_type pos) { return _data[pos]; }

    [[nodiscard]] constexpr const_reference operator[](size_type pos) const { return _data[pos]; }

    [[nodiscard]] constexpr reference front() { return _data[0]; }

    [[nodiscard]] constexpr const_reference front() const { return _data[0]; }

    [[nodiscard]] constexpr reference back() { return _data[N - 1]; }

    [[nodiscard]] constexpr const_reference back() const { return _data[N - 1]; }

    // string operations
    [[nodiscard]] constexpr const_pointer c_str() const noexcept { return _data; }

    [[nodiscard]] constexpr const_pointer data() const noexcept { return _data; }

    [[nodiscard]] constexpr std::string_view view() const noexcept { return {_data, N}; }

    constexpr operator std::string_view() const noexcept { return {_data, N}; }

    [[nodiscard]] explicit operator std::string() const noexcept { return {_data, N}; }

    template<size_t N2>
    [[nodiscard]] constexpr friend fixed_string<N + N2, CharT> operator+(const fixed_string& lhs, const fixed_string<N2, CharT>& rhs) noexcept {
        return [&]<size_t... Is>(std::index_sequence<Is...>) { //
            return fixed_string<N + N2, CharT>{(Is < N ? lhs[Is] : rhs[Is - N])...};
        }(std::make_index_sequence<N + N2>());
    }

    [[nodiscard]] constexpr friend fixed_string<N + 1, CharT> operator+(const fixed_string& lhs, CharT rhs) noexcept {
        return [&]<size_t... Is>(std::index_sequence<Is...>) { //
            return fixed_string<N + 1, CharT>{(Is < N ? lhs[Is] : rhs)...};
        }(std::make_index_sequence<N + 1>());
    }

    [[nodiscard]] constexpr friend fixed_string<1 + N, CharT> operator+(const CharT lhs, const fixed_string& rhs) noexcept {
        return [&]<size_t... Is>(std::index_sequence<Is...>) { //
            return fixed_string<N + 1, CharT>{(Is < 1 ? lhs : rhs[Is - 1])...};
        }(std::make_index_sequence<N + 1>());
    }

    template<size_t N2>
    [[nodiscard]] constexpr friend fixed_string<N + N2 - 1, CharT> operator+(const fixed_string& lhs, const CharT (&rhs)[N2]) noexcept {
        return [&]<size_t... Is>(std::index_sequence<Is...>) { //
            return fixed_string<N + N2 - 1, CharT>{(Is < N ? lhs[Is] : rhs[Is - N])...};
        }(std::make_index_sequence<N + N2 - 1>());
    }

    template<size_t N1>
    [[nodiscard]] constexpr friend fixed_string<N1 + N - 1, CharT> operator+(const CharT (&lhs)[N1], const fixed_string& rhs) noexcept {
        return [&]<size_t... Is>(std::index_sequence<Is...>) { //
            return fixed_string<N1 + N - 1, CharT>{(Is < N1 - 1 ? lhs[Is] : rhs[Is - N1 + 1])...};
        }(std::make_index_sequence<N1 + N - 1>());
    }

    [[nodiscard]] constexpr size_t find_char(CharT c) const noexcept {
        for (size_t i = 0; i < N; ++i) {
            if (_data[i] == c) {
                return i;
            }
        }
        return N;
    }

    template<typename NewSize>
    [[nodiscard]] friend consteval fixed_string<NewSize::value, CharT> resize(const fixed_string& old, NewSize) noexcept {
        static_assert(NewSize::value <= N);
        return fixed_string<NewSize::value, CharT>(std::make_index_sequence<NewSize::value>(), old._data);
    }

    template<typename Offset, typename NewSize = std::integral_constant<size_t, N - Offset::value>>
    [[nodiscard]] friend consteval fixed_string<NewSize::value, CharT> substring(const fixed_string& old, Offset, NewSize = {}) noexcept {
        static_assert(Offset::value + NewSize::value <= N);
        static_assert(Offset::value >= 0);
        static_assert(NewSize::value >= 0);
        return fixed_string<NewSize::value, CharT>(std::make_index_sequence<NewSize::value>(), old._data + Offset::value);
    }

    // [fixed.string.comparison], non-member comparison functions
    [[nodiscard]] friend constexpr bool operator==(const fixed_string& lhs, const fixed_string& rhs) { //
        return lhs.view() == rhs.view();
    }

    template<std::size_t N2>
    [[nodiscard]] friend constexpr bool operator==(const fixed_string&, const fixed_string<N2, CharT>&) { //
        return false;
    }

    template<size_t N2>
    requires(N2 != N + 1)
    [[nodiscard]] friend constexpr bool operator==(const fixed_string&, const CharT (&)[N2]) { //
        return false;
    }

    [[nodiscard]] friend constexpr auto operator<=>(const fixed_string& lhs, const fixed_string& rhs) { //
        return lhs.view() <=> rhs.view();
    }

    template<size_t N2>
    requires(N2 != N)
    [[nodiscard]] friend constexpr auto operator<=>(const fixed_string& lhs, const fixed_string<N2, CharT>& rhs) { //
        return lhs.view() <=> rhs.view();
    }

    template<size_t N2>
    requires(N2 != N + 1)
    [[nodiscard]] friend constexpr auto operator<=>(const fixed_string& lhs, const CharT (&rhs)[N2]) { //
        return lhs.view() <=> std::string_view(rhs, rhs + N2 - 1);
    }
};

template<fixed_string S, typename T = std::remove_const_t<decltype(S)>>
class constexpr_string;

// fixed_string deduction guides
template<typename CharT, std::convertible_to<CharT>... Rest>
fixed_string(CharT, Rest...) -> fixed_string<1 + sizeof...(Rest), CharT>;

template<typename CharT, size_t N>
fixed_string(const CharT (&str)[N]) -> fixed_string<N - 1, CharT>;

template<auto S>
fixed_string(constexpr_string<S>) -> fixed_string<S.size, typename decltype(S)::value_type>;

// fixed_string trait
template<typename T>
struct is_fixed_string : std::false_type {};

template<typename CharT, std::size_t N>
struct is_fixed_string<gr::meta::fixed_string<N, CharT>> : std::true_type {};

template<typename T>
concept FixedString = is_fixed_string<T>::value;

/**
 * Store a compile-time string as a type, rather than a value. This enables:
 *
 * 1. Passing strings as function parameters and using them in constant expressions in the function body.
 *
 * 2. Conversion to C-String and std::string_view can return a never-dangling pointer to .rodata.
 */
template<fixed_string S, typename T> // The T parameter exists solely for enabling lookup of fixed_string operators (ADL).
class constexpr_string {
public:
    static constexpr auto value = S;

    constexpr operator T() const { return value; }

    // types
    using value_type      = typename T::value_type;
    using pointer         = value_type*;
    using const_pointer   = const value_type*;
    using reference       = value_type&;
    using const_reference = const value_type&;
    using size_type       = size_t;
    using difference_type = std::ptrdiff_t;

    // capacity
    static constexpr auto size = S.size;

    static constexpr auto length = S.length;

    static constexpr auto max_size = S.max_size;

    [[nodiscard]] static constexpr bool empty() noexcept { return S.empty(); }

    // element access
    [[nodiscard]] consteval const_reference operator[](size_type pos) const { return S[pos]; }

    [[nodiscard]] consteval const_reference front() const { return S.front(); }

    [[nodiscard]] consteval const_reference back() const { return S.back(); }

    // string operations
    [[nodiscard]] consteval const_pointer c_str() const noexcept { return S.c_str(); }

    [[nodiscard]] consteval const_pointer data() const noexcept { return S.data(); }

    [[nodiscard]] consteval std::string_view view() const noexcept { return S.view(); }

    constexpr operator std::string_view() const noexcept { return S.view(); }

    constexpr operator std::string() const noexcept { return static_cast<std::string>(S); }

    template<fixed_string S2>
    consteval friend constexpr_string<S + S2> operator+(constexpr_string, constexpr_string<S2>) noexcept {
        return {};
    }

    template<typename rhs>
    requires std::same_as<decltype(rhs::value), const value_type>
    consteval friend constexpr_string<S + rhs::value> operator+(constexpr_string, rhs) noexcept {
        return {};
    }

    template<typename lhs>
    requires std::same_as<decltype(lhs::value), const value_type>
    consteval friend constexpr_string<lhs::value + S> operator+(lhs, constexpr_string) noexcept {
        return {};
    }

    template<typename c>
    requires std::same_as<decltype(c::value), const value_type>
    consteval std::integral_constant<size_t, S.find_char(c::value)> find_char(c) const noexcept {
        return {};
    }

    template<typename NewSize>
    consteval constexpr_string<resize(S, NewSize())> resize(NewSize) const noexcept {
        return {};
    }

    template<typename Offset, typename NewSize = std::integral_constant<size_t, size - Offset::value>>
    consteval constexpr_string<substring(S, Offset(), NewSize())> substring(Offset, NewSize = {}) const noexcept {
        return {};
    }
};

template<fixed_string S1, typename T1, fixed_string S2, typename T2>
consteval bool operator==(constexpr_string<S1, T1>, constexpr_string<S2, T2>) {
    return S1 == S2;
}

template<typename T>
[[nodiscard]] std::string type_name() noexcept; // defined below; needed by the template-argument renderer

namespace detail {
template<std::integral auto N>
consteval auto fixed_string_from_number_impl() {
    constexpr size_t buf_len = [] {
        auto   x   = N;
        size_t len = 0UZ;
        if constexpr (std::is_signed_v<decltype(N)>) {
            len = x < 0 ? 1UZ : 0UZ; // minus character
        }
        while (x != 0) { // count digits
            ++len;
            x /= 10;
        }
        return len;
    }();
    fixed_string<buf_len> ret{};

    constexpr bool negative = N < 0;

    // do *not* do abs(N) here to support INT_MIN
    auto   x = N;
    size_t i = buf_len;
    while (x != 0) {
        ret[--i] = static_cast<char>('0' + (negative ? -1 : 1) * static_cast<int>(x % 10));
        x /= 10;
    }
    if (negative) {
        ret[--i] = '-';
    }
    if (i != 0) { // this should be impossible
        throw i;
    }
    return ret;
}

[[nodiscard]] inline std::string stripMsvcTypeDecorations(std::string name) {
    auto eraseAll = [&name](std::string_view token, auto isTokenStart) {
        for (std::size_t pos = 0UZ; (pos = name.find(token, pos)) != std::string::npos;) {
            if (isTokenStart(pos)) {
                name.erase(pos, token.size());
            } else {
                pos += token.size();
            }
        }
    };

    const auto startsIdentifier = [&name](std::size_t pos) {
        if (pos == 0UZ) {
            return true;
        }
        const unsigned char previous = static_cast<unsigned char>(name[pos - 1UZ]);
        return !(std::isalnum(previous) || previous == '_' || previous == ':');
    };
    for (std::string_view keyword : {"class ", "struct ", "union ", "enum "}) {
        eraseAll(keyword, startsIdentifier);
    }
    eraseAll(" __ptr64", [](std::size_t) { return true; });
    return name;
}

template<typename T>
[[nodiscard]] std::string local_type_name() noexcept {
    const std::string typeName = typeid(T).name();
#ifdef _MSC_VER
    return stripMsvcTypeDecorations(typeName);
#else
    int                                    status = -1;
    std::unique_ptr<char, void (*)(char*)> demangledName(abi::__cxa_demangle(typeName.c_str(), nullptr, nullptr, &status), [](char* p) { std::free(p); });
    return (status == 0 && demangledName) ? std::string(demangledName.get()) : typeName;
#endif
}

inline std::string makePortableTypeName(std::string_view name) {
    auto trimmed = [](std::string_view view) {
        while (view.starts_with(' ')) {
            view.remove_prefix(1);
        }
        while (view.ends_with(' ')) {
            view.remove_suffix(1);
        }
        return view;
    };

    using namespace std::string_literals;
    using gr::meta::detail::local_type_name;
    // Never destroyed. A function-local static with a non-trivial destructor registers an atexit
    // handler, and this function is reachable from threads that may still run as the process exits.
    static const auto& typeMapping = *new std::array<std::pair<std::string, std::string>, 17>{{
        {local_type_name<std::int8_t>(), "int8"s}, {local_type_name<std::int16_t>(), "int16"s}, {local_type_name<std::int32_t>(), "int32"s}, {local_type_name<std::int64_t>(), "int64"s},         //
        {local_type_name<std::uint8_t>(), "uint8"s}, {local_type_name<std::uint16_t>(), "uint16"s}, {local_type_name<std::uint32_t>(), "uint32"s}, {local_type_name<std::uint64_t>(), "uint64"s}, //
        {local_type_name<float>(), "float32"s}, {local_type_name<double>(), "float64"},                                                                                                           //                                                                                                                                                                                                                                                        //
        {local_type_name<std::float32_t>(), "float32"s}, {local_type_name<std::float64_t>(), "float64"},                                                                                          //
        {local_type_name<std::string>(), "string"s},                                                                                                                                              //
        {local_type_name<std::complex<float>>(), "complex<float32>"s}, {local_type_name<std::complex<double>>(), "complex<float64>"s},                                                            //
        {local_type_name<std::complex<std::float32_t>>(), "complex<float32>"s}, {local_type_name<std::complex<std::float64_t>>(), "complex<float64>"s},                                           //
    }};

    const auto it = std::ranges::find_if(typeMapping, [&](const auto& pair) { return pair.first == name; });
    if (it != typeMapping.end()) {
        return it->second;
    }

    // The same types as `typeMapping`, spelled the way source text spells them: a registration alias or a compiler-rendered
    // template argument writes "int16_t" or "short int" where the demangler prints "short". Every entry maps to the demangled
    // spelling of the same type, so `typeMapping` still decides the portable name.
    static const auto& writtenMapping = *new std::array<std::pair<std::string, std::string>, 27>{{
        {"int8_t"s, local_type_name<std::int8_t>()}, {"std::int8_t"s, local_type_name<std::int8_t>()},                        //
        {"int16_t"s, local_type_name<std::int16_t>()}, {"std::int16_t"s, local_type_name<std::int16_t>()},                    //
        {"int32_t"s, local_type_name<std::int32_t>()}, {"std::int32_t"s, local_type_name<std::int32_t>()},                    //
        {"int64_t"s, local_type_name<std::int64_t>()}, {"std::int64_t"s, local_type_name<std::int64_t>()},                    //
        {"uint8_t"s, local_type_name<std::uint8_t>()}, {"std::uint8_t"s, local_type_name<std::uint8_t>()},                    //
        {"uint16_t"s, local_type_name<std::uint16_t>()}, {"std::uint16_t"s, local_type_name<std::uint16_t>()},                //
        {"uint32_t"s, local_type_name<std::uint32_t>()}, {"std::uint32_t"s, local_type_name<std::uint32_t>()},                //
        {"uint64_t"s, local_type_name<std::uint64_t>()}, {"std::uint64_t"s, local_type_name<std::uint64_t>()},                //
        {"float32_t"s, local_type_name<std::float32_t>()}, {"std::float32_t"s, local_type_name<std::float32_t>()},            //
        {"float64_t"s, local_type_name<std::float64_t>()}, {"std::float64_t"s, local_type_name<std::float64_t>()},            //
        {"short int"s, local_type_name<short>()}, {"short unsigned int"s, local_type_name<unsigned short>()},                 //
        {"long int"s, local_type_name<long>()}, {"long unsigned int"s, local_type_name<unsigned long>()},                     //
        {"long long int"s, local_type_name<long long>()}, {"long long unsigned int"s, local_type_name<unsigned long long>()}, //
        {"std::string"s, local_type_name<std::string>()},                                                                     //
    }};

    const auto writtenIt = std::ranges::find_if(writtenMapping, [&](const auto& pair) { return pair.first == name; });
    if (writtenIt != writtenMapping.end()) {
        const auto mappedIt = std::ranges::find_if(typeMapping, [&](const auto& pair) { return pair.first == writtenIt->second; });
        return mappedIt != typeMapping.end() ? mappedIt->second : writtenIt->second;
    }

    // Peel any pointer/reference suffix so the pointee gets normalised too, and so that MSVC's
    // "Foo<int> *" collapses onto the same spelling as GCC's "Foo<int>*".
    if (const auto suffixStart = name.find_last_not_of(" *&"); suffixStart != std::string_view::npos and suffixStart + 1UZ < name.size()) {
        std::string suffix(name.substr(suffixStart + 1UZ));
        std::erase(suffix, ' ');
        if (!suffix.empty()) {
            return makePortableTypeName(trimmed(name.substr(0UZ, suffixStart + 1UZ))) + suffix;
        }
    }

    auto stripStdPrivates = [](std::string_view _name) -> std::string {
        // There's an issue in std::regex in libstdcpp which tries to construct
        // a vector of larger-than-possible size in some cases. Need to
        // implement this manually. To simplify, we will remove any namespace
        // starting with an underscore.
        // static const std::regex stdPrivate("::_[A-Z_][a-zA-Z0-9_]*");
        // return std::regex_replace(std::string(_name), stdPrivate, std::string());
        std::string result(_name);
        std::size_t oldStart = 0UZ;
        while (true) {
            auto delStart = result.find("::_"s, oldStart);
            if (delStart == std::string::npos) {
                break;
            }

            auto delEnd = delStart + 3;
            while (delEnd < result.size() && (std::isalnum(result[delEnd]) || result[delEnd] == '_')) {
                delEnd++;
            }

            result.erase(delStart, delEnd - delStart);
            oldStart = delStart;
        }
        return result;
    };

    std::string_view view   = name;
    auto             cursor = view.find("<");
    if (cursor == std::string_view::npos) {
        return stripStdPrivates(std::string{name});
    }
    auto base = stripStdPrivates(view.substr(0, cursor));
    if (base == "std::complex") {
        base = "complex";
    }

    view.remove_prefix(cursor + 1);
    if (!view.ends_with(">")) {
        return stripStdPrivates(std::string{name});
    }
    view.remove_suffix(1);
    while (view.ends_with(' ')) {
        view.remove_suffix(1);
    }

    std::vector<std::string> params;
    std::vector<std::string> rawParams; // as the compiler spelled them, before normalisation

    std::size_t depth = 0;
    cursor            = 0;

    while (cursor < view.size()) {
        if (view[cursor] == '<') {
            depth++;
        } else if (view[cursor] == '>') {
            depth--;
        } else if (view[cursor] == ',' && depth == 0) {
            auto param = trimmed(view.substr(0, cursor));
            rawParams.emplace_back(param);
            params.push_back(makePortableTypeName(param));
            view.remove_prefix(cursor + 1);
            cursor = 0;
            continue;
        }
        cursor++;
    }
    rawParams.emplace_back(trimmed(view));
    params.push_back(makePortableTypeName(trimmed(view)));
    // DataSet<T> is DataSet<T, double>: the defaulted axis type must not alter the canonical name. The
    // test is on the spelling as given, because normalising also maps the distinct std::float64_t to
    // float64; "float64" itself is accepted so that a name already made portable maps onto itself.
    if (base == "gr::DataSet" and rawParams.size() == 2UZ and (rawParams[1] == local_type_name<double>() or rawParams[1] == "double" or rawParams[1] == "float64")) {
        params.pop_back();
    }
    auto join = [](const auto& range, std::string_view sep = ", ") -> std::string {
        std::string out;
        auto        it2  = std::ranges::begin(range);
        const auto  end2 = std::ranges::end(range);
        if (it2 != end2) {
            out += std::format("{}", *it2);
            while (++it2 != end2) {
                out += std::format("{}{}", sep, *it2);
            }
        }
        return out;
    };
    return std::format("{}<{}>", base, join(params, ", "));
}

/// Render one non-type template argument the way the Itanium demangler does, which is the spelling
/// makePortableTypeName() normalises towards. The typeid() name cannot be used for this on MSVC: it
/// mangles every integral and enum argument as a bare number ($0<n>), so `true` and `Color::Red` both
/// arrive as digits carrying no trace of their type.
template<auto kValue>
[[nodiscard]] std::string renderTemplateArgument() {
    using ValueType = decltype(kValue);
    if constexpr (std::same_as<ValueType, bool>) {
        return kValue ? "true" : "false";
    } else if constexpr (std::is_enum_v<ValueType>) {
        // the unary plus promotes a `char` underlying type to int: std::format gives `char` character
        // presentation, so an enumerator of value 65 would otherwise render as `A` instead of `65`
        return std::format("({}){}", type_name<ValueType>(), +static_cast<std::underlying_type_t<ValueType>>(kValue));
    } else {
        return std::format("{}", kValue);
    }
}

template<auto kValue>
inline constexpr bool kIsTypeSensitiveArgument = std::same_as<decltype(kValue), bool> || std::is_enum_v<decltype(kValue)>;

template<typename T>
struct TemplateArguments {
    static constexpr bool kRenderable = false;
};

template<template<typename, auto...> class Tpl, typename T0, auto... kValues>
struct TemplateArguments<Tpl<T0, kValues...>> {
    static constexpr bool kRenderable = (... || kIsTypeSensitiveArgument<kValues>);

    [[nodiscard]] static std::string render() {
        std::string out = type_name<T0>();
        ((out += ", " + renderTemplateArgument<kValues>()), ...);
        return out;
    }
};

template<template<auto...> class Tpl, auto... kValues>
struct TemplateArguments<Tpl<kValues...>> {
    static constexpr bool kRenderable = (... || kIsTypeSensitiveArgument<kValues>);

    [[nodiscard]] static std::string render() {
        std::string out;
        ((out += (out.empty() ? "" : ", ") + renderTemplateArgument<kValues>()), ...);
        return out;
    }
};

} // namespace detail

template<std::integral auto N>
inline constexpr auto fixed_string_from_number = detail::fixed_string_from_number_impl<N>();

template<std::integral auto N>
requires(N >= 0 and N < 10)
inline constexpr auto fixed_string_from_number<N> = fixed_string<1>('0' + N);

template<std::integral auto N>
using constexpr_string_from_number_t = constexpr_string<fixed_string_from_number<N>>;

template<std::integral auto N>
inline constexpr constexpr_string_from_number_t<N> constexpr_string_from_number_v{};

template<int N>
[[deprecated("use fixed_string_from_number<N> or constexpr_string_from_number_v<N> instead")]]
constexpr auto make_fixed_string() noexcept {
    return fixed_string_from_number<N>;
}

static_assert(fixed_string("0") == fixed_string_from_number<0>);
static_assert(fixed_string("1") == fixed_string_from_number<1>);
static_assert(fixed_string("-1") == fixed_string_from_number<-1>);
static_assert(fixed_string("2") == fixed_string_from_number<2>);
static_assert(fixed_string("123") == fixed_string_from_number<123>);
static_assert((fixed_string("out") + fixed_string_from_number<123>) == fixed_string("out123"));

template<typename T>
[[nodiscard]] std::string type_name() noexcept {
    const std::string localName = detail::local_type_name<T>();
#ifdef _MSC_VER
    // MSVC's typeid() spelling renders bool and enum template arguments as bare numbers, losing the
    // information the Itanium demangler keeps ("true", "(gr::Color)0"). Rebuild those template-ids
    // from the arguments themselves so a type reads the same on either toolchain. these names are
    // block registration keys and end up in serialised graphs, so they have to agree across platforms.
    if constexpr (detail::TemplateArguments<T>::kRenderable) {
        if (const auto baseEnd = localName.find('<'); baseEnd != std::string::npos) {
            return std::format("{}<{}>", localName.substr(0UZ, baseEnd), detail::TemplateArguments<T>::render());
        }
    }
#endif
    return detail::makePortableTypeName(localName);
}

namespace detail {

inline std::string shorten_qualified_name(std::string_view name) {
    using namespace std::string_view_literals;

    const bool hasLeading   = name.starts_with("::"sv);
    const bool hasTrailing  = name.ends_with("::"sv);
    const auto toStringView = [](auto&& r) { return std::string_view(r.begin(), r.end()); };

    std::vector<std::string_view> parts;
    for (auto&& token : name | std::views::split("::"sv)) {
        if (auto sv = toStringView(token); !sv.empty()) {
            parts.push_back(sv);
        }
    }

    if (parts.empty()) {
        return hasLeading || hasTrailing ? "::" : "";
    }

    std::string result;
    if (hasLeading) {
        result += "::"sv;
    }

    if (parts.size() == 1UZ) {
        result += hasTrailing ? std::string(1, parts.front().front()) : std::string(parts.front());
    } else {
        for (auto&& part : parts | std::views::take(parts.size() - 1UZ)) {
            result += part.front();
        }
        if (!hasTrailing) {
            result += "::";
        }
        result += parts.back();
    }

    if (hasTrailing) {
        result += "::";
    }

    return result;
}

} // namespace detail

// shortens every qualified name in the string to the initials of its leading components plus
// the final one, leaving template brackets and other separators in place — a templated name
// is a sequence of qualified names, and shortening across its brackets scrambles it
inline std::string shorten_type_name(std::string_view name) {
    const auto isNamePart = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == ':'; };

    std::string result;
    std::size_t i = 0UZ;
    while (i < name.size()) {
        if (isNamePart(name[i])) {
            std::size_t j = i;
            while (j < name.size() && isNamePart(name[j])) {
                ++j;
            }
            result += detail::shorten_qualified_name(name.substr(i, j - i));
            i = j;
        } else {
            result += name[i++];
        }
    }
    return result;
}

template<fixed_string val>
struct message_type {};

template<class... T>
constexpr bool always_false = false;

inline constexpr std::size_t invalid_index              = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t default_message_port_index = std::numeric_limits<std::size_t>::max() - 1UZ;

/**
 * T is tuple-like if it implements std::tuple_size, std::tuple_element, and std::get.
 * Tuples with size 0 are excluded.
 */
template<typename T>
concept tuple_like = (std::tuple_size<T>::value > 0) && requires(T tup) {
    { std::get<0>(tup) } -> std::same_as<typename std::tuple_element_t<0, T>&>;
};

template<template<typename...> class Template, typename Class>
struct is_instantiation : std::false_type {};

template<template<typename...> class Template, typename... Args>
struct is_instantiation<Template, Template<Args...>> : std::true_type {};
template<typename Class, template<typename...> class Template>
concept is_instantiation_of = is_instantiation<Template, Class>::value;

template<typename T>
concept map_type = is_instantiation_of<T, std::map> || is_instantiation_of<T, std::unordered_map>;

template<typename T>
concept vector_type = is_instantiation_of<std::remove_cv_t<T>, std::vector>;

template<typename T>
struct is_std_array_type : std::false_type {};

template<typename T, std::size_t N>
struct is_std_array_type<std::array<T, N>> : std::true_type {};

template<typename T>
concept array_type = is_std_array_type<std::remove_cv_t<T>>::value;

template<typename T, typename V = void>
concept array_or_vector_type = (vector_type<T> || array_type<T>) && (std::same_as<V, void> || std::same_as<typename T::value_type, V>);

template<typename T>
concept complex_like = std::is_same_v<T, std::complex<float>> || std::is_same_v<T, std::complex<double>>;

namespace detail {
template<typename TPort>
consteval auto staticPortName() {
    if constexpr (requires { TPort::Name; }) {
        return TPort::Name;
    } else {
        // should never see a tuple here => needs to be flattened into given PortList earlier
        return TPort::value_type::Name;
    }
}
} // namespace detail

template<fixed_string Name, typename PortList>
consteval std::size_t indexForName() {
    auto helper = []<std::size_t... Ids>(std::index_sequence<Ids...>) {
        constexpr int n_matches = ((detail::staticPortName<typename PortList::template at<Ids>>() == Name) + ...);
        static_assert(n_matches <= 1, "Multiple ports with that name were found. The name must be unique. You can "
                                      "still use a port index instead.");
        static_assert(n_matches == 1, "No port with the given name exists.");
        constexpr std::size_t result = (((detail::staticPortName<typename PortList::template at<Ids>>() == Name) * Ids) + ...);
        return result;
    };
    return helper(std::make_index_sequence<PortList::size>());
}

template<template<typename> typename Pred, typename... Items>
struct find_type;

template<template<typename> typename Pred>
struct find_type<Pred> {
    using type = std::tuple<>;
};

template<template<typename> typename Pred, typename First, typename... Rest>
struct find_type<Pred, First, Rest...> {
    using type = decltype(std::tuple_cat(std::conditional_t<Pred<First>::value, std::tuple<First>, std::tuple<>>(), typename find_type<Pred, Rest...>::type()));
};

template<template<typename> typename Pred, typename... Items>
using find_type_t = typename find_type<Pred, Items...>::type;

template<typename Tuple, typename Default = void>
struct get_first_or_default;

template<typename First, typename... Rest, typename Default>
struct get_first_or_default<std::tuple<First, Rest...>, Default> {
    using type = First;
};

template<typename Default>
struct get_first_or_default<std::tuple<>, Default> {
    using type = Default;
};

template<typename Tuple, typename Default = void>
using get_first_or_default_t = typename get_first_or_default<Tuple, Default>::type;

template<typename... Lambdas>
struct overloaded : Lambdas... {
    using Lambdas::operator()...;
};

template<typename... Lambdas>
overloaded(Lambdas...) -> overloaded<Lambdas...>;

namespace detail {
template<template<typename...> typename Mapper, template<typename...> typename Wrapper, typename... Args>
Wrapper<Mapper<Args>...>* type_transform_impl(Wrapper<Args...>*);

template<template<typename...> typename Mapper, typename T>
Mapper<T>* type_transform_impl(T*);

template<template<typename...> typename Mapper>
void* type_transform_impl(void*);
} // namespace detail

template<template<typename...> typename Mapper, typename T>
using type_transform = std::remove_pointer_t<decltype(detail::type_transform_impl<Mapper>(static_cast<T*>(nullptr)))>;

template<typename Arg, typename... Args>
auto safe_min(Arg&& arg, Args&&... args) {
    if constexpr (sizeof...(Args) == 0) {
        return arg;
    } else {
        return std::min(std::forward<Arg>(arg), std::forward<Args>(args)...);
    }
}

template<typename Arg, typename... Args>
auto safe_pair_min(Arg&& arg, Args&&... args) {
    if constexpr (sizeof...(Args) == 0) {
        return arg;
    } else {
        return std::make_pair(std::min(std::forward<Arg>(arg).first, std::forward<Args>(args).first...), std::min(std::forward<Arg>(arg).second, std::forward<Args>(args).second...));
    }
}

template<typename Function, typename Tuple, typename... Tuples>
void tuple_for_each(Function&& function, Tuple&& tuple, Tuples&&... tuples) {
    static_assert(((std::tuple_size_v<std::remove_cvref_t<Tuple>> == std::tuple_size_v<std::remove_cvref_t<Tuples>>) && ...));
    [&]<std::size_t... Idx>(std::index_sequence<Idx...>) {
        [[maybe_unused]] auto helper = [&]<std::size_t I>() { function(std::get<I>(tuple), std::get<I>(tuples)...); };
        (helper.template operator()<Idx>(), ...);
    }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<Tuple>>>());
}

template<typename Function, typename Tuple, typename... Tuples>
void tuple_for_each_enumerate(Function&& function, Tuple&& tuple, Tuples&&... tuples) {
    static_assert(((std::tuple_size_v<std::remove_cvref_t<Tuple>> == std::tuple_size_v<std::remove_cvref_t<Tuples>>) && ...));
    [&]<std::size_t... Idx>(std::index_sequence<Idx...>) {
        [[maybe_unused]] auto helper = [&]<std::size_t I>() { function(std::integral_constant<std::size_t, I>{}, std::get<I>(tuple), std::get<I>(tuples)...); };
        (helper.template operator()<Idx>(), ...);
    }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<Tuple>>>());
}

template<typename Function, typename Tuple, typename... Tuples>
auto tuple_transform(Function&& function, Tuple&& tuple, Tuples&&... tuples) {
    static_assert(((std::tuple_size_v<std::remove_cvref_t<Tuple>> == std::tuple_size_v<std::remove_cvref_t<Tuples>>) && ...));
    return [&]<std::size_t... Idx>(std::index_sequence<Idx...>) {
        [[maybe_unused]] auto helper = [&]<std::size_t I>() { return function(std::get<I>(tuple), std::get<I>(tuples)...); };
        return std::make_tuple(helper.template operator()<Idx>()...);
    }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<Tuple>>>());
}

template<typename Function, typename Tuple, typename... Tuples>
auto tuple_transform_enumerated(Function&& function, Tuple&& tuple, Tuples&&... tuples) {
    static_assert(((std::tuple_size_v<std::remove_cvref_t<Tuple>> == std::tuple_size_v<std::remove_cvref_t<Tuples>>) && ...));
    return [&]<std::size_t... Idx>(std::index_sequence<Idx...>) {
        [[maybe_unused]] auto helper = [&]<std::size_t I>() { return function(std::integral_constant<std::size_t, I>{}, std::get<I>(tuple), std::get<I>(tuples)...); };
        return std::make_tuple(helper.template operator()<Idx>()...);
    }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<Tuple>>>());
}

static_assert(std::is_same_v<std::vector<int>, type_transform<std::vector, int>>);
static_assert(std::is_same_v<std::tuple<std::vector<int>, std::vector<float>>, type_transform<std::vector, std::tuple<int, float>>>);
static_assert(std::is_same_v<void, type_transform<std::vector, void>>);

namespace detail {

template<typename T>
concept HasValueType = requires { typename T::value_type; };

template<typename T, typename = void>
struct fundamental_base_value_type {
    using type = T;
};

template<HasValueType T>
struct fundamental_base_value_type<T> {
    using type = typename fundamental_base_value_type<typename T::value_type>::type;
};

} // namespace detail

template<typename T>
using fundamental_base_value_type_t = typename detail::fundamental_base_value_type<T>::type;

static_assert(std::is_same_v<fundamental_base_value_type_t<int>, int>);
static_assert(std::is_same_v<fundamental_base_value_type_t<std::vector<float>>, float>);
static_assert(std::is_same_v<fundamental_base_value_type_t<std::vector<std::complex<double>>>, double>);

template<typename T>
concept string_like = std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || std::is_convertible_v<T, std::string_view>;

namespace detail {
template<typename T>
struct is_const_member_function : std::false_type {};

template<typename T, typename TReturn, typename... Args>
struct is_const_member_function<TReturn (T::*)(Args...) const> : std::true_type {};

template<typename T, typename TReturn, typename... Args>
struct is_const_member_function<TReturn (T::*)(Args...) const noexcept> : std::true_type {};

template<typename T>
struct is_noexcept_member_function : std::false_type {};

template<typename T, typename TReturn, typename... Args>
struct is_noexcept_member_function<TReturn (T::*)(Args...) noexcept> : std::true_type {};

template<typename T, typename TReturn, typename... Args>
struct is_noexcept_member_function<TReturn (T::*)(Args...) const noexcept> : std::true_type {};
} // namespace detail

template<typename T>
concept IsConstMemberFunction = std::is_member_function_pointer_v<T> && detail::is_const_member_function<T>::value;

template<typename T>
concept IsNoexceptMemberFunction = std::is_member_function_pointer_v<T> && detail::is_noexcept_member_function<T>::value;

} // namespace meta

/** A scalar arithmetic or supported complex number. */
template<typename T>
concept arithmetic_or_complex_like = std::is_arithmetic_v<std::remove_cvref_t<T>> || meta::complex_like<std::remove_cvref_t<T>>;

/** Extension point for compact numeric wrappers that can use arithmetic stream-port handling. */
template<typename T>
struct is_arithmetic_sample : std::bool_constant<arithmetic_or_complex_like<T>> {};

/** A complex number of any arithmetic type, such as the std::complex<std::int16_t> of a radio. */
template<typename T>
requires std::is_arithmetic_v<T>
struct is_arithmetic_sample<std::complex<T>> : std::true_type {};

template<typename T>
inline constexpr bool is_arithmetic_sample_v = is_arithmetic_sample<std::remove_cvref_t<T>>::value;

template<typename T>
concept arithmetic_sample_like = is_arithmetic_sample_v<T>;

template<typename Fn>
struct on_scope_exit {
    Fn function;
    on_scope_exit(Fn fn) : function(std::move(fn)) {}
    on_scope_exit(const on_scope_exit&)            = delete;
    on_scope_exit(on_scope_exit&&)                 = delete;
    on_scope_exit& operator=(const on_scope_exit&) = delete;
    on_scope_exit& operator=(on_scope_exit&&)      = delete;
    ~on_scope_exit() { function(); }
};

struct normalise_t {};
inline constexpr normalise_t normalise{};

struct Ratio {
    // data first
    std::int32_t numerator{1};
    std::int32_t denominator{1};

    static constexpr Ratio invalid() noexcept { return Ratio{0, 0}; }

    constexpr Ratio(std::int32_t n = 1, std::int32_t d = 1) noexcept : numerator(n), denominator(d) {}
    constexpr Ratio(std::int32_t n, std::int32_t d, normalise_t) noexcept : Ratio(n, d) { normalise(); }

    explicit constexpr Ratio(std::string_view sv) noexcept : Ratio(parse(sv).value_or(invalid())) {}
    explicit constexpr Ratio(std::string_view sv, normalise_t) noexcept : Ratio(sv) { normalise(); }

    template<class R> // std::ratio<N,D>
    constexpr static Ratio from() {
        return Ratio(R::num, R::den);
    }

    constexpr std::int32_t num() const noexcept { return numerator; }
    constexpr std::int32_t den() const noexcept { return denominator; }

    template<typename T = double>
    constexpr T value() const noexcept {
        return static_cast<T>(numerator) / static_cast<T>(denominator);
    }

    constexpr Ratio reciprocal() const {
        assert(numerator != 0);
        return Ratio(denominator, numerator);
    }

    friend constexpr Ratio operator+(const Ratio& a, const Ratio& b) {
        // minimise overflow: a/b + c/d = (a*lcm_den/b)*lcm_den + ...
        auto g = std::gcd(a.denominator, b.denominator);
        // a/b + c/d = (a*(d/g) + c*(b/g)) / lcm
        std::int32_t l = b.denominator / g;
        std::int32_t r = a.denominator / g;
        return Ratio(a.numerator * l + b.numerator * r, a.denominator * l);
    }

    friend constexpr Ratio operator-(const Ratio& a, const Ratio& b) {
        auto         g = std::gcd(a.denominator, b.denominator);
        std::int32_t l = b.denominator / g;
        std::int32_t r = a.denominator / g;
        return Ratio(a.numerator * l - b.numerator * r, a.denominator * l);
    }

    friend constexpr Ratio operator*(const Ratio& a, const Ratio& b) {
        auto g1 = std::gcd(a.numerator, b.denominator);
        auto g2 = std::gcd(b.numerator, a.denominator);
        return Ratio((a.numerator / g1) * (b.numerator / g2), (a.denominator / g2) * (b.denominator / g1));
    }

    friend constexpr Ratio operator/(const Ratio& a, const Ratio& b) {
        assert(b.numerator != 0);
        // a/b ÷ c/d = (a*d)/(b*c)
        auto g1 = std::gcd(a.numerator, b.numerator);
        auto g2 = std::gcd(a.denominator, b.denominator);
        return Ratio((a.numerator / g1) * (b.denominator / g2), (a.denominator / g2) * (b.numerator / g1));
    }

    friend constexpr Ratio operator-(const Ratio& r) { return Ratio(-r.numerator, r.denominator); }
    friend constexpr auto  operator<=>(const Ratio& a, const Ratio& b) = default;
    friend constexpr bool  operator==(const Ratio& a, const Ratio& b)  = default;

    constexpr Ratio& operator+=(const Ratio& other) { return *this = *this + other; }
    constexpr Ratio& operator-=(const Ratio& other) { return *this = *this - other; }
    constexpr Ratio& operator*=(const Ratio& other) { return *this = *this * other; }
    constexpr Ratio& operator/=(const Ratio& other) { return *this = *this / other; }

    // helper
    static constexpr std::optional<Ratio> parse(std::string_view sv) noexcept {
        constexpr auto parse = [](std::string_view s) -> std::optional<std::int32_t> {
            if (s.empty()) {
                return std::nullopt;
            }

            bool        neg = (s.front() == '-');
            std::size_t i   = (s.front() == '+' || neg) ? 1 : 0;
            if (i == s.size()) {
                return std::nullopt;
            }

            std::int32_t   v = 0;
            constexpr auto M = std::numeric_limits<std::int32_t>::max();
            constexpr auto m = std::numeric_limits<std::int32_t>::min();

            for (; i < s.size(); ++i) {
                char c = s[i];
                if (c < '0' || c > '9') {
                    return std::nullopt;
                }
                const std::int32_t d = c - '0';

                if (!neg) {
                    if (v > (M - d) / 10) {
                        return std::nullopt;
                    }
                    v = v * 10 + d;
                } else {
                    if (v < (m + d) / 10) {
                        return std::nullopt;
                    }
                    v = v * 10 - d;
                }
            }
            return v;
        };

        const auto slash = sv.find('/');
        const auto lhs   = sv.substr(0, slash);
        const auto rhs   = (slash == std::string_view::npos) ? std::string_view{"1"} : sv.substr(slash + 1);

        auto n = parse(lhs);
        auto d = parse(rhs);
        if (!n || !d || *d == 0) {
            return std::nullopt;
        }
        return Ratio{*n, *d};
    }

    constexpr void normalise() {
        if (denominator == 0) {
            std::unreachable();
        }
        if (denominator < 0) {
            denominator = -denominator;
            numerator   = -numerator;
        }
        if (auto g = std::gcd(numerator, denominator); g > 1) {
            numerator /= g;
            denominator /= g;
        }
    }
};

} // namespace gr

template<>
struct std::formatter<gr::Ratio> : std::formatter<std::string_view> {
    template<class FormatContext>
    auto format(const gr::Ratio& r, FormatContext& ctx) const {
        return std::formatter<std::string_view>::format((r.den() == 1) ? std::format("{}", r.num()) : std::format("{}/{}", r.num(), r.den()), ctx);
    }
};

#endif // include guard
