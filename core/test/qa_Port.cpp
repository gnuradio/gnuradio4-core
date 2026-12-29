#include <boost/ut.hpp>

#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory_resource>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <string>
#include <vector>

#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/meta/formatter.hpp>

/**
 * std::ranges::equal does not work correctly in gcc < 14.2 because InputSpan::tags() contains references to the tag property maps, while in the expected vector we have values
 */
bool equalTags(auto tags, auto expected) {
    // deliberately not using std::ranges::equal (gcc bug)
    if (static_cast<std::size_t>(std::ranges::distance(tags)) != expected.size()) {
        return false;
    }
    for (const auto& [tag, expectedTag] : std::views::zip(tags, expected)) {
        if (tag.first != expectedTag.first) {
            return false;
        }
        if (tag.second.get() != expectedTag.second) {
            return false;
        }
    }
    return true;
}

// counts the bytes a ring allocates through it
struct CountingResource : std::pmr::memory_resource {
    std::size_t allocated{0UZ};

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        allocated += bytes;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override { std::pmr::new_delete_resource()->deallocate(p, bytes, alignment); }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

static inline gr::property_map propMap(std::initializer_list<std::pair<const std::string, gr::pmt::Value>> init) { return gr::property_map{init.begin(), init.end()}; }

const boost::ut::suite<"Port"> _portTests = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "CustomSizePort"_test = [] {
        using T = int;
        PortOut<T, RequiredSamples<1, 16>, StreamBufferType<CircularBuffer<T, 32UZ>>> out;
        expect(out.resizeBuffer(32UZ).has_value());
#if defined(__linux__) || defined(__gnu_linux__)
        expect(eq(out.buffer().streamBuffer.size(), static_cast<std::size_t>(getpagesize()) / sizeof(T)));
#else
        // 4096 (page-size) is the minimum buffer size
        // may be difficult to test across other architectures
#endif
    };

    "ResizeBuffer is no-op for input"_test = [] {
        PortIn<int> in;
        auto        before = in.buffer().streamBuffer.size();
        expect(in.resizeBuffer(1234UZ).has_value());
        expect(eq(in.buffer().streamBuffer.size(), before));
    };

    "defaultValue/setDefaultValue"_test = [] {
        PortOut<int> port;
        expect(eq(std::any_cast<int>(port.defaultValue()), 0));
        expect(port.setDefaultValue(std::any(42)));
        expect(eq(std::any_cast<int>(port.defaultValue()), 42));
        expect(!port.setDefaultValue(std::any(std::string{"oops"})));
    };

    "InputPort"_test = [] { // NOSONAR (N.B. lambda size)
        PortIn<int> in;
        expect(ge(in.buffer().streamBuffer.size(), 4096UZ)); // N.B. GE because the size rounds up to whole pages

        auto writer    = in.buffer().streamBuffer.new_writer();
        auto tagWriter = in.buffer().tagBuffer.new_writer();
        { // put testdata into buffer
            auto writeSpan = writer.tryReserve<SpanReleasePolicy::ProcessAll>(8UZ);
            auto tagSpan   = tagWriter.tryReserve(6UZ);
            expect(eq(writeSpan.size(), 8UZ));
            expect(eq(tagSpan.size(), 6UZ));
            tagSpan[0] = {0, {{"id", "tag@100"}, {"id0", true}}};
            tagSpan[1] = {1, {{"id", "tag@101"}, {"id1", true}}};
            tagSpan[2] = {3, {{"id", "tag@103"}, {"id3", true}}};
            tagSpan[3] = {4, {{"id", "tag@104"}, {"id4", true}}};
            tagSpan[4] = {5, {{"id", "tag@105"}, {"id5", true}}};
            tagSpan[5] = {6, {{"id", "tag@106"}, {"id6", true}}};
            std::iota(writeSpan.begin(), writeSpan.end(), 100);
            tagSpan.publish(6);   // this should not be necessary as the ProcessAll policy should publish automatically
            writeSpan.publish(8); // this should not be necessary as the ProcessAll policy should publish automatically
        }
        { // partial consume
            auto data = in.get<SpanReleasePolicy::ProcessAll>(6UZ);
            expect(std::ranges::equal(data.rawTags, std::vector<Tag>{{0UZ, {{"id", "tag@100"}, {"id0", true}}}, {1, {{"id", "tag@101"}, {"id1", true}}}, {3, {{"id", "tag@103"}, {"id3", true}}}, {4, {{"id", "tag@104"}, {"id4", true}}}, {5, {{"id", "tag@105"}, {"id5", true}}}}));
            expect(equalTags(data.tags(), std::vector{std::make_pair(0L,
                                                          property_map{//
                                                              {"id", "tag@100"}, {"id0", true}}),
                                              std::make_pair(1L, property_map{{"id", "tag@101"}, {"id1", true}}), std::make_pair(3L, property_map{{"id", "tag@103"}, {"id3", true}}), std::make_pair(4L, property_map{{"id", "tag@104"}, {"id4", true}}), std::make_pair(5L, property_map{{"id", "tag@105"}, {"id5", true}})}));
            expect(std::ranges::equal(data, std::views::iota(100) | std::views::take(6UZ)));
            expect(equalTags(data.tags(1), std::vector{std::make_pair(0L, property_map{{"id", "tag@100"}, {"id0", true}})}));
            expect(data.consume(3));
        }
        { // full consume
            auto data = in.get<SpanReleasePolicy::ProcessAll>(2);
            expect(std::ranges::equal(data.rawTags, std::vector<Tag>{{3UZ, {{"id", "tag@103"}, {"id3", true}}}, {4UZ, {{"id", "tag@104"}, {"id4", true}}}}));
            expect(equalTags(data.tags(), std::vector{std::make_pair(0L, property_map{{"id", "tag@103"}, {"id3", true}}), std::make_pair(1L, property_map{{"id", "tag@104"}, {"id4", true}})}));
            expect(std::ranges::equal(data, std::views::iota(100) | std::views::drop(3UZ) | std::views::take(2UZ)));
            expect(equalTags(data.tags(1), std::vector{std::make_pair(0L, property_map{{"id", "tag@103"}, {"id3", true}})}));
        }
        { // get empty range
            auto data = in.get<SpanReleasePolicy::ProcessAll>(0UZ);
            expect(eq(data.rawTags.size(), 0UZ));
            expect(eq(data.tags().size(), 0UZ));
            expect(std::ranges::equal(data, std::ranges::empty_view<int>()));
            expect(eq(std::ranges::distance(data.tags(1)), 0L));
            // consuming nothing must not crash
        }
        { // get consume only first tag
            auto data = in.get<SpanReleasePolicy::ProcessAll, true>(2UZ);
            expect(std::ranges::equal(data.rawTags, std::vector<Tag>{{5UZ, {{"id", "tag@105"}, {"id5", true}}}, {6UZ, {{"id", "tag@106"}, {"id6", true}}}}));
            expect(equalTags(data.tags(), std::vector{std::make_pair(0L, property_map{{"id", "tag@105"}, {"id5", true}}), std::make_pair(1L, property_map{{"id", "tag@106"}, {"id6", true}})}));
            expect(std::ranges::equal(data, std::views::iota(100) | std::views::drop(5UZ) | std::views::take(2UZ)));
            expect(equalTags(data.tags(1), std::vector{std::make_pair(0L, property_map{{"id", "tag@105"}, {"id5", true}})}));
        }
        { // get last sample, last tag is still available
            auto data = in.get<SpanReleasePolicy::ProcessAll>(1UZ);
            expect(std::ranges::equal(data.rawTags, std::vector<Tag>{{6UZ, {{"id", "tag@106"}, {"id6", true}}}}));
            expect(equalTags(data.tags(), std::vector{std::make_pair(-1L, property_map{{"id", "tag@106"}, {"id6", true}})}));
            expect(std::ranges::equal(data, std::views::iota(100) | std::views::drop(7UZ) | std::views::take(1UZ)));
            expect(equalTags(data.tags(1), std::vector{std::make_pair(-1L, property_map{{"id", "tag@106"}, {"id6", true}})}));
        }
    };

