#ifndef GNURADIO_YAML_PMT_HPP
#define GNURADIO_YAML_PMT_HPP

#include <algorithm>
#include <cassert>
#include <cctype>
#include <charconv>
#include <complex>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <format>
#include <iomanip>
#include <list>
#include <locale>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/Value.hpp>
#include <gnuradio-4.0/ValueHelper.hpp>

namespace gr::pmt::yaml {

enum class TypeTagMode {
    None, /// do not set !!<type>
    Auto  /// set !!<type> type-tags explicitely
};

struct ParseError {
    std::size_t line   = std::numeric_limits<std::size_t>::max();
    std::size_t column = std::numeric_limits<std::size_t>::max();
    std::string message;
};

namespace detail {

inline constexpr auto value_construct = [](const auto& value) { return pmt::Value(value); };

template<typename T>
struct is_complex : std::false_type {};

template<typename T>
struct is_complex<std::complex<T>> : std::true_type {};

template<typename T>
constexpr bool is_complex_v = is_complex<T>::value;

// serialization

inline std::string escapeString(std::string_view str, bool escapeForQuotedString) {
    std::string result;
    result.reserve(2 * str.size());
    for (char c : str) {
        if (c == '"' && escapeForQuotedString) {
            result.append("\\\"");
        } else if (c == '\n' && escapeForQuotedString) {
            result.append("\\n");
        } else if (c == '\\' && escapeForQuotedString) {
            result.append("\\\\");
        } else if (c == '\t' && escapeForQuotedString) {
            result.append("\\t");
        } else if (c == '\r' && escapeForQuotedString) {
            result.append("\\r");
        } else if (c == '\b') {
            result.append("\\b");
        } else if ((static_cast<unsigned char>(c) < 0x20 || c == 0x7f) && c != '\n') {
            result.append(std::format("\\x{:02x}", static_cast<unsigned char>(c)));
        } else {
            result.push_back(c);
        }
    }
    return result;
}

inline constexpr bool isIgnorableLine(std::string_view line) {
    if (line.empty()) {
        return true; // empty line
    }
    auto it = std::ranges::find_if_not(line, [](char c) { // skip leading whitespace
        return std::isspace(static_cast<unsigned char>(c)) || std::iscntrl(static_cast<unsigned char>(c));
    });
    return it == line.end() || *it == '#'; // nothing remains or the first non-space char is '#'
}

inline constexpr std::string_view trim(std::string_view sv) {
    auto first = std::ranges::find_if_not(sv, isspace);
    auto last  = std::ranges::find_if_not(sv | std::views::reverse, isspace).base();
    return sv.substr(static_cast<std::size_t>(first - sv.begin()), static_cast<std::size_t>(last - first));
}

// a comment starts at a '#' that opens the text or follows a space or a tab
inline constexpr bool isCommentStart(std::string_view sv, std::size_t pos) { return sv[pos] == '#' && (pos == 0UZ || sv[pos - 1UZ] == ' ' || sv[pos - 1UZ] == '\t'); }

inline constexpr std::size_t findComment(std::string_view sv) {
    std::size_t pos = sv.find('#');
    while (pos != std::string_view::npos && !isCommentStart(sv, pos)) {
        pos = sv.find('#', pos + 1UZ);
    }
    return pos;
}

inline constexpr std::string_view stripComment(std::string_view sv) { return sv.substr(0UZ, findComment(sv)); }

inline constexpr std::string_view trimAndStripComment(std::string_view sv) { return trim(stripComment(sv)); }

inline void indent(std::ostream& os, int level) { os << std::setw(level * 2) << std::setfill(' ') << ""; }

template<TypeTagMode tagMode = TypeTagMode::Auto>
void serialize(std::ostream& os, const pmt::Value& value, int level = 0, std::span<const std::string_view> keyPriority = {});

inline void serializeString(std::ostream& os, std::string_view value, int level, bool useMultiline = false) noexcept {
    if (useMultiline) {
        const bool endsWithNewline = value.ends_with('\n');
        os << "|";
        if (!endsWithNewline) {
            os << "-";
        }
        os << "\n";
        std::istringstream stream(std::string(value.data(), value.size()));

        std::string line;
        while (std::getline(stream, line)) {
            indent(os, level + 1); // increase indentation for multi-line content
            os << escapeString(line, false) << "\n";
        }
    } else {
        os << std::format("\"{}\"\n", escapeString(value, true));
    }
}

template<typename T>
constexpr std::string_view tag_for_type() noexcept {
    if constexpr (std::is_same_v<T, std::monostate>) {
        return "!!null";
    } else if constexpr (std::is_same_v<T, bool>) {
        return "!!bool";
    } else if constexpr (std::is_same_v<T, std::uint8_t>) {
        return "!!uint8";
    } else if constexpr (std::is_same_v<T, std::uint16_t>) {
        return "!!uint16";
    } else if constexpr (std::is_same_v<T, std::uint32_t>) {
        return "!!uint32";
    } else if constexpr (std::is_same_v<T, std::uint64_t>) {
        return "!!uint64";
    } else if constexpr (std::is_same_v<T, std::int8_t>) {
        return "!!int8";
    } else if constexpr (std::is_same_v<T, std::int16_t>) {
        return "!!int16";
    } else if constexpr (std::is_same_v<T, std::int32_t>) {
        return "!!int32";
    } else if constexpr (std::is_same_v<T, std::int64_t>) {
        return "!!int64";
    } else if constexpr (std::is_same_v<T, float>) {
        return "!!float32";
    } else if constexpr (std::is_same_v<T, double>) {
        return "!!float64";
    } else if constexpr (std::is_same_v<T, std::complex<float>>) {
        return "!!complex32";
    } else if constexpr (std::is_same_v<T, std::complex<double>>) {
        return "!!complex64";
    } else if constexpr (std::is_same_v<T, std::string>) {
        return "!!str";
    } else {
        return "";
    }
}

template<std::floating_point T>
void serializeFloatingPoint(std::ostream& os, T value) {
    if (std::isnan(value)) {
        os << ".nan";
    } else if (std::isinf(value)) {
        os << (value < 0 ? "-.inf" : ".inf");
    } else {
        // shortest form that parses back to the same value; the stream's default of six
        // significant digits would emit 433921337.0 as 4.33921e+08 and read back 433921000
        os << std::format("{}", value);
    }
}

template<TypeTagMode tagMode>
void serialize(std::ostream& os, const pmt::Value& var, int level, std::span<const std::string_view> keyPriority) {
    gr::pmt::ValueVisitor([&os, level, keyPriority]<typename T>(const T& value) {
        if constexpr (tagMode == TypeTagMode::Auto && !std::is_same_v<T, pmt::Value::Map>) {
            if constexpr (!std::is_same_v<T, std::string> && !std::is_same_v<T, std::string_view> && !std::is_same_v<T, std::pmr::string> && std::ranges::random_access_range<T>) {
                os << tag_for_type<typename T::value_type>();
            } else {
                os << tag_for_type<T>() << " ";
            }
        }
        if constexpr (std::same_as<T, std::monostate>) {
            os << "null\n";
        } else if constexpr (std::same_as<T, bool>) {
            os << (value ? "true" : "false") << "\n";
        } else if constexpr (std::is_integral_v<T>) {
            if constexpr (sizeof(T) == 1) {
                // write uint8_t and int8_t as integer, not char
                os << static_cast<int>(value) << "\n";
            } else {
                os << value << "\n";
            }
        } else if constexpr (std::is_floating_point_v<T>) {
            serializeFloatingPoint(os, value);
            os << "\n";
        } else if constexpr (is_complex_v<T>) {
            os << "(";
            serializeFloatingPoint(os, value.real());
            os << ",";
            serializeFloatingPoint(os, value.imag());
            os << ")\n";
        } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || std::is_same_v<T, std::pmr::string>) {
            // Use multiline for strings containing newlines and printable characters only.
            // The reader takes the indentation from the first line with text and keeps one line break at the end.
            // A string that these two rules would change is quoted.
            const std::size_t firstText = value.find_first_not_of('\n');
            const bool        multiline = value.contains('\n') && firstText != T::npos && value[firstText] != ' ' && !value.ends_with("\n\n") && std::ranges::all_of(value, [](unsigned char c) { return std::isprint(c) || c == '\n'; });
            serializeString(os, value, level, multiline);
        } else if constexpr (std::same_as<T, pmt::Value::Map>) {
            // flow-style formatting
            if (value.empty()) {
                os << " {}\n";
                return;
            }
            // block-style formatting. The map's own iteration order is a hash
            // artifact, so keys are emitted deterministically: keys named in
            // keyPriority first, in that order, the remainder lexicographically.
            os << "\n";
            std::vector<const typename T::value_type*> entries;
            entries.reserve(value.size());
            for (const auto& entry : value) {
                entries.push_back(std::addressof(entry));
            }
            auto rank = [&keyPriority](std::string_view key) {
                const auto it = std::ranges::find(keyPriority, key);
                return static_cast<std::size_t>(it - keyPriority.begin());
            };
            std::ranges::sort(entries, [&rank](const auto* lhs, const auto* rhs) {
                const std::size_t lhsRank = rank(lhs->first);
                const std::size_t rhsRank = rank(rhs->first);
                return lhsRank != rhsRank ? lhsRank < rhsRank : lhs->first < rhs->first;
            });
            for (const auto* entry : entries) {
                const auto& [key, val] = *entry;
                indent(os, level + 1);
                if (key.empty() || key.starts_with('-') || std::isspace(static_cast<unsigned char>(key.front())) || std::isspace(static_cast<unsigned char>(key.back())) || key.find_first_of(":#[]{}\"'\\") != std::string::npos || !std::ranges::all_of(key, [](unsigned char c) { return std::isprint(c); })) {
                    os << std::format("\"{}\": ", escapeString(key, true));
                } else {
                    os << key << ": ";
                }
                serialize<tagMode>(os, val, level + 1, keyPriority);
            }
        } else if constexpr (std::ranges::random_access_range<T>) {
            // flow-style formatting
            if (value.empty()) {
                os << " []\n";
                return;
            }
            // block-style formatting
            os << "\n";
            for (const auto& item : value) {
                indent(os, level + 1);
                os << "- ";
                constexpr TypeTagMode childTagMode = tagMode == TypeTagMode::Auto ? std::is_same_v<typename T::value_type, pmt::Value> ? TypeTagMode::Auto : TypeTagMode::None : tagMode;
                serialize<childTagMode>(os, pmt::Value(item), level + 1, keyPriority);
            }
        }
    }).visit(var);
}

// deserialization

struct ValueParseError {
    std::size_t offset;
    std::string message;
};

struct ParseContext {
    std::span<const std::string_view> lines;
    std::size_t                       lineIdx              = 0;
    std::size_t                       columnIdx            = 0;
    bool                              lastLineHasLineBreak = true;

