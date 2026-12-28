#include <boost/ut.hpp>

#include <algorithm>
#include <bit>
#include <complex>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gnuradio-4.0/BinaryPmt.hpp>

using namespace boost::ut;
using gr::Tensor;
using gr::pmt::Value;
namespace binary = gr::pmt::binary;

namespace {
using Bytes = std::vector<std::byte>;

Bytes makeBytes(std::initializer_list<unsigned> values) {
    Bytes bytes;
    std::ranges::transform(values, std::back_inserter(bytes), [](unsigned value) { return static_cast<std::byte>(value); });
    return bytes;
}

Bytes withHeader(std::initializer_list<unsigned> values) {
    Bytes bytes = makeBytes({'G', 'R', '4', 'B', 1U});
    std::ranges::copy(makeBytes(values), std::back_inserter(bytes));
    return bytes;
}

Bytes encode(const Value& value) { return binary::serialize(value).value_or(Bytes{}); }

void expectRoundTrip(const Value& value, std::source_location location = std::source_location::current()) {
    const Bytes bytes  = encode(value);
    const auto  result = binary::deserialize(bytes);
    expect(result.has_value() and !bytes.empty(), location);
    if (result) {
        expect(result->operator==(value), location);
        expect(result->value_type() == value.value_type() and result->container_type() == value.container_type(), location);
        expect(std::ranges::equal(encode(*result), bytes), location);
    }
}

void expectError(const Bytes& bytes, std::size_t offset, std::string_view message, std::source_location location = std::source_location::current()) {
    const auto result = binary::deserialize(bytes);
    expect(!result.has_value(), location);
    if (!result) {
        expect(eq(result.error().offset, offset), location);
        expect(eq(std::string_view(result.error().message), message), location);
    }
}

template<typename T>
void expectNumberRoundTrips() {
    Tensor<T> matrix(gr::extents_from, std::vector<std::size_t>{2UZ, 3UZ});
    std::ranges::fill(matrix, T(1));
    *matrix.begin() = T(0);
    expectRoundTrip(Value(T(1)));
    expectRoundTrip(Value(matrix));
    expectRoundTrip(Value(Tensor<T>()));
    expectRoundTrip(Value(Tensor<T>(gr::extents_from, std::vector<std::size_t>{})));         // rank 0, one element
    expectRoundTrip(Value(Tensor<T>(gr::extents_from, std::vector<std::size_t>{0UZ, 3UZ}))); // no element
    if constexpr (std::is_arithmetic_v<T>) {
        expectRoundTrip(Value(std::numeric_limits<T>::lowest()));
        expectRoundTrip(Value(std::numeric_limits<T>::max()));
    }
}

Value nested(std::size_t depth) {
    Value value(true);
    for (std::size_t i = 0UZ; i < depth; ++i) {
        Value::Map map;
        map.emplace("k", std::move(value));
        value = Value(std::move(map));
    }
    return value;
}

Value mixedMap() {
    Tensor<Value> list(gr::extents_from, std::vector<std::size_t>{2UZ, 1UZ});
    *list.begin()            = Value("text");
    *std::next(list.begin()) = nested(2UZ);
    Tensor<std::pmr::string> names(gr::extents_from, std::vector<std::size_t>{2UZ});
    *names.begin() = "first";
    Value::Map map;
    map.emplace("empty", Value());
    map.emplace("list", Value(std::move(list)));
    map.emplace("names", Value(std::move(names)));
    map.emplace("samples", Value(std::vector<float>{1.f, -2.f}));
    map.emplace("flags", Value(Tensor<bool>(gr::extents_from, std::vector<std::size_t>{2UZ})));
    map.emplace("sample_rate", Value(1e6));
    return Value(std::move(map));
}
} // namespace