    "InputSpan tags(untilLocalIndex)"_test = [] { // NOSONAR (N.B. lambda size)
        PortIn<int> in2;
        auto        w  = in2.buffer().streamBuffer.new_writer();
        auto        tw = in2.buffer().tagBuffer.new_writer();
        {
            auto ws = w.tryReserve<SpanReleasePolicy::ProcessAll>(4);
            auto ts = tw.tryReserve(3UZ);
            ws[0UZ] = 1;
            ws[1UZ] = 2;
            ws[2UZ] = 3;
            ws[3UZ] = 4;
            ts[0UZ] = {0UZ, propMap({{"a", 1}})};
            ts[1UZ] = {1UZ, propMap({{"b", 2}})};
            ts[2UZ] = {3UZ, propMap({{"c", 3}})};
            ts.publish(3UZ);
            ws.publish(4UZ);
        }
        auto span    = in2.get<SpanReleasePolicy::ProcessAll>(4);
        auto tagsAll = span.tags();
        auto tags    = span.tags(3UZ); // tags at indices 0 and 1
        expect(equalTags(tags, std::vector{std::make_pair(0L, property_map{{"a", 1}}), std::make_pair(1L, property_map{{"b", 2}})}));
        expect(equalTags(tagsAll, std::vector{std::make_pair(0L, property_map{{"a", 1}}), std::make_pair(1L, property_map{{"b", 2}}), std::make_pair(3L, property_map{{"c", 3}})}));
        span.consumeTags(2);
        expect(span.consume(3));
    };

    "OutputPort"_test = [] { // NOSONAR (N.B. lambda size)
        PortOut<int> out;
        auto         reader    = out.buffer().streamBuffer.new_reader();
        auto         tagReader = out.buffer().tagBuffer.new_reader();
        {
            auto data = out.tryReserve<SpanReleasePolicy::ProcessAll>(5);
            expect(eq(data.size(), 5UZ));
            data.publishTag(property_map{{"id", "tag@0"}}, 0UZ);
            data.publishTag(property_map{{"id", "tag@101"}}, 1UZ);
            data.publishTag(property_map{{"id", "tag@104"}}, 4UZ);
            std::iota(data.begin(), data.end(), 100);
            data.publish(5); // should be automatic
        }
        {
            auto data = reader.get<SpanReleasePolicy::ProcessAll>();
            auto tags = tagReader.get<SpanReleasePolicy::ProcessAll>();
            expect(std::ranges::equal(data, std::views::iota(100) | std::views::take(5UZ)));
            expect(std::ranges::equal(tags, std::vector<Tag>{{0UZ, {{"id", "tag@0"}}}, {1UZ, {{"id", "tag@101"}}}, {4UZ, {{"id", "tag@104"}}}}));
        }
        {
            auto data = out.tryReserve<SpanReleasePolicy::ProcessAll>(5);
            expect(eq(data.size(), 5UZ));
            data.publishTag(property_map{{"id", "tag@0"}}, 0UZ);
            data.publishTag(property_map{{"id", "tag@106"}}, 1UZ);
            data.publishTag(property_map{{"id", "tag@109"}}, 4UZ);
            std::iota(data.begin(), data.end(), 105);
            data.publish(5); // should be automatic
        }
        {
            auto data = reader.get();
            auto tags = tagReader.get();
            expect(std::ranges::equal(data, std::views::iota(105) | std::views::take(5UZ)));
            expect(std::ranges::equal(tags, std::vector<Tag>{{5UZ, {{"id", "tag@0"}}}, {6UZ, {{"id", "tag@106"}}}, {9UZ, {{"id", "tag@109"}}}}));
        }
    };

    "publishPendingTags with the same indices"_test = [] { // NOSONAR (N.B. lambda size)
        PortOut<int> out;
        auto         reader    = out.buffer().streamBuffer.new_reader();
        auto         tagReader = out.buffer().tagBuffer.new_reader();
        {
            auto s = out.tryReserve<SpanReleasePolicy::ProcessAll>(2);
            s.publishTag(propMap({{"k1", 1}}), 0UZ);
            s.publishTag(propMap({{"k2", 2}}), 0UZ); // same index, but should not be merged
            s[0UZ] = 11;
            s[1UZ] = 22;
            s.publish(2UZ);
        }
        {
            auto data = reader.get();
            auto tags = tagReader.get();
            expect(eq(tags.size(), 2UZ));
            expect(eq(tags[0].map.size(), 1UZ));
            expect(eq(tags[0].map.at("k1").value_or(-1), 1));
            expect(eq(tags[1].map.size(), 1UZ));
            expect(eq(tags[1].map.at("k2").value_or(-1), 2));
            expect(std::ranges::equal(data, std::vector<int>{11, 22}));
        }
    };

    "a published key with a leading colon arrives in its canonical spelling"_test = [] {
        PortOut<int>      out;
        auto              reader    = out.buffer().streamBuffer.new_reader();
        auto              tagReader = out.buffer().tagBuffer.new_reader();
        const std::string colonKey  = std::format(":{}", gr::tag::SAMPLE_RATE.key());
        {
            auto s = out.tryReserve<SpanReleasePolicy::ProcessAll>(2UZ);
            s.publishTag(propMap({{colonKey, 1.f}, {":record_id", 7}, {"plain", 3}}), 0UZ);
            s.publishTag(propMap({{":both", 1}, {"both", 2}}), 1UZ);
            s[0UZ] = 11;
            s[1UZ] = 22;
            s.publish(2UZ);
        }
        out.publishTag(propMap({{":direct", 5}}), 0UZ);
        {
            std::ignore = reader.get();
            auto tags   = tagReader.get();
            expect(fatal(eq(tags.size(), 3UZ)));
            expect(tags[0].map.contains(std::pmr::string(gr::tag::SAMPLE_RATE.key()))) << "the colon key reaches the reader in another spelling";
            expect(tags[0].map.contains("record_id") && tags[0].map.contains("plain"));
            expect(std::ranges::none_of(tags[0].map, [](const auto& entry) { return entry.first.starts_with(':'); })) << "a leading colon reaches the reader";
            expect(eq(tags[1].map.size(), 1UZ)) << "a key in both spellings reaches the reader twice";
            expect(eq(tags[1].map.at("both").value_or(-1), 2)) << "the canonical spelling's value is lost";
            expect(tags[2].map.contains("direct") && !tags[2].map.contains(":direct")) << "the port's own publishTag keeps the colon";
        }
    };

