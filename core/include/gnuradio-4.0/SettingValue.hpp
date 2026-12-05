#ifndef GNURADIO_SETTING_VALUE_HPP
#define GNURADIO_SETTING_VALUE_HPP

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <concepts>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Exception.hpp>
#include <gnuradio-4.0/Export.hpp>
#include <gnuradio-4.0/PmtTypeHelpers.hpp>
#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/Tensor.hpp>
#include <gnuradio-4.0/Value.hpp>
#include <gnuradio-4.0/meta/reflection.hpp>
#include <gnuradio-4.0/meta/utils.hpp>

namespace gr::settings {

// one entry of a refusal: the call was refused and no key of it took effect, or a read named an undeclared key
struct Rejection {
    std::string key; // empty for an entry that names no key, such as a faulty description
    std::string reason;

    bool operator==(const Rejection&) const = default;
};

using Rejected = std::vector<Rejection>;

// the entries as one text, `key, key: reason` for the keys that share a reason, or the reason alone for an entry that
// names no key
[[nodiscard]] inline std::string describeRejected(const Rejected& rejected) {
    std::vector<std::pair<std::string, std::string>> byReason; // the keys of one reason, in the order the reasons come
    for (const Rejection& entry : rejected) {
        const auto same = std::ranges::find(byReason, entry.reason, &std::pair<std::string, std::string>::second);
        if (same == byReason.end()) {
            byReason.emplace_back(entry.key, entry.reason);
        } else if (!entry.key.empty()) {
            same->first += same->first.empty() ? entry.key : ", " + entry.key;
        }
    }
    std::string text;
    for (const auto& [keys, reason] : byReason) {
        text += std::format("{}{}{}{}", text.empty() ? "" : "; ", keys, keys.empty() ? "" : ": ", reason);
    }
    return text;
}

// the entries as a host reads them, each key as `<block>.<key>` and an entry that names no key as `<block>`, where
// `block` is the unique name of the refusing block or scheduler
[[nodiscard]] inline Rejected keyedByBlock(std::string_view block, Rejected rejected) {
    for (Rejection& entry : rejected) {
        entry.key = entry.key.empty() ? std::string(block) : std::format("{}.{}", block, entry.key);
    }
    return rejected;
}

// the refusal of settings where no result carries one: a constructor's, or the loader's while it builds a graph. The
// message names the refused entries, which `rejected` holds, and `block` is the unique name of the block or scheduler
// that refused them. Its destructor is defined in gnuradio-shared-state, as that of gr::exception, so that a catch in
// one shared object recognizes the type thrown in another
struct GNURADIO_EXPORT RefusedSettings : gr::exception {
    Rejected    rejected;
    std::string block; // the unique name of the refusing block or scheduler

