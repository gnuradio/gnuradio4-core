#include <gnuradio-4.0/Block.hpp>

// A block whose check hook is not const.
struct MutableCheck : gr::Block<MutableCheck> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(MutableCheck, in, out, settings);

    [[nodiscard]] constexpr float processOne(float sample) const noexcept { return sample; }

    std::optional<gr::Refused> checkSettings(const Settings& /*s*/) { return {}; }
};

int main() {
    MutableCheck block;
    return block.get().has_value() ? 0 : 1;
}
