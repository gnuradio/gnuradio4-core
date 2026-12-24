#include <boost/ut.hpp>

#include <gnuradio-4.0/meta/formatter.hpp>

#include <gnuradio-4.0/Buffer.hpp>
#include <gnuradio-4.0/Graph.hpp>

#include <gnuradio-4.0/meta/utils.hpp>

using namespace std::string_literals;

template<typename T, T Scale, typename R = decltype(std::declval<T>() * std::declval<T>())>
class scale : public gr::Block<scale<T, Scale, R>> {
public:
    gr::PortIn<T>  original;
    gr::PortOut<R> scaled;

    GR_MAKE_REFLECTABLE(scale, original, scaled);

    template<gr::meta::t_or_simd<T> V>
    [[nodiscard]] constexpr auto processOne(V a) const noexcept {
        return a * Scale;
    }
};

template<typename T, T val, std::size_t count = 10UZ>
class repeater_source : public gr::Block<repeater_source<T, val>> {
public:
    gr::PortOut<T> value;
    std::size_t    _counter = 0;

    GR_MAKE_REFLECTABLE(repeater_source, value);

    T processOne() {
        _counter++;
        if (_counter >= count) {
            this->requestStop();
        }
        return val;
    }
};

static_assert(gr::BlockLike<repeater_source<int, 42>>);

// a block whose ports take their attributes from the test, for example a stream buffer type of their own
template<typename T, typename... PortAttributes>
class copy_block : public gr::Block<copy_block<T, PortAttributes...>> {
public:
    gr::PortIn<T, PortAttributes...>  in;
    gr::PortOut<T, PortAttributes...> out;

    GR_MAKE_REFLECTABLE(copy_block, in, out);

    [[nodiscard]] constexpr T processOne(T value) const noexcept { return value; }
};

const boost::ut::suite PortApiTests = [] {
    using namespace boost::ut;
    using namespace boost::ut::literals;
    using boost::ut::expect, boost::ut::eq, boost::ut::ge, boost::ut::nothrow, boost::ut::throws;
    using namespace gr;
    using namespace gr;

    "ConnectionApi - Port-level"_test = [] {
        gr::Graph flow;
        auto&     number = flow.emplaceBlock<repeater_source<int, 6>>();
        auto&     scaled = flow.emplaceBlock<scale<int, 2>>();

        expect(!number.value.isConnected());
        expect(!scaled.original.isConnected());
        expect(number.value.connect(scaled.original).has_value()) << "connect on a port-level-basis";
        expect(number.value.isConnected());
        expect(scaled.original.isConnected());

        expect(scaled.original.disconnect().has_value()) << "disconnect destination port";
        expect(!number.value.isConnected());
        expect(!scaled.original.isConnected());

        expect(number.value.connect(scaled.original).has_value()) << "reconnect on a port-level-basis";
        expect(number.value.isConnected());
        expect(scaled.original.isConnected());

        "disconnect source port"_test = [&number, &scaled] {
            expect(number.value.disconnect().has_value()) << "disconnect source port";
            expect(!number.value.isConnected());
            expect(!scaled.original.isConnected());
        };

        std::println("after final test");
    };

    "ConnectionApi - buffer types"_test = [] {
        // an input reads its output's buffer, and both use one stream buffer type. An input naming a type other than
        // the default takes an output of the same type, a copy block for example
        using MultiProducerBuffer = StreamBufferType<CircularBuffer<int, std::dynamic_extent, ProducerType::Multi>>;
        gr::Graph flow;
        auto&     plain  = flow.emplaceBlock<copy_block<int>>();
        auto&     multi1 = flow.emplaceBlock<copy_block<int, MultiProducerBuffer>>();
        auto&     multi2 = flow.emplaceBlock<copy_block<int, MultiProducerBuffer>>();

        DynamicPort plainOut(plain.out, DynamicPort::non_owned_reference_tag{});
        DynamicPort multi1Out(multi1.out, DynamicPort::non_owned_reference_tag{});
        DynamicPort multi2In(multi2.in, DynamicPort::non_owned_reference_tag{});

        const auto refused = plainOut.connect(multi2In);
        expect(!refused.has_value()) << "an output and an input of different stream buffer types";
        if (!refused.has_value()) {
            std::println("refused as expected: {}", refused.error().message);
        }
        expect(!multi2In.isConnected());

        expect(multi1Out.connect(multi2In).has_value()) << "an output and an input of the same stream buffer type";
        expect(multi2In.isConnected());
    };
};