    std::string_view currentLine() { return lineIdx < lines.size() ? lines[lineIdx] : std::string_view{}; }

    bool documentStart() const { return lineIdx == 0 && columnIdx == 0; }

    bool startsWith(std::string_view sv) const {
        if (atEndOfLine()) {
            return false;
        }
        return lines[lineIdx].substr(columnIdx).starts_with(sv);
    }

    bool startsWithToken(std::string_view sv) const {
        if (atEndOfLine()) {
            return false;
        }
        if (columnIdx + sv.size() < lines[lineIdx].size() && !std::isspace(static_cast<unsigned char>(lines[lineIdx][columnIdx + sv.size()]))) {
            return false;
        }
        return lines[lineIdx].substr(columnIdx).starts_with(sv);
    }

    bool startsWith(char c) const {
        if (atEndOfLine()) {
            return false;
        }
        return lines[lineIdx][columnIdx] == c;
    }

    bool consumeIfStartsWith(std::string_view sv) {
        if (startsWith(sv)) {
            consume(sv.size());
            return true;
        }
        return false;
    }

    bool consumeIfStartsWith(char c) {
        if (startsWith(c)) {
            consume(1);
            return true;
        }
        return false;
    }

    bool consumeIfStartsWithToken(std::string_view sv) {
        if (startsWithToken(sv)) {
            consume(sv.size());
            return true;
        }
        return false;
    }

    char front() const {
        assert(lineIdx < lines.size());
        assert(columnIdx < lines[lineIdx].size());
        return lines[lineIdx][columnIdx];
    }

    void skipToNextLine() {
        if (lineIdx < lines.size()) {
            ++lineIdx;
            columnIdx = 0;
        }
    }

    void consume(std::size_t n) {
        columnIdx += n;
        assert(columnIdx <= lines[lineIdx].size());
    }

    void consumeSpaces(std::string_view spaceChars = " ") {
        if (atEndOfDocument() || atEndOfLine()) {
            return;
        }
        const std::size_t nextNonSpace = lines[lineIdx].find_first_not_of(spaceChars, columnIdx);
        if (nextNonSpace != std::string_view::npos) {
            columnIdx = nextNonSpace;
        } else {
            columnIdx = lines[lineIdx].size();
        }
    }

    void consumeWhitespaceAndComments(std::string_view spaceChars = " ") {
        while (!atEndOfDocument()) {
            consumeSpaces(spaceChars);
            if (!isIgnorableLine(remainingLine())) {
                break;
            }
            skipToNextLine();
        }
    }

    std::string_view remainingLine() const { return atEndOfLine() ? std::string_view{} : lines[lineIdx].substr(columnIdx); }

    bool atEndOfLine() const { return atEndOfDocument() || columnIdx == lines[lineIdx].size(); }

    bool atEndOfDocument() const { return lineIdx == lines.size(); }

    std::size_t currentIndent(std::string_view indentChars = " ") const { return lines[lineIdx].find_first_not_of(indentChars); }

    ParseError makeError(std::string message) const { return {.line = lineIdx + 1, .column = columnIdx + 1, .message = std::move(message)}; }

    ParseError makeErrorAtColumn(std::string message, std::size_t colIdx) const { return {.line = lineIdx + 1, .column = colIdx + 1, .message = std::move(message)}; }

