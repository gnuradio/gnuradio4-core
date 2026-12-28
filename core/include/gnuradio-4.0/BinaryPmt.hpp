#ifndef GNURADIO_BINARY_PMT_HPP
#define GNURADIO_BINARY_PMT_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <complex>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iterator>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gnuradio-4.0/Tensor.hpp>
#include <gnuradio-4.0/Value.hpp>

namespace gr::pmt::binary {

struct Error {
    std::size_t offset = 0UZ; // byte position in the buffer
    std::string message;
};

inline constexpr std::array<std::uint8_t, 4UZ> kMagic{'G', 'R', '4', 'B'};
inline constexpr std::uint8_t                  kVersion  = 1U;
inline constexpr std::size_t                   kMaxDepth = 64UZ; // containers a value may be nested in

namespace detail {

template<typename T>
inline constexpr bool isComplex = std::same_as<T, std::complex<float>> || std::same_as<T, std::complex<double>>;

// the enumerators' numbers are part of the wire format: changing one requires a new kVersion
template<typename Fn>
bool withType(Value::ValueType type, Fn&& fn) {
    using enum Value::ValueType;
    switch (type) {
    case Monostate: return fn.template operator()<std::monostate>();
    case Bool: return fn.template operator()<bool>();
    case Int8: return fn.template operator()<std::int8_t>();
    case Int16: return fn.template operator()<std::int16_t>();
    case Int32: return fn.template operator()<std::int32_t>();
    case Int64: return fn.template operator()<std::int64_t>();
    case UInt8: return fn.template operator()<std::uint8_t>();
    case UInt16: return fn.template operator()<std::uint16_t>();
    case UInt32: return fn.template operator()<std::uint32_t>();
    case UInt64: return fn.template operator()<std::uint64_t>();
    case Float32: return fn.template operator()<float>();
    case Float64: return fn.template operator()<double>();
    case ComplexFloat32: return fn.template operator()<std::complex<float>>();
    case ComplexFloat64: return fn.template operator()<std::complex<double>>();
    case String: return fn.template operator()<std::pmr::string>();
    case Value: return fn.template operator()<pmt::Value>();
    }
    return fn.template operator()<void>(); // a number no enumerator has
}

// tensor elements whose memory is their encoding
template<typename T>
inline constexpr bool isBulkCopyable = std::endian::native == std::endian::little && !std::same_as<T, bool> && (std::is_arithmetic_v<T> || isComplex<T>);

struct Writer {
    std::vector<std::byte> bytes{};

    void append(std::span<const std::byte> data) { bytes.insert(bytes.end(), data.begin(), data.end()); }

    template<typename T>
    void write(const T& number) {
        if constexpr (isComplex<T>) {
            write(number.real());
            write(number.imag());
        } else {
            auto raw = std::bit_cast<std::array<std::byte, sizeof(T)>>(number);
            if constexpr (std::endian::native == std::endian::big) {
                std::ranges::reverse(raw);
            }
            append(raw);
        }
    }

    void writeHeader() {
        append(std::as_bytes(std::span(kMagic)));
        write(kVersion);
    }

    void writeSize(std::size_t size) { write(static_cast<std::uint64_t>(size)); }

    void writeType(Value::ContainerType container, Value::ValueType type) {
        write(static_cast<std::uint8_t>(container));
        write(static_cast<std::uint8_t>(type));
    }

    void writeText(std::string_view text) {
        writeSize(text.size());
        append(std::as_bytes(std::span(text)));
    }

    template<typename T>
    [[nodiscard]] bool writeTensor(const Tensor<T>& tensor, std::size_t depth) {
        write(static_cast<std::uint8_t>(tensor.rank()));
        std::ranges::for_each(tensor.extents(), [this](std::size_t extent) { writeSize(extent); });
        writeSize(tensor.size());
        if constexpr (std::same_as<T, Value>) {
            return std::ranges::all_of(tensor, [this, depth](const Value& element) { return writeValue(element, depth + 1UZ); });
        } else if constexpr (std::same_as<T, std::pmr::string>) {
            std::ranges::for_each(tensor, [this](const std::pmr::string& element) { writeText(element); });
        } else if constexpr (isBulkCopyable<T>) {
            append(std::as_bytes(std::span(tensor.data(), tensor.size())));
        } else if constexpr (std::same_as<T, bool>) { // bit-packed in memory
            const std::size_t start = bytes.size();
            bytes.resize(start + tensor.size());
            std::ranges::transform(tensor, bytes.begin() + static_cast<std::ptrdiff_t>(start), [](bool element) { return static_cast<std::byte>(element); });
        } else {
            std::ranges::for_each(tensor, [this](T element) { write(element); });
        }
        return true;
    }

