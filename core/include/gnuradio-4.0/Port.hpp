#ifndef GNURADIO_PORT_HPP
#define GNURADIO_PORT_HPP

#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <typeinfo>
#include <utility>
#include <variant>
#include <vector>

#include <gnuradio-4.0/Export.hpp>
#include <gnuradio-4.0/PmtTypeHelpers.hpp>
#include <gnuradio-4.0/meta/utils.hpp>

#include "CircularBuffer.hpp"
#include "DataSet.hpp"
#include "Message.hpp"
#include "SegmentedBuffer.hpp"
#include "Tag.hpp"
#include "annotated.hpp"

namespace gr {

using gr::meta::fixed_string;

enum class PortDirection { INPUT, OUTPUT };

enum class PortType {
    STREAM,  /*!< used for single-producer-only ond usually synchronous one-to-one or one-to-many communications */
    MESSAGE, /*!< used for multiple-producer one-to-one, one-to-many, many-to-one, or many-to-many communications */
    ANY      // 'ANY' only for querying and not to be used for port declarations
};

enum class PortSync { SYNCHRONOUS, ASYNCHRONOUS };

using PairRelIndexMapRef = std::pair<std::ptrdiff_t, std::reference_wrapper<const property_map>>;

struct ToPairRelIndexMapRef {
    std::size_t        streamIndex{};
    PairRelIndexMapRef operator()(const Tag& tag) const noexcept { return {relIndex(tag.index, streamIndex), std::cref(tag.map)}; }

    [[nodiscard]] static constexpr std::ptrdiff_t relIndex(std::size_t abs, std::size_t base) noexcept { return abs >= base ? static_cast<std::ptrdiff_t>(abs - base) : -static_cast<std::ptrdiff_t>(base - abs); }
};

namespace port {
enum class BitMask : uint8_t {
    None        = 0U,
    Input       = 1U << 0U,
    Stream      = 1U << 1U,
    Synchronous = 1U << 2U,
    Optional    = 1U << 3U,
    Connected   = 1U << 4U,
};

constexpr BitMask operator|(BitMask a, BitMask b) { return static_cast<BitMask>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b)); }
constexpr BitMask operator&(BitMask a, BitMask b) { return static_cast<BitMask>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b)); }
constexpr bool    any(BitMask mask, BitMask test) { return static_cast<uint8_t>(mask & test) != 0; }

[[nodiscard]] inline constexpr BitMask encodeMask(PortDirection dir, PortType type, bool synchronous, bool optional, bool connected) noexcept {
    assert(type != PortType::ANY && "ANY is not encodable");

    using enum BitMask;
    BitMask mask = None;
    if (dir == PortDirection::INPUT) {
        mask = mask | Input;
    }
    if (type == PortType::STREAM) {
        mask = mask | Stream;
    }
    if (synchronous) {
        mask = mask | Synchronous;
    }
    if (optional) {
        mask = mask | Optional;
    }
    if (connected) {
        mask = mask | Connected;
    }
    return mask;
}

struct BitPattern {
    std::uint8_t mask;
    std::uint8_t value;

    constexpr BitPattern(BitMask m, BitMask v) : mask(static_cast<std::uint8_t>(m)), value(static_cast<std::uint8_t>(v)) {}
    constexpr BitPattern(BitMask m, std::uint8_t v) : mask(static_cast<std::uint8_t>(m)), value(v) {}
    constexpr BitPattern(std::uint8_t m, std::uint8_t v) : mask(m), value(v) {}

    [[nodiscard]] constexpr bool matches(std::uint8_t bits) const { return (bits & mask) == value; }
    [[nodiscard]] constexpr bool matches(BitMask b) const { return matches(static_cast<std::uint8_t>(b)); }
    constexpr BitPattern         operator|(const BitPattern& other) const { return BitPattern(static_cast<uint8_t>(mask | other.mask), static_cast<uint8_t>(value | other.value)); }
    static constexpr BitPattern  Any() { return BitPattern{0U, 0U}; }
};

[[nodiscard]] inline constexpr bool isConnected(BitMask m) { return any(m, BitMask::Connected); }
[[nodiscard]] inline constexpr bool isInput(BitMask m) { return any(m, BitMask::Input); }
[[nodiscard]] inline constexpr bool isStream(BitMask m) { return any(m, BitMask::Stream); }
[[nodiscard]] inline constexpr bool isSynchronous(BitMask m) { return any(m, BitMask::Synchronous); }

[[nodiscard]] inline constexpr PortDirection decodeDirection(BitMask m) { return isInput(m) ? PortDirection::INPUT : PortDirection::OUTPUT; }
[[nodiscard]] inline constexpr PortType      decodePortType(BitMask m) { return isStream(m) ? PortType::STREAM : PortType::MESSAGE; }

// comparison operators
[[nodiscard]] inline constexpr bool operator==(BitMask mask, PortDirection dir) { return decodeDirection(mask) == dir; }
[[nodiscard]] inline constexpr bool operator!=(BitMask mask, PortDirection dir) { return !(mask == dir); }
[[nodiscard]] inline constexpr bool operator==(BitMask mask, PortType type) { return decodePortType(mask) == type; }
[[nodiscard]] inline constexpr bool operator!=(BitMask mask, PortType type) { return !(mask == type); }
[[nodiscard]] inline constexpr bool operator==(PortDirection dir, BitMask mask) { return mask == dir; }
[[nodiscard]] inline constexpr bool operator!=(PortDirection dir, BitMask mask) { return !(mask == dir); }
[[nodiscard]] inline constexpr bool operator==(PortType type, BitMask mask) { return mask == type; }
[[nodiscard]] inline constexpr bool operator!=(PortType type, BitMask mask) { return !(mask == type); }

[[nodiscard]] inline constexpr BitPattern matchBits(PortDirection d) {
    using enum BitMask;
    switch (d) {
    case PortDirection::INPUT: return {Input, Input};
    case PortDirection::OUTPUT: return {Input, 0UZ};
    default: return BitPattern::Any();
    }
}

[[nodiscard]] inline constexpr BitPattern matchBits(PortType t) {
    using enum BitMask;
    switch (t) {
    case PortType::STREAM: return {Stream, Stream};
    case PortType::MESSAGE: return {Stream, 0UZ};
    case PortType::ANY: return BitPattern::Any();
    }
    return BitPattern::Any();
}

[[nodiscard]] inline constexpr BitPattern matchBits(PortSync s) {
    using enum BitMask;
    switch (s) {
    case PortSync::SYNCHRONOUS: return {Synchronous, Synchronous};
    case PortSync::ASYNCHRONOUS: return {Synchronous, 0UZ};
    }
    return BitPattern::Any();
}

template<auto... Enums>
[[nodiscard]] consteval BitPattern pattern() {
    BitPattern combined = BitPattern::Any();
    ((combined = combined | matchBits(Enums)), ...);
    return combined;
}
} // namespace port

/**
 * @brief optional port annotation argument to described whether the port can be handled within the same scheduling domain.
 *
 * @tparam PortDomainName the unique name of the domain, name shouldn't clash with other existing definitions (e.g. 'CPU' and 'GPU')
 */
template<fixed_string PortDomainName>
struct PortDomain {
    static constexpr fixed_string Name = PortDomainName;
};

template<typename T>
concept PortDomainLike = requires { T::Name; } && std::is_base_of_v<PortDomain<T::Name>, T>;

template<typename T>
using is_port_domain = std::bool_constant<PortDomainLike<T>>;

struct CPU : PortDomain<"CPU"> {};

struct GPU : PortDomain<"GPU"> {};

static_assert(is_port_domain<CPU>::value);
static_assert(is_port_domain<GPU>::value);
static_assert(!is_port_domain<int>::value);

struct PortMetaInfo {
    using description = Doc<R"*(@brief Port meta-information for increased type and physical-unit safety. Uses ISO 80000-1:2022 conventions.

**Some example usages:**
  * prevents to accidentally connect ports with incompatible sampling rates, quantity- and unit-types.
  * used to condition graphs/charts (notably the min/max range),
  * detect saturation/LNA non-linearities,
  * detect computation errors
  * ...

Follows the ISO 80000-1:2022 Quantities and Units conventions:
  * https://www.iso.org/standard/76921.html
  * https://en.wikipedia.org/wiki/ISO/IEC_80000
  * https://blog.ansi.org/iso-80000-1-2022-quantities-and-units/
)*">; // long-term goal: enable compile-time checks based on https://github.com/mpusz/mp-units (N.B. will become part of C++26)

    Annotated<std::string, Doc<"portable port data type name">>                                       data_type = "<unknown>";
    Annotated<std::string, Doc<"port name">>                                                          name;
    Annotated<double, Doc<"sampling rate in samples per second (Hz)">>                                sample_rate = 1.0;
    Annotated<std::string, Doc<"name of the signal">>                                                 signal_name = "<unnamed>";
    Annotated<std::string, Doc<"physical quantity (e.g., 'voltage'). Follows ISO 80000-1:2022.">>     signal_quantity{};
    Annotated<std::string, Doc<"unit of measurement (e.g., '[V]', '[m]'). Follows ISO 80000-1:2022">> signal_unit{};
    Annotated<float, Doc<"minimum expected signal value">>                                            signal_min = std::numeric_limits<float>::lowest();
    Annotated<float, Doc<"maximum expected signal value">>                                            signal_max = std::numeric_limits<float>::max();

    GR_MAKE_REFLECTABLE(PortMetaInfo, data_type, name, sample_rate, signal_name, signal_quantity, signal_unit, signal_min, signal_max);

    /// the `gr:` tag keys whose value a field of the same name takes from a tag
    static constexpr std::array<std::string_view, 6> kTagKeys = {gr::tag::SAMPLE_RATE.key(), gr::tag::SIGNAL_NAME.key(), gr::tag::SIGNAL_QUANTITY.key(), gr::tag::SIGNAL_UNIT.key(), gr::tag::SIGNAL_MIN.key(), gr::tag::SIGNAL_MAX.key()};

    // the names of the fields that update() and updateFromTag() set; reset() restores the names of kTagKeys
    std::set<std::string, std::less<>> auto_update = defaultAutoUpdate();

    constexpr PortMetaInfo() noexcept = default;
    explicit PortMetaInfo(std::string_view dataTypeName) noexcept : data_type(dataTypeName) {};
    explicit PortMetaInfo(std::initializer_list<std::pair<const std::string, pmt::Value>> initMetaInfo) noexcept(false) //
        : PortMetaInfo(property_map{initMetaInfo.begin(), initMetaInfo.end()}) {}
    explicit PortMetaInfo(const property_map& metaInfo) noexcept(false);

    /**
     * The bodies below walk this fixed eight-field aggregate by reflection, which drags the pmt
     * conversions, the std::format refusal paths and the type-name machinery in behind them. None
     * of that varies with the including translation unit -- PortMetaInfo is not a template -- so
     * the bodies are compiled once in Port.cpp instead of once per port element type.
     */
    void reset();

    /// sets the fields that metaInfo names by field name
    [[nodiscard]] std::expected<void, Error> update(const property_map& metaInfo, const std::source_location location = std::source_location::current()) noexcept;
    /// sets the fields that a tag names by `gr:` key; a key in another domain or with no domain sets nothing
    [[nodiscard]] std::expected<void, Error> updateFromTag(const property_map& tagMap, const std::source_location location = std::source_location::current()) noexcept;

    [[nodiscard]] property_map get() const noexcept;