    ParseError makeError(ValueParseError error) const { return {.line = lineIdx + 1, .column = columnIdx + 1 + error.offset, .message = std::move(error.message)}; }
};

inline std::vector<std::string_view> split(std::string_view str, std::string_view separator = "\n") {
    std::vector<std::string_view> lines;

    std::size_t start = 0;
    while (start < str.size()) {
        std::size_t end = str.find(separator, start);
        if (end == std::string_view::npos) {
            end = str.size();
        }
        std::string_view line = str.substr(start, end - start);
        lines.emplace_back(line);
        start = end + separator.size();
    }
    return lines;
}

template<typename R, template<typename> class Fnc, typename... Args>
R applyTag(std::string_view tag, Args&&... args) {
    if (tag == "!!bool") {
        return Fnc<bool>{}(std::forward<Args>(args)...);
    } else if (tag == "!!int8") {
        return Fnc<int8_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!int16") {
        return Fnc<int16_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!int32") {
        return Fnc<int32_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!int64") {
        return Fnc<int64_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!uint8") {
        return Fnc<uint8_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!uint16") {
        return Fnc<uint16_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!uint32") {
        return Fnc<uint32_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!uint64") {
        return Fnc<uint64_t>{}(std::forward<Args>(args)...);
    } else if (tag == "!!float32") {
        return Fnc<float>{}(std::forward<Args>(args)...);
    } else if (tag == "!!float64") {
        return Fnc<double>{}(std::forward<Args>(args)...);
    } else if (tag == "!!complex32") {
        return Fnc<std::complex<float>>{}(std::forward<Args>(args)...);
    } else if (tag == "!!complex64") {
        return Fnc<std::complex<double>>{}(std::forward<Args>(args)...);
    } else if (tag == "!!str") {
        return Fnc<std::string>{}(std::forward<Args>(args)...);
    } else {
        return Fnc<std::monostate>{}(std::forward<Args>(args)...);
    }
}

inline std::optional<std::string> parseBytesFromHex(std::string_view sv) {
    std::string result;
    if (sv.size() % 2 != 0) {
        return std::nullopt;
    }
    result.reserve(sv.size() / 2);
    for (std::size_t i = 0; i < sv.size(); i += 2) {
        std::string_view byte = sv.substr(i, 2);
        unsigned         u8;
        if (auto [_, ec] = std::from_chars(byte.data(), byte.data() + byte.size(), u8, 16); ec == std::errc{}) {
            result.push_back(static_cast<char>(u8));
        } else {
            return std::nullopt;
        }
    }
    return result;
}

inline std::expected<std::string, ValueParseError> resolveYamlEscapes_quoted(std::string_view str) {
    std::string result;
    result.reserve(str.size());
    for (std::size_t i = 0UZ; i < str.size(); ++i) {
        if (str[i] == '\\' && i + 1 < str.size()) {
            ++i;
            switch (str[i]) {
            case '\\': result.push_back('\\'); break;
            case 'b': result.push_back('\b'); break;
            case 'n': result.push_back('\n'); break;
            case 't': result.push_back('\t'); break;
            case 'r': result.push_back('\r'); break;
            case '"': result.push_back('"'); break;
            case '/': result.push_back('/'); break;
            case ' ': result.push_back(' '); break;
            case '\t': result.push_back('\t'); break;
            case 'a': result.push_back('\a'); break;
            case 'e': result.push_back('\x1b'); break;
            case 'f': result.push_back('\f'); break;
            case 'v': result.push_back('\v'); break;
            case 'N': result.append("\xc2\x85"); break;     // next line, U+0085
            case '_': result.append("\xc2\xa0"); break;     // no-break space, U+00A0
            case 'L': result.append("\xe2\x80\xa8"); break; // line separator, U+2028
            case 'P': result.append("\xe2\x80\xa9"); break; // paragraph separator, U+2029
            case '0': result.push_back('\0'); break;
            case 'x': {
                if (i + 2 >= str.size()) {
                    result.push_back('\\');
                    result.push_back(str[i]);
                    break;
                }
                const std::optional<std::string> byte = parseBytesFromHex(str.substr(i + 1, 2));
                if (!byte) {
                    result.push_back('\\');
                    result.push_back(str[i]);
                    break;
                }
                // the two digits are a code point, and one above 0x7f takes two bytes in UTF-8
                if (const auto codePoint = static_cast<unsigned char>(byte->front()); codePoint > 0x7f) {
                    result.push_back(static_cast<char>(0xc0 | (codePoint >> 6)));
                    result.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
                } else {
                    result.append(*byte);
                }
                i += 2;
                break;
            }
            case 'u':
            case 'U': {
                return std::unexpected(ValueParseError{i, "Parser limitation: Unicode escape sequences are not supported"});
            }
            default:
                result.push_back('\\');
                result.push_back(str[i]);
                break;
            }
        } else {
            result.push_back(str[i]);
        }
    }
    return result;
};

template<typename T>
std::expected<T, ValueParseError> parseAs(std::string_view sv) {
    if constexpr (std::is_same_v<T, std::monostate>) {
        return std::monostate{};
    } else if constexpr (std::is_same_v<T, bool>) {
        sv = trimAndStripComment(sv); // trim leading and trailing whitespace
        if (sv == "true" || sv == "True" || sv == "TRUE") {
            return true;
        }
        if (sv == "false" || sv == "False" || sv == "FALSE") {
            return false;
        }
        return std::unexpected(ValueParseError{0UZ, "Invalid value for bool-type"});
    } else if constexpr (std::is_floating_point_v<T>) {
        sv = trimAndStripComment(sv); // trim leading and trailing whitespace
        if (sv == ".nan" || sv == ".NaN" || sv == ".NAN") {
            return std::numeric_limits<T>::quiet_NaN();
        }
        if (sv.starts_with('+') && !sv.starts_with("+-")) {
            sv.remove_prefix(1UZ);
        }
        if (sv == ".inf" || sv == ".Inf" || sv == ".INF") {
            return std::numeric_limits<T>::infinity();
        } else if (sv == "-.inf" || sv == "-.Inf" || sv == "-.INF") {
            return -std::numeric_limits<T>::infinity();
        }
        // std::from_chars reads numbers below the smallest normal one and uses no locale
        T value{};
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
        if (ec != std::errc{}) {
            return std::unexpected(ValueParseError{0UZ, std::format("Invalid floating-point-type value '{}' (error: {})", sv, std::make_error_code(ec).message())});
        }
        if (ptr != sv.data() + sv.size()) {
            return std::unexpected(ValueParseError{0UZ, std::format("Invalid floating-point-type value '{}' (error: trailing characters)", sv)});
        }
        return value;
    } else if constexpr (std::is_integral_v<T>) {
        sv                 = trim(sv); // trim leading and trailing whitespace
        auto parseWithBase = [](std::string_view s, int base) -> std::expected<T, ValueParseError> {
            T value;
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
            if (ec != std::errc{} || ptr != s.data() + s.size()) {
                return std::unexpected(ValueParseError{0UZ, std::format("Invalid integral-type value '{}' (error: {})", s, std::make_error_code(ec).message())});
            }
            return value;
        };
        if (sv.starts_with("0x")) {
            return parseWithBase(sv.substr(2), 16);
        } else if (sv.starts_with("0o")) {
            return parseWithBase(sv.substr(2), 8);
        } else if (sv.starts_with("0b")) {
            return parseWithBase(sv.substr(2), 2);
        }
        return parseWithBase(sv.starts_with('+') && !sv.starts_with("+-") ? sv.substr(1UZ) : sv, 10);
    } else if constexpr (is_complex_v<T>) {
        sv = trimAndStripComment(sv);
        if (!sv.starts_with('(') || !sv.ends_with(')')) {
            return std::unexpected(ValueParseError{0UZ, "Invalid value for complex<>-type"});
        }
        sv.remove_prefix(1UZ);
        sv.remove_suffix(1UZ);
        const std::vector<std::string_view> segments = split(sv, ",");
        if (segments.size() != 2UZ) {
            return std::unexpected(ValueParseError{0UZ, "Invalid value for complex<>-type"});
        }
        using value_type = typename T::value_type;
        auto real        = parseAs<value_type>(trim(segments[0UZ]));
        if (!real) {
            return real;
        }
        auto imag = parseAs<value_type>(trim(segments[1]));
        if (!imag) {
            return imag;
        }
        return T{*real, *imag};
    } else if constexpr (std::is_same_v<T, std::string>) {
        // present default behaviour: no trimming for strings i.e. keep spaces if any
        return std::string(sv);
    } else {
        meta::print_types<meta::message_type<"Type not supported">, T>{};
        static_assert(false, "Unsupported type");
    }
}

template<typename T>
struct ParseAs {
    std::expected<T, ValueParseError> operator()(std::string_view sv) { return parseAs<T>(sv); }
};
template<typename T>
struct ParseAsValue {
    std::expected<pmt::Value, ValueParseError> operator()(std::string_view sv) { return parseAs<T>(sv).transform(value_construct); }
};

inline bool isKnownTag(std::string_view tag) { return tag == "!!null" || tag == "!!bool" || tag == "!!uint8" || tag == "!!uint16" || tag == "!!uint32" || tag == "!!uint64" || tag == "!!int8" || tag == "!!int16" || tag == "!!int32" || tag == "!!int64" || tag == "!!float32" || tag == "!!float64" || tag == "!!complex32" || tag == "!!complex64" || tag == "!!str"; }

inline std::expected<std::string_view, ParseError> parseTag(ParseContext& ctx) {
    std::string_view tag;
    if (ctx.startsWith("!!")) {
        std::string_view line    = ctx.remainingLine();
        std::size_t      tag_end = line.find(' ');
        if (tag_end != std::string_view::npos) {
            tag = line.substr(0, tag_end);
            if (!isKnownTag(tag)) {
                return std::unexpected(ctx.makeError("Unsupported type"));
            }
            ctx.consume(tag_end + 1);
        } else {
            tag = line;
            if (!isKnownTag(tag)) {
                return std::unexpected(ctx.makeError("Unsupported type"));
            }
            ctx.consume(line.size());
        }
    }
    return tag;
}

std::expected<pmt::Value::Map, ParseError> parseMap(ParseContext& ctx, int parent_indent_level);
std::expected<pmt::Value, ParseError>      parseList(ParseContext& ctx, std::string_view type_tag, int parent_indent_level);

inline size_t findClosingQuote(std::string_view sv, char quoteChar) {
    const bool hasEscapes = quoteChar == '"';
    bool       inEscape   = false;
    for (size_t i = 1; i < sv.size(); ++i) {
        if (inEscape) {
            inEscape = false;
            continue;
        }
        if (hasEscapes && sv[i] == '\\') {
            inEscape = true;
            continue;
        }
        if (sv[i] == quoteChar) {
            return i;
        }
    }
    return std::string_view::npos;
}

// a backslash is an escape in double quotes alone
inline std::expected<std::string, ValueParseError> resolveText(std::string_view sv, bool isDoubleQuoted) {
    if (isDoubleQuoted) {
        return resolveYamlEscapes_quoted(sv);
    }
    return std::string(sv);
}

inline std::pair<std::size_t, std::size_t> findString(std::string_view sv, std::string_view extraDelimiters = {}) {
    if (sv.empty()) {
        return {0, 0};
    }
    const char firstChar = sv.front();
    const bool quoted    = firstChar == '"' || firstChar == '\'';
    if (!quoted) {
        sv = sv.substr(0UZ, sv.find_first_of(extraDelimiters));
        return {0, std::min(findComment(sv), sv.size())};
    }

    std::size_t closePos = findClosingQuote(sv, firstChar);
    if (closePos != std::string_view::npos) {
        return {1, closePos - 1};
    }
    return {std::string_view::npos, std::string_view::npos}; // Unterminated quote
}

// a ':' separates a key from its value when a space or the end of the text follows it
inline std::size_t findKeySeparator(std::string_view sv) {
    std::size_t pos = sv.find(':');
    while (pos != std::string_view::npos && pos + 1UZ < sv.size() && !std::isspace(static_cast<unsigned char>(sv[pos + 1UZ]))) {
        pos = sv.find(':', pos + 1UZ);
    }
    return pos;
}

template<typename Fnc>
std::expected<pmt::Value, ParseError> parseNextString(ParseContext& ctx, std::string_view extraDelimiters, Fnc fnc) {
    auto [offset, length] = findString(ctx.remainingLine(), extraDelimiters);
    if (offset == std::string_view::npos) {
        return std::unexpected(ctx.makeError("Unterminated quote"));
    }
    if (offset == 0UZ && !extraDelimiters.empty() && findKeySeparator(ctx.remainingLine().substr(0UZ, length)) != std::string_view::npos) {
        return std::unexpected(ctx.makeError("Parser limitation: A map in a flow list or map needs braces, and a text with ': ' needs quotes"));
    }
    ctx.consume(offset);
    const auto fncResult = fnc(offset, ctx.remainingLine().substr(0, length));
    if (!fncResult) {
        return std::unexpected(ctx.makeError(fncResult.error()));
    }
    // Only move cursor in the good case, to not lose the error location (column)
    ctx.consume(offset + length);
    return *fncResult;
}

// a text without quotes and tag is a number in the forms of the YAML core schema alone: 42, +5, 0x1F, 0o17, 2.5e-3, .inf and .nan
inline std::expected<pmt::Value, ValueParseError> parseNumberOrText(std::string_view sv) {
    const bool             hasBase = sv.starts_with("0x") || sv.starts_with("0o");
    const bool             hasSign = sv.starts_with('+') || sv.starts_with('-');
    const std::string_view number  = sv.substr(hasBase ? 2UZ : (hasSign ? 1UZ : 0UZ));
    const std::string_view digits  = sv.starts_with("0x") ? "0123456789abcdefABCDEF" : (hasBase ? "01234567" : "0123456789");

    if (!number.empty() && number.find_first_not_of(digits) == std::string_view::npos) {
        if (const std::expected<std::int64_t, ValueParseError> asInt = parseAs<std::int64_t>(sv)) {
            return pmt::Value(*asInt);
        }
        if (parseAs<std::uint64_t>(sv)) {
            return std::unexpected(ValueParseError{0UZ, std::format("Integer '{}' is too large for int64; write !!uint64 {}", sv, sv)});
        }
        return std::unexpected(ValueParseError{0UZ, std::format("Integer '{}' does not fit 64 bits; write it in decimal after !!float64", sv)});
    }

    if (number == ".inf" || number == ".Inf" || number == ".INF" || sv == ".nan" || sv == ".NaN" || sv == ".NAN") {
        return parseAs<double>(sv).transform(value_construct);
    }

    if (!hasBase && !number.empty() && (number.front() == '.' || std::isdigit(static_cast<unsigned char>(number.front())))) {
        double value         = 0.0;
        const auto [ptr, ec] = std::from_chars(number.data(), number.data() + number.size(), value);
        if (ptr == number.data() + number.size() && ec != std::errc::invalid_argument) {
            if (ec == std::errc::result_out_of_range) {
                // libstdc++ leaves the value as it was; a stream gives zero, the largest double or infinity
                std::istringstream stream{std::string(number)};
                stream.imbue(std::locale::classic());
                stream >> value;
                value = value < 1.0 ? 0.0 : std::numeric_limits<double>::infinity();
            }
            return pmt::Value(sv.starts_with('-') ? -value : value);
        }
    }

    // Anything else: string
    return pmt::Value(std::string(sv));
}

inline std::expected<pmt::Value, ParseError> parsePlainScalar(ParseContext& ctx, std::string_view typeTag, std::string_view extraDelimiters = {}) {
    const bool isDoubleQuoted = ctx.startsWith('"');

    // in a flow list or map, a '?' before a delimiter stands alone too
    const bool startsWithKeyMark = ctx.startsWithToken("?") || (ctx.startsWith('?') && extraDelimiters.contains(ctx.remainingLine()[1UZ]));
    if (ctx.startsWith('&') || ctx.startsWith('*') || ctx.startsWith('!') || startsWithKeyMark) {
        return std::unexpected(ctx.makeError("Parser limitation: Anchors, aliases, other tags and '?' are not supported; put a text in quotes"));
    }

    // if we have a type tag, enforce the type
    if (!typeTag.empty()) {
        return parseNextString(ctx, extraDelimiters, [typeTag, isDoubleQuoted](std::size_t quoteOffset, std::string_view sv) -> std::expected<pmt::Value, ValueParseError> {
            // string without quotes -> trim
            if (typeTag == "!!str") {
                return resolveText(quoteOffset == 0 ? trimAndStripComment(sv) : sv, isDoubleQuoted).transform(value_construct);
            }

            return applyTag<std::expected<pmt::Value, ValueParseError>, ParseAsValue>(typeTag, sv);
        });
    }

    // fallback for parsing without a YAML tag
    return parseNextString(ctx, extraDelimiters, [isDoubleQuoted](std::size_t quoteOffset, std::string_view sv) -> std::expected<pmt::Value, ValueParseError> {
        if (quoteOffset > 0) { // quoted, treat as string
            return resolveText(sv, isDoubleQuoted).transform(value_construct);
        }
        sv = trimAndStripComment(sv); // unquoted string -> trim & strip comments

        // null
        if (sv.empty() || sv == "null" || sv == "Null" || sv == "NULL" || sv == "~") {
            return pmt::Value{};
        }

        // boolean
        if (sv == "true" || sv == "True" || sv == "TRUE") {
            return pmt::Value(true);
        }
        if (sv == "false" || sv == "False" || sv == "FALSE") {
            return pmt::Value(false);
        }

        return parseNumberOrText(sv);
    });
}

// moves to the next line; only a comment may follow a value
inline std::expected<void, ParseError> finishLine(ParseContext& ctx) {
    ctx.consumeSpaces(" \t");
    if (!ctx.atEndOfLine() && !isCommentStart(ctx.currentLine(), ctx.columnIdx)) {
        return std::unexpected(ctx.makeError("Unexpected characters after the value"));
    }
    ctx.skipToNextLine();
    return {};
}

inline std::expected<pmt::Value, ParseError> parseScalar(ParseContext& ctx, std::string_view typeTag, int currentIndentLevel) {
    const pmt::Value  emptyValue  = typeTag == "!!str" ? pmt::Value(std::string{}) : pmt::Value();
    const std::size_t initialLine = ctx.lineIdx;
    ctx.consumeWhitespaceAndComments();

    if (ctx.atEndOfDocument()) {
        return emptyValue;
    }
    ctx.consumeSpaces(" \t");
    const bool skippedLines = ctx.lineIdx > initialLine;
    if (skippedLines && currentIndentLevel >= 0 && ctx.currentIndent() <= static_cast<std::size_t>(currentIndentLevel)) {
        return emptyValue;
    }
    // handle multi-line indicators '|', '|-', '>', '>-'
    if ((typeTag == "!!str" || typeTag.empty()) && (!ctx.atEndOfLine() && (ctx.front() == '|' || ctx.front() == '>'))) {
        char indicator = ctx.front();
        ctx.consume(1);

        const bool trailingNewline = !ctx.consumeIfStartsWith('-');

        ctx.consumeSpaces();
        const auto [offset, length] = findString(ctx.remainingLine());
        if (length > 0) {
            return std::unexpected(ctx.makeError("Unexpected characters after multi-line indicator"));
        }
        std::string                result;
        const std::size_t          minimumIndent = static_cast<std::size_t>(currentIndentLevel + 1);
        std::optional<std::size_t> textIndent;             // the indentation of the first line with text
        std::size_t                nEmptyLines      = 0UZ; // since the last line with text
        std::size_t                longestEmptyLine = 0UZ;
        bool                       hasLastLineBreak = false;
        bool                       wasIndented      = false; // the last line with text was indented further than the first

        ctx.skipToNextLine();

        for (; !ctx.atEndOfDocument(); ctx.skipToNextLine()) {
            const std::string_view line       = ctx.currentLine();
            const std::size_t      lineIndent = std::min(ctx.currentIndent(), line.size());
            if (lineIndent == line.size() && lineIndent <= textIndent.value_or(lineIndent)) {
                ++nEmptyLines;
                longestEmptyLine = std::max(longestEmptyLine, line.size());
                continue;
            }

            if (lineIndent < textIndent.value_or(minimumIndent)) {
                // indentation decreased; end of multi-line string
                break;
            }

            const bool isFirstLine = !textIndent.has_value();
            if (isFirstLine) {
                if (longestEmptyLine > lineIndent) {
                    return std::unexpected(ctx.makeErrorAtColumn("An empty line before the multi-line string has more spaces than its first line", lineIndent));
                }
                textIndent = lineIndent;
            }
            const std::string_view text       = line.substr(*textIndent);
            const bool             isIndented = text.starts_with(' ') || text.starts_with('\t');
            if (!isFirstLine) {
                // '>' joins two lines with a space; an empty line between them or a further indented line keeps the line break
                if (indicator == '|' || isIndented || wasIndented) {
                    result.push_back('\n');
                } else if (nEmptyLines == 0UZ) {
                    result.push_back(' ');
                }
            }
            result.append(nEmptyLines, '\n');
            result.append(text);
            wasIndented      = isIndented;
            nEmptyLines      = 0UZ;
            hasLastLineBreak = ctx.lineIdx + 1UZ < ctx.lines.size() || ctx.lastLineHasLineBreak;
        }

        // only comments may stand between the text and the next line at the indentation of the key or less
        ctx.consumeWhitespaceAndComments();
        if (!ctx.atEndOfDocument() && ctx.currentIndent() >= minimumIndent) {
            return std::unexpected(ctx.makeError("Line is indented more than the key but is not part of the multi-line string"));
        }

        // without '-', one line break stays at the end and the empty lines after the text are dropped
        if (trailingNewline && hasLastLineBreak) {
            result.push_back('\n');
        }
        return pmt::Value(result);
    }

    std::expected<pmt::Value, ParseError> result = parsePlainScalar(ctx, typeTag);

    if (!result) {
        return std::unexpected(result.error());
    }

    if (const auto endOfLine = finishLine(ctx); !endOfLine) {
        return std::unexpected(endOfLine.error());
    }

    return result;
}

enum class ValueType { List, Map, Scalar };

inline std::expected<std::string, ParseError> parseKey(ParseContext& ctx, std::string_view extraDelimiters = {}) {
    ctx.consumeSpaces();

    if (ctx.startsWithToken("-")) {
        return std::unexpected(ctx.makeError("Unexpected list item in map"));
    }

    const auto& [quoteOffset, length] = findString(ctx.remainingLine(), extraDelimiters);
    if (quoteOffset == std::string_view::npos) {
        return std::unexpected(ctx.makeError("Unterminated quote"));
    }
    if (quoteOffset > 0) {
        // quoted
        auto maybeKey = resolveText(ctx.remainingLine().substr(quoteOffset, length), ctx.startsWith('"'));
        if (!maybeKey) {
            return std::unexpected(ctx.makeError(maybeKey.error()));
        }
        ctx.consume(2 * quoteOffset + length);
        ctx.consumeSpaces(" \t");
        if (!ctx.consumeIfStartsWithToken(":")) {
            return std::unexpected(ctx.makeError("Could not find key/value separator ':'"));
        }
        return *maybeKey;
    }

    // not quoted
    const std::size_t colonPos = findKeySeparator(ctx.remainingLine().substr(0UZ, length));
    if (colonPos == std::string_view::npos) {
        return std::unexpected(ctx.makeError("Could not find key/value separator ':'"));
    }
    std::string key(ctx.remainingLine().substr(0, colonPos));
    ctx.consume(colonPos + 1);
    key = std::string(trim(key));

    return key;
}

inline ValueType peekToFindValueType(ParseContext ctx, int previousIndent) {
    const std::size_t initialLine = ctx.lineIdx;
    ctx.consumeWhitespaceAndComments();

    if (ctx.atEndOfDocument()) {
        return ValueType::Scalar;
    }

    ctx.consumeSpaces(" \t");
    const bool skippedLines = ctx.lineIdx > initialLine;
    if (skippedLines && previousIndent >= 0 && ctx.currentIndent() <= static_cast<std::size_t>(previousIndent)) {
        return ValueType::Scalar;
    }
    if (ctx.startsWith("[") || ctx.startsWithToken("-")) {
        return ValueType::List;
    }

    if (ctx.startsWith("{")) {
        return ValueType::Map;
    }

    const std::expected<std::string, ParseError> key = parseKey(ctx);
    return key.has_value() ? ValueType::Map : ValueType::Scalar;
}

template<typename T>
struct ConvertList {
    pmt::Value operator()(const Tensor<pmt::Value>& list) {
        if constexpr (std::is_same_v<T, std::monostate>) {
            return pmt::Value();
        } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || std::is_same_v<T, std::pmr::string>) {
            auto resultView = list | std::views::transform([](const auto& item) { return pmt::Value(item.value_or(std::string{})); });
            return pmt::Value(Tensor<pmt::Value>(resultView.begin(), resultView.end()));
        } else {
            auto resultView = list | std::views::filter([](const auto& item) { return item.template holds<T>(); }) | //
                              std::views::transform([](const auto& item) { return *item.template get_if<T>(); });
            return pmt::Value(Tensor<T>(resultView.begin(), resultView.end()));
        }
    }
};