    "a tag key splits into its domain and its name"_test = [] {
        static_assert(gr::tag::domainOf("gr:sample_rate") == "gr" && gr::tag::nameOf("gr:sample_rate") == "sample_rate");
        static_assert(gr::tag::domainOf("foo:x:y") == "foo" && gr::tag::nameOf("foo:x:y") == "x:y");
        static_assert(gr::tag::domainOf("x").empty() && gr::tag::nameOf("x") == "x");
        static_assert(gr::tag::canonicalKey(":x") == "x" && gr::tag::canonicalKey("x") == "x" && gr::tag::canonicalKey("gr:x") == "gr:x");
        static_assert(gr::tag::nameOf(gr::tag::SAMPLE_RATE.key()) == std::string_view(gr::tag::SAMPLE_RATE.name()));
        expect(gr::tag::SAMPLE_RATE == std::string(gr::tag::SAMPLE_RATE.key()));
        expect(gr::tag::SAMPLE_RATE == std::format(":{}", gr::tag::SAMPLE_RATE.key())) << "the colon spelling of the key is another key";
        expect(!(gr::tag::SAMPLE_RATE == std::string(gr::tag::SAMPLE_RATE.name()))) << "the bare name equals the gr: key";
        expect(!(std::string_view("foo:sample_rate") == gr::tag::SAMPLE_RATE)) << "a key in another domain equals the gr: key";
    };

