#include <boost/ut.hpp>

#include <complex>
#include <expected>
#include <vector>

#include <format>
#include <gnuradio-4.0/DataSet.hpp>
#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/meta/formatter.hpp>

namespace gr::meta::test {

const boost::ut::suite<"Source Location formatter"> sourceLocationFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<std::source_location>"_test = [] {
        const auto loc = std::source_location::current();
        expect(!std::format("{:s}", loc).empty());
        expect(!std::format("{:t}", loc).empty());
        expect(!std::format("{:f}", loc).empty());
    };
};

const boost::ut::suite<"Pointer helper"> pointerHelper = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "gr::ptr<T*>"_test = [] {
        int  val = 42;
        auto str = gr::ptr(&val);
        expect(str.starts_with("0x")); // not deeply checked, just format
    };
};

const boost::ut::suite<"gr::join helper"> joinHelpers = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "gr::join<vector<int>>"_test = [] {
        std::vector<int> v{1, 2, 3};
        expect(eq("1, 2, 3"s, gr::join(v)));
    };

    "gr::format_join<vector<int>>"_test = [] {
        std::vector<int>   v{1, 2, 3};
        std::ostringstream oss;
        gr::format_join(std::ostream_iterator<char>(oss), v, "; ");
        expect(eq("1; 2; 3"s, oss.str()));
    };
};

const boost::ut::suite<"std::complex formatter"> complexFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::complex_literals;
    using namespace std::literals::string_literals;

    using C                                = std::complex<double>;
    "std::formatter<std::complex<T>>"_test = [] {
        expect(eq("(1+1i)"s, std::format("{}", C(1., +1.))));
        expect(eq("(1-1i)"s, std::format("{}", C(1., -1.))));
        expect(eq("1"s, std::format("{}", C(1., 0.))));
        expect(eq("(1.234+1.12346e+12i)"s, std::format("{}", C(1.234, 1123456789012))));
        expect(eq("(1+1i)"s, std::format("{:g}", C(1., +1.))));
        expect(eq("(1-1i)"s, std::format("{:g}", C(1., -1.))));
        expect(eq("1"s, std::format("{:g}", C(1., 0.))));
        expect(eq("(1.12346e+12+1.234i)"s, std::format("{:g}", C(1123456789012, 1.234))));
        expect(eq("1.12346e+12"s, std::format("{:g}", C(1123456789012, 0))));
        expect(eq("(1.234+1.12346e+12i)"s, std::format("{:g}", C(1.234, 1123456789012))));
        expect(eq("(1.12346E+12+1.234i)"s, std::format("{:G}", C(1123456789012, 1.234))));
        expect(eq("1.12346E+12"s, std::format("{:G}", C(1123456789012, 0))));
        expect(eq("(1.234+1.12346E+12i)"s, std::format("{:G}", C(1.234, 1123456789012))));

        expect(eq("(1.000000+1.000000i)"s, std::format("{:f}", C(1., +1.))));
        expect(eq("(1.000000-1.000000i)"s, std::format("{:f}", C(1., -1.))));
        expect(eq("1.000000"s, std::format("{:f}", C(1., 0.))));
        expect(eq("(1.000000+1.000000i)"s, std::format("{:F}", C(1., +1.))));
        expect(eq("(1.000000-1.000000i)"s, std::format("{:F}", C(1., -1.))));
        expect(eq("1.000000"s, std::format("{:F}", C(1., 0.))));

        expect(eq("(1.000000e+00+1.000000e+00i)"s, std::format("{:e}", C(1., +1.))));
        expect(eq("(1.000000e+00-1.000000e+00i)"s, std::format("{:e}", C(1., -1.))));
        expect(eq("1.000000e+00"s, std::format("{:e}", C(1., 0.))));
        expect(eq("(1.000000E+00+1.000000E+00i)"s, std::format("{:E}", C(1., +1.))));
        expect(eq("(1.000000E+00-1.000000E+00i)"s, std::format("{:E}", C(1., -1.))));
        expect(eq("1.000000E+00"s, std::format("{:E}", C(1., 0.))));
    };
};