enum class FlowType { List, Map };
template<FlowType Type>
std::expected<pmt::Value, ParseError> parseFlow(ParseContext& ctx, std::string_view typeTag, int parentIndentLevel) {
    using ResultType          = std::conditional_t<Type == FlowType::List, pmt::Value, pmt::Value::Map>;
    using TemporaryResultType = std::conditional_t<Type == FlowType::List, Tensor<pmt::Value>, pmt::Value::Map>;
    using ReturnType          = std::expected<ResultType, ParseError>;

    auto              makeError    = [&](std::string message) -> ReturnType { return std::unexpected(ctx.makeError(std::move(message))); };
    const std::size_t startLineIdx = ctx.lineIdx;

    constexpr char closingChar = Type == FlowType::List ? ']' : '}';

    TemporaryResultType result;

    while (!ctx.atEndOfDocument()) {
        ctx.consumeWhitespaceAndComments(" \t");

        if (ctx.atEndOfDocument()) {
            return makeError("Unexpected end of document");
        }
        if (ctx.consumeIfStartsWith(closingChar)) {
            // end of flow sequence
            break;
        }
        if (ctx.lineIdx > startLineIdx && parentIndentLevel >= 0 && ctx.currentIndent() <= static_cast<std::size_t>(parentIndentLevel)) {
            return makeError("Flow sequence insufficiently indented");
        }

        auto parseElementValue = [&] -> std::expected<pmt::Value, ParseError> {
            const std::expected<std::string_view, ParseError> maybeTag = parseTag(ctx);
            if (!maybeTag.has_value()) {
                return ReturnType{std::unexpected(maybeTag.error())};
            }
            std::string_view nestedTag = maybeTag.value();

            if (!typeTag.empty() && !nestedTag.empty()) {
                return makeError("Cannot have type tag for both list and list item");
            }

            const std::string_view localTag = !nestedTag.empty() ? nestedTag : typeTag;

            ctx.consumeWhitespaceAndComments(" \t");

            if (ctx.consumeIfStartsWith('[')) {
                return parseFlow<FlowType::List>(ctx, localTag, parentIndentLevel);
            }
            if (ctx.consumeIfStartsWith('{')) {
                return parseFlow<FlowType::Map>(ctx, localTag, parentIndentLevel);
            }

            constexpr std::string_view extraDelimiters = Type == FlowType::List ? ",]" : ",}";
            return parsePlainScalar(ctx, localTag, extraDelimiters);
        };

        if constexpr (Type == FlowType::List) {
            if (ctx.startsWith(',')) {
                return makeError("Expected a list element");
            }
            std::expected<pmt::Value, ParseError> value = parseElementValue();
            if (!value.has_value()) {
                return ReturnType{std::unexpected(value.error())};
            }
            result.emplace_back(value.value());
        } else {
            const std::size_t                      keyPos = ctx.columnIdx;
            std::expected<std::string, ParseError> key    = parseKey(ctx, ",}");
            if (!key.has_value()) {
                return ReturnType{std::unexpected(key.error())};
            }
            if (result.contains(convert_string_domain(key.value()))) {
                return ReturnType{std::unexpected(ctx.makeErrorAtColumn(std::format("Duplicate key '{}'", key.value()), keyPos))};
            }
            ctx.consumeWhitespaceAndComments(" \t");
            std::expected<pmt::Value, ParseError> value = parseElementValue();
            if (!value.has_value()) {
                return ReturnType{std::unexpected(value.error())};
            }
            // result is a std::map<std::string, pmt, ...>
            result.insert_or_assign(convert_string_domain(key.value()), value.value());
        }
        ctx.consumeSpaces(" \t");
        if (ctx.startsWith('#') && !isCommentStart(ctx.currentLine(), ctx.columnIdx)) {
            return makeError("Unexpected characters after scalar value");
        }
        ctx.consumeWhitespaceAndComments(" \t");
        if (ctx.consumeIfStartsWith(",")) {
            // continue to next value
        } else if (ctx.consumeIfStartsWith(closingChar)) {
            // end of flow sequence
            break;
        } else {
            if constexpr (Type == FlowType::List) {
                return makeError("Expected ',' or ']'");
            } else {
                return makeError("Expected ',' or '}'");
            }
        }
    }
    if constexpr (Type == FlowType::List) {
        if (typeTag.empty()) {
            return pmt::Value(result);
        }
        return ReturnType{applyTag<pmt::Value, ConvertList>(typeTag, result)};
    } else {
        return ReturnType{result};
    }
}