    "a tag flood cannot swallow the end-of-stream marker"_test = [] {
        PortOut<int> out;
        auto         reader    = out.buffer().streamBuffer.new_reader();
        auto         tagReader = out.buffer().tagBuffer.new_reader();
        std::size_t  capacity  = 0UZ;
        {
            auto span = out.tryReserve<SpanReleasePolicy::ProcessAll>(8UZ);
            capacity  = span.tags.size();
            expect(gt(capacity, 1UZ));

            const std::size_t attempts = capacity + 16UZ;
            for (std::size_t i = 0UZ; i < attempts; ++i) {
                span.publishTag(propMap({{"n", static_cast<int>(i)}}), 0UZ);
            }
            expect(eq(span.tagsPublished, capacity - 1UZ)) << "ordinary tags stop one short of the reservation";
            expect(eq(span.tagsDropped, attempts - (capacity - 1UZ))) << "every refused tag is counted";

            span.publishEoSTag(property_map{{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}, 7UZ);
            expect(eq(span.tagsPublished, capacity)) << "the marker alone takes the final slot";
            expect(eq(span.tagsDropped, attempts - (capacity - 1UZ))) << "the marker was not refused";

            std::iota(span.begin(), span.end(), 0);
            span.publish(8UZ);
        }
        {
            auto tags = tagReader.get<SpanReleasePolicy::ProcessAll>();
            expect(eq(tags.size(), capacity));
            expect(tags[tags.size() - 1UZ].map.contains(static_cast<std::pmr::string>(gr::tag::END_OF_STREAM))) << "the ending survived the flood";
            std::ignore = reader.get<SpanReleasePolicy::ProcessAll>();
        }
    };

    // The tag ring is allocated one slot beyond the requested size, so reserving a slot for the
    // marker does not reduce the port's nominal tag capacity. The direct path fills the ring to one
    // slot short of its end and the marker still fits.
    "the direct path keeps a slot for the end-of-stream marker"_test = [] {
        PortOut<int> out;
        expect(out.resizeBuffer(16UZ).has_value());
        auto              reader    = out.buffer().streamBuffer.new_reader(); // an output port counts as connected once its stream has a reader
        auto              tagReader = out.buffer().tagBuffer.new_reader();
        const std::size_t ringSize  = out.buffer().tagBuffer.size();
        expect(ge(ringSize - 1UZ, 16UZ)) << std::format("a ring asked for 16 tags holds {} minus the marker's slot: the reservation must not cost the capacity that was asked for", ringSize);

        const std::size_t attempts = ringSize + 8UZ;
        for (std::size_t i = 0UZ; i < attempts; ++i) {
            out.publishTag(propMap({{"n", static_cast<int>(i)}}), 0UZ);
        }
        expect(eq(out.nTagsDropped, attempts - (ringSize - 1UZ))) << "ordinary tags must stop one short of the ring";
        expect(eq(out.nEoSTagsLost, 0UZ)) << "no marker has been published yet";

        out.publishEoSTag(property_map{{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}, 0UZ);
        expect(eq(out.nEoSTagsLost, 0UZ)) << "the marker found no slot on a ring only its own port had filled";

        auto tags = tagReader.get<SpanReleasePolicy::ProcessAll>();
        expect(eq(tags.size(), ringSize)) << "the ring holds its nominal tags plus the marker";
        expect(tags[tags.size() - 1UZ].map.contains(static_cast<std::pmr::string>(gr::tag::END_OF_STREAM))) << "the ending survived the flood";
        std::ignore = reader.get<SpanReleasePolicy::ProcessAll>();
    };

    "an input counts the tags it had not read when it is disconnected or connected anew"_test = [] {
        PortOut<int> out;
        PortIn<int>  in;
        expect(out.resizeBuffer(16UZ).has_value());
        expect(out.connect(in).has_value());
        auto publishTagged = [&out](std::size_t nTags) {
            auto span = out.tryReserve<SpanReleasePolicy::ProcessAll>(nTags);
            for (std::size_t i = 0UZ; i < nTags; ++i) {
                span.publishTag(propMap({{"n", static_cast<int>(i)}}), i);
            }
            std::iota(span.begin(), span.end(), 0);
            span.publish(nTags);
        };

        publishTagged(3UZ);
        expect(eq(in.tagReader().available(), 3UZ)) << "three tags wait for the input";
        expect(in.disconnect().has_value());
        expect(eq(in.nTagsDropped, 3UZ)) << "disconnect() counts the tags the input had not read";
        expect(eq(out.nTagsDropped, 0UZ)) << "the output published every tag";

        expect(out.connect(in).has_value());
        expect(eq(in.nTagsDropped, 3UZ)) << "a connection that replaces no reader counts nothing";
        publishTagged(2UZ);
        PortOut<int> other;
        expect(other.resizeBuffer(16UZ).has_value());
        expect(other.connect(in).has_value());
        expect(eq(in.nTagsDropped, 5UZ)) << "a new connection counts the tags the replaced reader had not read";
    };

    // Only the consumer frees ring space, so a downstream that has stopped consuming is the one
    // case the reservation cannot cover. Waiting here would block a scheduler thread on work that
    // may never arrive, possibly work scheduled to its own pool, so the marker is reported lost
    // instead and counted separately from ordinary tag drops.
    "a marker that cannot be published is a terminal loss, not a wait"_test = [] {
        PortOut<int> out;
        expect(out.resizeBuffer(16UZ).has_value());
        auto              reader    = out.buffer().streamBuffer.new_reader();
        auto              tagReader = out.buffer().tagBuffer.new_reader(); // never consumes
        const std::size_t ringSize  = out.buffer().tagBuffer.size();

        for (std::size_t i = 0UZ; i < ringSize; ++i) {
            out.publishTag(propMap({{"n", static_cast<int>(i)}}), 0UZ);
        }
        out.publishEoSTag(property_map{{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}, 0UZ);
        expect(eq(out.nEoSTagsLost, 0UZ)) << "the first marker had its reserved slot";

        const auto before = std::chrono::steady_clock::now();
        out.publishEoSTag(property_map{{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}, 0UZ);
        const auto elapsed = std::chrono::steady_clock::now() - before;

        expect(eq(out.nEoSTagsLost, 1UZ)) << "a marker with nowhere to go must be counted as the terminal failure it is";
        expect(that % (elapsed < std::chrono::milliseconds(50))) << "the marker path waited on a consumer that was never going to run";
        std::ignore = tagReader.get<SpanReleasePolicy::ProcessAll>();
    };

    // A reader that consumes a whole span retires the span's tags with its samples. A run carries
    // more tags than the cap through the capped ring while no more than the cap wait for the reader.
    "a deep edge carries more tags than the cap over a run and loses none"_test = [] {
        using T                       = float;
        constexpr std::size_t kCap    = PortOut<T>::kMaxTagBufferSize;
        constexpr std::size_t kDeep   = 4194304UZ;
        constexpr std::size_t kChunk  = kCap / 4UZ;
        constexpr std::size_t kRounds = 3UZ;

        PortOut<T> out;
        PortIn<T>  in;
        expect(out.resizeBuffer(kDeep).has_value());
        expect(out.connect(in).has_value());

        std::size_t written   = 0UZ;
        std::size_t received  = 0UZ;
        std::size_t misplaced = 0UZ;
        for (std::size_t round = 0UZ; round < kRounds; ++round) {
            for (std::size_t c = 0UZ; c < kCap / kChunk; ++c) { // the reader lags a whole cap of tagged samples
                auto span = out.tryReserve<SpanReleasePolicy::ProcessAll>(kChunk);
                expect(fatal(eq(span.size(), kChunk)));
                for (std::size_t i = 0UZ; i < kChunk; ++i) {
                    span.publishTag(propMap({{"n", static_cast<int>(written + i)}}), i);
                    span[i] = static_cast<T>(written + i);
                }
                span.publish(kChunk);
                written += kChunk;
            }
            auto span = in.get<SpanReleasePolicy::ProcessAll>(kCap);
            expect(fatal(eq(span.size(), kCap)));
            for (const auto& tag : span.rawTags) {
                const auto n = static_cast<std::size_t>(tag.map.at("n").value_or(-1));
                misplaced += (tag.index != n || span[tag.index - span.streamIndex] != static_cast<T>(n)) ? 1UZ : 0UZ;
                ++received;
            }
        }
        expect(gt(written, kCap)) << "the run must carry more tags than the ring holds";
        expect(eq(out.nTagsDropped, 0UZ)) << "no tag found the ring full";
        expect(eq(received, written)) << "every published tag reaches the reader";
        expect(eq(misplaced, 0UZ)) << "every tag arrives at the sample it was published on";
    };

    "Async/Optional attribute flags"_test = [] {
        using OptionalPort = PortIn<int, gr::Optional>;
        using AsyncPort    = PortIn<int, gr::Async>;
        static_assert(OptionalPort::kIsOptional);
        static_assert(OptionalPort::kIsSynch);
        static_assert(!AsyncPort::kIsSynch);
        static_assert(!AsyncPort::kIsOptional);
    };

    "nSamplesUntilNextTag & samples_to_eos_tag"_test = [] {
        PortIn<int> in;
        auto        w  = in.buffer().streamBuffer.new_writer();
        auto        tw = in.buffer().tagBuffer.new_writer();
        {
            auto ws = w.tryReserve<SpanReleasePolicy::ProcessAll>(10UZ);
            auto ts = tw.tryReserve(2UZ);
            std::iota(ws.begin(), ws.end(), 0);
            ts[0UZ] = {3UZ, propMap({{"id", "t0"}})};
            ts[1UZ] = {8UZ, propMap({{"id", "eos"}, {gr::tag::END_OF_STREAM, true}})};
            ts.publish(2UZ);
            ws.publish(10UZ);
        }
        auto dist1 = gr::nSamplesUntilNextTag(in, 0);
        expect(dist1.has_value());
        expect(eq(dist1.value(), 3UZ));

        auto dist2 = gr::samples_to_eos_tag(in, 0);
        expect(dist2.has_value());
        expect(eq(dist2.value(), 8UZ));
    };
};

const boost::ut::suite<"port::BitMask"> _bitmask = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;
    using enum gr::PortDirection;
    using enum gr::PortType;
    using port::BitMask;
    using port::BitPattern;

    "bitmask encode/decode"_test = [] {
        constexpr BitMask mask = port::encodeMask(INPUT, STREAM, true, false, false);
        using enum BitMask;
        expect(static_cast<bool>(mask & Input));
        expect(static_cast<bool>(mask & Stream));
        expect(static_cast<bool>(mask & Synchronous));
        expect(not static_cast<bool>(mask & BitMask::Optional)); // N.B. qualified: gr::Optional is also a type
        expect(not static_cast<bool>(mask & Connected));
    };

    "bitmask match - any port direction"_test = [] {
        constexpr BitMask    mask    = port::encodeMask(INPUT, STREAM, true, false, false);
        constexpr BitPattern pattern = port::pattern<PortDirection::INPUT, PortDirection::OUTPUT>();
        expect(pattern.matches(mask)) << "ANY direction must not filter";
    };

    "pattern composition with |"_test = [] {
        constexpr BitPattern pattern1 = port::matchBits(INPUT);
        constexpr BitPattern pattern2 = port::matchBits(PortSync::SYNCHRONOUS);
        constexpr BitPattern composed = pattern1 | pattern2;

        constexpr BitMask mask = port::encodeMask(INPUT, STREAM, true, false, false);
        expect(composed.matches(mask)) << "composed mask should match";
    };

    "pattern<...> NTTP matcher"_test = [] {
        constexpr BitPattern pattern = port::pattern<OUTPUT, PortSync::ASYNCHRONOUS>();
        constexpr BitMask    mask1   = port::encodeMask(OUTPUT, MESSAGE, false, false, false);
        constexpr BitMask    mask2   = port::encodeMask(INPUT, MESSAGE, false, false, false);

        expect(pattern.matches(mask1));
        expect(!pattern.matches(mask2));
    };

    "encodeMask OUTPUT/MESSAGE/optional/connected"_test = [] {
        constexpr BitMask mask = port::encodeMask(OUTPUT, MESSAGE, false, true, true);
        expect(not any(mask, BitMask::Input));
        expect(not any(mask, BitMask::Stream));
        expect(not any(mask, BitMask::Synchronous));
        expect(any(mask, BitMask::Optional));
        expect(any(mask, BitMask::Connected));
    };

    "predicates & decoders"_test = [] {
        constexpr BitMask mask = port::encodeMask(INPUT, STREAM, true, true, true);
        expect(isInput(mask));
        expect(isStream(mask));
        expect(isSynchronous(mask));
        expect(isConnected(mask));
        expect(decodeDirection(mask) == INPUT);
        expect(decodePortType(mask) == STREAM);
    };

    "decode from None"_test = [] {
        constexpr BitMask mask = BitMask::None;
        expect(not isInput(mask));
        expect(not isStream(mask));
        expect(not isSynchronous(mask));
        expect(not isConnected(mask));
        expect(decodeDirection(mask) == OUTPUT); // default when Input-bit not set
        expect(decodePortType(mask) == MESSAGE); // default when Stream-bit not set
    };

    "enum comparison operators"_test = [] {
        constexpr BitMask mask = port::encodeMask(INPUT, STREAM, false, false, false);
        expect(mask == INPUT);
        expect(mask != OUTPUT);
        expect(STREAM == mask);
        expect(MESSAGE != mask);
    };

    "bitwise ops"_test = [] {
        using enum BitMask;
        constexpr BitMask a = Input | Stream;
        constexpr BitMask b = Stream | Synchronous;
        expect(any(a & Input, Input));
        expect(any(b & Stream, Stream));
        expect(not any(a & Synchronous, Synchronous));
    };

    "BitPattern::Any matches everything"_test = [] {
        constexpr BitPattern anyPattern = BitPattern::Any();
        constexpr BitMask    mask1      = port::encodeMask(INPUT, STREAM, true, false, false);
        constexpr BitMask    mask2      = port::encodeMask(OUTPUT, MESSAGE, false, true, true);
        expect(anyPattern.matches(mask1));
        expect(anyPattern.matches(mask2));
        expect(anyPattern.matches(BitMask::None));
    };

    "matchBits don't-care Optional/Connected"_test = [] {
        constexpr BitPattern pattern = port::matchBits(INPUT); // only masks 'Input'
        constexpr BitMask    mask    = port::encodeMask(INPUT, STREAM, true, true, true);
        expect(pattern.matches(mask)) << "Extra bits must not invalidate the match";
    };

    "matchBits OUTPUT/MESSAGE"_test = [] {
        constexpr BitPattern patternDirection = port::matchBits(OUTPUT);
        constexpr BitPattern patternType      = port::matchBits(MESSAGE);
        constexpr BitMask    mask             = port::encodeMask(OUTPUT, MESSAGE, false, false, false);
        expect(patternDirection.matches(mask));
        expect(patternType.matches(mask));
    };

    "pattern<> empty pack == Any"_test = [] {
        constexpr BitPattern pat  = port::pattern<>();
        constexpr BitMask    mask = port::encodeMask(INPUT, STREAM, true, false, true);
        expect(pat.matches(mask));
        expect(pat.matches(BitMask::None));
    };

    "pattern mismatch"_test = [] {
        constexpr BitPattern pattern = port::matchBits(INPUT) | port::matchBits(PortSync::ASYNCHRONOUS);
        constexpr BitMask    mask    = port::encodeMask(INPUT, STREAM, true, false, false); // SYNC
        expect(not pattern.matches(mask));
    };
};

const boost::ut::suite<"PortMetaInfo"> _pmi = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;
    using namespace std::string_literals;

    "default ctor"_test = [] {
        PortMetaInfo metaInfo;
        expect(eq(metaInfo.sample_rate.value, 1.0));
        expect(eq(metaInfo.signal_name.value, "<unnamed>"s));
    };

    "initializer list ctor"_test = [] {
        PortMetaInfo portMetaInfo({{gr::tag::SAMPLE_RATE.name(), 48000.0}, {gr::tag::SIGNAL_NAME.name(), "TestSignal"}, //
            {gr::tag::SIGNAL_QUANTITY.name(), "voltage"}, {gr::tag::SIGNAL_UNIT.name(), "V"},                           //
            {gr::tag::SIGNAL_MIN.name(), -1.f}, {gr::tag::SIGNAL_MAX.name(), 1.f}});

        expect(eq(48000.0, portMetaInfo.sample_rate.value));
        expect(eq("TestSignal"s, portMetaInfo.signal_name.value));
        expect(eq("voltage"s, portMetaInfo.signal_quantity.value));
        expect(eq("V"s, portMetaInfo.signal_unit.value));
        expect(eq(-1.f, portMetaInfo.signal_min.value));
        expect(eq(+1.f, portMetaInfo.signal_max.value));
    };

    "property_map ctor throw"_test = [] {
        property_map props = {{gr::tag::SAMPLE_RATE.name(), "WRONG TYPE STRING"s}};
        expect(throws<std::exception>([&] { PortMetaInfo portMetaInfo(props); }));
    };

    "update & get roundtrip"_test = [] {
        PortMetaInfo metaInfo{"f32"};
        metaInfo.name = "TestPortName";
        property_map props;
        props["data_type"]                 = "f32_42";          // this field won't be updated, not in auto_update
        props["name"]                      = "TestPortName_42"; // this field won't be updated, not in auto_update
        props[tag::SAMPLE_RATE.name()]     = 61440000.5;        // no float holds it
        props[tag::SIGNAL_NAME.name()]     = std::string("IF");
        props[tag::SIGNAL_QUANTITY.name()] = std::string("voltage");
        props[tag::SIGNAL_UNIT.name()]     = std::string("[V]");
        props[tag::SIGNAL_MIN.name()]      = -1.f;
        props[tag::SIGNAL_MAX.name()]      = 1.f;
        expect(metaInfo.update(props).has_value());
        expect(eq(metaInfo.sample_rate.value, 61440000.5));
        expect(eq(metaInfo.signal_name.value, "IF"s));
        expect(eq(metaInfo.signal_quantity.value, "voltage"s));
        expect(eq(metaInfo.signal_unit.value, "[V]"s));
        expect(eq(metaInfo.signal_min.value, -1.f));
        expect(eq(metaInfo.signal_max.value, +1.f));

        const property_map out = metaInfo.get();
        expect(eq(out.at("data_type").value_or(std::string()), "f32"s));
        expect(eq(out.at("name").value_or(std::string()), "TestPortName"s));
        expect(eq(out.at(tag::SAMPLE_RATE.name()).value_or(0.0), 61440000.5));
        expect(eq(out.at(tag::SIGNAL_NAME.name()).value_or(std::string()), "IF"s));
        expect(eq(out.at(tag::SIGNAL_QUANTITY.name()).value_or(std::string()), "voltage"s));
        expect(eq(out.at(tag::SIGNAL_UNIT.name()).value_or(std::string()), "[V]"s));
        expect(eq(out.at(tag::SIGNAL_MIN.name()).value_or(0.0f), -1.f));
        expect(eq(out.at(tag::SIGNAL_MAX.name()).value_or(0.0f), 1.f));
    };

    "update value out of the member's range"_test = [] {
        PortMetaInfo metaInfo;
        metaInfo.signal_max = 2.f;
        property_map outOfRange;
        outOfRange[tag::SIGNAL_MAX.name()] = 1e300; // convertible type, unrepresentable value
        expect(!metaInfo.update(outOfRange).has_value());
        expect(eq(metaInfo.signal_max.value, 2.f));
    };

    "update applies the convertible keys and reports the others"_test = [] {
        PortMetaInfo metaInfo;
        property_map p;
        metaInfo.auto_update = {gr::tag::SAMPLE_RATE.name(), gr::tag::SIGNAL_MIN.name(), gr::tag::SIGNAL_MAX.name()};

        p[gr::tag::SAMPLE_RATE.name()] = 42.0;                             // matching type
        p[gr::tag::SIGNAL_MIN.name()]  = std::string("wrong_type_string"); // no conversion to float exists
        p[gr::tag::SIGNAL_MAX.name()]  = 42.;                              // float64 narrowed onto the float member

        expect(!metaInfo.update(p).has_value());
        expect(eq(metaInfo.sample_rate.value, 42.0));
        expect(eq(metaInfo.signal_max.value, 42.f));
        expect(eq(metaInfo.signal_min.value, std::numeric_limits<float>::lowest())); // default value
    };

    "reset auto_update"_test = [] {
        PortMetaInfo portMetaInfo;
        property_map p;
        p[tag::SAMPLE_RATE.name()] = 42.0;
        expect(portMetaInfo.update(p).has_value());
        expect(eq(portMetaInfo.sample_rate.value, 42.0));
        portMetaInfo.auto_update.clear();
        p[tag::SAMPLE_RATE.name()] = 99.0;
        expect(portMetaInfo.update(p).has_value()); // shouldn't update
        expect(eq(portMetaInfo.sample_rate.value, 42.0));
        portMetaInfo.reset();
        expect(portMetaInfo.auto_update.contains(gr::tag::SAMPLE_RATE.name()));
        expect(portMetaInfo.auto_update.contains(gr::tag::SIGNAL_NAME.name()));
        expect(portMetaInfo.auto_update.contains(gr::tag::SIGNAL_QUANTITY.name()));
        expect(portMetaInfo.auto_update.contains(gr::tag::SIGNAL_UNIT.name()));
        expect(portMetaInfo.auto_update.contains(gr::tag::SIGNAL_MIN.name()));
        expect(portMetaInfo.auto_update.contains(gr::tag::SIGNAL_MAX.name()));
        expect(eq(portMetaInfo.sample_rate.value, 42.0)); // shouldn't reset sample_rate
        expect(portMetaInfo.update(p).has_value());
        expect(eq(portMetaInfo.sample_rate.value, 99.0));
    };

    // extra tests
    "auto_update subset only updates selected keys"_test = [] {
        PortMetaInfo m;
        m.sample_rate = 1.0;
        m.signal_name = "orig"s;
        m.auto_update = {gr::tag::SAMPLE_RATE.name()}; // Only SAMPLE_RATE will be updated

        property_map p;
        p[gr::tag::SAMPLE_RATE.name()] = 12345.0;
        p[gr::tag::SIGNAL_NAME.name()] = std::string("new-name");

        expect(m.update(p).has_value());
        expect(eq(m.sample_rate.value, 12345.0));
        expect(eq(m.signal_name.value, "orig"s)); // unchanged
    };

    "updateFromTag sets a field from its gr: key alone"_test = [] {
        PortMetaInfo m{"f32"};
        property_map tagMap;
        tagMap[gr::tag::SAMPLE_RATE.key()] = 12345.0;
        tagMap[gr::tag::SIGNAL_NAME.key()] = std::string("tagged");
        expect(m.updateFromTag(tagMap).has_value());
        expect(eq(m.sample_rate.value, 12345.0));
        expect(eq(m.signal_name.value, "tagged"s));

        property_map otherKeys;
        otherKeys[gr::tag::SAMPLE_RATE.name()]                                          = 1.f;
        otherKeys[std::pmr::string(std::format("foo:{}", gr::tag::SIGNAL_NAME.name()))] = std::string("foreign");
        expect(m.updateFromTag(otherKeys).has_value());
        expect(eq(m.sample_rate.value, 12345.0)) << "a bare sample_rate key updates the field";
        expect(eq(m.signal_name.value, "tagged"s)) << "a key in another domain updates the field";

        m.sample_rate = 2.0;
        expect(m.update(tagMap).has_value());
        expect(eq(m.sample_rate.value, 2.0)) << "update() takes a gr: key for a field name";
    };
};

namespace {
template<typename TOutput, typename TInput>
concept Connectable = requires(TOutput& output, TInput& input) { output.connect(input); };
} // namespace

const boost::ut::suite<"Port domains"> _portDomains = [] {
    using namespace boost::ut;
    using namespace gr;

    "an output connects only to an input of its own domain"_test = [] {
        static_assert(Connectable<PortOut<float>, PortIn<float>>);
        static_assert(!Connectable<PortOut<float, GPU>, PortIn<float>>);
        static_assert(!Connectable<PortOut<float>, PortIn<float, GPU>>);

        PortOut<float, GPU> out;
        PortIn<float, GPU>  in;
        expect(out.connect(in).has_value());
        expect(in.isConnected());
    };
};

const boost::ut::suite<"DynamicPort"> _dyn = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "construct & weakRef"_test = [] {
        PortOut<int>      src;
        const DynamicPort dynSrc(src, DynamicPort::non_owned_reference_tag{});
        const DynamicPort wearReference = dynSrc.weakRef();
        expect(dynSrc == wearReference);
        expect(port::decodeDirection(dynSrc.portMaskInfo()) == PortDirection::OUTPUT);
        expect(port::decodePortType(dynSrc.portMaskInfo()) == PortType::STREAM);
        expect(dynSrc.typeName() == std::string("int32"));
    };

    "resizeBuffer via DynamicPort (only output)"_test = [] {
        PortIn<int>  in;
        PortOut<int> out;
        DynamicPort  dynIn(in, DynamicPort::non_owned_reference_tag{});
        DynamicPort  dynOut(out, DynamicPort::non_owned_reference_tag{});
        expect(!dynIn.resizeBuffer(2048UZ).has_value());
        const std::size_t before = out.buffer().streamBuffer.size();
        expect(dynOut.resizeBuffer(before * 2UZ).has_value());
        expect(eq(out.buffer().streamBuffer.size(), before * 2UZ));
    };

    "portInfo/mask/meta snapshot"_test = [] {
        PortOut<float>    src;
        const DynamicPort dynSrc(src, DynamicPort::non_owned_reference_tag{});
        expect(port::decodePortType(dynSrc.portMaskInfo()) == PortType::STREAM);
        expect(port::decodeDirection(dynSrc.portMaskInfo()) == PortDirection::OUTPUT);
        expect(dynSrc.isArithmeticLikeValueType());
        PortOut<std::complex<std::int16_t>> complexIntegers;
        expect(DynamicPort(complexIntegers, DynamicPort::non_owned_reference_tag{}).isArithmeticLikeValueType()) << "an edge of complex integers gets the default size of a numeric type";
        port::BitMask mask = dynSrc.portMaskInfo();
        expect(gr::port::decodeDirection(mask) == PortDirection::OUTPUT);
        expect(!gr::port::isConnected(mask));
        PortMetaInfo metaInfo = dynSrc.metaInfo;
        expect(eq(metaInfo.data_type.value, std::string("float32")));
    };
};

const boost::ut::suite<"DynamicPort edge/error"> _dyn_edges = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "direction/type mismatch -> FAILED"_test = [] {
        PortIn<int> inA;
        PortIn<int> inB;
        DynamicPort dynInA(inA, DynamicPort::non_owned_reference_tag{});
        DynamicPort dynInB(inB, DynamicPort::non_owned_reference_tag{});
        // input -> input: should not connect
        expect(!dynInA.connect(dynInB).has_value());

        MsgPortOut  msgOut;
        PortIn<int> streamIn;
        DynamicPort dynMsgOut(msgOut, DynamicPort::non_owned_reference_tag{});
        DynamicPort dynStreamIn(streamIn, DynamicPort::non_owned_reference_tag{});
        // message -> stream (value_type mismatch): should fail
        expect(!dynMsgOut.connect(dynStreamIn).has_value());
    };