const suite<"BinaryPmt"> binaryPmtTests = [] {
    "every number type round-trips as a scalar and as a tensor"_test = [] {
        expectNumberRoundTrips<bool>();
        expectNumberRoundTrips<std::int8_t>();
        expectNumberRoundTrips<std::int16_t>();
        expectNumberRoundTrips<std::int32_t>();
        expectNumberRoundTrips<std::int64_t>();
        expectNumberRoundTrips<std::uint8_t>();
        expectNumberRoundTrips<std::uint16_t>();
        expectNumberRoundTrips<std::uint32_t>();
        expectNumberRoundTrips<std::uint64_t>();
        expectNumberRoundTrips<float>();
        expectNumberRoundTrips<double>();
        expectNumberRoundTrips<std::complex<float>>();
        expectNumberRoundTrips<std::complex<double>>();
    };

    "empty values, strings and nested containers round-trip"_test = [] {
        expectRoundTrip(Value());
        expectRoundTrip(Value(""));
        expectRoundTrip(Value(std::string("a\0b", 3UZ)));
        expectRoundTrip(Value(Value::Map{}));
        expectRoundTrip(Value(Tensor<Value>()));
        expectRoundTrip(Value(Tensor<std::pmr::string>()));
        expectRoundTrip(mixedMap());
    };

    "a NaN keeps its bits and an infinity its sign"_test = [] {
        const double nan    = std::bit_cast<double>(0x7ff8'0000'dead'beefULL);
        const auto   result = binary::deserialize(encode(Value(nan)));
        expect(fatal(result.has_value()));
        expect(eq(std::bit_cast<std::uint64_t>(result->value_or(0.0)), 0x7ff8'0000'dead'beefULL));
        expectRoundTrip(Value(-std::numeric_limits<float>::infinity()));
    };

    "the encoded bytes match version 1 of the format"_test = [] {
        expect(std::ranges::equal(encode(Value()), withHeader({0, 0})));
        expect(std::ranges::equal(encode(Value(true)), withHeader({0, 1, 1})));
        expect(std::ranges::equal(encode(Value(std::int32_t{42})), withHeader({0, 4, 42, 0, 0, 0})));
        expect(std::ranges::equal(encode(Value(std::uint16_t{0x0102})), withHeader({0, 7, 2, 1})));
        expect(std::ranges::equal(encode(Value(1.f)), withHeader({0, 10, 0, 0, 0x80, 0x3f})));
        expect(std::ranges::equal(encode(Value(std::complex<float>(1.f, 0.f))), withHeader({1, 12, 0, 0, 0x80, 0x3f, 0, 0, 0, 0})));
        expect(std::ranges::equal(encode(Value("hi")), withHeader({2, 14, 2, 0, 0, 0, 0, 0, 0, 0, 'h', 'i'})));
        expect(std::ranges::equal(encode(Value(std::vector<std::int16_t>{1, -1})), withHeader({3, 3, 1, 2, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0xff, 0xff})));
        Value::Map map;
        map.emplace("b", Value(true));
        map.emplace("a", Value());
        expect(std::ranges::equal(encode(Value(map)), withHeader({4, 15, 2, 0, 0, 0, 0, 0, 0, 0, //
                                                          1, 0, 0, 0, 0, 0, 0, 0, 'a', 0, 0,     //
                                                          1, 0, 0, 0, 0, 0, 0, 0, 'b', 0, 1, 1})));
    };

    "nesting is limited when writing and when reading"_test = [] {
        expectRoundTrip(nested(binary::kMaxDepth));
        expect(!binary::serialize(nested(binary::kMaxDepth + 1UZ)).has_value());

        Bytes bytes = withHeader({});
        for (std::size_t i = 0UZ; i < 100'000UZ; ++i) { // a one-element Tensor<Value> of rank 0 in each other
            std::ranges::copy(makeBytes({3, 15, 0, 1, 0, 0, 0, 0, 0, 0, 0}), std::back_inserter(bytes));
        }
        expectError(bytes, 5UZ + 11UZ * (binary::kMaxDepth + 1UZ), "the value is nested too deeply");
    };

    "every truncated buffer and any trailing byte is refused"_test = [] {
        Bytes bytes = encode(mixedMap());
        for (std::size_t size = 0UZ; size < bytes.size(); ++size) {
            expect(!binary::deserialize(std::span(bytes).first(size)).has_value()) << size;
        }
        bytes.push_back(std::byte{0});
        expectError(bytes, bytes.size() - 1UZ, "unexpected data after the value");
    };

    "a buffer with any one byte changed is read or refused without a fault"_test = [] {
        const Bytes original = encode(mixedMap());
        for (std::size_t i = 0UZ; i < original.size(); ++i) {
            for (unsigned value = 0U; value < 256U; ++value) {
                Bytes bytes = original;
                bytes[i]    = static_cast<std::byte>(value);
                if (const auto result = binary::deserialize(bytes)) {
                    expect(binary::serialize(*result).has_value());
                }
            }
        }
    };

    "malformed input names the reason and its position"_test = [] {
        expectError(makeBytes({'X', 'R', '4', 'B', 1, 0, 0}), 0UZ, "not a serialized value");
        expectError(makeBytes({'G', 'R', '4', 'B', 2, 0, 0}), 4UZ, "unsupported format version");
        expectError(withHeader({0, 16}), 5UZ, "unknown value type");
        expectError(withHeader({5, 1, 1}), 5UZ, "unknown value type");
        expectError(withHeader({1, 1, 1}), 5UZ, "unknown value type");
        expectError(withHeader({3, 0, 0}), 5UZ, "unknown value type");
        expectError(withHeader({4, 1, 0}), 5UZ, "unknown value type");
        expectError(withHeader({0, 1, 2}), 7UZ, "a bool is neither 0 nor 1");
        expectError(withHeader({3, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2}), 24UZ, "a bool is neither 0 nor 1");
        expectError(withHeader({2, 14, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x0f}), 15UZ, "unexpected end of data");
        expectError(withHeader({3, 6, 9}), 7UZ, "the tensor rank is too large");
        expectError(withHeader({3, 6, 1, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 7}), 7UZ, "the tensor extents do not match its element count");
        expectError(withHeader({3, 6, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}), 7UZ, "the tensor extents overflow");
        expectError(withHeader({3, 9, 1, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 0, 0, 0x20}), 24UZ, "unexpected end of data"); // count * 8 wraps to 0
        expectError(withHeader({3, 15, 1, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 0, 0, 0x20}), 24UZ, "unexpected end of data");
        expectError(withHeader({4, 15, 2, 0, 0, 0, 0, 0, 0, 0, //
                        1, 0, 0, 0, 0, 0, 0, 0, 'a', 0, 0,     //
                        1, 0, 0, 0, 0, 0, 0, 0, 'a', 0, 0}),
            26UZ, "a map key is repeated");
    };
};