inline std::expected<pmt::Value::Map, ParseError> parseMap(ParseContext& ctx, int parentIndentLevel) {
    ctx.consumeWhitespaceAndComments();
    if (ctx.consumeIfStartsWith("{")) {
        auto result = parseFlow<FlowType::Map>(ctx, "", parentIndentLevel);
        if (!result) {
            return std::unexpected(result.error());
        }
        if (const auto endOfLine = finishLine(ctx); !endOfLine) {
            return std::unexpected(endOfLine.error());
        }

        auto ptr = result->get_if<pmt::Value::Map>();
        if (!ptr) {
            return std::unexpected(ctx.makeError("Expected map in flow-style map"));
        }

        return *ptr;
    }

    pmt::Value::Map map;
    bool            firstLine = true;
    std::size_t     mapIndent = 0UZ;

    while (!ctx.atEndOfDocument()) {
        if (ctx.startsWith("---")) {
            return std::unexpected(ctx.makeError("Parser limitation: Multiple documents not supported"));
        }
        ctx.consumeWhitespaceAndComments();
        if (ctx.atEndOfDocument()) {
            break;
        }

        const std::size_t line_indent = firstLine ? ctx.columnIdx : ctx.currentIndent(); // the "- " of a list item may precede the first key
        if (parentIndentLevel >= 0 && line_indent <= static_cast<std::size_t>(parentIndentLevel)) {
            // indentation decreased; end of current map
            break;
        }

        if (ctx.startsWith('\t')) {
            return std::unexpected(ctx.makeError("Tab in the indentation"));
        }

        if (firstLine) {
            mapIndent = line_indent;
        } else if (line_indent != mapIndent) {
            return std::unexpected(ctx.makeError("Line is not indented like the first key of its map; a text over several lines needs '|' or '>'"));
        }
        firstLine = false;

        const std::size_t                            keyPos   = ctx.columnIdx;
        const std::expected<std::string, ParseError> maybeKey = parseKey(ctx);
        if (!maybeKey.has_value()) {
            return std::unexpected(maybeKey.error());
        }

        std::string key = maybeKey.value();
        if (map.contains(convert_string_domain(key))) {
            return std::unexpected(ctx.makeErrorAtColumn(std::format("Duplicate key '{}'", key), keyPos));
        }

        ctx.consumeSpaces(" \t");
        std::size_t                                       tagPos   = ctx.columnIdx;
        const std::expected<std::string_view, ParseError> maybeTag = parseTag(ctx);
        if (!maybeTag.has_value()) {
            return std::unexpected(maybeTag.error());
        }
        std::string_view typeTag = maybeTag.value();
        ctx.consumeSpaces(" \t");

        const auto peekedType       = peekToFindValueType(ctx, static_cast<int>(line_indent));
        const bool isBlockOnKeyLine = !isIgnorableLine(ctx.remainingLine()) && !ctx.startsWith('[') && !ctx.startsWith('{');
        if (peekedType != ValueType::Scalar && isBlockOnKeyLine) {
            return std::unexpected(ctx.makeError("A map or list in block style starts on a line of its own; put a text with ': ' in quotes"));
        }

        switch (peekedType) {
        case ValueType::List: {
            std::expected<pmt::Value, ParseError> parsedValue = parseList(ctx, typeTag, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            map.insert_or_assign(convert_string_domain(key), parsedValue.value());
            break;
        }
        case ValueType::Map: {
            if (!typeTag.empty()) {
                return std::unexpected(ctx.makeErrorAtColumn("Cannot have type tag for maps", tagPos));
            }
            std::expected<pmt::Value::Map, ParseError> parsedValue = parseMap(ctx, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            map.insert_or_assign(convert_string_domain(key), parsedValue.value());
            break;
        }
        case ValueType::Scalar: {
            std::expected<pmt::Value, ParseError> parsedValue = parseScalar(ctx, typeTag, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            map.insert_or_assign(convert_string_domain(key), parsedValue.value());
            break;
        }
        }
    }
    return map;
}

inline std::expected<pmt::Value, ParseError> parseList(ParseContext& ctx, std::string_view typeTag, int parentIndentLevel) {
    ctx.consumeWhitespaceAndComments();
    if (ctx.consumeIfStartsWith("[")) {
        auto l = parseFlow<FlowType::List>(ctx, typeTag, parentIndentLevel);
        if (!l) {
            return l;
        }
        if (const auto endOfLine = finishLine(ctx); !endOfLine) {
            return std::unexpected(endOfLine.error());
        }
        return l;
    }

    // Use std::list instead of std::vector as a workaround to the ASAN problem with emscripten 4.0.8 due to vector reallocation.
    // A list never relocates its nodes, so references and iterators remain valid for the lifetime of the container.
    // Once parsing ends, we copy to std::vector.
    std::list<pmt::Value>      list;
    std::optional<std::size_t> listIndent;

    while (!ctx.atEndOfDocument()) {
        ctx.consumeWhitespaceAndComments();

        if (ctx.atEndOfDocument()) {
            break;
        }

        const std::size_t line_indent = ctx.currentIndent();
        if (parentIndentLevel >= 0 && line_indent <= static_cast<size_t>(parentIndentLevel)) {
            // indentation decreased; end of current list
            break;
        }

        if (ctx.startsWith('\t')) {
            return std::unexpected(ctx.makeError("Tab in the indentation"));
        }

        if (!ctx.consumeIfStartsWithToken("-")) {
            // not a list item
            return std::unexpected(ctx.makeError("Expected list item"));
        }
        if (line_indent != listIndent.value_or(line_indent)) {
            return std::unexpected(ctx.makeErrorAtColumn("List item is not indented like the first item of its list", line_indent));
        }
        listIndent = line_indent;

        ctx.consumeSpaces(" \t");

        const std::size_t itemIndent = ctx.columnIdx;

        const std::expected<std::string_view, ParseError> maybeLocalTag = parseTag(ctx);
        if (!maybeLocalTag.has_value()) {
            return std::unexpected(maybeLocalTag.error());
        }
        std::string_view localTag = maybeLocalTag.value();
        if (!typeTag.empty() && !localTag.empty()) {
            return std::unexpected(ctx.makeError("Cannot have type tag for both list and list item"));
        }

        const std::string_view tag = !typeTag.empty() ? typeTag : localTag;

        ctx.consumeSpaces(" \t");

        const ValueType peekedType = peekToFindValueType(ctx, static_cast<int>(line_indent));
        switch (peekedType) {
        case ValueType::List: {
            if (!typeTag.empty()) {
                return std::unexpected(ctx.makeErrorAtColumn("Cannot have type tag for list containing lists", itemIndent));
            }
            if (ctx.startsWith('-')) {
                return std::unexpected(ctx.makeError("Parser limitation: A list in a list starts on a line of its own"));
            }
            std::expected<pmt::Value, ParseError> parsedValue = parseList(ctx, tag, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            list.push_back(parsedValue.value());
            break;
        }
        case ValueType::Map: {
            if (!localTag.empty()) {
                return std::unexpected(ctx.makeErrorAtColumn("Cannot have type tag for maps", itemIndent));
            }
            std::expected<pmt::Value::Map, ParseError> parsedValue = parseMap(ctx, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            list.emplace_back(parsedValue.value());
            break;
        }
        case ValueType::Scalar: {
            std::expected<pmt::Value, ParseError> parsedValue = parseScalar(ctx, tag, static_cast<int>(line_indent));
            if (!parsedValue.has_value()) {
                return std::unexpected(parsedValue.error());
            }
            list.emplace_back(parsedValue.value());
            break;
        }
        }
    }
    Tensor<pmt::Value> vec(list.begin(), list.end());
    if (typeTag.empty()) {
        return pmt::Value(vec);
    }
    return applyTag<pmt::Value, ConvertList>(typeTag, vec);
}

} // namespace detail

template<TypeTagMode tagMode = TypeTagMode::Auto>
std::string serialize(const pmt::Value::Map& map, std::span<const std::string_view> keyPriority = {}) {
    std::ostringstream oss;
    if (!map.empty()) {
        detail::serialize<tagMode>(oss, map, -1, keyPriority); // Start at level -1 to avoid indenting top-level keys
    }
    return oss.str();
}

inline std::expected<pmt::Value::Map, ParseError> deserialize(std::string_view yaml_str) {
    if (constexpr std::string_view kByteOrderMark = "\xef\xbb\xbf"; yaml_str.starts_with(kByteOrderMark)) {
        yaml_str.remove_prefix(kByteOrderMark.size());
    }
    std::vector<std::string_view> lines = detail::split(yaml_str, "\n");
    // YAML 1.2 (5.4 "Line Break Characters") treats CR LF as a single line break, so a document written
    // with Windows line endings has to parse identically to one written with UNIX line endings. The views
    // point into yaml_str, so trimming the CR is free.
    for (std::string_view& line : lines) {
        if (line.ends_with('\r')) {
            line.remove_suffix(1UZ);
        }
    }
    detail::ParseContext ctx{.lines = lines, .lastLineHasLineBreak = yaml_str.ends_with('\n')};
    ctx.consumeWhitespaceAndComments();
    ctx.consumeIfStartsWithToken("---");
    auto map = detail::parseMap(ctx, -1);
    ctx.consumeWhitespaceAndComments();
    if (map && !ctx.atEndOfDocument()) {
        return std::unexpected(ctx.makeError("Unexpected characters after the map of the document"));
    }
    return map;
}

namespace detail {
template<std::size_t N>
struct fixed_string {
    char data[N]{};
    constexpr fixed_string(const char (&arr)[N]) {
        for (std::size_t i = 0; i < N; ++i) {
            data[i] = arr[i];
        }
    }
};
} // namespace detail

template<detail::fixed_string lineEndMarker = "⏎", detail::fixed_string lineStartMarker = "│", detail::fixed_string chevron = "^">
std::string formatAsLines(std::string_view input, std::size_t line = std::numeric_limits<std::size_t>::max(), std::size_t column = std::numeric_limits<std::size_t>::max(), std::string_view errorMsg = {}) {
    std::size_t total = input.empty() ? 0UZ : 1UZ + static_cast<std::size_t>(std::ranges::count(input, '\n'));
    if (!total) {
        return std::string(input);
    }

    std::size_t width = std::to_string(total - 1UZ).size();
    std::string out;
    out.reserve(input.size() + total * 10UZ);

    std::size_t start = 0UZ;
    for (std::size_t i = 0UZ; i < total; ++i) {
        auto pos = input.find('\n', start);
        if (pos == std::string_view::npos) {
            pos = input.size();
        }
        auto lineView = input.substr(start, pos - start);

        std::format_to(std::back_inserter(out), "{:>{}}:{}{}{}\n", i, width, lineStartMarker.data, lineView, lineEndMarker.data);

        if (i == line) {
            std::size_t col = std::min(column, lineView.size());
            std::format_to(std::back_inserter(out), "{:>{}}", "", width + 2UZ);
            if (errorMsg.empty()) {
                std::format_to(std::back_inserter(out), "{:>{}}{}\n", ' ', col, chevron.data);
            } else if (errorMsg.size() < col + 1UZ) {
                if (col - errorMsg.length() == 0UZ) {
                    std::format_to(std::back_inserter(out), "{}{}\n", errorMsg, chevron.data);
                } else {
                    std::format_to(std::back_inserter(out), "{:>{}}{}{}\n", ' ', col - errorMsg.length(), errorMsg, chevron.data);
                }
            } else {
                if (col == 0UZ) {
                    std::format_to(std::back_inserter(out), "{}{}\n", chevron.data, errorMsg);
                } else {
                    std::format_to(std::back_inserter(out), "{:>{}}{}{}\n", ' ', col, chevron.data, errorMsg);
                }
            }
            std::format_to(std::back_inserter(out), "{:>{}}\n", "", width + 2UZ);
        }
        start = (pos == input.size()) ? pos : pos + 1;
    }
    return out;
}

template<detail::fixed_string lineEndMarker = "⏎", detail::fixed_string lineStartMarker = "│", detail::fixed_string chevron = "^">
constexpr std::string formatAsLines(std::string_view input, ParseError error = {}) {
    return formatAsLines<lineEndMarker, lineStartMarker, chevron>(input, error.line, error.column, error.message);
}

} // namespace gr::pmt::yaml

#endif // GNURADIO_YAML_PMT_HPP