    [[nodiscard]] bool writeMap(const Value::Map& map, std::size_t depth) {
        std::vector<const Value::Map::value_type*> entries;
        entries.reserve(map.size());
        std::ranges::transform(map, std::back_inserter(entries), [](const auto& entry) { return &entry; });
        std::ranges::sort(entries, {}, [](const auto* entry) { return std::string_view(entry->first); }); // equal maps give equal bytes

        writeSize(entries.size());
        return std::ranges::all_of(entries, [this, depth](const auto* entry) {
            writeText(entry->first);
            return writeValue(entry->second, depth + 1UZ);
        });
    }

    // false: the value is nested too deeply
    [[nodiscard]] bool writeValue(const Value& value, std::size_t depth) {
        if (depth > kMaxDepth) {
            return false;
        }
        writeType(value.container_type(), value.value_type());
        if (value.is_map()) {
            return writeMap(*value.get_if<Value::Map>(), depth);
        }
        return withType(value.value_type(), [this, &value, depth]<typename T>() {
            if constexpr (!std::is_void_v<T> && !std::same_as<T, std::monostate>) {
                if (value.is_tensor()) {
                    return writeTensor(*value.get_if<Tensor<T>>(), depth);
                }
                if constexpr (std::same_as<T, std::pmr::string>) {
                    writeText(*value.get_if<T>());
                } else if constexpr (!std::same_as<T, Value>) {
                    write(*value.get_if<T>());
                }
            }
            return true;
        });
    }
};

// each read returns false once `error` is set
struct Reader {
    std::span<const std::byte> bytes;
    std::size_t                position = 0UZ;
    std::optional<Error>       error{};

    [[nodiscard]] std::size_t remaining() const noexcept { return bytes.size() - position; }

    [[nodiscard]] bool fail(std::size_t offset, std::string_view message) {
        error = Error{.offset = offset, .message = std::string(message)};
        return false;
    }

    [[nodiscard]] bool copyTo(void* target, std::size_t size) {
        if (size > remaining()) {
            return fail(position, "unexpected end of data");
        }
        if (size != 0UZ) {
            std::memcpy(target, bytes.data() + position, size);
        }
        position += size;
        return true;
    }

    template<typename T>
    [[nodiscard]] bool read(T& number) {
        if constexpr (isComplex<T>) {
            typename T::value_type real{};
            typename T::value_type imag{};
            if (!read(real) || !read(imag)) {
                return false;
            }
            number = T(real, imag);
        } else if constexpr (std::same_as<T, bool>) {
            std::uint8_t raw{};
            if (!read(raw)) {
                return false;
            }
            if (raw > 1U) {
                return fail(position - 1UZ, "a bool is neither 0 nor 1");
            }
            number = raw == 1U;
        } else {
            std::array<std::byte, sizeof(T)> raw{};
            if (!copyTo(raw.data(), raw.size())) {
                return false;
            }
            if constexpr (std::endian::native == std::endian::big) {
                std::ranges::reverse(raw);
            }
            number = std::bit_cast<T>(raw);
        }
        return true;
    }

    [[nodiscard]] bool readSize(std::size_t& size) {
        std::uint64_t raw{};
        if (!read(raw)) {
            return false;
        }
        if (!std::in_range<std::size_t>(raw)) {
            return fail(position - sizeof(raw), "a size exceeds this platform's range");
        }
        size = static_cast<std::size_t>(raw);
        return true;
    }

    [[nodiscard]] bool readText(std::pmr::string& text) {
        std::size_t size{};
        if (!readSize(size)) {
            return false;
        }
        if (size > remaining()) {
            return fail(position, "unexpected end of data");
        }
        text.resize(size);
        return copyTo(text.data(), size);
    }

    [[nodiscard]] bool readShape(std::vector<std::size_t>& extents, std::size_t& count) {
        const std::size_t start = position;
        std::uint8_t      rank{};
        if (!read(rank)) {
            return false;
        }
        if (rank > gr::detail::kMaxRank) {
            return fail(start, "the tensor rank is too large");
        }
        extents.resize(rank);
        if (!std::ranges::all_of(extents, [this](std::size_t& extent) { return readSize(extent); }) || !readSize(count)) {
            return false;
        }
        std::size_t product = 1UZ;
        for (const std::size_t extent : extents) {
            if (extent != 0UZ && product > std::numeric_limits<std::size_t>::max() / extent) {
                return fail(start, "the tensor extents overflow");
            }
            product *= extent;
        }
        const bool isDefaultConstructed = rank == 0U && count == 0UZ;
        return count == product || isDefaultConstructed || fail(start, "the tensor extents do not match its element count");
    }