    "double-connect idempotence & counts"_test = [] {
        PortOut<int> src;
        PortIn<int>  dst;
        DynamicPort  dynSrc(src, DynamicPort::non_owned_reference_tag{});
        DynamicPort  dynDst(dst, DynamicPort::non_owned_reference_tag{});

        expect(dynSrc.connect(dynDst).has_value());
        expect(dynSrc.connect(dynDst).has_value()); // second time should be harmless
        expect(eq(dynSrc.nReaders(), 1UZ));
        expect(eq(dynDst.nWriters(), 1UZ));
    };

    "owned_value_tag move semantics"_test = [] {
        PortOut<int> src;
        DynamicPort  dynPort1(std::move(src), DynamicPort::owned_value_tag{});
        std::size_t  id_before = dynPort1.bufferSize();

        DynamicPort dynPort2(std::move(dynPort1));
        expect(dynPort2.bufferSize() == id_before);
        // d1 is moved-from; no neat way to inspect, but at least ensure d2 still works:
        expect(!dynPort2.isConnected());
    };
};

const boost::ut::suite<"Buffer sizing & counts"> _buf = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "resize output twice reallocates & grows"_test = [] {
        PortOut<int> out;
        std::size_t  oldSize = out.buffer().streamBuffer.size();
        expect(out.resizeBuffer(oldSize * 2).has_value());
        std::size_t midSize = out.buffer().streamBuffer.size();
        expect(eq(midSize, oldSize * 2UZ));
        expect(out.resizeBuffer(midSize * 2).has_value());
        expect(eq(out.buffer().streamBuffer.size(), midSize * 2UZ));
    };
};