    RefusedSettings(std::string_view msg, Rejected entries, std::string_view blockName, std::source_location location = std::source_location::current()) : gr::exception(msg, location), rejected(std::move(entries)), block(blockName) {}
    RefusedSettings(const RefusedSettings&)            = default;
    RefusedSettings(RefusedSettings&&)                 = default;
    RefusedSettings& operator=(const RefusedSettings&) = default;
    RefusedSettings& operator=(RefusedSettings&&)      = default;
    ~RefusedSettings() override;
};

// the causes of a call's pending value; where several apply, the first is given. A `noWait` call, or one on a scheduler's
// worker thread, waits for no apply, since the apply may need that thread. It names the work call, or, while an apply
// is under way, that apply, which applies the key when it ends; a work call's apply leaves the key to the next work
// call. A set() on a running scheduler returns each of its keys pending for its next start and waits for no apply. A
// read's pending value gives no cause
inline constexpr std::string_view kPendingNotRunning = "not running";
inline constexpr std::string_view kPendingOnWorker   = "applies at the block's next work call";
inline constexpr std::string_view kPendingQueued     = "queued while the block's settings are busy";
inline constexpr std::string_view kPendingTimeout    = "timeout";
inline constexpr std::string_view kPendingNextStart  = "applies at the scheduler's next start";

// a call's timeout: `noWait` and any negative duration do not wait, and no timeout given waits the scheduler's
// default, else `kDefaultTimeout`
inline constexpr std::chrono::milliseconds noWait{0};
inline constexpr std::chrono::milliseconds kDefaultTimeout{1000};
using Timeout = std::optional<std::chrono::milliseconds>;

namespace detail {

template<typename T>
inline constexpr bool kIsComplex = false;
template<typename T>
inline constexpr bool kIsComplex<std::complex<T>> = true;

template<typename T>
concept SettingScalar = std::same_as<T, bool> || std::integral<T> || std::floating_point<T> || kIsComplex<T>;

// two values are the same when equal or both not-a-number, part by part for a complex number and element by element
// for a list of numbers
template<typename T>
[[nodiscard]] constexpr bool sameNumber(const T& left, const T& right) {
    if constexpr (std::floating_point<T>) {
        return left == right || (std::isnan(left) && std::isnan(right));
    } else if constexpr (kIsComplex<T>) {
        return sameNumber(left.real(), right.real()) && sameNumber(left.imag(), right.imag());
    } else if constexpr (requires { requires std::floating_point<std::ranges::range_value_t<T>> || kIsComplex<std::ranges::range_value_t<T>>; }) {
        return std::ranges::equal(left, right, [](const auto& one, const auto& two) { return sameNumber(one, two); });
    } else {
        return left == right;
    }
}

// a number as a floating-point or complex T at the nearest value T holds: an integer rounds to the nearest T, a finite
// floating-point value past T's range is refused, a NaN or an infinity passes as itself, a complex value converts part
// by part and a real one takes a zero imaginary part
template<typename T, typename S>
requires(std::floating_point<T> || kIsComplex<T>)
[[nodiscard]] std::expected<T, std::string> nearestNumber(const S& source) {
    if constexpr (kIsComplex<T> && kIsComplex<S>) {
        const std::expected<typename T::value_type, std::string> real = nearestNumber<typename T::value_type>(source.real());
        const std::expected<typename T::value_type, std::string> imag = nearestNumber<typename T::value_type>(source.imag());
        if (!real || !imag) {
            return std::unexpected(real ? imag.error() : real.error());
        }
        return T{*real, *imag};
    } else if constexpr (kIsComplex<T>) {
        return nearestNumber<typename T::value_type>(source).transform([](typename T::value_type real) { return T{real}; });
    } else if constexpr (std::integral<S> && !std::same_as<S, bool>) {
        return static_cast<T>(source);
    } else {
        if constexpr (std::floating_point<S>) {
            if (!std::isfinite(source)) {
                return static_cast<T>(source);
            }
        }
        return pmt::convert_safely<T>(source);
    }
}

// the source as a T when T holds it exactly; a complex value converts part by part, a real number to a complex one
// with a zero imaginary part, a text to a text or to the enumerator it names
template<typename T, typename S>
[[nodiscard]] std::optional<T> exactCast(const S& source) {
    if constexpr (std::same_as<T, S>) {
        return source;
    } else if constexpr (std::convertible_to<const S&, std::string_view> && std::constructible_from<T, std::string_view>) { // a text of another allocator
        return T(std::string_view(source));
    } else if constexpr (std::is_enum_v<T> && std::convertible_to<const S&, std::string_view>) {
        return gr::meta::parseEnum<T>(std::string_view(source));
    } else if constexpr (!SettingScalar<S> || !SettingScalar<T>) {
        return std::nullopt;
    } else if constexpr (std::integral<S> || std::integral<T> || (kIsComplex<S> && !kIsComplex<T>)) { // convert_safely converts an integer source or target only exactly, and refuses a complex source for a real T
        const std::expected<T, std::string> converted = pmt::convert_safely<T>(source);
        return converted ? std::optional<T>(*converted) : std::nullopt;
    } else { // the nearest T, when it converts back to the source
        const auto backToSource = [](const T& value) -> S {
            if constexpr (kIsComplex<S>) {
                return S{static_cast<typename S::value_type>(value.real()), static_cast<typename S::value_type>(value.imag())};
            } else if constexpr (kIsComplex<T>) {
                return static_cast<S>(value.real());
            } else {
                return static_cast<S>(value);
            }
        };
        const std::expected<T, std::string> nearest = nearestNumber<T>(source);
        return nearest && sameNumber(backToSource(*nearest), source) ? std::optional<T>(*nearest) : std::nullopt;
    }
}

template<typename T>
inline constexpr bool kIsSequence = gr::meta::vector_type<T> || gr::meta::array_type<T> || is_tensor<T>;

/**
 * @brief The type a setting holds, in the terms of a stored `pmt::Value`.
 *
 * A scalar setting has the container `Scalar`, `Complex` or `String`; a list has `Tensor` and its element type, a text
 * list the element `String`; a map has `Map`. The element `Monostate` marks a setting that takes any value.
 */
struct SettingType {
    pmt::Value::ValueType     element   = pmt::Value::ValueType::Monostate;
    pmt::Value::ContainerType container = pmt::Value::ContainerType::Scalar;
    std::size_t               extent    = 0UZ; // the element count of a fixed-size list; 0 for any count