const boost::ut::suite propertyMapFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<gr::property_map>"_test = [] {
        {
            gr::property_map pmInt{{"key0", 0}, {"key1", 1}, {"key2", 2}};
            // Ordering is not guaranteed, we want to test this:
            // expect(eq("{\"key2\": 2, \"key1\": 1, \"key0\": 0}"s, std::format("{}", pmInt)));
            auto formatted = std::format("{}", pmInt);
            expect(formatted.contains("\"key2\": 2"));
            expect(formatted.contains("\"key1\": 1"));
            expect(formatted.contains("\"key0\": 0"));
        }

        {
            gr::property_map pmFloat{{"key0", 0.01f}, {"key1", 1.01f}, {"key2", 2.01f}};
            // Ordering is not guaranteed, we want to test this:
            // expect(eq("{\"key2\": 2.010000, \"key1\": 1.010000, \"key0\": 0.010000}"s, std::format("{}", pmFloat)));
            auto formatted = std::format("{}", pmFloat);
            expect(formatted.contains("\"key2\": 2.010000"));
            expect(formatted.contains("\"key1\": 1.010000"));
            expect(formatted.contains("\"key0\": 0.010000"));
        }
    };
};

const boost::ut::suite vectorBoolFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<vector<bool>>"_test = [] {
        std::vector<bool> boolVector{true, false, true};
        expect(eq("[true, false, true]"s, std::format("{}", boolVector)));
        expect(eq("[true, false, true]"s, std::format("{:c}", boolVector)));
        expect(eq("[true false true]"s, std::format("{:s}", boolVector)));
    };
};

const boost::ut::suite<"expected formatter"> expectedFormatter = [] {
    using namespace boost::ut;
    using namespace std::string_literals;
    using Expected = std::expected<int, std::string>;

    auto value = std::format("{}", Expected(5));
    std::println("expected formatter test: {}", value);

    auto error = std::format("{}", Expected(std::unexpected("Error")));
    std::println("expected formatter test: {}", error);
    expect(eq(value, "<std::expected-value: 5>"s));
    expect(eq(error, "<std::unexpected: Error>"s));
};

const boost::ut::suite<"Range<T> formatter"> _rangeFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<Range<std::int32t>>"_test = [] {
        gr::Range<std::int32_t> range{-2, 2};
        expect(eq("[min: -2, max: 2]"s, std::format("{}", range)));
    };
};

const boost::ut::suite<"std::pair<,> formatter"> pairFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<std::pair<T1, T2>>"_test = [] {
        expect(eq("(42, test)"s, std::format("{}", std::pair{42, "test"s})));
        expect(eq("(3.14, 1.59)"s, std::format("{}", std::pair{3.14, 1.59})));
    };
};

const boost::ut::suite<"Formatable range/Collection formatter"> rangeFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<std::vector<int>>"_test = [] {
        std::vector<int> v{1, 2, 3};
        expect(eq("[1, 2, 3]"s, std::format("{}", v)));
    };
};

const boost::ut::suite<"std::exception formatter"> exceptionFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<std::exception>"_test = [] {
        std::runtime_error err("failure");
        expect(eq("failure"s, std::format("{}", err)));
    };
};

enum class Mode { A, B, C };

const boost::ut::suite enumFormatter = [] {
    using namespace boost::ut;
    using namespace std::literals::string_literals;

    "std::formatter<enum class>"_test = [] {
        expect(eq("A"s, std::format("{}", Mode::A)));
        expect(eq("     B"s, std::format("{:>6}", Mode::B)));
        expect(eq("42"s, std::format("{}", static_cast<Mode>(42)))); // fallback
    };
};

} // namespace gr::meta::test