private:
    [[nodiscard]] static std::set<std::string, std::less<>> defaultAutoUpdate() {
        std::set<std::string, std::less<>> names;
        for (const std::string_view key : kTagKeys) {
            names.emplace(gr::tag::nameOf(key));
        }
        return names;
    }
};

template<class T>
concept PortLike = requires(T t, const std::size_t n_items, const std::any& newDefault, std::pmr::memory_resource* resource) { // dynamic definitions
    typename T::value_type;
    { t.defaultValue() } -> std::same_as<std::any>;
    { t.setDefaultValue(newDefault) } -> std::same_as<bool>;
    { t.priority } -> std::convertible_to<std::int32_t>;
    { t.min_samples } -> std::convertible_to<std::size_t>;
    { t.max_samples } -> std::convertible_to<std::size_t>;
    { t.metaInfo } -> std::convertible_to<gr::PortMetaInfo>;
    { t.domain() } -> std::same_as<std::string_view>;
    { t.resizeBuffer(n_items, resource, resource) } -> std::same_as<std::expected<void, Error>>;
    { t.isConnected() } -> std::same_as<bool>;
    { t.disconnect() } -> std::same_as<std::expected<void, Error>>;
    { t.isSynchronous() } -> std::same_as<bool>;
    { t.isOptional() } -> std::same_as<bool>;
};

namespace detail {
// A type that one shared object hands to another: its type_info, size and alignment. A null type means that no type
// is known.
struct RuntimeType {
    const std::type_info* type      = nullptr;
    std::size_t           size      = 0UZ;
    std::size_t           alignment = 0UZ;
};

template<typename T>
[[nodiscard]] RuntimeType runtimeTypeOf() noexcept {
    return {&typeid(T), sizeof(T), alignof(T)};
}

// true when a type name contains a form given to a type without external linkage. gcc and clang name the type
// mangled: an anonymous namespace (_GLOBAL__N), an entity local to a function with internal linkage (ZL), an unnamed
// class or closure (clang's $_, gcc's ._anon_) or a closure or unnamed type in a mangled scope (Ul, Ut). MSVC names
// it undecorated: an anonymous namespace (`anonymous namespace'), a function's scope ('::`), a closure (<lambda_) or
// an unnamed class (<unnamed-). MSVC spells a local class of an inline function as it does one of a static function,
// so both are refused. A name that contains one of these strings by chance is refused too.
[[nodiscard]] inline bool namesTypeWithoutExternalLinkage(std::string_view typeName) noexcept {
    constexpr std::array<std::string_view, 10UZ> kMarkers{"_GLOBAL__N", "ZL", "$_", "._anon_", "Ul", "Ut", "`anonymous namespace'", "'::`", "<lambda_", "<unnamed-"};
    return std::ranges::any_of(kMarkers, [typeName](std::string_view marker) { return typeName.contains(marker); });
}

// A loaded shared object and the program compile one type into two objects. Under hidden visibility each object holds
// its own type_info for that type, and a runtime that compares type_info by address finds the two unequal. The mangled
// name identifies a type across objects only when the type has external linkage. Two objects can give one mangled
// name to two distinct types in anonymous namespaces, to two local classes of functions with internal linkage, and to
// two unnamed classes or closures. Two types are one when they share one type_info, or when their name carries none of
// these forms and their sizes and alignments agree.
[[nodiscard]] inline bool sameRuntimeType(const RuntimeType& first, const RuntimeType& second) noexcept {
    if (first.type == nullptr || second.type == nullptr) {
        return false;
    }
    if (first.type == second.type) {
        return true;
    }
    const std::string_view name = first.type->name();
    return !namesTypeWithoutExternalLinkage(name) && name == std::string_view(second.type->name()) && first.size == second.size && first.alignment == second.alignment;
}
} // namespace detail

/**
 * @brief internal port buffer handler
 *
 * N.B. void* needed for type-erasure/Python compatibility/wrapping
 */
struct InternalPortBuffers {
    void*               streamHandler;
    void*               tagHandler;
    detail::RuntimeType streamHandlerType{}; // type of the writer behind streamHandler
    detail::RuntimeType tagHandlerType{};    // type of the writer behind tagHandler

    std::shared_ptr<const void> ringIdentity{}; // the output's, for as long as it keeps its ring; each connected input holds it
};

/**
 * @brief optional port annotation argument to describe the min/max number of samples required from this port before invoking the blocks work function.
 *
 * @tparam minSamples (>0) specifies the minimum number of samples the port/block requires for processing in one scheduler iteration
 * @tparam maxSamples specifies the maximum number of samples the port/block can process in one scheduler iteration
 * @tparam isConst specifies if the range is constant or can be modified during run-time.
 */
template<std::size_t minSamples = std::dynamic_extent, std::size_t maxSamples = std::dynamic_extent, bool isConst = false>
struct RequiredSamples {
    static_assert(minSamples > 0, "Port<T, ..., RequiredSamples::MIN_SAMPLES, ...>, ..> must be >= 0");
    static constexpr std::size_t kMinSamples = minSamples == std::dynamic_extent ? 1UZ : minSamples;
    static constexpr std::size_t kMaxSamples = maxSamples == std::dynamic_extent ? std::numeric_limits<std::size_t>::max() : maxSamples;
    static constexpr bool        kIsConst    = isConst;
};

template<typename T>
concept IsRequiredSamples = requires {
    T::kMinSamples;
    T::kMaxSamples;
    T::kIsConst;
} && std::is_base_of_v<RequiredSamples<T::kMinSamples, T::kMaxSamples, T::kIsConst>, T>;

template<typename T>
using is_required_samples = std::bool_constant<IsRequiredSamples<T>>;

static_assert(is_required_samples<RequiredSamples<1, 1024>>::value);
static_assert(!is_required_samples<int>::value);

/**
 * @brief optional port annotation argument informing the graph/scheduler that a given port does not require to be connected
 */
struct Optional {};

/**
 * @brief optional port annotation argument to define the buffer implementation to be used for streaming data
 *
 * @tparam BufferType user-extendable buffer implementation for the streaming data
 */
template<gr::BufferLike BufferType>
struct StreamBufferType {
    using type = BufferType;
};

/**
 * @brief optional port annotation argument to define the buffer implementation to be used for tag data
 *
 * @tparam BufferType user-extendable buffer implementation for the tag data
 */
template<gr::BufferLike BufferType>
struct TagBufferType {
    using type = BufferType;
};

template<typename T>
concept IsStreamBufferAttribute = requires { typename T::type; } && gr::BufferLike<typename T::type> && std::is_base_of_v<StreamBufferType<typename T::type>, T>;

template<typename T>
concept IsTagBufferAttribute = requires { typename T::type; } && gr::BufferLike<typename T::type> && std::is_base_of_v<TagBufferType<typename T::type>, T>;

template<typename T>
using is_stream_buffer_attribute = std::bool_constant<IsStreamBufferAttribute<T>>;

template<typename T>
using is_tag_buffer_attribute = std::bool_constant<IsTagBufferAttribute<T>>;

template<typename T>
struct DefaultStreamBuffer : StreamBufferType<gr::CircularBuffer<T>> {};

struct DefaultMessageBuffer : StreamBufferType<gr::CircularBuffer<Message, std::dynamic_extent, gr::ProducerType::Multi>> {};

struct DefaultTagBuffer : TagBufferType<gr::SegmentedBuffer<Tag>> {};

static_assert(is_stream_buffer_attribute<DefaultStreamBuffer<int>>::value);
static_assert(is_stream_buffer_attribute<DefaultMessageBuffer>::value);
static_assert(!is_stream_buffer_attribute<DefaultTagBuffer>::value);
static_assert(!is_tag_buffer_attribute<DefaultStreamBuffer<int>>::value);
static_assert(is_tag_buffer_attribute<DefaultTagBuffer>::value);

} // namespace gr

namespace gr {

/**
 * @brief Annotation for making a port asynchronous in a signal flow-graph block.
 *
 * In a standard block, the processing function is invoked based on the least common number of samples
 * available across all input and output ports. When a port is annotated with `Async`, it is excluded from this
 * least common number calculation.
 *
 * Applying `Async` as an optional template argument of the Port class essentially marks the port as "optional" for the
 * synchronization mechanism. The block's processing function will be invoked regardless of the number of samples
 * available at this specific port, relying solely on the state of other ports that are not marked as asynchronous.
 *
 * Use this annotation to create ports that do not constrain the block's ability to process data, making it
 * asynchronous relative to the other ports in the block.
 */
struct Async {};

/**
 * @brief Provides an interface for accessing input samples and their associated tags within the `processBulk` function.
 *
 * The `InputSpanLike` concept is used as the type for input parameters in the `processBulk` function:`work::Status processBulk(InputSpanLike auto& in, OutputSpan auto& out);`
 * **Features:**
 * - Access to Samples: Allows direct access to samples via array indexing (via conversion to `std::span`): `auto value = in[0];  // Access the first sample`
 * - Consuming Samples: Provides a `consume(nSamplesToConsume)` method to indicate how many samples to consume.
 *   - Default Behavior:
 *     - For `Synch` ports, all samples are published by default.
 *     - For `Async` ports, no samples are published by default.
 * - Access to Tags:
 *   - Using `tags()`: Returns a `range::view` of all input tags. Indices are relative to the first sample in the span and can be negative for unconsumed tags.
 *   - Using `tags(untilLocalIndex)`: Returns a `range::view` of input tags up to `untilLocalIndex` (exclusively). Indices are relative to the first sample in the span and can be negative for unconsumed tags.
 *   - Using `rawTags`: Provides direct access to the underlying random-access `ReaderSpan<Tag>` for advanced manipulation.
 * - Consuming Tags: By default, tags associated with samples up to and including the first sample are consumed. One can manually consume tags up to a specific sample index using `consumeTags(streamSampleIndex)`.
 */
template<typename T>
concept InputSpanLike = std::ranges::contiguous_range<T> && ConstSpanLike<T> && requires(T& span, std::size_t n) {
    { span.consume(0) };
    { span.isConnected } -> std::convertible_to<bool>;
    { span.isSync } -> std::convertible_to<bool>;
    { span.rawTags };
    requires RandomAccessReaderSpanLike<std::remove_cvref_t<decltype(span.rawTags)>> && std::same_as<gr::Tag, std::ranges::range_value_t<decltype(span.rawTags)>>;
    { span.tags() } -> std::ranges::range;
    { span.tags(n) } -> std::ranges::range;
    { span.consumeTags(n) };
};

/**
 * @brief Provides an interface for writing output samples and publishing tags within the `processBulk` function.
 *
 * The `OutputSpan` concept is used as the type for output parameters in the `processBulk` function: `work::Status processBulk(InputSpanLike auto& in, OutputSpan auto& out);`
 * **Features:**
 * - Writing Output Samples: Allows writing to output samples via array indexing (via conversion to `std::span`): `out[0] = 4.2;  // Write a value to the first output sample`
 * - Publishing Samples: Provides a `publish(nSamplesToPublish)` method to indicate how many samples are to be published.
 *   - Default Behavior:
 *     - For `Synch` ports, all samples are published by default.
 *     - For `Async` ports, no samples are published by default.
 *   - Publishing fewer samples than the span holds is allowed: the remainder is released back to the buffer, so a
 *     `processBulk` may end its chunk early — including on the call where `input_chunk_size`/`output_chunk_size`
 *     changed, which resizes the *next* span, not the one in hand. Ports on a multi-producer buffer are the
 *     exception and must publish the whole span, since the gap would stall every later publication.
 *   - Publishing more than the span holds is a contract violation: it is clamped to the reservation and reported.
 * - Publishing Tags: Use `publishTag(tagData, tagOffset)` to publish tags. `tagOffset` is relative to the first sample.
 */
template<typename T>
concept OutputSpanLike = std::ranges::contiguous_range<T> && std::ranges::output_range<T, std::remove_cvref_t<typename T::value_type>> && SpanLike<T> && requires(T& span, property_map& tagData, std::size_t tagOffset) {
    span.publish(0UZ);
    { span.isConnected } -> std::convertible_to<bool>;
    { span.isSync } -> std::convertible_to<bool>;
    requires RandomAccessWriterSpanLike<std::remove_cvref_t<decltype(span.tags)>>;
    { *span.tags.begin() } -> std::same_as<gr::Tag&>;
    { span.publishTag(tagData, tagOffset) } -> std::same_as<void>;
};

namespace detail {
enum PortOrCollectionKind { SinglePort, DynamicPortCollection, StaticPortCollection, TupleOfPorts };

// int KindExtraData -- tuple index for ports in tuples, array size for arrays of ports, unused otherwise
template<typename T, meta::fixed_string portName, PortType portType, PortDirection portDirection, PortOrCollectionKind Kind, std::size_t KindExtraData, std::size_t MemberIdx, typename... Attributes>
struct PortDescriptor {
    static_assert(not portName.empty());
    static_assert(MemberIdx != size_t(-1));