    [[nodiscard]] bool isInteger() const noexcept { return container == pmt::Value::ContainerType::Scalar && element >= pmt::Value::ValueType::Int8 && element <= pmt::Value::ValueType::UInt64; }
    [[nodiscard]] bool isNumber() const noexcept { return isInteger() || (container == pmt::Value::ContainerType::Scalar && (element == pmt::Value::ValueType::Float32 || element == pmt::Value::ValueType::Float64)); }
    [[nodiscard]] bool isText() const noexcept { return container == pmt::Value::ContainerType::String; }
    [[nodiscard]] bool isBool() const noexcept { return container == pmt::Value::ContainerType::Scalar && element == pmt::Value::ValueType::Bool; }

    bool operator==(const SettingType&) const = default;
};

// the spelling of a type in the metadata and in a recipe parameter's declaration: `float32`, `str`, `map`, `float32_vector`
[[nodiscard]] std::string                typeName(const SettingType& type);
[[nodiscard]] std::optional<SettingType> parseTypeName(std::string_view name);

template<typename T>
inline constexpr bool kIsText = std::same_as<T, std::string> || std::same_as<T, std::pmr::string>;

// the fixed-width integer of a field's size and signedness; `std::size_t` is `uint64` on a 64-bit platform and `uint32` on wasm32
template<typename T>
using StoredScalar = std::conditional_t<std::same_as<T, bool> || !std::integral<T>, T,
    std::conditional_t<std::is_signed_v<T>,                                                                                                                                      //
        std::conditional_t<sizeof(T) == 1UZ, std::int8_t, std::conditional_t<sizeof(T) == 2UZ, std::int16_t, std::conditional_t<sizeof(T) == 4UZ, std::int32_t, std::int64_t>>>, //
        std::conditional_t<sizeof(T) == 1UZ, std::uint8_t, std::conditional_t<sizeof(T) == 2UZ, std::uint16_t, std::conditional_t<sizeof(T) == 4UZ, std::uint32_t, std::uint64_t>>>>>;

template<typename T>
[[nodiscard]] consteval pmt::Value::ValueType elementTypeOf() {
    using S = StoredScalar<T>;
    if constexpr (kIsText<S> || std::is_enum_v<S>) {
        return pmt::Value::ValueType::String;
    } else if constexpr (std::same_as<S, pmt::Value>) {
        return pmt::Value::ValueType::Monostate;
    } else {
        return pmt::detail::valueTypeFor<S>();
    }
}

template<typename T>
[[nodiscard]] consteval pmt::Value::ContainerType scalarContainerOf() {
    if constexpr (kIsComplex<T>) {
        return pmt::Value::ContainerType::Complex;
    } else if constexpr (kIsText<T> || std::is_enum_v<T>) {
        return pmt::Value::ContainerType::String;
    } else {
        return pmt::Value::ContainerType::Scalar;
    }
}

template<typename T>
[[nodiscard]] consteval SettingType settingTypeOf() {
    if constexpr (std::same_as<T, property_map>) {
        return {.element = pmt::Value::ValueType::Value, .container = pmt::Value::ContainerType::Map};
    } else if constexpr (kIsSequence<T>) {
        std::size_t extent = 0UZ;
        if constexpr (gr::meta::array_type<T>) {
            extent = std::tuple_size_v<T>;
        }
        return {.element = elementTypeOf<typename T::value_type>(), .container = pmt::Value::ContainerType::Tensor, .extent = extent};
    } else {
        return {.element = elementTypeOf<T>(), .container = scalarContainerOf<T>()};
    }
}

// the extents a list keeps: a tensor's own from rank two, else its element count
template<typename TList>
[[nodiscard]] std::vector<std::size_t> listExtents(const TList& list) {
    if constexpr (is_tensor<TList>) {
        if (list.rank() > 1UZ) {
            return std::vector<std::size_t>(list.extents().begin(), list.extents().end());
        }
    }
    return {static_cast<std::size_t>(std::ranges::size(list))};
}

template<typename T>
[[nodiscard]] std::optional<T> losslessAs(const pmt::Value& value);

template<typename T>
[[nodiscard]] std::optional<T> losslessSequenceAs(const pmt::Value& value) {
    using TElement = typename T::value_type;
    std::optional<std::vector<TElement>> elements;
    std::vector<std::size_t>             extents;
    pmt::ValueVisitor([&elements, &extents]<typename TStored>(const TStored& stored) {
        if constexpr (is_tensor<TStored>) {
            extents = listExtents(stored);
            std::vector<TElement> out;
            out.reserve(stored.size());
            for (const auto& element : stored) {
                std::optional<TElement> converted;
                if constexpr (std::same_as<typename TStored::value_type, pmt::Value>) {
                    converted = losslessAs<TElement>(element);
                } else {
                    converted = exactCast<TElement>(element);
                }
                if (!converted) {
                    return;
                }
                out.push_back(std::move(*converted));
            }
            elements = std::move(out);
        }
    }).visit(value);
    if (!elements) {
        return std::nullopt;
    }
    if constexpr (gr::meta::vector_type<T>) {
        return T(elements->begin(), elements->end());
    } else if constexpr (gr::meta::array_type<T>) {
        if (elements->size() != std::tuple_size_v<T>) {
            return std::nullopt;
        }
        T out{};
        std::ranges::move(*elements, out.begin());
        return out;
    } else {
        T out(extents_from, extents);
        std::ranges::move(*elements, out.begin());
        return out;
    }
}

// the value as a T when T holds it without loss; a text reads as a text or an enumerator's name, a list element by element
template<typename T>
[[nodiscard]] std::optional<T> losslessAs(const pmt::Value& value) {
    if constexpr (std::same_as<T, pmt::Value>) {
        return value;
    } else if constexpr (std::same_as<T, std::string> || std::same_as<T, std::pmr::string>) {
        return value.is_string() ? std::optional<T>(T(value.value_or(std::string_view{}))) : std::nullopt;
    } else if constexpr (std::is_enum_v<T>) {
        return value.is_string() ? gr::meta::parseEnum<T>(value.value_or(std::string_view{})) : std::nullopt;
    } else if constexpr (std::same_as<T, property_map>) {
        const property_map* map = value.get_if<property_map>();
        return map != nullptr ? std::optional<T>(*map) : std::nullopt;
    } else if constexpr (SettingScalar<T>) {
        std::optional<T> held;
        pmt::ValueVisitor([&held]<typename TStored>(const TStored& stored) {
            if constexpr (SettingScalar<TStored>) {
                held = exactCast<T>(stored);
            }
        }).visit(value);
        return held;
    } else if constexpr (kIsSequence<T>) {
        return losslessSequenceAs<T>(value);
    } else {
        static_assert(gr::meta::always_false<T>, "a setting reads as a number, a bool, a complex number, a text, an enumeration, a map, a list of these or a pmt::Value");
    }
}

} // namespace detail

/**
 * @brief One entry of a settings result or read: a value, a pending value with its cause, or a failed key with its
 * reason.
 *
 * A value entry carries the block's reason when the block substituted the value in force; a recipe composite's
 * parameter carries its stored value, with the values its inner blocks run in `reason`.
 */
struct Value {
    enum class State : std::uint8_t { value, pending, failed };

