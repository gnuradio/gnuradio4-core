#include <gnuradio-4.0/Block.hpp>

// A block that declares a member named like one of the block's settings calls, which hides that call.
struct CheckFlag : gr::Block<CheckFlag> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;
    bool               check = false;
    GR_MAKE_REFLECTABLE(CheckFlag, in, out);

    [[nodiscard]] constexpr float processOne(float sample) const noexcept { return sample; }
};

int main() {
    CheckFlag block;
    return block.check ? 1 : 0;
}