    // descriptor for a std::vector<Port> (or similar dynamically sized container)
    static constexpr bool kIsDynamicCollection = Kind == DynamicPortCollection;
    static constexpr bool kIsStaticCollection  = Kind == StaticPortCollection;

    // tuple-like
    static constexpr bool kPartOfTuple = Kind == TupleOfPorts;

    static constexpr PortDirection kDirection                 = portDirection;
    static constexpr PortType      kPortType                  = portType;
    static constexpr bool          kIsInput                   = portDirection == PortDirection::INPUT;
    static constexpr bool          kIsOutput                  = portDirection == PortDirection::OUTPUT;
    static constexpr bool          kIsArithmeticLikeValueType = gr::arithmetic_sample_like<T>;
    static constexpr bool          kIsSynch                   = !std::disjunction_v<std::is_same<Async, Attributes>...>;   // false -> asynchronous: does not gate scheduling
    static constexpr bool          kIsOptional                = std::disjunction_v<std::is_same<Optional, Attributes>...>; // port may be left unconnected

    using Required = meta::typelist<Attributes...>::template find_or_default<is_required_samples, RequiredSamples<std::dynamic_extent, std::dynamic_extent>>;

    // directly used as the return type of processOne (if there are multiple PortDescriptors a tuple of all value_types)
    using value_type =                                                            //
        std::conditional_t<kIsDynamicCollection, std::vector<T>,                  //
            std::conditional_t<kIsStaticCollection, std::array<T, KindExtraData>, //
                T>>;
    using inner_value_type = T;

    template<typename TBlock>
    requires std::same_as<std::remove_cvref_t<TBlock>, typename std::remove_cvref_t<TBlock>::derived_t>
    static constexpr decltype(auto) getPortObject(TBlock&& obj) {
        if constexpr (kPartOfTuple) {
            return std::get<KindExtraData>(refl::data_member<MemberIdx>(obj));
        } else {
            return refl::data_member<MemberIdx>(obj);
        }
    }

    using NameT = meta::constexpr_string<portName>;

    static constexpr NameT Name{};

    PortDescriptor()  = delete;
    ~PortDescriptor() = delete;
};

template<typename T>
concept PortDescription = requires {
    typename T::value_type;
    typename T::NameT;
    typename T::Required;
    // N.B. spelled as nested requirements rather than `{ auto(T::kFoo) } -> std::same_as<bool>`
    // because MSVC cannot parse the `auto(x)` decay-copy inside a compound requirement.
    requires std::same_as<std::decay_t<decltype(T::kIsDynamicCollection)>, bool>;
    requires std::same_as<std::decay_t<decltype(T::kIsStaticCollection)>, bool>;
    requires std::same_as<std::decay_t<decltype(T::kPartOfTuple)>, bool>;
    requires std::same_as<std::decay_t<decltype(T::kIsInput)>, bool>;
    requires std::same_as<std::decay_t<decltype(T::kIsOutput)>, bool>;
};
} // namespace detail

namespace detail {
// whether a key of `map` begins with one of `prefixes`
[[nodiscard]] inline bool holdsKeyWithPrefix(const property_map& map, std::span<const std::string> prefixes) noexcept {
    return std::ranges::any_of(map, [prefixes](const auto& entry) { return std::ranges::any_of(prefixes, [key = std::string_view(entry.first)](const std::string& prefix) { return key.starts_with(prefix); }); });
}

[[nodiscard]] inline property_map withoutKeysWithPrefix(const property_map& map, std::span<const std::string> prefixes) {
    property_map kept;
    for (const auto& [key, value] : map) {
        if (std::ranges::none_of(prefixes, [keyView = std::string_view(key)](const std::string& prefix) { return keyView.starts_with(prefix); })) {
            kept.insert_or_assign(key, value);
        }
    }
    return kept;
}
} // namespace detail

/**
 * @brief 'ports' are interfaces that allows data to flow between blocks in a graph, similar to RF connectors.
 * Each block can have zero or more input/output ports. When connecting ports, either a single-step or a two-step
 * connection method can be used. Ports belong to a computing domain, such as CPU, GPU, or FPGA, and transitions
 * between domains require explicit data conversion.
 * Each port consists of a synchronous performance-optimised streaming and asynchronous tag communication component:
 *                                                                                      ┌───────────────────────
 *         ───────────────────┐                                       ┌─────────────────┤  <node/block definition>
 *             output-port    │                                       │    input-port   │  ...
 *          stream-buffer<T>  │>───────┬─────────────────┬───────────>│                 │
 *          tag-buffer<Tag>   │      tag#0             tag#1          │                 │
 *                            │                                       │                 │
 *         ───────────────────┘                                       └─────────────────┤
 *
 * Tags contain the index ID of the sending/receiving stream sample <T> they are attached to. Block implementations
 * may choose to chunk the data based on the MIN_SAMPLES/MAX_SAMPLES criteria only, or in addition break-up the stream
 * so that there is only one tag per scheduler iteration. Multiple tags on the same sample shall be merged to one.
 *
 * @tparam T the data type of the port. It can be any copyable preferably cache-aligned (i.e. 64 byte-sized) type.
 * @tparam portType STREAM  or MESSAGE
 * @tparam portDirection either input or output
 * @tparam Attributes optional: default to 'DefaultStreamBuffer' and DefaultTagBuffer' based on 'gr::circular_buffer', and CPU domain
 */
template<typename T, PortType portType, PortDirection portDirection, typename... Attributes>
struct Port {
    template<meta::fixed_string newName, detail::PortOrCollectionKind Kind, std::size_t KindExtraData, size_t MemberIdx>
    using make_port_descriptor = detail::PortDescriptor<T, newName, portType, portDirection, Kind, KindExtraData, MemberIdx, Attributes...>;

    static_assert(portType != PortType::ANY, "ANY reserved for queries and not port type declarations");
    static_assert(portType == PortType::STREAM || std::is_same_v<T, gr::Message>, "If a port type is MESSAGE, the value type needs to be gr::Message");

    using value_type        = T;
    using AttributeTypeList = gr::meta::typelist<Attributes...>;
    using Domain            = AttributeTypeList::template find_or_default<is_port_domain, CPU>;
    using Required          = AttributeTypeList::template find_or_default<is_required_samples, RequiredSamples<std::dynamic_extent, std::dynamic_extent>>;
    using BufferType        = AttributeTypeList::template find_or_default<is_stream_buffer_attribute, DefaultStreamBuffer<T>>::type;
    using TagBufferType     = AttributeTypeList::template find_or_default<is_tag_buffer_attribute, DefaultTagBuffer>::type;

    static constexpr bool        kIsArithmeticLikeValueType = gr::arithmetic_sample_like<T> && sizeof(T) <= 16UZ;
    static constexpr std::size_t kDefaultBufferSize         = 4096UZ; // TODO: limit initial max buffer size based on kIsArithmeticLikeValueType
    /// largest number of tag slots of an output port, besides the end-of-stream slot
    static constexpr std::size_t kMaxTagBufferSize = 65536UZ;

    // constexpr members:
    static constexpr PortDirection kDirection = portDirection;
    static constexpr PortType      kPortType  = portType;
    static constexpr bool          kIsInput   = portDirection == PortDirection::INPUT;
    static constexpr bool          kIsOutput  = portDirection == PortDirection::OUTPUT;

    // dependent types
    using ReaderType        = decltype(std::declval<BufferType>().new_reader());
    using WriterType        = decltype(std::declval<BufferType>().new_writer());
    using IoType            = std::conditional_t<kIsInput, ReaderType, WriterType>;
    using TagReaderType     = decltype(std::declval<TagBufferType>().new_reader());
    using TagWriterType     = decltype(std::declval<TagBufferType>().new_writer());
    using TagIoType         = std::conditional_t<kIsInput, TagReaderType, TagWriterType>;
    using TagReaderSpanType = decltype(std::declval<TagReaderType>().get());
    using TagWriterSpanType = decltype(std::declval<TagWriterType>().reserve(0UZ));

    // public properties
    // kIsSynch:
    //   true  -> port participates in synchronous scheduling with other sync ports
    //   false -> port is asynchronous (does not gate scheduling)
    constexpr static bool kIsSynch    = !std::disjunction_v<std::is_same<Async, Attributes>...>;
    constexpr static bool kIsOptional = std::disjunction_v<std::is_same<Optional, Attributes>...>; // port may be left unconnected

    std::int16_t priority      = 0; // → dependents of a higher-prio port should be scheduled first (Q: make this by order of ports?)
    T            default_value = T{};

    //
    std::conditional_t<Required::kIsConst, const std::size_t, std::size_t> min_samples = Required::kMinSamples;
    std::conditional_t<Required::kIsConst, const std::size_t, std::size_t> max_samples = Required::kMaxSamples;

    // Port meta-information for increased type and physical-unit safety. Uses ISO 80000-1:2022 conventions.
    PortMetaInfo metaInfo{std::string_view(gr::meta::type_name<T>())};

    GR_MAKE_REFLECTABLE(Port, kDirection, kPortType, kIsInput, kIsOutput, kIsSynch, kIsOptional, priority, min_samples, max_samples, metaInfo);

    template<SpanReleasePolicy spanReleasePolicy>
    using ReaderSpanType = decltype(std::declval<ReaderType>().template get<spanReleasePolicy>());

    template<SpanReleasePolicy spanReleasePolicy, bool consumeOnlyFirstTag = false>
    struct InputSpan : public ReaderSpanType<spanReleasePolicy> {
        TagReaderSpanType rawTags;
        std::size_t       streamIndex;
        bool              isConnected = true; // true if Port is connected
        bool              isSync      = true; // true if  Port is Sync