    State       state = State::value;
    pmt::Value  value{};
    std::string reason{}; // pending: the cause; failed: the reason; value: the block's reason for a substitute

    [[nodiscard]] bool isValue() const noexcept { return state == State::value; }
    [[nodiscard]] bool isPending() const noexcept { return state == State::pending; }
    [[nodiscard]] bool isFailed() const noexcept { return state == State::failed; }

    // the value as T, refused unless T holds it without loss
    template<typename T>
    [[nodiscard]] std::expected<T, Rejected> as() const {
        const auto refuse = [](std::string why) { return std::unexpected(Rejected{Rejection{.key = {}, .reason = std::move(why)}}); };
        switch (state) {
        case State::pending:
        case State::failed: return refuse(reason);
        case State::value: break;
        }
        if (value.is_monostate()) {
            return refuse(reason.empty() ? std::string("no value") : reason);
        }
        std::optional<T> converted = detail::losslessAs<T>(value);
        if (!converted) {
            return refuse(std::format("not convertible to {} without loss: {}", detail::typeName(detail::settingTypeOf<T>()), value));
        }
        return std::move(*converted);
    }

    bool operator==(const Value&) const = default;
};

using Values = std::map<std::string, Value, std::less<>>;

// each key of a read that holds a value, at that value; empty for a refused read
[[nodiscard]] property_map heldValues(const std::expected<Values, Rejected>& read);

namespace detail {
// each failed key of a result with its reason, for a caller that takes a failed key as an error of the whole call
[[nodiscard]] Rejected failedKeys(const Values& values);
} // namespace detail

} // namespace gr::settings

#endif // GNURADIO_SETTING_VALUE_HPP