struct TrackingResource : std::pmr::memory_resource {
    std::pmr::memory_resource* _upstream;
    std::atomic<std::size_t>   _allocCount{0};
    std::atomic<std::size_t>   _bytesAllocated{0};

    explicit TrackingResource(std::pmr::memory_resource* upstream = std::pmr::get_default_resource()) : _upstream(upstream) {}

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        ++_allocCount;
        _bytesAllocated += bytes;
        return _upstream->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override { _upstream->deallocate(p, bytes, alignment); }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

const boost::ut::suite<"PMR resource forwarding"> _pmr = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "resizeBuffer with both custom resources"_test = [] {
        TrackingResource dataTracker;
        TrackingResource tagTracker;
        PortOut<float>   out;

        expect(out.resizeBuffer(4096UZ, &dataTracker, &tagTracker).has_value());
        auto reader = out.buffer().streamBuffer.new_reader();
        out.publishTag(property_map{{"k", 1}}, 0UZ);
        expect(gt(dataTracker._allocCount.load(), 0UZ)) << "data resource should have been used";
        expect(gt(tagTracker._allocCount.load(), 0UZ)) << "tag resource should have been used";
    };

    "resizeBuffer with nullptr uses default allocator"_test = [] {
        PortOut<float> out;
        auto           sizeBefore = out.buffer().streamBuffer.size();

        expect(out.resizeBuffer(sizeBefore * 2, nullptr, nullptr).has_value());
        expect(eq(out.buffer().streamBuffer.size(), sizeBefore * 2));
    };