        InputSpan(std::size_t nSamples_, ReaderType& reader, TagReaderType& tagReader, bool connected, bool sync) //
            : ReaderSpanType<spanReleasePolicy>(reader.template get<spanReleasePolicy>(nSamples_)),               //
              rawTags(getTagsInRange(nSamples_, tagReader, reader.position())),                                   //
              streamIndex{reader.position()}, isConnected(connected), isSync(sync) {}

        /// no samples, and every tag the ring holds at an index up to lastIndex: a tag at or past the read position
        /// sits at a relative index of zero or more
        InputSpan(ReaderType& reader, TagReaderType& tagReader, std::size_t lastIndex, bool connected, bool sync) //
            : ReaderSpanType<spanReleasePolicy>(reader.template get<spanReleasePolicy>(0UZ)), rawTags(getTagsUpTo(lastIndex, tagReader)), streamIndex{reader.position()}, isConnected(connected), isSync(sync) {}

        InputSpan(const InputSpan&)                = delete;
        InputSpan& operator=(const InputSpan&)     = delete;
        InputSpan(InputSpan&&) noexcept            = default;
        InputSpan& operator=(InputSpan&&) noexcept = default;

        ~InputSpan() {
            if (ReaderSpanType<spanReleasePolicy>::instanceCount() == 1UZ) { // has to be one, because the parent destructor which decrements it to zero is only called afterward
                if (rawTags.isConsumeRequested()) {                          // the user has already manually consumed tags
                    return;
                }

                if (this->empty() //
                    || (ReaderSpanType<spanReleasePolicy>::isConsumeRequested() && ReaderSpanType<spanReleasePolicy>::nRequestedSamplesToConsume() == 0)) {
                    return;
                }

                if constexpr (consumeOnlyFirstTag) {
                    consumeTags(1UZ);
                } else {
                    if (ReaderSpanType<spanReleasePolicy>::isConsumeRequested()) {
                        consumeTags(ReaderSpanType<spanReleasePolicy>::nRequestedSamplesToConsume());
                    } else {
                        if (ReaderSpanType<spanReleasePolicy>::spanReleasePolicy() == SpanReleasePolicy::ProcessAll) {
                            consumeTags(ReaderSpanType<spanReleasePolicy>::size());
                        }
                    }
                }
            }
        }

        [[nodiscard]] auto tags() { return std::views::transform(rawTags, ToPairRelIndexMapRef{streamIndex}); }

        [[nodiscard]] auto tags(std::size_t untilLocalIndex) {
            const std::size_t untilIndex = streamIndex + untilLocalIndex;
            // Note: Use lower_bound + subrange over take_while
            // take_while downgrades to input_range, but AdjacentDeduplicateView (and chunk_by) needs a forward_range.
            auto last        = std::ranges::lower_bound(rawTags, untilIndex, std::ranges::less{}, &Tag::index); // First element with index >= untilIndex
            auto prefixRange = std::ranges::subrange(std::ranges::begin(rawTags), last);
            return prefixRange | std::views::transform(ToPairRelIndexMapRef{streamIndex});
        }

        void consumeTags(std::size_t untilLocalIndex) {
            std::size_t tagsToConsume = static_cast<std::size_t>(std::ranges::count_if(rawTags | std::views::take_while([untilLocalIndex, this](auto& t) { return t.index < streamIndex + untilLocalIndex; }), [](auto /*v*/) { return true; }));
            std::ignore               = rawTags.tryConsume(tagsToConsume);
        }

    private:
        [[nodiscard]] static constexpr std::ptrdiff_t relIndex(std::size_t abs, std::size_t base) noexcept { return abs >= base ? static_cast<std::ptrdiff_t>(abs - base) : -static_cast<std::ptrdiff_t>(base - abs); }

        auto getTagsInRange(std::size_t nSamples, TagReaderType& reader, std::size_t currentStreamOffset) {
            const std::size_t nAvailableTags = reader.available();
            if (nAvailableTags == 0UZ) [[likely]] {
                return reader.get(0UZ);
            }
            const auto tags = reader.get(nAvailableTags);
            const auto it   = std::ranges::find_if_not(tags, [nSamples, currentStreamOffset](const auto& tag) { return tag.index < currentStreamOffset + nSamples; });
            const auto n    = static_cast<std::size_t>(std::distance(tags.begin(), it));
            return reader.get(n);
        }

        auto getTagsUpTo(std::size_t lastIndex, TagReaderType& reader) {
            const auto tags = reader.get(reader.available());
            const auto it   = std::ranges::find_if(tags, [lastIndex](const auto& tag) { return tag.index > lastIndex; });
            return reader.get(static_cast<std::size_t>(std::distance(tags.begin(), it)));
        }
    }; // end of InputSpan
    static_assert(ReaderSpanLike<InputSpan<gr::SpanReleasePolicy::ProcessAll, false>>);
    static_assert(InputSpanLike<InputSpan<gr::SpanReleasePolicy::ProcessAll, false>>);

    template<SpanReleasePolicy spanReleasePolicy>
    using WriterSpanType = decltype(std::declval<WriterType>().template reserve<spanReleasePolicy>(1UZ));

    template<SpanReleasePolicy spanReleasePolicy, WriterSpanReservePolicy spanReservePolicy>
    struct OutputSpan : public WriterSpanType<spanReleasePolicy> {
        TagWriterSpanType tags;
        std::size_t       streamIndex;
        std::size_t       tagsPublished{0UZ};
        std::size_t       tagsDropped{0UZ};   // tags refused because the reservation was exhausted
        bool              isConnected = true; // true if Port is connected
        bool              isSync      = true; // true if  Port is Sync

        // The span's counter is discarded with the reservation, so it is added to the port's
        // persistent counter when the span publishes. nTagsDropped is the counter a post-run
        // diagnostic reads.
        std::size_t* portTagsDropped{nullptr};

        std::span<const std::string> droppedTagKeyPrefixes{}; // the port's: a tag published here loses each key they begin

        constexpr OutputSpan(std::size_t nSamples, WriterType& streamWriter, TagWriterType& tagsWriter, std::size_t streamOffset, bool connected, bool sync, std::size_t* portDropCounter = nullptr, std::span<const std::string> droppedPrefixes = {}) noexcept //
        requires(spanReservePolicy == WriterSpanReservePolicy::Reserve)
            : WriterSpanType<spanReleasePolicy>(streamWriter.template reserve<spanReleasePolicy>(nSamples)), //
              tags(tagsWriter.template reserve<SpanReleasePolicy::ProcessNone>(tagsWriter.available())),     //
              streamIndex{streamOffset}, isConnected(connected), isSync(sync), portTagsDropped(portDropCounter), droppedTagKeyPrefixes(droppedPrefixes) {}

        constexpr OutputSpan(std::size_t nSamples_, WriterType& streamWriter, TagWriterType& tagsWriter, std::size_t streamOffset, bool connected, bool sync, std::size_t* portDropCounter = nullptr, std::span<const std::string> droppedPrefixes = {}) noexcept //
        requires(spanReservePolicy == WriterSpanReservePolicy::TryReserve)
            : WriterSpanType<spanReleasePolicy>(streamWriter.template tryReserve<spanReleasePolicy>(nSamples_)), //
              tags(tagsWriter.template tryReserve<SpanReleasePolicy::ProcessNone>(tagsWriter.available())),      //
              streamIndex{streamOffset}, isConnected(connected), isSync(sync), portTagsDropped(portDropCounter), droppedTagKeyPrefixes(droppedPrefixes) {}

        OutputSpan(const OutputSpan&)                = delete;
        OutputSpan& operator=(const OutputSpan&)     = delete;
        OutputSpan(OutputSpan&&) noexcept            = default;
        OutputSpan& operator=(OutputSpan&&) noexcept = default;

        ~OutputSpan() {
            if (WriterSpanType<spanReleasePolicy>::instanceCount() == 1UZ) { // has to be one, because the parent destructor which decrements it to zero is only called afterward
                tags.publish(tagsPublished);
                if (portTagsDropped != nullptr) {
                    *portTagsDropped += tagsDropped;
                }
            }
        }

        template<PropertyMapType TPropertyMap>
        inline constexpr void publishTag(TPropertyMap&& tagData, std::size_t tagOffset = 0UZ) noexcept {
            // Do not publish tags if port is not connected, as it can lead to a tag buffer overflow.
            if (!isConnected) {
                return;
            }
            if (!droppedTagKeyPrefixes.empty() && detail::holdsKeyWithPrefix(tagData, droppedTagKeyPrefixes)) {
                if (property_map kept = detail::withoutKeysWithPrefix(tagData, droppedTagKeyPrefixes); !kept.empty()) {
                    publishTag(std::move(kept), tagOffset);
                }
                return;
            }

            // the reservation's final slot is held back for the end-of-stream marker: a tag flood
            // that exhausts the reservation must not also be able to swallow the stream's ending
            if (tagsPublished + 1UZ >= tags.size()) {
                ++tagsDropped;
                if (tagsDropped == 1UZ) { // one line per reservation: a flood is counted, not narrated
                    std::println(stderr, "gr::Port: tag buffer full (published: {}, size: {}), dropping tag at offset {}; further drops in this span are counted in tagsDropped", tagsPublished, tags.size(), tagOffset);
                }
                return;
            }
            placeTag(std::forward<TPropertyMap>(tagData), tagOffset);
        }

        // publishes the end-of-stream marker, which alone may take the reservation's final slot:
        // an ordinary tag is an annotation, this one is what lets a finite graph terminate
        template<PropertyMapType TPropertyMap>
        inline constexpr void publishEoSTag(TPropertyMap&& tagData, std::size_t tagOffset = 0UZ) noexcept {
            if (!isConnected) {
                return;
            }
            if (tagsPublished >= tags.size()) {
                ++tagsDropped;
                std::println(stderr, "gr::Port: tag buffer full (published: {}, size: {}), dropping the end-of-stream tag at offset {}", tagsPublished, tags.size(), tagOffset);
                return;
            }
            placeTag(std::forward<TPropertyMap>(tagData), tagOffset);
        }

    private:
        template<PropertyMapType TPropertyMap>
        inline constexpr void placeTag(TPropertyMap&& tagData, std::size_t tagOffset) noexcept {
            const auto index = streamIndex + tagOffset;

#ifndef NDEBUG
            if (tagsPublished > 0) {
                auto& lastTag = tags[tagsPublished - 1];
                if (lastTag.index > index) { // check the order of published Tags.index
                    std::println(stderr, "Tag indices are not in the correct order, tagsPublished:{}, lastTag.index:{}, index:{}", tagsPublished, lastTag.index, index);
                    std::abort();
                }
            }
#endif
            tags[tagsPublished] = {index, std::forward<TPropertyMap>(tagData)};
            gr::tag::canonicalizeKeys(tags[tagsPublished].map);
            ++tagsPublished;
        }
    }; // end of PortOutputSpan
    static_assert(WriterSpanLike<OutputSpan<gr::SpanReleasePolicy::ProcessAll, WriterSpanReservePolicy::Reserve>>);
    static_assert(OutputSpanLike<OutputSpan<gr::SpanReleasePolicy::ProcessAll, WriterSpanReservePolicy::Reserve>>);

public:
    // Post-run drop accounting. Every tag this port refused for lack of tag store space is counted
    // here, whether it was refused on the direct path or inside a reservation whose own counter is
    // discarded with the span. An input also counts here the tags it had not read when disconnect()
    // or a new connection releases its tag reader, except the end-of-stream marker. An end-of-stream
    // marker that cannot be published is not counted here: it is a terminal failure rather than a
    // dropped annotation, and has its own counter.
    std::size_t nTagsDropped{0UZ};
    std::size_t nEoSTagsLost{0UZ}; // end-of-stream markers this port could not publish

