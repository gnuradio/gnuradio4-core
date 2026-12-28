#ifndef GNURADIO_BINARY_MESSAGE_HPP
#define GNURADIO_BINARY_MESSAGE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/BinaryPmt.hpp>
#include <gnuradio-4.0/Message.hpp>

namespace gr::pmt::binary {

/**
 * @brief Encodes a message as the bytes of a map with one entry per field, without copying its data first.
 *
 * An error keeps its text and time. Its source location stays behind: it cannot be rebuilt from received data.
 */
[[nodiscard]] inline std::expected<std::vector<std::byte>, Error> serialize(const Message& message) {
    using Container = Value::ContainerType;
    using Type      = Value::ValueType;

    detail::Writer writer;
    const auto     writeTextField = [&writer](std::string_view key, std::string_view text) {
        writer.writeText(key);
        writer.writeType(Container::String, Type::String);
        writer.writeText(text);
    };

    // the keys are in sorted order, as in every encoded map
    writer.writeHeader();
    writer.writeType(Container::Map, Type::Value);
    writer.writeSize(7UZ);
    writeTextField("client_request_id", message.clientRequestID);
    writer.writeText("cmd");
    writer.writeType(Container::Scalar, Type::UInt8);
    writer.write(static_cast<std::uint8_t>(message.cmd));
    if (message.data) {
        writer.writeText("data");
        writer.writeType(Container::Map, Type::Value);
        if (!writer.writeMap(*message.data, 1UZ)) {
            return std::unexpected(Error{.offset = writer.bytes.size(), .message = "the value is nested too deeply"});
        }
    }
    writeTextField("endpoint", message.endpoint);
    if (!message.data) {
        const std::int64_t time = std::chrono::duration_cast<std::chrono::nanoseconds>(message.data.error().errorTime.time_since_epoch()).count();
        writer.writeText("error");
        writer.writeType(Container::Map, Type::Value);
        writer.writeSize(2UZ);
        writeTextField("message", message.data.error().message);
        writer.writeText("time_ns");
        writer.writeType(Container::Scalar, Type::Int64);
        writer.write(time);
    }
    writeTextField("protocol", message.protocol);
    writeTextField("rbac", message.rbac);
    writeTextField("service_name", message.serviceName);
    return std::move(writer.bytes);
}

/**
 * @brief Decodes exactly one message written by `serialize`; safe for untrusted input.
 *
 * It checks that the message is well-formed, not that its sender may send it: that is for the receiver to decide.
 */
[[nodiscard]] inline std::expected<Message, Error> deserializeMessage(std::span<const std::byte> bytes) {
    std::expected<Value, Error> value = deserialize(bytes);
    if (!value) {
        return std::unexpected(std::move(value.error()));
    }

    constexpr std::size_t valueOffset = kMagic.size() + sizeof(kVersion);
    const auto            invalid     = [](std::string_view reason) { return std::unexpected(Error{.offset = valueOffset, .message = std::string(reason)}); };

    Value::Map* fields = value->get_if<Value::Map>();
    if (fields == nullptr || fields->size() != 7UZ) {
        return invalid("not a message");
    }

    const auto find = []<typename T>(Value::Map& map, std::string_view key, std::type_identity<T>) -> T* {
        const auto it = map.find(std::pmr::string(key));
        return it == map.end() ? nullptr : it->second.template get_if<T>();
    };
    const auto readTextField = [&find](Value::Map& map, std::string_view key, std::string& target) {
        const auto* text = find(map, key, std::type_identity<std::pmr::string>{});
        if (text != nullptr) {
            target.assign(*text);
        }
        return text != nullptr;
    };

    Message message;
    if (!readTextField(*fields, "client_request_id", message.clientRequestID) || !readTextField(*fields, "endpoint", message.endpoint) //
        || !readTextField(*fields, "protocol", message.protocol) || !readTextField(*fields, "rbac", message.rbac)                      //
        || !readTextField(*fields, "service_name", message.serviceName)) {
        return invalid("a message field is missing or has the wrong type");
    }

    const auto* command = find(*fields, "cmd", std::type_identity<std::uint8_t>{});
    if (command == nullptr || *command > static_cast<std::uint8_t>(message::Command::Heartbeat)) {
        return invalid("the message command is missing or unknown");
    }
    message.cmd = static_cast<message::Command>(*command);

    if (auto* data = find(*fields, "data", std::type_identity<Value::Map>{})) {
        message.data = std::move(*data);
        return message;
    }

    auto*       errorFields = find(*fields, "error", std::type_identity<Value::Map>{});
    std::string text;
    if (errorFields == nullptr || errorFields->size() != 2UZ || !readTextField(*errorFields, "message", text)) {
        return invalid("the message has neither data nor a valid error");
    }
    const auto* time = find(*errorFields, "time_ns", std::type_identity<std::int64_t>{});
    if (time == nullptr) {
        return invalid("the message has neither data nor a valid error");
    }
    const auto sinceEpoch = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(*time));
    message.data          = std::unexpected(gr::Error(text, std::source_location{}, std::chrono::system_clock::time_point(sinceEpoch)));
    return message;
}

} // namespace gr::pmt::binary

#endif // GNURADIO_BINARY_MESSAGE_HPP