    "DynamicPort resizeBuffer forwards PMR resources"_test = [] {
        TrackingResource dataTracker;
        PortOut<float>   out;
        DynamicPort      dynOut(out, DynamicPort::non_owned_reference_tag{});

        expect(dynOut.resizeBuffer(4096UZ, &dataTracker, nullptr).has_value());
        expect(gt(dataTracker._allocCount.load(), 0UZ)) << "data resource should have been forwarded through DynamicPort";
    };
};

const boost::ut::suite<"tag-distance helpers"> _tagdist = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;

    "inspection preserves live InputSpan tag consumption"_test = [] {
        // Include no progress, a boundary tag, explicit full consumption and default ProcessAll.
        for (const std::size_t consumed : {0UZ, 2UZ, 6UZ}) {
            for (const bool explicitConsume : {false, true}) {
                if (!explicitConsume && consumed != 6UZ) {
                    continue;
                }
                for (const bool inspectEOS : {false, true}) {
                    PortIn<int> in;
                    auto        writer    = in.buffer().streamBuffer.new_writer();
                    auto        tagWriter = in.buffer().tagBuffer.new_writer();
                    {
                        auto data = writer.reserve<SpanReleasePolicy::ProcessAll>(6UZ);
                        std::iota(data.begin(), data.end(), 0);
                        auto tags = tagWriter.reserve<SpanReleasePolicy::ProcessAll>(4UZ);
                        tags[0]   = {0UZ, {{"id", 0}}};
                        tags[1]   = {1UZ, {{"id", 1}}};
                        tags[2]   = {2UZ, {{"id", 2}}};
                        tags[3]   = {4UZ, {{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}};
                    }
                    {
                        auto data = in.get<SpanReleasePolicy::ProcessAll>(6UZ);
                        expect(eq(data.rawTags.size(), 4UZ));
                        const auto distance = inspectEOS ? samples_to_eos_tag(in) : nSamplesUntilNextTag(in, 1UZ);
                        expect(eq(distance.value_or(99UZ), inspectEOS ? 4UZ : 1UZ));
                        if (explicitConsume) {
                            expect(data.consume(consumed));
                        }
                    }
                    expect(eq(in.streamReader().position(), consumed));
                    const std::size_t remaining = consumed == 0UZ ? 4UZ : consumed == 2UZ ? 2UZ : 0UZ;
                    expect(eq(in.tagReader().available(), remaining)) << "inspection must not retain consumed tags";
                    {
                        auto next = in.get<SpanReleasePolicy::ProcessAll>(6UZ - consumed);
                        expect(eq(next.rawTags.size(), remaining)) << "consumed tags must not be delivered again";
                        if (!next.rawTags.empty()) {
                            expect(eq(next.rawTags.front().index, consumed));
                        }
                    }
                    expect(eq(in.tagReader().available(), 0UZ));
                }
            }
        }
    };

    "repeated inspection preserves boundary and EOS tags"_test = [] {
        PortIn<int> in;
        auto        writer    = in.buffer().streamBuffer.new_writer();
        auto        tagWriter = in.buffer().tagBuffer.new_writer();
        {
            auto data = writer.reserve<SpanReleasePolicy::ProcessAll>(5UZ);
            std::iota(data.begin(), data.end(), 0);
            auto tags = tagWriter.reserve<SpanReleasePolicy::ProcessAll>(2UZ);
            tags[0]   = {0UZ, {{"id", 0}}};
            tags[1]   = {4UZ, {{static_cast<std::pmr::string>(gr::tag::END_OF_STREAM), true}}};
        }
        std::size_t delivered = 0UZ;
        for (const auto n : {2UZ, 2UZ, 0UZ, 1UZ}) {
            const auto position = in.streamReader().position();
            auto       data     = in.get<SpanReleasePolicy::ProcessAll>(n);
            delivered += data.rawTags.size();
            for (int repeat = 0; repeat < 3; ++repeat) {
                expect(eq(nSamplesUntilNextTag(in).value_or(99UZ), position == 0UZ ? 0UZ : 4UZ - position));
                expect(eq(samples_to_eos_tag(in).value_or(99UZ), 4UZ - position));
                expect(!nSamplesUntilNextTag(in, 5UZ).has_value());
            }
            expect(data.consume(n));
        }
        expect(eq(delivered, 2UZ));
        expect(eq(in.streamReader().position(), 5UZ));
        expect(eq(in.tagReader().available(), 0UZ));
        expect(!samples_to_eos_tag(in).has_value());
    };
};

