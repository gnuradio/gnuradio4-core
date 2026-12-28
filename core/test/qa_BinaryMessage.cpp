#include <boost/ut.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gnuradio-4.0/BinaryMessage.hpp>

using namespace boost::ut;
using gr::Message;
using gr::pmt::Value;
namespace binary = gr::pmt::binary;

namespace {
using Bytes = std::vector<std::byte>;

Message makeMessage() {
    Message message;
    message.protocol        = "MDPC03";
    message.cmd             = gr::message::Command::Set;
    message.serviceName     = "block#1";
    message.clientRequestID = "request 7";
    message.endpoint        = "settings";
    message.rbac            = "token";
    message.data            = gr::property_map{{"sample_rate", Value(1e6)}, {"samples", Value(std::vector<float>{1.f, -2.f})}};
    return message;
}

Message makeErrorMessage() {
    Message message = makeMessage();
    message.data    = std::unexpected(gr::Error("no such block", std::source_location::current(), std::chrono::system_clock::time_point(std::chrono::seconds(1'700'000'000))));
    return message;
}

Bytes encode(const auto& value) { return binary::serialize(value).value_or(Bytes{}); }

void expectSameFields(const Message& actual, const Message& expected) {
    expect(eq(actual.protocol, expected.protocol));
    expect(actual.cmd == expected.cmd);
    expect(eq(actual.serviceName, expected.serviceName));
    expect(eq(actual.clientRequestID, expected.clientRequestID));
    expect(eq(actual.endpoint, expected.endpoint));
    expect(eq(actual.rbac, expected.rbac));
}

void expectRefused(const Value::Map& fields, std::string_view reason) {
    const auto result = binary::deserializeMessage(encode(Value(fields)));
    expect(!result.has_value());
    if (!result) {
        expect(eq(std::string_view(result.error().message), reason));
    }
}
} // namespace

const suite<"BinaryMessage"> binaryMessageTests = [] {
    "a message with data round-trips"_test = [] {
        const Message message = makeMessage();
        const auto    result  = binary::deserializeMessage(encode(message));
        expect(fatal(result.has_value()));
        expectSameFields(*result, message);
        expect(fatal(result->data.has_value()));
        expect(Value(*result->data) == Value(*message.data));
    };

    "a default message and every command round-trip"_test = [] {
        expect(binary::deserializeMessage(encode(Message{})).has_value());
        for (std::uint8_t command = 0U; command <= static_cast<std::uint8_t>(gr::message::Command::Heartbeat); ++command) {
            Message message;
            message.cmd       = static_cast<gr::message::Command>(command);
            const auto result = binary::deserializeMessage(encode(message));
            expect(result.has_value() and result->cmd == message.cmd);
        }
    };

    "an error keeps its text and time but not its source location"_test = [] {
        const Message message = makeErrorMessage();
        const auto    result  = binary::deserializeMessage(encode(message));
        expect(fatal(result.has_value()));
        expectSameFields(*result, message);
        expect(fatal(!result->data.has_value()));
        expect(eq(result->data.error().message, message.data.error().message));
        expect(result->data.error().errorTime == message.data.error().errorTime);
        expect(eq(result->data.error().sourceLocation.line(), 0U));
    };

    "an encoded message is a canonical encoded map"_test = [] {
        for (const Message& message : {makeMessage(), makeErrorMessage()}) {
            const Bytes bytes = encode(message);
            const auto  value = binary::deserialize(bytes);
            expect(fatal(value.has_value()));
            expect(std::ranges::equal(encode(*value), bytes));
        }
    };

    "every truncated message and any trailing byte is refused"_test = [] {
        for (const Message& message : {makeMessage(), makeErrorMessage()}) {
            Bytes bytes = encode(message);
            for (std::size_t size = 0UZ; size < bytes.size(); ++size) {
                expect(!binary::deserializeMessage(std::span(bytes).first(size)).has_value()) << size;
            }
            bytes.push_back(std::byte{0});
            expect(!binary::deserializeMessage(bytes).has_value());
        }
    };

    "a message with any one byte changed is read or refused without a fault"_test = [] {
        for (const Message& message : {makeMessage(), makeErrorMessage()}) {
            const Bytes original = encode(message);
            for (std::size_t i = 0UZ; i < original.size(); ++i) {
                for (unsigned value = 0U; value < 256U; ++value) {
                    Bytes bytes = original;
                    bytes[i]    = static_cast<std::byte>(value);
                    if (const auto result = binary::deserializeMessage(bytes)) {
                        expect(binary::serialize(*result).has_value());
                    }
                }
            }
        }
    };

    "a value that is not a message is refused with the reason"_test = [] {
        expect(!binary::deserializeMessage(encode(Value(1.0))).has_value());
        expectRefused({}, "not a message");

        const auto changed = [](const Message& message, std::string_view key, Value replacement) {
            Value::Map fields = *binary::deserialize(encode(message))->get_if<Value::Map>();
            fields.insert_or_assign(std::pmr::string(key), std::move(replacement));
            return fields;
        };
        expectRefused(changed(makeMessage(), "extra", Value(1.0)), "not a message");
        expectRefused(changed(makeMessage(), "endpoint", Value(1.0)), "a message field is missing or has the wrong type");
        expectRefused(changed(makeMessage(), "cmd", Value(std::uint8_t{11})), "the message command is missing or unknown");
        expectRefused(changed(makeMessage(), "cmd", Value("Set")), "the message command is missing or unknown");
        expectRefused(changed(makeMessage(), "data", Value(1.0)), "the message has neither data nor a valid error");
        expectRefused(changed(makeErrorMessage(), "error", Value(Value::Map{})), "the message has neither data nor a valid error");
        expectRefused(changed(makeErrorMessage(), "error", Value(Value::Map{{"message", Value("text")}, {"time_ns", Value(1.0)}})), "the message has neither data nor a valid error");
    };

    "message data nested too deeply is refused when writing"_test = [] {
        Value value(true);
        for (std::size_t i = 0UZ; i <= binary::kMaxDepth; ++i) {
            Value::Map map;
            map.emplace("k", std::move(value));
            value = Value(std::move(map));
        }
        Message message;
        message.data = gr::property_map{{"k", std::move(value)}};
        expect(!binary::serialize(message).has_value());
    };
};
