#ifndef GNURADIO_TRIGGERMATCHER_HPP
#define GNURADIO_TRIGGERMATCHER_HPP

#include "gnuradio-4.0/Message.hpp"
#include "gnuradio-4.0/Tag.hpp"
#include "gnuradio-4.0/meta/formatter.hpp"

namespace gr::trigger {

constexpr inline std::string_view RANGE_OP = ",";

enum class MatchResult {
    Matching,    ///< tag matches
    NotMatching, ///< tag does not match
    Ignore       ///< Ignore tag
};

/**
 * Used for testing whether a tag should trigger data acquisition.
 *
 * For the 'Triggered' (data window) and 'Snapshot' (single sample) acquisition modes:
 * Stateless predicate to check whether a tag matches the trigger criteria.
 *
 * @code
 * auto matcher = [](std::string_view optionalCriteria, const auto &tag, property_map& filterState) {
 *     const auto isTrigger = ...check if tag is trigger...;
 *     return isTrigger ? trigger::MatchResult::Matching : trigger::MatchResult::Ignore;
 * };
 * @endcode
 *
 * For the 'Multiplexed' acquisition mode: Possibly stateful object checking all incoming tags to control which data should be sent
 * to the listener.
 *
 * A new dataset is started when the matcher returns @c Start or @c StopAndStart.
 * A dataset is closed and sent when @c Stop or @StopAndStart is returned.
 *
 * For the multiplexed case, the matcher might be stateful and can rely on being called with each incoming tag exactly once, in the order they arrive.
 *
 * Example:
 *
 * @code
 * // matcher observing three possible tag values, "green", "yellow", "red".
 * // starting a dataset when seeing "green", stopping on "red", starting a new dataset on "yellow"
 * struct ColorMatcher {
 *     trigger::MatcherResult operator()(std::string_view optionalCriteria, const auto &tag, property_map& filterState) {
 *         if (tag == green || tag == yellow) {
 *             return trigger::MatchResult::Matching;
 *         }
 *         if (tag == red) {
 *             return trigger::MatchResult::NotMatching;
 *         }
 *
 *         return trigger::MatchResult::Ignore;
 *     }
 * };
 * @endcode
 *
 * @see trigger::MatchResult
 */
template<typename T>
concept Matcher = requires(T matcher, std::string_view filterDefinition, const Tag& tag, property_map& filterState) {
    { matcher(filterDefinition, tag, filterState) } -> std::convertible_to<trigger::MatchResult>;
} or requires(T matcher, std::string_view filterDefinition, const Tag& tag, const property_map& filterState) {
    { matcher(filterDefinition, tag, filterState) } -> std::convertible_to<trigger::MatchResult>;
};

namespace detail {
[[nodiscard]] inline constexpr std::string_view trim(std::string_view str) noexcept {
    const auto first = str.find_first_not_of(" \t\n\r\f\v");
    if (first == std::string_view::npos) {
        return ""; // all whitespace
    }

    const auto last = str.find_last_not_of(" \t\n\r\f\v");
    return str.substr(first, last - first + 1);
}

inline void parse(std::string_view trigger, std::string& triggerName, bool& triggerNameEnds) {
    triggerName = trim(trigger);
    if (triggerNameEnds = triggerName.starts_with('^'); triggerNameEnds) {
        triggerName = std::string(trim(std::string_view(triggerName).substr(1)));
    }
}
} // namespace detail

namespace BasicTriggerNameCtxMatcher {

namespace key {
constexpr const char* kFilter                  = "filter";
constexpr const char* kStartDefined            = "startDefined";
constexpr const char* kStopDefined             = "stopDefined";
constexpr const char* kStartTriggerName        = "startTriggerName";
constexpr const char* kStopTriggerName         = "stopTriggerName";
constexpr const char* kStartTriggerNameEnds    = "startTriggerNameEnds";
constexpr const char* kStopTriggerNameEnds     = "stopTriggerNameEnds";
constexpr const char* kTriggerActive           = "triggerActive";
constexpr const char* kWaitingForStartNonMatch = "waitingForStartNonMatch";
constexpr const char* kWaitingForStopNonMatch  = "waitingForStopNonMatch";
constexpr const char* kIsSingleTrigger         = "isSingleTrigger";
} // namespace key

inline void reset(property_map& state) noexcept {
    state[key::kTriggerActive]           = false;
    state[key::kWaitingForStartNonMatch] = false;
    state[key::kWaitingForStopNonMatch]  = false;
}

// the state map belongs to the caller, so a value of the wrong type in it is an input and not a
// broken invariant: every read below is a non-terminating pointer, which keeps the null tests that
// follow reachable, and those treat the state as unusable and leave the tag unmatched
[[nodiscard]] inline bool isSingleTrigger(const property_map& state) noexcept {
    if (state.contains(key::kStartDefined) && state.contains(key::kStopDefined)) {
        const auto startDefined = checked_access_ptr<const bool, false>{state.at(key::kStartDefined).get_if<bool>()};
        const auto endDefined   = checked_access_ptr<const bool, false>{state.at(key::kStopDefined).get_if<bool>()};
        return startDefined != nullptr && endDefined != nullptr && (*startDefined xor *endDefined);
    } else {
        return false;
    }
}

inline void verifyFilterState(std::string_view matchCriteria, property_map& state) {
    using namespace std::string_literals;
    using namespace gr::trigger::detail;
    if (state.contains(key::kFilter) && //
        (state.at(key::kFilter).value_or(std::string_view{}) == matchCriteria)) {
        return;
    }

    state.erase(std::pmr::string(key::kFilter)); // stored again once the criteria are parsed

    // default config
    state[key::kStartDefined]         = false;
    state[key::kStopDefined]          = false;
    state[key::kStartTriggerName]     = ""s;
    state[key::kStopTriggerName]      = ""s;
    state[key::kStartTriggerNameEnds] = false;
    state[key::kStopTriggerNameEnds]  = false;

    // reset state
    reset(state);

    if (matchCriteria.empty()) {
        state[key::kFilter] = ""s;
        return;
    }
    std::string_view criteria = matchCriteria;
    if ((criteria.front() == '[') && (criteria.back() == ']')) { // strip surrounding brackets if needed
        criteria = criteria.substr(1, criteria.size() - 2);
    } else if ((criteria.front() == '[') xor (criteria.back() == ']')) {
        throw gr::exception(std::format("unmatched bracket pair: '{}'", criteria));
    }

    std::string_view startPart;
    std::string_view stopPart;
    if (const size_t arrowPos = criteria.find(RANGE_OP); arrowPos != std::string_view::npos) {
        startPart = detail::trim(criteria.substr(0, arrowPos));
        stopPart  = detail::trim(criteria.substr(arrowPos + RANGE_OP.size()));
    } else {
        startPart = criteria;
    }

    if (!startPart.empty()) {
        const auto _startTriggerName    = state[key::kStartTriggerName].value_or(std::string_view{});
        const auto startTriggerNameEnds = checked_access_ptr<bool, false>{state[key::kStartTriggerNameEnds].get_if<bool>()};
        if (_startTriggerName.data() == nullptr || startTriggerNameEnds == nullptr) {
            return;
        }
        std::string startTriggerName(_startTriggerName);
        detail::parse(startPart, startTriggerName, *startTriggerNameEnds);
        state[key::kStartTriggerName] = std::move(startTriggerName);
        state[key::kStartDefined]     = true;
    } else {
        state[key::kStartTriggerName] = ""s;
    }

    if (!stopPart.empty()) {
        const auto _stopTriggerName    = state[key::kStopTriggerName].value_or(std::string_view{});
        const auto stopTriggerNameEnds = checked_access_ptr<bool, false>{state[key::kStopTriggerNameEnds].get_if<bool>()};
        if (_stopTriggerName.data() == nullptr || stopTriggerNameEnds == nullptr) {
            return;
        }
        std::string stopTriggerName(_stopTriggerName);
        detail::parse(stopPart, stopTriggerName, *stopTriggerNameEnds);
        state[key::kStopTriggerName] = std::move(stopTriggerName);
        state[key::kStopDefined]     = true;
    } else {
        state[key::kStopTriggerName] = ""s;
    }

    if (isSingleTrigger(state) && /* checked in isSingleTrigger*/ *state[key::kStopDefined].get_if<bool>()) {
        std::swap(state[key::kStartTriggerName], state[key::kStopTriggerName]);
        state[key::kStopTriggerName] = ""s;
    }

    const auto startTriggerName = state[key::kStartTriggerName].value_or(std::string_view{});
    const auto stopTriggerName  = state[key::kStopTriggerName].value_or(std::string_view{});
    assert(startTriggerName.data() && stopTriggerName.data());
    if (startTriggerName == stopTriggerName) {
        state[key::kStartDefined]    = true;
        state[key::kStopDefined]     = false;
        state[key::kStopTriggerName] = ""s;
    }

    if (isSingleTrigger(state) && (state[key::kStartTriggerNameEnds].value_or(false) || state[key::kStopTriggerNameEnds].value_or(false))) {
        throw gr::exception(std::format("'^' needs a range of two different triggers: '{}'", matchCriteria));
    }

    const auto startDefined      = checked_access_ptr<bool, false>{state[key::kStartDefined].get_if<bool>()};
    const auto stopDefined       = checked_access_ptr<bool, false>{state[key::kStopDefined].get_if<bool>()};
    state[key::kIsSingleTrigger] = startDefined != nullptr && stopDefined != nullptr && (*startDefined xor *stopDefined);
    state[key::kFilter]          = std::string(matchCriteria);
}

[[nodiscard]] inline trigger::MatchResult filter(std::string_view filterDefinition, const Tag& tag, property_map& filterState) {
    using namespace gr::trigger::detail;
    verifyFilterState(filterDefinition, filterState); // N.B. automatically generates config and state variables if needed

    const auto startDefined = checked_access_ptr<bool, false>{filterState[key::kStartDefined].get_if<bool>()};
    const auto stopDefined  = checked_access_ptr<bool, false>{filterState[key::kStopDefined].get_if<bool>()};
    if (startDefined == nullptr || stopDefined == nullptr || (!*startDefined && !*stopDefined) || tag.map.empty()) {
        return trigger::MatchResult::Ignore;
    }
    const auto triggerActive    = checked_access_ptr<bool, false>{filterState[key::kTriggerActive].get_if<bool>()};
    const auto startTriggerName = filterState[key::kStartTriggerName].value_or(std::string_view{});
    const auto stopTriggerName  = filterState[key::kStopTriggerName].value_or(std::string_view{});
    if (triggerActive == nullptr || startTriggerName.data() == nullptr || stopTriggerName.data() == nullptr) {
        return trigger::MatchResult::Ignore;
    }

    std::string triggerName;
    if (tag.map.contains(tag::TRIGGER_NAME.key()) && tag.map.at(tag::TRIGGER_NAME.key()).holds<std::string>()) {
        const auto str = tag.map.at(tag::TRIGGER_NAME.key()).value_or(std::string_view{});
        if (str.data() != nullptr) {
            triggerName = str;
        }
    }

    if (isSingleTrigger(filterState) && (startTriggerName.empty() || triggerName == startTriggerName)) {
        return MatchResult::Matching;
    }

    if (*startDefined && *stopDefined) {
        auto waitingForStartNonMatch = [&] {
            auto ptr = checked_access_ptr<bool, false>{filterState[key::kWaitingForStartNonMatch].get_if<bool>()};
            return ptr != nullptr && *ptr;
        };
        auto waitingForStopNonMatch = [&] {
            auto ptr = checked_access_ptr<bool, false>{filterState[key::kWaitingForStopNonMatch].get_if<bool>()};
            return ptr != nullptr && *ptr;
        };
        if (!*triggerActive || waitingForStartNonMatch()) {
            const bool triggerMatch = startTriggerName.empty() || triggerName == startTriggerName;
            if (triggerMatch) {
                filterState[key::kTriggerActive]           = true;
                const auto startTriggerNameEnds            = checked_access_ptr<bool, false>{filterState[key::kStartTriggerNameEnds].get_if<bool>()};
                filterState[key::kWaitingForStartNonMatch] = startTriggerNameEnds != nullptr && *startTriggerNameEnds;
                return waitingForStartNonMatch() ? MatchResult::Ignore : MatchResult::Matching;
            } else if (waitingForStartNonMatch()) {
                filterState[key::kWaitingForStartNonMatch] = false;
                return MatchResult::Matching;
            }
        } else {
            const bool triggerMatch = stopTriggerName.empty() || triggerName == stopTriggerName;
            if (triggerMatch || waitingForStopNonMatch()) {
                const auto stopTriggerNameEnds            = checked_access_ptr<bool, false>{filterState[key::kStopTriggerNameEnds].get_if<bool>()};
                filterState[key::kWaitingForStopNonMatch] = stopTriggerNameEnds != nullptr && *stopTriggerNameEnds;
                if (!waitingForStopNonMatch()) {
                    reset(filterState);
                    return MatchResult::NotMatching;
                } else if (!triggerMatch) {
                    reset(filterState);
                    return MatchResult::NotMatching;
                }
                return MatchResult::Ignore;
            }
        }
    }

    return trigger::MatchResult::Ignore;
}

static_assert(Matcher<decltype(&filter)>);

/**
 * @brief Matches a tag's trigger name against a single trigger `name` or a range `[name, name]`.
 *
 * A name in the filter matches a tag with the same trigger name. An empty text matches no tag, and `[]` matches every
 * tag. In a range, a `^` before a name puts that end at the first later tag without that trigger name. A `^` in a
 * single trigger, or in a range whose two ends are the same trigger, is an error.
 */
struct Filter {
    [[nodiscard]] inline trigger::MatchResult operator()(std::string_view filterDefinition, const Tag& tag, property_map& filterState) const { return filter(filterDefinition, tag, filterState); }
};

static_assert(Matcher<Filter>);

} // namespace BasicTriggerNameCtxMatcher

} // namespace gr::trigger

template<>
struct std::formatter<gr::trigger::MatchResult> {
    constexpr auto parse(format_parse_context& ctx) -> decltype(ctx.begin()) { return ctx.begin(); }

    // Formats the source_location, using 'f' for file and 'l' for line
    template<typename FormatContext>
    auto format(const gr::trigger::MatchResult& ret, FormatContext& ctx) const -> decltype(ctx.out()) {
        return std::format_to(ctx.out(), "{}", gr::meta::enumName(ret).value_or(""));
    }
};

#endif // GNURADIO_TRIGGERMATCHER_HPP
