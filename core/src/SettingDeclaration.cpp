#include <gnuradio-4.0/SettingDeclaration.hpp>

#include <gnuradio-4.0/PmtTypeHelpers.hpp>
#include <gnuradio-4.0/SettingNotification.hpp>
#include <gnuradio-4.0/ValueHelper.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <variant>

namespace gr::settings::detail {

namespace {

using ValueType     = pmt::Value::ValueType;
using ContainerType = pmt::Value::ContainerType;

struct ElementName {
    ValueType        element;
    std::string_view name;
};

constexpr std::array<ElementName, 14UZ> kElementNames{{
    {ValueType::Bool, "bool"},
    {ValueType::Int8, "int8"},
    {ValueType::Int16, "int16"},
    {ValueType::Int32, "int32"},
    {ValueType::Int64, "int64"},
    {ValueType::UInt8, "uint8"},
    {ValueType::UInt16, "uint16"},
    {ValueType::UInt32, "uint32"},
    {ValueType::UInt64, "uint64"},
    {ValueType::Float32, "float32"},
    {ValueType::Float64, "float64"},
    {ValueType::ComplexFloat32, "complex32"},
    {ValueType::ComplexFloat64, "complex64"},
    {ValueType::String, "str"},
}};

constexpr std::string_view kVectorSuffix = "_vector";

[[nodiscard]] std::string_view elementName(ValueType element) {
    const auto it = std::ranges::find(kElementNames, element, &ElementName::element);
    return it != kElementNames.end() ? it->name : std::string_view{"any"};
}

[[nodiscard]] ContainerType scalarContainer(ValueType element) {
    if (element == ValueType::ComplexFloat32 || element == ValueType::ComplexFloat64) {
        return ContainerType::Complex;
    }
    return element == ValueType::String ? ContainerType::String : ContainerType::Scalar;
}

// calls `visitor` with `std::type_identity<T>` for the C++ type of a number, bool or complex element, else with
// `std::type_identity<std::monostate>`
template<typename TVisitor>
decltype(auto) withElementType(ValueType element, TVisitor&& visitor) {
    switch (element) {
    case ValueType::Bool: return visitor(std::type_identity<bool>{});
    case ValueType::Int8: return visitor(std::type_identity<std::int8_t>{});
    case ValueType::Int16: return visitor(std::type_identity<std::int16_t>{});
    case ValueType::Int32: return visitor(std::type_identity<std::int32_t>{});
    case ValueType::Int64: return visitor(std::type_identity<std::int64_t>{});
    case ValueType::UInt8: return visitor(std::type_identity<std::uint8_t>{});
    case ValueType::UInt16: return visitor(std::type_identity<std::uint16_t>{});
    case ValueType::UInt32: return visitor(std::type_identity<std::uint32_t>{});
    case ValueType::UInt64: return visitor(std::type_identity<std::uint64_t>{});
    case ValueType::Float32: return visitor(std::type_identity<float>{});
    case ValueType::Float64: return visitor(std::type_identity<double>{});
    case ValueType::ComplexFloat32: return visitor(std::type_identity<std::complex<float>>{});
    case ValueType::ComplexFloat64: return visitor(std::type_identity<std::complex<double>>{});
    default: return visitor(std::type_identity<std::monostate>{});
    }
}

// a name matches the enumerator spelled exactly as it is, so every host sends one spelling
[[nodiscard]] std::optional<std::string_view> enumeratorNamed(const std::vector<std::string>& enumerators, std::string_view name) {
    const auto found = std::ranges::find(enumerators, name);
    return found != enumerators.end() ? std::optional<std::string_view>(*found) : std::nullopt;
}

// the choices as core stores and returns them; an empty choice, such as the notification level's, reads "(or empty)"
[[nodiscard]] std::string noneOfChoices(const Declaration& declaration) {
    std::string choices;
    bool        takesEmpty = false;
    for (const std::string& choice : declaration.choices) {
        if (choice.empty()) {
            takesEmpty = true;
            continue;
        }
        choices += std::format("{}{}", choices.empty() ? "" : ", ", choice);
    }
    return std::format("not one of: {}{}", choices, takesEmpty ? " (or empty)" : "");
}

[[nodiscard]] bool isTextList(const pmt::Value& value) {
    if (value.get_if<Tensor<std::pmr::string>>() != nullptr) {
        return true;
    }
    const Tensor<pmt::Value>* elements = value.get_if<Tensor<pmt::Value>>();
    return elements != nullptr && std::ranges::all_of(*elements, [](const pmt::Value& element) { return element.is_string(); });
}

[[nodiscard]] std::size_t elementCount(const pmt::Value& value) {
    std::size_t count = 0UZ;
    pmt::ValueVisitor([&count]<typename S>(const S& stored) {
        if constexpr (is_tensor<S>) {
            count = stored.size();
        }
    }).visit(value);
    return count;
}

// a value as T: a floating-point or complex T takes the nearest value it holds, an integer or a bool T only a value it
// holds exactly, and a text reads as a number or a bool; a bool is a value of a bool T alone. An empty reason: the value
// is not of T's kind
template<typename T, typename S>
[[nodiscard]] std::expected<T, std::string> numberAs(const S& source) {
    constexpr bool kNumber       = (std::is_arithmetic_v<S> && !std::same_as<S, bool>) || kIsComplex<S>;
    constexpr bool kTakesNearest = kNumber && (kIsComplex<T> || (std::floating_point<T> && !kIsComplex<S>));
    constexpr bool kTakesExact   = !kIsComplex<T> && ((kNumber && !kIsComplex<S>) || (std::same_as<S, bool> && std::same_as<T, bool>) || std::same_as<S, std::string_view>);
    if constexpr (std::same_as<S, pmt::Value>) {
        std::expected<T, std::string> converted = std::unexpected(std::string{});
        pmt::ValueVisitor([&converted]<typename TStored>(const TStored& stored) { converted = numberAs<T>(stored); }).visit(source);
        return converted;
    } else if constexpr (std::same_as<S, std::pmr::string>) {
        return numberAs<T>(std::string_view(source));
    } else if constexpr (kTakesNearest) {
        return nearestNumber<T>(source);
    } else if constexpr (kTakesExact) {
        return pmt::convert_safely<T>(source);
    } else {
        return std::unexpected(std::string{});
    }
}

// a list as a list of T, element by element, in the same extents or as rank one; an empty reason: the value is no list of
// T's kind
template<typename T>
[[nodiscard]] std::expected<pmt::Value, std::string> listAs(const pmt::Value& sent, bool keepsExtents) {
    std::expected<pmt::Value, std::string> result = std::unexpected(std::string{});
    pmt::ValueVisitor([&result, keepsExtents]<typename S>(const S& stored) {
        if constexpr (is_tensor<S>) {
            Tensor<T>   converted(extents_from, keepsExtents ? listExtents(stored) : std::vector<std::size_t>{stored.size()});
            std::size_t index = 0UZ;
            for (const auto& element : stored) {
                const std::expected<T, std::string> elementValue = numberAs<T>(static_cast<const typename S::value_type&>(element));
                if (!elementValue) {
                    result = std::unexpected(elementValue.error().empty() ? std::string{} : std::format("element {}: {}", index, elementValue.error()));
                    return;
                }
                converted[index++] = *elementValue;
            }
            result = pmt::Value(std::move(converted));
        }
    }).visit(sent);
    return result;
}

// a list converts element by element; an empty reason: the value is no list of the setting's element kind
[[nodiscard]] std::expected<pmt::Value, std::string> convertList(const SettingType& type, const pmt::Value& sent, bool keepsExtents) {
    if (!sent.is_tensor()) {
        return std::unexpected(std::string{});
    }
    if (type.extent != 0UZ && elementCount(sent) != type.extent) {
        return std::unexpected(std::format("not of length {}", type.extent));
    }
    if (type.element == ValueType::Monostate) {
        return sent;
    }
    if (type.element == ValueType::String) {
        return isTextList(sent) ? std::expected<pmt::Value, std::string>(sent) : std::unexpected(std::string{});
    }
    return withElementType(type.element, [&sent, keepsExtents]<typename T>(std::type_identity<T>) -> std::expected<pmt::Value, std::string> {
        if constexpr (std::same_as<T, std::monostate>) {
            return std::unexpected(std::string{});
        } else {
            return listAs<T>(sent, keepsExtents);
        }
    });
}

// a number as a limit's bound reads; any other value as it formats
[[nodiscard]] std::string scalarText(const pmt::Value& value) {
    std::string text = std::format("{}", value);
    pmt::ValueVisitor([&text]<typename T>([[maybe_unused]] const T& number) {
        if constexpr (std::is_arithmetic_v<T> && !std::same_as<T, bool>) {
            text = gr::detail::limitValueText(number);
        }
    }).visit(value);
    return text;
}

// the end of a refusal that names the value sent: the text or the number, after a colon; none for a list or a map
[[nodiscard]] std::string sentValueSuffix(const pmt::Value& sent) {
    if (sent.is_string()) {
        return std::format(": {}", sent.value_or(std::string_view{}));
    }
    return sent.is_arithmetic() ? std::format(": {}", scalarText(sent)) : std::string{};
}

// the refusal of the first element of a text list that names no enumerator of the declaration, or nothing
[[nodiscard]] std::optional<std::string> refuseUnknownEnumerators(const Declaration& declaration, const pmt::Value& list) {
    std::optional<std::string> refusal;
    pmt::ValueVisitor([&declaration, &refusal]<typename S>(const S& stored) {
        if constexpr (is_tensor<S>) {
            std::size_t index = 0UZ;
            for (const auto& element : stored) {
                const pmt::Value name(element);
                if (!enumeratorNamed(declaration.choices, name.value_or(std::string_view{}))) {
                    refusal = std::format("element {}: {}{}", index, noneOfChoices(declaration), sentValueSuffix(name));
                    return;
                }
                ++index;
            }
        }
    }).visit(list);
    return refusal;
}

[[nodiscard]] std::optional<std::string_view> updatePolicyExport(const Declaration& declaration) {
    if (declaration.isPortKey()) {
        return "topology";
    }
    return declaration.stoppedOnly ? std::optional<std::string_view>("stopped") : std::nullopt;
}

void writeKeyMetadata(property_map& metaInformation, std::string_view key, const Declaration& declaration) {
    const auto put = [&metaInformation, key](std::string_view field, pmt::Value value) { metaInformation.insert_or_assign(std::pmr::string(std::format("{}::{}", key, field)), std::move(value)); };
    put("type", typeName(declaration.type));
    if (const std::optional<std::string_view> policy = updatePolicyExport(declaration); policy) {
        put("update_policy", *policy);
    }
    if (declaration.portCollections.size() == 1UZ) {
        put("port_count_for", declaration.portCollections.front());
    } else if (declaration.isPortKey()) {
        put("port_count_for", declaration.portCollections);
    }
    if (declaration.isReadOnly()) {
        put("access", std::string_view("read_only"));
    }
    if (declaration.minimum.has_value()) {
        put("minimum", declaration.minimum);
        put("minimum_excluded", declaration.minimumExcluded);
    }
    if (declaration.maximum.has_value()) {
        put("maximum", declaration.maximum);
        put("maximum_excluded", declaration.maximumExcluded);
    }
    if (declaration.oneOf.has_value()) {
        put("one_of", declaration.oneOf);
    }
    if (!declaration.limits.empty()) {
        put("limits", declaration.limits);
    }
    if (declaration.annotated) {
        put("documentation", declaration.documentation);
        put("unit", declaration.unit);
        put("visible", declaration.visible);
    }
    if (!declaration.choices.empty()) {
        put("enum_values", declaration.choices);
    }
    if (!declaration.enumType.empty()) {
        put("enum_type", declaration.enumType);
    }
}

} // namespace

DeclarationTable makeDeclarationTable(std::string blockType, std::span<const ReflectedMember> members, bool isScheduler) {
    DeclarationTable table{.blockType = std::move(blockType), .isScheduler = isScheduler};
    for (const ReflectedMember& member : members) {
        if (member.role == ReflectedMember::Role::portCollection) {
            table.portCollections.emplace_back(member.name);
            if (member.resizeCollection != nullptr) {
                table.collectionResizes.emplace(member.name, member.resizeCollection);
            }
            if (member.sizeOfCollection != nullptr) {
                table.collectionSizes.emplace(member.name, member.sizeOfCollection);
            }
        } else if (member.declare != nullptr) {
            Declaration declaration{.name = std::string(member.name)};
            member.declare(declaration);
            table.keys.emplace(declaration.name, std::move(declaration));
        }
    }
    finishDeclarationTable(table);
    return table;
}

std::string typeName(const SettingType& type) {
    if (type.container == ContainerType::Map) {
        return "map";
    }
    if (type.container != ContainerType::Tensor) {
        return std::string(elementName(type.element));
    }
    return type.extent == 0UZ ? std::format("{}{}", elementName(type.element), kVectorSuffix) : std::format("{}{}[{}]", elementName(type.element), kVectorSuffix, type.extent);
}

std::optional<SettingType> parseTypeName(std::string_view name) {
    if (name == "map") {
        return SettingType{.element = ValueType::Value, .container = ContainerType::Map};
    }
    const bool       isVector = name.ends_with(kVectorSuffix);
    std::string_view element  = isVector ? name.substr(0UZ, name.size() - kVectorSuffix.size()) : name;
    const auto       it       = std::ranges::find(kElementNames, element, &ElementName::name);
    if (it == kElementNames.end()) {
        return std::nullopt;
    }
    return SettingType{.element = it->element, .container = isVector ? ContainerType::Tensor : scalarContainer(it->element)};
}

std::expected<pmt::Value, std::string> convert(const Declaration& declaration, const pmt::Value& sent) {
    const SettingType& type      = declaration.type;
    const auto         wrongKind = [&type, &sent]() -> std::expected<pmt::Value, std::string> { return std::unexpected(std::format("not of type {}{}", typeName(type), sentValueSuffix(sent))); };
    switch (type.container) {
    case ContainerType::Map: return sent.is_map() ? std::expected<pmt::Value, std::string>(sent) : wrongKind();
    case ContainerType::Tensor: {
        std::expected<pmt::Value, std::string> converted = convertList(type, sent, declaration.keepsExtents);
        if (converted && !declaration.enumType.empty()) {
            if (std::optional<std::string> refusal = refuseUnknownEnumerators(declaration, *converted)) {
                return std::unexpected(std::move(*refusal));
            }
        }
        return converted || !converted.error().empty() ? converted : wrongKind();
    }
    case ContainerType::String:
        if (!sent.is_string()) {
            return wrongKind();
        }
        if (!declaration.enumType.empty()) {
            const std::optional<std::string_view> enumerator = enumeratorNamed(declaration.choices, sent.value_or(std::string_view{}));
            if (!enumerator) {
                return std::unexpected(noneOfChoices(declaration) + sentValueSuffix(sent));
            }
            return pmt::Value(std::string(*enumerator));
        }
        return sent;
    default: break;
    }
    return withElementType(type.element, [&sent, &wrongKind]<typename T>(std::type_identity<T>) -> std::expected<pmt::Value, std::string> {
        if constexpr (std::same_as<T, std::monostate>) {
            return sent;
        } else {
            const std::expected<T, std::string> converted = numberAs<T>(sent);
            if (!converted) {
                return converted.error().empty() ? wrongKind() : std::unexpected(converted.error());
            }
            return pmt::Value(*converted);
        }
    });
}

std::optional<std::string> refuseByLimits(const Declaration& declaration, const pmt::Value& converted) {
    if (declaration.checkFieldLimit != nullptr) {
        return declaration.checkFieldLimit(converted);
    }
    if (!declaration.choices.empty() && converted.is_string() && std::ranges::find(declaration.choices, converted.value_or(std::string_view{})) == declaration.choices.end()) {
        return noneOfChoices(declaration) + sentValueSuffix(converted);
    }
    return std::nullopt;
}

const Declaration* DeclarationTable::find(std::string_view key) const noexcept {
    const auto it = keys.find(key);
    return it != keys.end() ? &it->second : nullptr;
}

void finishDeclarationTable(DeclarationTable& table) {
    if (table.isScheduler) { // the empty level, the default, inherits the level of the scheduler above
        Declaration level{.name = std::string(kNotificationLevelKey), .type = {.element = ValueType::String, .container = ContainerType::String}, .source = DeclarationSource::core};
        level.defaultValue = pmt::Value(std::string_view{});
        level.choices.emplace_back();
        for (auto named = std::to_underlying(NotificationLevel::trace); named <= std::to_underlying(NotificationLevel::off); ++named) {
            level.choices.emplace_back(notificationLevelName(static_cast<NotificationLevel>(named)));
        }
        table.keys.emplace(level.name, std::move(level));
    }
    for (const auto& [name, declaration] : table.keys) {
        if (declaration.source != DeclarationSource::core) {
            writeKeyMetadata(table.keyMetadata, name, declaration);
        }
    }
}

void writeMetadata(const DeclarationTable& table, std::string_view blockDescription, property_map& metaInformation) {
    if (!blockDescription.empty()) {
        metaInformation.insert_or_assign(std::pmr::string("description"), pmt::Value(blockDescription));
    }
    for (const auto& [key, value] : table.keyMetadata) {
        metaInformation.insert_or_assign(key, value);
    }
}

} // namespace gr::settings::detail
