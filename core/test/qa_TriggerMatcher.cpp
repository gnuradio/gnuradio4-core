#include <gnuradio-4.0/TriggerMatcher.hpp>

#include <iostream>

std::ostream& operator<<(std::ostream& os, const gr::trigger::MatchResult& result) { return os << std::format("{}", result); }

#include <boost/ut.hpp>

const boost::ut::suite<"BasicTriggerNameCtxMatcher"> triggerTest = [] {
    using namespace boost::ut;
    using namespace gr;

    "trigger parser"_test = [] {
        using namespace std::string_literals;
        std::string triggerName;
        bool        triggerNameEnds = false;

        trigger::detail::parse("alarm", triggerName, triggerNameEnds);
        expect(eq(triggerName, "alarm"s));
        expect(!triggerNameEnds);

        trigger::detail::parse(" ^ alarm ", triggerName, triggerNameEnds);
        expect(eq(triggerName, "alarm"s));
        expect(triggerNameEnds);
    };

    "BasicTriggerNameCtxMatcher Tests"_test = [] {
        using enum gr::trigger::MatchResult;
        constexpr auto createTag = [](std::string triggerName) noexcept { return Tag(0, {{tag::TRIGGER_NAME.key(), triggerName}, {tag::TRIGGER_META_INFO.key(), property_map{}}}); };

        "trigger on room1-room3 (exclusive)"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[room1, room3]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(!state.at("isSingleTrigger").value_or(true));

            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), NotMatching));
            expect(eq(matcher(filter, createTag("room4"), state), Ignore));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), NotMatching));

            expect(nothrow([&state] { trigger::BasicTriggerNameCtxMatcher::reset(state); })) << "reset matcher for next scenario";
        };

        "trigger on room1-^room3 (inclusive)"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[room1, ^room3]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(!state.at("isSingleTrigger").value_or(true));

            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), Ignore));
            expect(eq(matcher(filter, createTag("room4"), state), NotMatching));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), Ignore));
            expect(eq(matcher(filter, createTag("room4"), state), NotMatching));
        };

        "trigger on ^room1-^room3 (inclusive)"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[^room1, ^room3]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(!state.at("isSingleTrigger").value_or(true));

            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Matching));
            expect(eq(matcher(filter, createTag("room3"), state), Ignore));
            expect(eq(matcher(filter, createTag("room4"), state), NotMatching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), Ignore));
            expect(eq(matcher(filter, createTag("room4"), state), NotMatching));
        };

        "trigger on ^room1-room3"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[^room1, room3]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(!state.at("isSingleTrigger").value_or(true));

            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room3"), state), NotMatching));
            expect(eq(matcher(filter, createTag("room1"), state), Ignore));
            expect(eq(matcher(filter, createTag("room2"), state), Matching));
            expect(eq(matcher(filter, createTag("room3"), state), NotMatching));
        };

        "single trigger 1"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[room1]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(state.at("isSingleTrigger").value_or(false));

            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
        };

        "single trigger 2"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[, room1]"; // note: extra ',' separator
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(state.at("isSingleTrigger").value_or(false));

            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(trigger::BasicTriggerNameCtxMatcher::isSingleTrigger(state));
        };

        "single trigger 3"_test = [&] {
            auto&          matcher = trigger::BasicTriggerNameCtxMatcher::filter;
            constexpr auto filter  = "[room1, room1]";
            property_map   state;

            expect(nothrow([&] { expect(eq(matcher(filter, Tag{}, state), Ignore)); }));
            expect(state.at("isSingleTrigger").value_or(false));

            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
            expect(eq(matcher(filter, createTag("room2"), state), Ignore));
            expect(eq(matcher(filter, createTag("room1"), state), Matching));
        };
    };

    // the state map is the caller's, so a value of the wrong type in it is unusable input rather
    // than a broken invariant: the matcher reports the state as unusable instead of ending the
    // process, which is what a terminating pointer read would do
    "a state map carrying the wrong types is refused, not fatal"_test = [] {
        using enum gr::trigger::MatchResult;
        static constexpr auto filter = "[room1, room3]";

        // the criteria already stored, so the matcher keeps the values below instead of rebuilding them
        property_map state{{"filter", std::string(filter)}, {"startDefined", 42}, {"stopDefined", 42}, {"triggerActive", 42}, //
            {"startTriggerName", std::string("room1")}, {"stopTriggerName", std::string("room3")},                            //
            {"startTriggerNameEnds", 42}, {"stopTriggerNameEnds", 42}};

        const Tag tag(0, {{gr::tag::TRIGGER_NAME.key(), std::string("room1")}});
        expect(nothrow([&] { expect(eq(trigger::BasicTriggerNameCtxMatcher::filter(filter, tag, state), Ignore)); }));
        expect(nothrow([&] { expect(!trigger::BasicTriggerNameCtxMatcher::isSingleTrigger(state)); }));
    };
};
