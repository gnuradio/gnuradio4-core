#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/SettingDeclaration.hpp>

// Each struct misuses PortCountFor in one way, which the build refuses.

template<typename TBlock>
bool declares() {
    return !gr::settings::detail::declarationTable<TBlock>().keys.empty();
}

#ifdef cf_PortCountFor_float
struct CountOnFloat {
    std::vector<gr::PortIn<float>> inputs{1UZ};
    struct Settings {
        gr::Annotated<float, gr::PortCountFor<"inputs">> n_inputs = 1.f;
        GR_MAKE_REFLECTABLE(Settings, n_inputs);
    } settings;
    GR_MAKE_REFLECTABLE(CountOnFloat, inputs, settings);
};
template bool declares<CountOnFloat>();
#endif

#ifdef cf_PortCountFor_no_collection
// `taps` is no dynamic port collection of the block
struct CountOfTaps {
    std::vector<gr::PortIn<float>> inputs{1UZ};
    struct Settings {
        std::vector<float>                                  taps{};
        gr::Annotated<gr::Size_t, gr::PortCountFor<"taps">> n_taps = 1U;
        GR_MAKE_REFLECTABLE(Settings, taps, n_taps);
    } settings;
    GR_MAKE_REFLECTABLE(CountOfTaps, inputs, settings);
};
template bool declares<CountOfTaps>();
#endif

#ifdef cf_PortCountFor_twice
struct CountedTwice {
    std::vector<gr::PortIn<float>> inputs{1UZ};
    struct Settings {
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">> n_inputs = 1U;
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">> n_more   = 1U;
        GR_MAKE_REFLECTABLE(Settings, n_inputs, n_more);
    } settings;
    GR_MAKE_REFLECTABLE(CountedTwice, inputs, settings);
};
template bool declares<CountedTwice>();
#endif

int main() { return 0; }