    // an output that leaves a composite drops the inner tag keys of that composite, which begin with its prefix here
    std::vector<std::string> droppedTagKeyPrefixes{};

private:
    // A port builds its stream and tag rings when it is sized or connected. Otherwise the first call that hands
    // out its reader or writer builds them at kDefaultBufferSize. An unconnected output publishes into that
    // ring, and a message port connected without a size gets it. Before that, nReaders(), nWriters(),
    // bufferSize() and available() report an empty ring of kDefaultBufferSize slots with no reader or writer,
    // and build nothing. disconnect() releases the rings.
    //
    // Every accessor of a ring reads _hasRings first. _ringsMutex serializes building, replacing and releasing
    // the rings, and _hasRings turns true only after both rings are whole. Threads that take a port's first
    // reader or writer at the same time build one pair of rings, and each of them sees that pair whole. The flag
    // does not order a connection or a disconnect() that replaces or releases the rings of a port another thread
    // reads.
    mutable std::optional<IoType>    _ioHandler;
    mutable std::optional<TagIoType> _tagIoHandler;
    mutable std::atomic<bool>        _hasRings{false};
    mutable std::mutex               _ringsMutex;
    std::shared_ptr<const void>      _ringIdentity; // made at an output's first connection, held by the inputs connected to its ring

    [[nodiscard]] bool hasRings() const noexcept { return _hasRings.load(std::memory_order_acquire); }

    // called with _ringsMutex held, before an input releases its tag reader; the end-of-stream marker is not a drop
    void countUnreadTagsAsDropped() noexcept
    requires(kIsInput)
    {
        if (!_tagIoHandler.has_value() || _tagIoHandler->available() == 0UZ) {
            return;
        }
        auto       unread           = _tagIoHandler->get();
        const auto isEndOfStreamTag = [](const Tag& tag) { return tag.map.contains(static_cast<std::pmr::string>(gr::tag::END_OF_STREAM)); };
        nTagsDropped += static_cast<std::size_t>(std::ranges::count_if(unread, std::not_fn(isEndOfStreamTag)));
    }

    void buildDefaultRings() const {
        std::lock_guard lock(_ringsMutex);
        if (!_hasRings.load(std::memory_order_relaxed)) {
            _ioHandler.emplace(newIoHandler());
            _tagIoHandler.emplace(newTagIoHandler());
            _hasRings.store(true, std::memory_order_release);
        }
    }

    constexpr IoType& ioHandler() const {
        if (!hasRings()) [[unlikely]] {
            buildDefaultRings();
        }
        return *_ioHandler;
    }

    constexpr TagIoType& tagIoHandler() const {
        if (!hasRings()) [[unlikely]] {
            buildDefaultRings();
        }
        return *_tagIoHandler;
    }

    [[nodiscard]] constexpr auto newIoHandler(std::size_t bufferSize = kDefaultBufferSize) const noexcept {
        if constexpr (kIsInput) {
            return BufferType(bufferSize).new_reader();
        } else {
            return BufferType(bufferSize).new_writer();
        }
    }

    // The tag store holds one slot beyond the requested size. Every ordinary publish path
    // stops one slot short, which reserves that slot for the end-of-stream marker. Taking the slot
    // out of the requested size would reduce the port's usable tag capacity by one.
    static constexpr std::size_t kTagRingReserve = 1UZ;

    // The tag store has one slot per requested stream sample, up to kMaxTagBufferSize slots, plus
    // kTagRingReserve. It allocates its slots in segments as tags are written and frees a segment
    // once every reader has passed it, so its memory follows the tags waiting on the edge. An edge
    // that carries no tag allocates no slot. A tag that finds the store full is dropped and counted
    // in nTagsDropped. Beyond the cap, the store fills once more than kMaxTagBufferSize tags wait
    // for the reader.
    [[nodiscard]] static constexpr std::size_t tagRingSize(std::size_t streamBufferSize) noexcept { return std::min(streamBufferSize, kMaxTagBufferSize) + kTagRingReserve; }

    [[nodiscard]] constexpr auto newTagIoHandler(std::size_t bufferSize = kDefaultBufferSize) const noexcept {
        if constexpr (kIsInput) {
            return TagBufferType(bufferSize).new_reader();
        } else {
            return TagBufferType(tagRingSize(bufferSize)).new_writer();
        }
    }

public:
    constexpr Port() noexcept = default;
    explicit Port(std::int16_t priority_, std::size_t min_samples_ = 0UZ, std::size_t max_samples_ = SIZE_MAX) noexcept : priority{priority_}, min_samples(min_samples_), max_samples(max_samples_) {}
    constexpr Port(Port&& other) noexcept : priority{other.priority}, min_samples(other.min_samples), max_samples(other.max_samples), metaInfo(std::move(other.metaInfo)), _ioHandler(std::move(other._ioHandler)), _tagIoHandler(std::move(other._tagIoHandler)), _hasRings(other.hasRings()), _ringIdentity(std::move(other._ringIdentity)) {}
    Port(const Port&)                                = delete;
    auto            operator=(const Port&)           = delete;
    constexpr Port& operator=(Port&& other) noexcept = delete;

    ~Port() = default;

    [[nodiscard]] constexpr bool initBuffer(std::size_t nSamples = 0) noexcept {
        if constexpr (kIsOutput) {
            // write one default value into output -- needed for cyclic graph initialisation
            return ioHandler().try_publish([val = default_value](std::span<T>& out) { std::ranges::fill(out, val); }, nSamples);
        }
        return true;
    }

    [[nodiscard]] InternalPortBuffers writerHandlerInternal() noexcept
    requires(kIsOutput)
    {
        void* streamHandler = std::addressof(ioHandler());
        void* tagHandler    = std::addressof(tagIoHandler());

        std::lock_guard lock(_ringsMutex);
        if (_ringIdentity == nullptr) {
            _ringIdentity = std::make_shared<const std::byte>();
        }
        return {streamHandler, tagHandler, detail::runtimeTypeOf<WriterType>(), detail::runtimeTypeOf<TagWriterType>(), _ringIdentity};
    }

    [[nodiscard]] std::expected<void, Error> updateReaderInternal(InternalPortBuffers buffer_writer_handler_other)
    requires(kIsInput)
    {
        if (buffer_writer_handler_other.streamHandler == nullptr || buffer_writer_handler_other.tagHandler == nullptr) {
            return std::unexpected(Error("the output port offers no writers"));
        }

        // this port casts the output's writers to its own writer types, and refuses writers of another type
        if (!detail::sameRuntimeType(buffer_writer_handler_other.streamHandlerType, detail::runtimeTypeOf<WriterType>()) || !detail::sameRuntimeType(buffer_writer_handler_other.tagHandlerType, detail::runtimeTypeOf<TagWriterType>())) {
            return std::unexpected(Error(std::format("the buffer types differ: {} uses {}", metaInfo.name, bufferTypeNames())));
        }
        auto typed_buffer_writer     = static_cast<WriterType*>(buffer_writer_handler_other.streamHandler);
        auto typed_tag_buffer_writer = static_cast<TagWriterType*>(buffer_writer_handler_other.tagHandler);
        setBuffer(typed_buffer_writer->buffer(), typed_tag_buffer_writer->buffer(), std::move(buffer_writer_handler_other.ringIdentity));
        return {};
    }

    [[nodiscard]] constexpr bool isConnected() const noexcept {
        if constexpr (kIsInput) {
            return nWriters() > 0;
        } else {
            return nReaders() > 0;
        }
    }

    [[nodiscard]] constexpr static PortType type() noexcept { return portType; }

    [[nodiscard]] constexpr static PortDirection direction() noexcept { return portDirection; }

    [[nodiscard]] constexpr static std::string_view domain() noexcept { return std::string_view(Domain::Name); }

    [[nodiscard]] constexpr static bool isSynchronous() noexcept { return kIsSynch; }

    [[nodiscard]] constexpr static bool isOptional() noexcept { return kIsOptional; }

    [[nodiscard]] constexpr std::size_t nReaders() const noexcept {
        if constexpr (kIsInput) {
            return -1UZ;
        } else if (!hasRings()) {
            return 0UZ;
        } else if constexpr (requires { _ioHandler->nReaders(); }) {
            return _ioHandler->nReaders();
        } else {
            return _ioHandler->buffer().n_readers();
        }
    }

    [[nodiscard]] constexpr std::size_t nWriters() const noexcept {
        if constexpr (kIsInput) {
            if (!hasRings()) {
                return 0UZ;
            }
            if constexpr (requires { _ioHandler->nWriters(); }) {
                return _ioHandler->nWriters();
            } else {
                return _ioHandler->buffer().n_writers();
            }
        } else {
            return -1UZ;
        }
    }

    [[nodiscard]] constexpr std::size_t bufferSize() const noexcept { return hasRings() ? _ioHandler->buffer().size() : kDefaultBufferSize; }

    /// false when the stream ring is in memory that the host may not access
    [[nodiscard]] constexpr bool isHostAccessible() const noexcept {
        if constexpr (requires { _ioHandler->buffer().isHostAccessible(); }) {
            return !hasRings() || _ioHandler->buffer().isHostAccessible();
        } else {
            return true;
        }
    }

    /// the same for an output and every input that connect() put on its ring, whatever the buffer type; nullptr for a port
    /// that connect() has not connected since it got its ring, or that has no ring
    [[nodiscard]] std::shared_ptr<const void> ringIdentity() const noexcept {
        std::lock_guard lock(_ringsMutex);
        return _ringIdentity;
    }

    [[nodiscard]] std::any defaultValue() const noexcept { return default_value; }

    [[nodiscard]] bool setDefaultValue(const std::any& newDefault) {
        if (newDefault.type() == typeid(T)) {
            default_value = std::any_cast<T>(newDefault);
            return true;
        }
        return false;
    }

    [[nodiscard]] constexpr std::size_t available() const noexcept {
        if (hasRings()) {
            return _ioHandler->available();
        }
        return kIsInput ? 0UZ : kDefaultBufferSize;
    }

    [[nodiscard]] constexpr std::size_t min_buffer_size() const noexcept {
        if constexpr (Required::kIsConst) {
            return Required::kMinSamples;
        } else {
            return min_samples;
        }
    }

    [[nodiscard]] constexpr std::size_t max_buffer_size() const noexcept {
        if constexpr (Required::kIsConst) {
            return Required::kMaxSamples;
        } else {
            return max_samples;
        }
    }

    [[nodiscard]] std::expected<void, Error> resizeBuffer(std::size_t min_size, std::pmr::memory_resource* dataResource = nullptr, std::pmr::memory_resource* tagResource = nullptr) {
        if constexpr (kIsInput) {
            return {};
        } else {
            try {
                BufferType    streamBuffer = dataResource ? BufferType(min_size, typename BufferType::Allocator(dataResource)) : BufferType(min_size);
                TagBufferType tagBuffer    = tagResource ? TagBufferType(tagRingSize(min_size), typename TagBufferType::Allocator(tagResource)) : TagBufferType(tagRingSize(min_size));
                setBuffer(std::move(streamBuffer), std::move(tagBuffer));
            } catch (const std::exception& e) {
                return std::unexpected(Error(std::format("failed to resize buffer to {}: {}", min_size, e.what())));
            } catch (...) {
                return std::unexpected(Error(std::format("failed to resize buffer to {}", min_size)));
            }
        }
        return {};
    }