const boost::ut::suite<"Port PMR resource access"> portResourceTests = [] {
    using namespace boost::ut;
    using namespace gr;

    "output port exposes custom resources after resizeBuffer"_test = [] {
        constexpr std::size_t               kArenaSize = 99'968; // ~100 kB, cache-line aligned (1562 × 64)
        std::array<std::byte, kArenaSize>   tagArena{};
        std::array<std::byte, kArenaSize>   dataArena{};
        std::pmr::monotonic_buffer_resource tagMr(tagArena.data(), tagArena.size(), std::pmr::null_memory_resource());
        std::pmr::monotonic_buffer_resource dataMr(dataArena.data(), dataArena.size(), std::pmr::null_memory_resource());

        PortOut<float> out;
        expect(out.resizeBuffer(32, &dataMr, &tagMr).has_value());

        expect(eq(out.tagResource(), static_cast<std::pmr::memory_resource*>(&tagMr)));
        expect(eq(out.dataResource(), static_cast<std::pmr::memory_resource*>(&dataMr)));
    };

    "makeTagMap returns property_map using tag buffer resource"_test = [] {
        PortOut<float> out;
        auto           tagMap = out.makeTagMap();
        expect(eq(tagMap.get_allocator().resource(), out.tagResource()));
    };

    "tag::put uses map allocator for keys and values"_test = [] {
        PortOut<float> out;
        auto           tagMap = out.makeTagMap();

        tag::put(tagMap, "trigger_name", std::string("GPS_PPS"));
        tag::put(tagMap, "trigger_time", std::uint64_t{42});

        expect(tagMap.contains(std::pmr::string("trigger_name")));
        expect(tagMap.contains(std::pmr::string("trigger_time")));

        auto nameIt = tagMap.find(std::pmr::string("trigger_name"));
        expect(nameIt != tagMap.end());
        expect(eq(nameIt->second.value_or(std::string_view{}), std::string_view("GPS_PPS")));
    };

    "tag::put with a DefaultTag writes its gr: key and the type it declares"_test = [] {
        PortOut<float> out;
        auto           tagMap = out.makeTagMap();

        tag::put(tagMap, tag::TRIGGER_NAME, std::string("GPS_PPS"));
        tag::put(tagMap, tag::TRIGGER_TIME, std::uint64_t{123456789});
        tag::put(tagMap, tag::TRIGGER_OFFSET, 0.5);
        tag::put(tagMap, tag::SAMPLE_RATE, 48000.f);
        tag::put(tagMap, tag::SIGNAL_NAME, std::string_view("IF"));
        static_assert(!tag::detail::StorableAs<int, gr::Size_t> && !tag::detail::StorableAs<const char*, bool>, "a value that the key could change is taken");

        expect(tagMap.contains(std::pmr::string(tag::TRIGGER_NAME.key()))) << "the gr: key is not used";
        expect(tagMap.contains(std::pmr::string(tag::TRIGGER_TIME.key())));
        expect(tagMap.contains(std::pmr::string(tag::TRIGGER_OFFSET.key())));
        expect(!tagMap.contains(std::pmr::string(tag::TRIGGER_NAME.name()))) << "the bare name is used";

        expect(eq(tagMap[std::pmr::string(tag::TRIGGER_TIME.key())].value_or(std::uint64_t{0}), std::uint64_t{123456789}));
        expect(eq(tagMap[std::pmr::string(tag::SAMPLE_RATE.key())].value_or(0.0), 48000.0)) << "a float rate is not stored as the declared double";
        expect(eq(tagMap[std::pmr::string(tag::TRIGGER_OFFSET.key())].value_or(0.f), 0.5f)) << "a double offset is not stored as the declared float";
        expect(eq(tagMap[std::pmr::string(tag::SIGNAL_NAME.key())].value_or(std::string_view{}), std::string_view("IF")));
    };
};

// makes a resource the default one for a scope; a ring on the heap allocates through the default resource
struct DefaultResourceScope {
    std::pmr::memory_resource* previous;

    explicit DefaultResourceScope(std::pmr::memory_resource* resource) : previous(std::pmr::set_default_resource(resource)) {}
    ~DefaultResourceScope() { std::pmr::set_default_resource(previous); }

    DefaultResourceScope(const DefaultResourceScope&)            = delete;
    DefaultResourceScope& operator=(const DefaultResourceScope&) = delete;
};

// A tag ring, a message ring and the stream ring of a type that is not trivially copyable come
// from the default resource. A counting default resource sees each of those rings.
const boost::ut::suite<"Port rings on first use"> _ringsOnFirstUse = [] { // NOSONAR (N.B. lambda size)
    using namespace boost::ut;
    using namespace gr;
    using namespace std::string_literals;
    static constexpr std::size_t kDefault = PortOut<float>::kDefaultBufferSize;

    "an unconnected output publishes into the ring it builds at the first reservation"_test = [] {
        property_map         tagData = propMap({{"key", "value"}});
        CountingResource     counted;
        DefaultResourceScope scope(&counted);
        PortOut<std::string> out;

        out.publishTag(tagData, 0UZ);
        expect(eq(out.nTagsDropped, 0UZ)) << "a tag on an unconnected output is not a drop";
        expect(eq(counted.allocated, 0UZ)) << std::format("a tag on an unconnected output allocated {} bytes", counted.allocated);

        {
            auto span = out.tryReserve<SpanReleasePolicy::ProcessAll>(kDefault);
            expect(fatal(eq(span.size(), kDefault))) << "an unconnected output takes a whole default ring";
            std::ranges::fill(span, "sample"s);
            span.publish(kDefault);
        }
        expect(gt(counted.allocated, 0UZ)) << "the first reservation builds the rings";
        expect(eq(out.bufferSize(), kDefault));
        expect(eq(out.available(), kDefault)) << "samples nobody reads leave the ring free";
    };

    "a disconnected port releases its rings and connects again"_test = [] {
        auto publishThree = [](PortOut<float>& out) {
            auto span = out.tryReserve<SpanReleasePolicy::ProcessAll>(3UZ);
            std::ranges::fill(span, 1.0f);
            span.publish(3UZ);
        };
        PortOut<float> outA;
        PortIn<float>  inA;
        PortOut<float> outB;
        PortIn<float>  inB;
        expect(fatal(outA.connect(inA).has_value()));
        expect(fatal(outB.connect(inB).has_value()));

        CountingResource counted;
        {
            DefaultResourceScope scope(&counted);
            expect(inA.disconnect().has_value());
            expect(outB.disconnect().has_value());
        }
        expect(eq(counted.allocated, 0UZ)) << std::format("disconnecting an input and an output allocated {} bytes", counted.allocated);
        expect(!inA.isConnected() && !outA.isConnected());
        expect(!inB.isConnected() && !outB.isConnected());

        expect(fatal(outA.connect(inA).has_value()));
        expect(fatal(outB.connect(inB).has_value()));
        publishThree(outA);
        publishThree(outB);
        expect(eq(inA.available(), 3UZ)) << "the reconnected input reads the output's samples";
        expect(eq(inB.available(), 3UZ)) << "the input of the reconnected output reads its samples";
    };

    "an unconnected input reads nothing and takes primed samples"_test = [] {
        CountingResource     counted;
        DefaultResourceScope scope(&counted);
        PortIn<std::string>  in;

        expect(!nSamplesUntilNextTag(in).has_value());
        expect(eq(in.available(), 0UZ));
        expect(eq(counted.allocated, 0UZ)) << std::format("inspecting an unconnected input allocated {} bytes", counted.allocated);

        auto writer = in.buffer().streamBuffer.new_writer();
        {
            auto span = writer.tryReserve<SpanReleasePolicy::ProcessAll>(2UZ);
            std::ranges::fill(span, "primed"s);
            span.publish(2UZ);
        }
        expect(eq(in.available(), 2UZ)) << "the input reads samples written into its own ring";
    };
};
