#include <gnuradio-4.0/Block.hpp>

// A block that defines a member named settingsChanged, which fails to compile.
struct OlderHook : gr::Block<OlderHook> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(OlderHook, in, out, settings);

    [[nodiscard]] constexpr float processOne(float sample) const noexcept { return sample; }

    void settingsChanged(const gr::property_map& /*oldSettings*/, const gr::property_map& /*newSettings*/) {}
};

int main() {
    OlderHook block;
    return block.get().has_value() ? 0 : 1;
}