    [[nodiscard]] auto buffer() {
        struct port_buffers {
            BufferType    streamBuffer;
            TagBufferType tagBuffer;
        };

        return port_buffers{ioHandler().buffer(), tagIoHandler().buffer()};
    }

    void setBuffer(gr::BufferLike auto streamBuffer, gr::BufferLike auto tagBuffer, std::shared_ptr<const void> ringIdentity = {}) noexcept {
        std::lock_guard lock(_ringsMutex);
        _ringIdentity = std::move(ringIdentity);
        if constexpr (kIsInput) {
            countUnreadTagsAsDropped();
            _ioHandler    = streamBuffer.new_reader();
            _tagIoHandler = tagBuffer.new_reader();
        } else {
            _ioHandler    = streamBuffer.new_writer();
            _tagIoHandler = tagBuffer.new_writer();
        }
        _hasRings.store(true, std::memory_order_release);
    }

    // N.B. constrained rather than static_assert'ed: the body is ill-formed for the wrong direction,
    // and MSVC instantiates member bodies eagerly enough to trip over it. A constraint also lets
    // `requires { port.streamWriter(); }` answer false instead of hard-erroring.
    [[nodiscard]] constexpr const ReaderType& streamReader() const noexcept
    requires(!kIsOutput)
    {
        return ioHandler();
    }

    [[nodiscard]] constexpr ReaderType& streamReader() noexcept
    requires(!kIsOutput)
    {
        return ioHandler();
    }

    [[nodiscard]] constexpr const WriterType& streamWriter() const noexcept
    requires(!kIsInput)
    {
        return ioHandler();
    }

    [[nodiscard]] constexpr WriterType& streamWriter() noexcept
    requires(!kIsInput)
    {
        return ioHandler();
    }

    [[nodiscard]] constexpr const TagReaderType& tagReader() const noexcept
    requires(!kIsOutput)
    {
        return tagIoHandler();
    }

    [[nodiscard]] constexpr TagReaderType& tagReader() noexcept
    requires(!kIsOutput)
    {
        return tagIoHandler();
    }

    [[nodiscard]] constexpr const TagWriterType& tagWriter() const noexcept
    requires(!kIsInput)
    {
        return tagIoHandler();
    }

    [[nodiscard]] constexpr TagWriterType& tagWriter() noexcept
    requires(!kIsInput)
    {
        return tagIoHandler();
    }

    [[nodiscard]] constexpr std::pmr::memory_resource* tagResource() const noexcept {
        static_assert(!kIsInput, "tagResource() not applicable for inputs (yet)");
        return tagIoHandler().resource();
    }

    [[nodiscard]] constexpr std::pmr::memory_resource* dataResource() const noexcept {
        static_assert(!kIsInput, "dataResource() not applicable for inputs (yet)");
        return ioHandler().resource();
    }

    [[nodiscard]] property_map makeTagMap() const noexcept {
        static_assert(!kIsInput, "makeTagMap() not applicable for inputs (yet)");
        return property_map(tagResource());
    }

    [[nodiscard]] std::expected<void, Error> disconnect() {
        if (!isConnected()) {
            return std::unexpected(Error("port not connected"));
        }
        std::lock_guard lock(_ringsMutex);
        if constexpr (kIsInput) {
            countUnreadTagsAsDropped();
            if constexpr (kPortType == PortType::MESSAGE) { // the messages this input had not read are lost with its reader
                gr::message::droppedMessageCount().fetch_add(_ioHandler->available(), std::memory_order_relaxed);
            }
        }
        _hasRings.store(false, std::memory_order_relaxed);
        _ioHandler.reset();
        _tagIoHandler.reset();
        _ringIdentity.reset();
        return {};
    }

    /// connects this output to an input of the same sample type and the same domain
    template<typename Other>
    [[nodiscard]] std::expected<void, Error> connect(Other&& other)
    requires(domain() == std::remove_cvref_t<Other>::domain())
    {
        static_assert(kIsOutput && std::remove_cvref_t<Other>::kIsInput);
        static_assert(std::is_same_v<value_type, typename std::remove_cvref_t<Other>::value_type>);
        auto src_buffer = writerHandlerInternal();
        if (auto connected = other.updateReaderInternal(src_buffer); !connected) {
            return std::unexpected(Error(std::format("failed to connect ports {} ({}) and {}: {}", metaInfo.name, bufferTypeNames(), other.metaInfo.name, connected.error().message)));
        }
        return {};
    }

    template<SpanReleasePolicy spanReleasePolicy, bool consumeOnlyFirstTag = false>
    InputSpan<spanReleasePolicy, consumeOnlyFirstTag> get(std::size_t nSamples)
    requires(kIsInput)
    {
        return InputSpan<spanReleasePolicy, consumeOnlyFirstTag>(nSamples, streamReader(), tagReader(), this->isConnected(), this->isSynchronous());
    }

    /// a span of no samples whose tags() holds every tag left in the ring at an index up to lastIndex, those at or past
    /// the read position included
    template<SpanReleasePolicy spanReleasePolicy, bool consumeOnlyFirstTag = false>
    InputSpan<spanReleasePolicy, consumeOnlyFirstTag> getRemainingTags(std::size_t lastIndex = std::numeric_limits<std::size_t>::max())
    requires(kIsInput)
    {
        return InputSpan<spanReleasePolicy, consumeOnlyFirstTag>(streamReader(), tagReader(), lastIndex, this->isConnected(), this->isSynchronous());
    }

    template<SpanReleasePolicy spanReleasePolicy>
    auto reserve(std::size_t nSamples)
    requires(kIsOutput)
    {
        return OutputSpan<spanReleasePolicy, WriterSpanReservePolicy::Reserve>(nSamples, streamWriter(), tagWriter(), streamWriter().position(), this->isConnected(), this->isSynchronous(), &nTagsDropped, droppedTagKeyPrefixes);
    }

    template<SpanReleasePolicy spanReleasePolicy>
    auto tryReserve(std::size_t nSamples)
    requires(kIsOutput)
    {
        return OutputSpan<spanReleasePolicy, WriterSpanReservePolicy::TryReserve>(nSamples, streamWriter(), tagWriter(), streamWriter().position(), this->isConnected(), this->isSynchronous(), &nTagsDropped, droppedTagKeyPrefixes);
    }

    template<PropertyMapType TPropertyMap>
    inline constexpr void publishTag(TPropertyMap&& tagData, std::size_t tagOffset = 0UZ) noexcept
    requires(kIsOutput)
    {
        if (isConnected() && !droppedTagKeyPrefixes.empty() && detail::holdsKeyWithPrefix(tagData, droppedTagKeyPrefixes)) {
            if (property_map kept = detail::withoutKeysWithPrefix(tagData, droppedTagKeyPrefixes); !kept.empty()) {
                publishTag(std::move(kept), tagOffset);
            }
            return;
        }
        if (isConnected()) {
            // two reserved, one published: the store's last free slot is held back for the
            // end-of-stream marker exactly as the reservation's last slot is, so a tag flood
            // cannot take the space the stream's ending needs
            RandomAccessWriterSpanLike auto outTags = tagWriter().tryReserve(2UZ);
            if (!outTags.empty()) {
                outTags[0].index = streamWriter().position() + tagOffset;
                outTags[0].map   = std::forward<TPropertyMap>(tagData);
                gr::tag::canonicalizeKeys(outTags[0].map);
                outTags.publish(1UZ);
            } else {
                ++nTagsDropped;
                if (nTagsDropped == 1UZ) { // as above: the first drop is news, the next half million are a number
                    std::println(stderr, "gr::Port: tag store full, dropping tag at offset {}; further drops on this port are counted in nTagsDropped", tagOffset);
                }
            }
        }
    }

    // Publishes the end-of-stream marker without waiting. The reserved slot is available because
    // every ordinary publish path stops one slot short of the store's end and the store carries
    // kTagRingReserve slots beyond its nominal size, so tag traffic from this port cannot consume
    // it. The reservation does not cover a downstream that has stopped consuming, since only the
    // consumer frees store space. Waiting here would block a scheduler thread, possibly on work
    // scheduled to its own pool, so a marker that cannot be published is reported and counted as a
    // terminal failure instead.
    template<PropertyMapType TPropertyMap>
    inline void publishEoSTag(TPropertyMap&& tagData, std::size_t tagOffset = 0UZ) noexcept
    requires(kIsOutput)
    {
        if (!isConnected()) {
            return;
        }
        RandomAccessWriterSpanLike auto outTags = tagWriter().tryReserve(1UZ);
        if (!outTags.empty()) {
            outTags[0].index = streamWriter().position() + tagOffset;
            outTags[0].map   = std::forward<TPropertyMap>(tagData);
            outTags.publish(1UZ);
            return;
        }
        ++nEoSTagsLost;
        std::println(stderr, "gr::Port: tag store full and unconsumed, the end-of-stream tag at offset {} could not be published; downstream will not observe the end of the stream", tagOffset);
    }

private:
    friend class DynamicPort;

    [[nodiscard]] static std::string bufferTypeNames() { return std::format("stream buffer {}, tag buffer {}", meta::type_name<BufferType>(), meta::type_name<TagBufferType>()); }
};

template<typename T, typename... Attributes>
using PortIn = Port<T, PortType::STREAM, PortDirection::INPUT, Attributes...>;
template<typename T, typename... Attributes>
using PortOut = Port<T, PortType::STREAM, PortDirection::OUTPUT, Attributes...>;

using MsgPortIn  = Port<Message, PortType::MESSAGE, PortDirection::INPUT, DefaultMessageBuffer>;
using MsgPortOut = Port<Message, PortType::MESSAGE, PortDirection::OUTPUT, DefaultMessageBuffer>;

struct BuiltinTag {};
using MsgPortInBuiltin  = Port<Message, PortType::MESSAGE, PortDirection::INPUT, DefaultMessageBuffer, BuiltinTag>;
using MsgPortOutBuiltin = Port<Message, PortType::MESSAGE, PortDirection::OUTPUT, DefaultMessageBuffer, BuiltinTag>;

struct FromChildrenTag {};
using MsgPortInFromChildren = Port<Message, PortType::MESSAGE, PortDirection::INPUT, DefaultMessageBuffer, FromChildrenTag>;

struct ForChildrenTag {};
using MsgPortOutForChildren = Port<Message, PortType::MESSAGE, PortDirection::OUTPUT, DefaultMessageBuffer, ForChildrenTag>;

static_assert(PortLike<PortIn<float>>);
static_assert(PortLike<decltype(PortIn<float>())>);
static_assert(PortLike<PortOut<float>>);
static_assert(PortLike<MsgPortIn>);
static_assert(PortLike<MsgPortOut>);

static_assert(std::is_same_v<MsgPortIn::BufferType, gr::CircularBuffer<Message, std::dynamic_extent, gr::ProducerType::Multi>>);

static_assert(PortIn<float, RequiredSamples<1, 2>>::Required::kMinSamples == 1);
static_assert(PortIn<float, RequiredSamples<1, 2>>::Required::kMaxSamples == 2);
static_assert(std::same_as<PortIn<float, RequiredSamples<1, 2>>::Domain, CPU>);
static_assert(std::same_as<PortIn<float, RequiredSamples<1, 2>, GPU>::Domain, GPU>);

static_assert(PortIn<float>::kPortType == PortType::STREAM);
static_assert(PortIn<Message>::kPortType == PortType::STREAM);
static_assert(MsgPortIn::kPortType == PortType::MESSAGE);

static_assert(std::is_default_constructible_v<PortIn<float>>);
static_assert(std::is_default_constructible_v<PortOut<float>>);

/**
 *  Runtime capable wrapper to be used within a block. It's primary purpose is to allow the runtime
 *  initialisation/connections between blocks that are not in the same compilation unit.
 *  Ownership is defined by if the strongly-typed port P is either passed
 *  a) as an lvalue (i.e. P& -> keep reference), or
 *  b) as an rvalue (P&& -> being moved into dyn_port).
 *
 *  N.B. the intended use is within the node/block interface where there is -- once initialised --
 *  always a strong-reference between the strongly-typed port and it's dyn_port wrapper. I.e no ports
 *  are added or removed after the initialisation and the port life-time is coupled to that of it's
 *  parent block/node.
 */
class DynamicPort {
public:
    std::int16_t priority;              // → dependents of a higher-prio port should be scheduled first (Q: make this by order of ports?)
    bool         exportedAbove = false; // on a port of a subgraph: the graph above exports the port again
    std::size_t  min_samples;
    std::size_t  max_samples;
    PortMetaInfo metaInfo;

private:
    // The destructors of model and HandlerAccess are defined in the library gnuradio-shared-state. The type information
    // and the virtual tables of both are emitted there, once for the whole program. handlers() casts a port wrapper
    // from model to HandlerAccess. For a wrapper that a loaded plugin built, the cast needs one definition of each
    // type.
    struct GNURADIO_EXPORT model { // intentionally class-private definition to limit interface exposure and enhance composition
        virtual ~model();