    template<typename T>
    [[nodiscard]] bool readTensor(Value& value, std::size_t depth) {
        std::vector<std::size_t> extents;
        std::size_t              count{};
        if (!readShape(extents, count)) {
            return false;
        }
        const auto makeTensor = [&extents, count] { return count == 0UZ && extents.empty() ? Tensor<T>() : Tensor<T>(gr::extents_from, extents); };

        if constexpr (std::same_as<T, Value> || std::same_as<T, std::pmr::string>) {
            std::vector<T> elements; // grows with the elements read: `count` is not trusted for an allocation
            for (std::size_t i = 0UZ; i < count; ++i) {
                T element{};
                if constexpr (std::same_as<T, Value>) {
                    if (!readValue(element, depth + 1UZ)) {
                        return false;
                    }
                } else if (!readText(element)) {
                    return false;
                }
                elements.push_back(std::move(element));
            }
            Tensor<T> tensor = makeTensor();
            std::ranges::move(elements, tensor.begin());
            value = Value(std::move(tensor));
        } else {
            if (count > remaining() / sizeof(T)) {
                return fail(position, "unexpected end of data");
            }
            Tensor<T> tensor = makeTensor();
            if constexpr (isBulkCopyable<T>) {
                if (!copyTo(tensor.data(), count * sizeof(T))) {
                    return false;
                }
            } else {
                for (auto&& element : tensor) {
                    T number{};
                    if (!read(number)) {
                        return false;
                    }
                    element = number;
                }
            }
            value = Value(std::move(tensor));
        }
        return true;
    }

    [[nodiscard]] bool readMap(Value& value, std::size_t depth) {
        std::size_t count{};
        if (!readSize(count)) {
            return false;
        }
        Value::Map map;
        for (std::size_t i = 0UZ; i < count; ++i) {
            const std::size_t start = position;
            std::pmr::string  key;
            Value             element;
            if (!readText(key) || !readValue(element, depth + 1UZ)) {
                return false;
            }
            if (!map.emplace(std::move(key), std::move(element)).second) {
                return fail(start, "a map key is repeated");
            }
        }
        value = Value(std::move(map));
        return true;
    }

    [[nodiscard]] bool readValue(Value& value, std::size_t depth) {
        using Container         = Value::ContainerType;
        const std::size_t start = position;
        if (depth > kMaxDepth) {
            return fail(start, "the value is nested too deeply");
        }
        std::uint8_t containerByte{};
        std::uint8_t typeByte{};
        if (!read(containerByte) || !read(typeByte)) {
            return false;
        }
        const auto container = static_cast<Container>(containerByte);
        const auto type      = static_cast<Value::ValueType>(typeByte);
        if (container == Container::Map && type == Value::ValueType::Value) {
            return readMap(value, depth);
        }
        return withType(type, [this, &value, depth, start, container]<typename T>() {
            if constexpr (std::same_as<T, std::monostate>) {
                if (container == Container::Scalar) {
                    value = Value();
                    return true;
                }
            } else if constexpr (!std::is_void_v<T>) {
                if (container == Container::Tensor) {
                    return readTensor<T>(value, depth);
                }
                if constexpr (std::same_as<T, std::pmr::string>) {
                    if (T text; container == Container::String) {
                        return readText(text) && (value = Value(text), true);
                    }
                } else if constexpr (!std::same_as<T, Value>) {
                    if (T number{}; container == (isComplex<T> ? Container::Complex : Container::Scalar)) {
                        return read(number) && (value = Value(number), true);
                    }
                }
            }
            return fail(start, "unknown value type");
        });
    }
};

} // namespace detail

/**
 * @brief Encodes a value as bytes, see docs/USER_API_Tensor_Value.md for the layout.
 *
 * Every number is little-endian and map keys are sorted, so equal maps give equal bytes on every platform. The only
 * error is a value nested in more than `kMaxDepth` containers.
 */
[[nodiscard]] inline std::expected<std::vector<std::byte>, Error> serialize(const Value& value) {
    detail::Writer writer;
    writer.writeHeader();
    if (!writer.writeValue(value, 0UZ)) {
        return std::unexpected(Error{.offset = writer.bytes.size(), .message = "the value is nested too deeply"});
    }
    return std::move(writer.bytes);
}

/**
 * @brief Decodes exactly one value written by `serialize`; safe for untrusted input.
 *
 * Malformed input gives an error, and memory use stays proportional to the size of the buffer.
 */
[[nodiscard]] inline std::expected<Value, Error> deserialize(std::span<const std::byte> bytes) {
    detail::Reader reader{.bytes = bytes};

    std::array<std::uint8_t, kMagic.size()> magic{};
    std::uint8_t                            version{};
    Value                                   value;

    const bool isRead = [&] {
        if (!reader.copyTo(magic.data(), magic.size())) {
            return false;
        }
        if (magic != kMagic) {
            return reader.fail(0UZ, "not a serialized value");
        }
        if (!reader.read(version)) {
            return false;
        }
        if (version != kVersion) {
            return reader.fail(kMagic.size(), "unsupported format version");
        }
        return reader.readValue(value, 0UZ) && (reader.remaining() == 0UZ || reader.fail(reader.position, "unexpected data after the value"));
    }();
    if (!isRead) {
        return std::unexpected(std::move(*reader.error));
    }
    return value;
}

} // namespace gr::pmt::binary

#endif // GNURADIO_BINARY_PMT_HPP