        [[nodiscard]] virtual DynamicPort weakRef() const noexcept = 0;

        [[nodiscard]] virtual std::intptr_t    internalId() const noexcept                   = 0;
        [[nodiscard]] virtual std::any         defaultValue() const noexcept                 = 0;
        [[nodiscard]] virtual bool             setDefaultValue(const std::any& val) noexcept = 0;
        [[nodiscard]] virtual std::string_view domain() const noexcept                       = 0;
        [[nodiscard]] virtual bool             isSynchronous() noexcept                      = 0;
        [[nodiscard]] virtual bool             isOptional() noexcept                         = 0;

        [[nodiscard]] virtual std::expected<void, Error> resizeBuffer(std::size_t min_size, std::pmr::memory_resource* dataResource = nullptr, std::pmr::memory_resource* tagResource = nullptr) = 0;
        [[nodiscard]] virtual bool                       isConnected() const noexcept                                                                                                            = 0;
        [[nodiscard]] virtual std::expected<void, Error> disconnect()                                                                                                                            = 0;
        [[nodiscard]] virtual std::expected<void, Error> connect(DynamicPort& dst_port)                                                                                                          = 0;

        // internal runtime polymorphism access
        [[nodiscard]] virtual std::expected<void, Error> updateReaderInternal(InternalPortBuffers buffer_other) = 0;

        [[nodiscard]] virtual std::size_t nReaders() const   = 0;
        [[nodiscard]] virtual std::size_t nWriters() const   = 0;
        [[nodiscard]] virtual std::size_t bufferSize() const = 0;

        [[nodiscard]] virtual std::string typeName() const = 0;

        [[nodiscard]] virtual port::BitMask portMaskInfo() const noexcept              = 0;
        [[nodiscard]] virtual bool          isValueTypeArithmeticLike() const noexcept = 0;
    };

    std::unique_ptr<model> _accessor;

    // The stream and tag handlers of a port hold its ring, its read or write position and its tags. A port without
    // rings holds no handlers, and an exchange moves the handlers or their absence together with the port's flag
    // that its rings are built. The type is the pair of handler types. A null type means that the port offers no
    // handlers to exchange.
    struct Handlers {
        void*                        stream       = nullptr;
        void*                        tags         = nullptr;
        std::atomic<bool>*           hasRings     = nullptr;
        std::shared_ptr<const void>* ringIdentity = nullptr;
        detail::RuntimeType          type{};
        bool                         spansInUse       = false; // a span of either handler is outstanding
        void (*exchange)(Handlers, Handlers) noexcept = nullptr;
    };

    // A wrapper offers its handlers through this interface and not through model. The layout of model stays as it is.
    // A wrapper compiled without the interface offers no handlers.
    struct GNURADIO_EXPORT HandlerAccess {
        virtual ~HandlerAccess();
        [[nodiscard]] virtual Handlers                    handlers() noexcept               = 0;
        [[nodiscard]] virtual bool                        isHostAccessible() const noexcept = 0; // of the ring that the stream handler holds
        [[nodiscard]] virtual std::shared_ptr<const void> ringIdentity() const noexcept     = 0;
    };

    [[nodiscard]] Handlers handlers() noexcept {
        auto* access = dynamic_cast<HandlerAccess*>(_accessor.get());
        return access != nullptr ? access->handlers() : Handlers{};
    }

    template<PortLike T, bool owning>
    class PortWrapper final : public model, public HandlerAccess {
        using TPortType = std::decay_t<T>;
        std::conditional_t<owning, TPortType, TPortType&> _value;

        [[nodiscard]] Handlers handlers() noexcept override {
            if constexpr (exchangesHandlers<TPortType>()) {
                using Stream          = decltype(TPortType::_ioHandler);
                using Tags            = decltype(TPortType::_tagIoHandler);
                using Pair            = std::pair<Stream, Tags>;
                const bool spansInUse = _value.hasRings() && (_value._ioHandler->hasOutstandingSpans() || _value._tagIoHandler->hasOutstandingSpans());
                return {std::addressof(_value._ioHandler), std::addressof(_value._tagIoHandler), std::addressof(_value._hasRings), std::addressof(_value._ringIdentity), detail::runtimeTypeOf<Pair>(), spansInUse, //
                    [](Handlers first, Handlers second) noexcept {
                        std::swap(*static_cast<Stream*>(first.stream), *static_cast<Stream*>(second.stream));
                        std::swap(*static_cast<Tags*>(first.tags), *static_cast<Tags*>(second.tags));
                        first.ringIdentity->swap(*second.ringIdentity);
                        const bool firstHasRings = first.hasRings->load(std::memory_order_acquire);
                        first.hasRings->store(second.hasRings->load(std::memory_order_acquire), std::memory_order_release);
                        second.hasRings->store(firstHasRings, std::memory_order_release);
                    }};
            }
            return {};
        }

        [[nodiscard]] bool isHostAccessible() const noexcept override {
            if constexpr (requires { _value.isHostAccessible(); }) {
                return _value.isHostAccessible();
            } else {
                return true;
            }
        }

        [[nodiscard]] std::shared_ptr<const void> ringIdentity() const noexcept override {
            if constexpr (requires { _value.ringIdentity(); }) {
                return _value.ringIdentity();
            } else {
                return nullptr;
            }
        }

        [[nodiscard]] InternalPortBuffers writerHandlerInternal() noexcept { return _value.writerHandlerInternal(); };

        [[nodiscard]] std::expected<void, Error> updateReaderInternal(InternalPortBuffers buffer_other) override {
            if constexpr (T::kIsInput) {
                return _value.updateReaderInternal(buffer_other);
            } else {
                assert(false && "This works only on input ports");
                return std::unexpected(Error("updateReaderInternal() works only on input ports"));
            }
        }

    public:
        PortWrapper() = delete;

        PortWrapper(const PortWrapper&) = delete;
        PortWrapper(PortWrapper&&)      = delete;

        auto& operator=(const PortWrapper&) = delete;
        auto& operator=(PortWrapper&&)      = delete;

        explicit constexpr PortWrapper(T& arg) noexcept : _value{arg} {
            if constexpr (T::kIsInput) {
                static_assert(requires { arg.updateReaderInternal(std::declval<InternalPortBuffers>()); }, "'private bool updateReaderInternal(void* buffer)' not implemented");
            } else {
                static_assert(requires { arg.writerHandlerInternal(); }, "'private void* writerHandlerInternal()' not implemented");
            }
        }

        explicit constexpr PortWrapper(T&& arg) noexcept : _value{std::move(arg)} {
            if constexpr (T::kIsInput) {
                static_assert(requires { arg.updateReaderInternal(std::declval<InternalPortBuffers>()); }, "'private bool updateReaderInternal(void* buffer)' not implemented");
            } else {
                static_assert(requires { arg.writerHandlerInternal(); }, "'private void* writerHandlerInternal()' not implemented");
            }
        }

        ~PortWrapper() override = default;

        [[nodiscard]] DynamicPort weakRef() const noexcept override;

        [[nodiscard]] std::intptr_t internalId() const noexcept override { return reinterpret_cast<std::intptr_t>(std::addressof(_value)); }

        [[nodiscard]] std::any defaultValue() const noexcept override { return _value.defaultValue(); }
        [[nodiscard]] bool     setDefaultValue(const std::any& val) noexcept override { return _value.setDefaultValue(val); }

        [[nodiscard]] constexpr std::string_view domain() const noexcept override { return _value.domain(); }
        [[nodiscard]] bool                       isSynchronous() noexcept override { return _value.isSynchronous(); }
        [[nodiscard]] bool                       isOptional() noexcept override { return _value.isOptional(); }

        [[nodiscard]] std::expected<void, Error> resizeBuffer(std::size_t min_size, std::pmr::memory_resource* dataResource = nullptr, std::pmr::memory_resource* tagResource = nullptr) override { return _value.resizeBuffer(min_size, dataResource, tagResource); }
        [[nodiscard]] std::size_t                nReaders() const override { return _value.nReaders(); }
        [[nodiscard]] std::size_t                nWriters() const override { return _value.nWriters(); }
        [[nodiscard]] std::size_t                bufferSize() const override { return _value.bufferSize(); }
        [[nodiscard]] bool                       isConnected() const noexcept override { return _value.isConnected(); }
        [[nodiscard]] std::expected<void, Error> disconnect() override { return _value.disconnect(); }

        [[nodiscard]] std::expected<void, Error> connect(DynamicPort& dst_port) override {
            port::BitMask thisMask = portMaskInfo();
            port::BitMask other    = dst_port.portMaskInfo();
            if (port::decodePortType(thisMask) != port::decodePortType(other)) {
                return std::unexpected(Error(std::format("port type mismatch: {}::{} != {}::{}", _value.metaInfo.name, port::decodePortType(thisMask), dst_port.metaInfo.name, port::decodePortType(other))));
            }
            if (_value.metaInfo.data_type != dst_port.metaInfo.data_type) {
                return std::unexpected(Error(std::format("port data type mismatch: {}::{} != {}::{}", _value.metaInfo.name, _value.metaInfo.data_type, dst_port.metaInfo.name, dst_port.metaInfo.data_type)));
            }
            if (_value.domain() != dst_port.domain()) {
                return std::unexpected(Error(std::format("port domain mismatch: {}::{} != {}::{}", _value.metaInfo.name, _value.domain(), dst_port.metaInfo.name, dst_port.domain())));
            }
            if constexpr (T::kIsOutput) {
                auto src_buffer = _value.writerHandlerInternal();
                if (auto connected = dst_port.updateReaderInternal(src_buffer); !connected) {
                    return std::unexpected(Error(std::format("failed to connect {}::{} ({}) to {}: {}", _value.metaInfo.name, _value.metaInfo.data_type, T::bufferTypeNames(), dst_port.metaInfo.name, connected.error().message)));
                }
                return {};
            } else {
                return std::unexpected(Error("connect() works only on output ports"));
            }
        }

        [[nodiscard]] std::string typeName() const override { return meta::type_name<typename T::value_type>(); }

        [[nodiscard]] port::BitMask portMaskInfo() const noexcept override { return port::encodeMask(T::kDirection, T::kPortType, T::kIsSynch, T::kIsOptional, _value.isConnected()); }
        [[nodiscard]] bool          isValueTypeArithmeticLike() const noexcept override { return T::kIsArithmeticLikeValueType; }
    };

    std::expected<void, Error> updateReaderInternal(InternalPortBuffers buffer_other) { return _accessor->updateReaderInternal(buffer_other); }

public:
    using value_type = void; // a sterile port

    // true when the stream and tag handlers of the port type report an outstanding span and swap without throwing. A
    // port of another type offers no handlers, and checkHandlerExchange() refuses it
    template<PortLike TPort>
    [[nodiscard]] static consteval bool exchangesHandlers() {
        if constexpr (requires(TPort& port) {
                          { port._ioHandler->hasOutstandingSpans() } noexcept;
                          { port._tagIoHandler->hasOutstandingSpans() } noexcept;
                          { port.hasRings() } noexcept;
                      }) {
            return std::is_nothrow_swappable_v<decltype(TPort::_ioHandler)> && std::is_nothrow_swappable_v<decltype(TPort::_tagIoHandler)>;
        } else {
            return false;
        }
    }

    struct owned_value_tag {};

    struct non_owned_reference_tag {};

    constexpr DynamicPort() = delete;

    DynamicPort(const DynamicPort& arg)            = delete;
    DynamicPort& operator=(const DynamicPort& arg) = delete;
    ~DynamicPort()                                 = default;

    DynamicPort(DynamicPort&& other) noexcept : priority(other.priority), exportedAbove(other.exportedAbove), min_samples(other.min_samples), max_samples(other.max_samples), metaInfo(other.metaInfo), _accessor(std::move(other._accessor)) {}
    auto& operator=(DynamicPort&& other) noexcept {
        auto tmp = std::move(other);
        std::swap(_accessor, tmp._accessor);
        std::swap(metaInfo, tmp.metaInfo);
        std::swap(priority, tmp.priority);
        std::swap(exportedAbove, tmp.exportedAbove);
        std::swap(min_samples, tmp.min_samples);
        std::swap(max_samples, tmp.max_samples);
        return *this;
    }

    template<class T>
    explicit constexpr DynamicPort(const T& arg, non_owned_reference_tag) noexcept            // TODO: remove const-cast (super dangerous, and only a temporary fix) -> Ivan volunteerd to fix in follor-up PR
    requires PortLike<std::remove_const_t<T>>                                                 //
        : priority(arg.priority), min_samples(arg.min_samples), max_samples(arg.max_samples), //
          metaInfo(arg.metaInfo), _accessor{std::make_unique<PortWrapper<std::remove_const_t<T>, false>>(const_cast<std::remove_const_t<T>&>(arg))} {}

    bool operator==(const DynamicPort& other) const noexcept { return _accessor->internalId() == other._accessor->internalId(); }
    bool operator!=(const DynamicPort& other) const noexcept { return _accessor->internalId() != other._accessor->internalId(); }

    // TODO: The lifetime of ports is a problem here, if we keep a reference to the port in DynamicPort, the port object/ can not be reallocated
    template<PortLike T>
    explicit constexpr DynamicPort(T& arg, non_owned_reference_tag) noexcept : priority(arg.priority), min_samples(arg.min_samples), max_samples(arg.max_samples), metaInfo(arg.metaInfo), _accessor{std::make_unique<PortWrapper<T, false>>(arg)} {}

    template<PortLike T>
    explicit constexpr DynamicPort(T&& arg, owned_value_tag) noexcept : priority(arg.priority), min_samples(arg.min_samples), max_samples(arg.max_samples), metaInfo(arg.metaInfo), _accessor{std::make_unique<PortWrapper<T, true>>(std::forward<T>(arg))} {}

    [[nodiscard]] DynamicPort weakRef() const noexcept { return _accessor->weakRef(); }
    [[nodiscard]] std::any    defaultValue() const noexcept { return _accessor->defaultValue(); }

    [[nodiscard]] bool             setDefaultValue(const std::any& val) noexcept { return _accessor->setDefaultValue(val); }
    [[nodiscard]] std::string_view domain() const noexcept { return _accessor->domain(); }
    [[nodiscard]] std::string      typeName() const noexcept { return _accessor->typeName(); }
    [[nodiscard]] port::BitMask    portMaskInfo() const noexcept { return _accessor->portMaskInfo(); }
    [[nodiscard]] bool             isArithmeticLikeValueType() const noexcept { return _accessor->isValueTypeArithmeticLike(); }

    [[nodiscard]] bool isSynchronous() noexcept { return _accessor->isSynchronous(); }

    [[nodiscard]] bool isOptional() noexcept { return _accessor->isOptional(); }

    [[nodiscard]] std::expected<void, Error> resizeBuffer(std::size_t min_size, std::pmr::memory_resource* dataResource = nullptr, std::pmr::memory_resource* tagResource = nullptr) {
        if (port::decodeDirection(portMaskInfo()) == PortDirection::OUTPUT) {
            return _accessor->resizeBuffer(min_size, dataResource, tagResource);
        }
        return std::unexpected(Error("resizeBuffer() only applicable for output ports"));
    }

    [[nodiscard]] bool isConnected() const noexcept { return _accessor->isConnected(); }

    [[nodiscard]] std::size_t nReaders() const { return _accessor->nReaders(); }
    [[nodiscard]] std::size_t nWriters() const { return _accessor->nWriters(); }
    [[nodiscard]] std::size_t bufferSize() const { return _accessor->bufferSize(); }

    /// true when connect() put this input on the ring that the given output writes; an input wired through setBuffer() has
    /// no identity and gives false
    [[nodiscard]] bool readsFrom(const DynamicPort& output) const noexcept {
        const auto identityOf = [](const DynamicPort& port) {
            const auto* access = dynamic_cast<const HandlerAccess*>(port._accessor.get());
            return access != nullptr ? access->ringIdentity() : nullptr;
        };
        const std::shared_ptr<const void> identity = identityOf(*this);
        return identity != nullptr && identity == identityOf(output);
    }

    /// false when the port's stream ring is in memory that the host may not access
    [[nodiscard]] bool isHostAccessible() const noexcept {
        const auto* access = dynamic_cast<const HandlerAccess*>(_accessor.get());
        return access == nullptr || access->isHostAccessible();
    }

    [[nodiscard]] std::expected<void, Error> disconnect() { return _accessor->disconnect(); }

    [[nodiscard]] std::expected<void, Error> connect(DynamicPort& dst_port) { return _accessor->connect(dst_port); }

    // Two ports can exchange their handlers when both hold handlers of one type and neither has a span outstanding.
    [[nodiscard]] std::expected<void, Error> checkHandlerExchange(DynamicPort& other) {
        const Handlers own   = handlers();
        const Handlers their = other.handlers();
        if (!detail::sameRuntimeType(own.type, their.type)) {
            return std::unexpected(Error(std::format("port {} ({}) cannot take the buffers of port {} ({})", other.metaInfo.name, other.typeName(), metaInfo.name, typeName())));
        }
        if (own.spansInUse || their.spansInUse) {
            return std::unexpected(Error(std::format("port {} or port {} has a span outstanding", metaInfo.name, other.metaInfo.name)));
        }
        return {};
    }

    // Each port takes the other's ring, read or write position and tags. The readers on an output's ring keep their
    // positions. checkHandlerExchange() must have succeeded for the pair.
    void exchangeHandlers(DynamicPort& other) noexcept {
        const Handlers own = handlers();
        own.exchange(own, other.handlers());
    }
};

template<PortLike T, bool owning>
[[nodiscard]] DynamicPort DynamicPort::PortWrapper<T, owning>::weakRef() const noexcept {
    return DynamicPort(_value, DynamicPort::non_owned_reference_tag{});
}

static_assert(PortLike<DynamicPort>);
static_assert(DynamicPort::exchangesHandlers<PortIn<float>>() && DynamicPort::exchangesHandlers<PortOut<float>>(), "a default stream port offers no handlers to exchange, and Graph::replaceBlock() refuses every block");
static_assert(DynamicPort::exchangesHandlers<MsgPortIn>() && DynamicPort::exchangesHandlers<MsgPortOut>(), "a default message port offers no handlers to exchange, and Graph::replaceBlock() refuses every block");

namespace detail {
template<typename T>
concept TagPredicate = requires(const T& t, const Tag& tag, std::size_t readPosition) {
    { t(tag, readPosition) } -> std::convertible_to<bool>;
};
inline constexpr TagPredicate auto defaultTagMatcher    = [](const Tag& tag, std::size_t readPosition) noexcept { return tag.index >= readPosition; };
inline constexpr TagPredicate auto defaultEOSTagMatcher = [](const Tag& tag, std::size_t readPosition) noexcept {
    if (tag.index < readPosition) {
        return false;
    }
    auto& map        = tag.map;
    auto  eosTagIter = map.find(static_cast<std::pmr::string>(gr::tag::END_OF_STREAM));
    return eosTagIter != map.end() && eosTagIter->second == true;
};
} // namespace detail

inline constexpr std::optional<std::size_t> nSamplesToNextTagConditional(PortLike auto& port, detail::TagPredicate auto& predicate, std::size_t readOffset) {
    // The default ProcessNone release leaves consumption to any live InputSpan.
    // An explicit consume(0) would instead override its reader-owned consume request.
    if (!port.isConnected()) {
        return std::nullopt;
    }
    RandomAccessReaderSpanLike auto tagData = port.tagReader().get();
    if (tagData.empty()) [[likely]] {
        return std::nullopt; // default: no tags in sight
    }
    const std::size_t readPosition = port.streamReader().position();

    // at least one tag is present -> if tag is not on the first tag position read up to the tag position
    const auto firstMatchingTag = std::ranges::find_if(tagData, [&](const auto& tag) { return predicate(tag, readPosition + readOffset); });
    if (firstMatchingTag != tagData.end()) {
        return static_cast<std::size_t>(std::max(firstMatchingTag->index - readPosition, std::size_t(0))); // Tags in the past will have a negative distance -> deliberately map them to '0'
    } else {
        return std::nullopt;
    }
}

inline constexpr std::optional<std::size_t> nSamplesUntilNextTag(PortLike auto& port, std::size_t offset = 0) { return nSamplesToNextTagConditional(port, detail::defaultTagMatcher, offset); }

inline constexpr std::optional<std::size_t> samples_to_eos_tag(PortLike auto& port, std::size_t offset = 0) { return nSamplesToNextTagConditional(port, detail::defaultEOSTagMatcher, offset); }

} // namespace gr

#endif // GNURADIO_PORT_HPP
