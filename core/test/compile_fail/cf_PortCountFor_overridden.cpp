#include <gnuradio-4.0/Block.hpp>

// The setting sizes the member inputs, but the override gives that name to
// a different collection. Graph edge checks must address the resized member.
struct SwappedCollections : gr::Block<SwappedCollections> {
    std::vector<gr::PortIn<float>> inputs;
    std::vector<gr::PortIn<float>> other;
    struct Settings {
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">> count = 1U;
        GR_MAKE_REFLECTABLE(Settings, count);
    } settings;

    static constexpr auto offset = gr::refl::data_member_count<gr::Block<SwappedCollections>>;
    using OverridePortList = gr::meta::typelist<
        gr::PortIn<float>::make_port_descriptor<"other", gr::detail::DynamicPortCollection, 0, offset>,
        gr::PortIn<float>::make_port_descriptor<"inputs", gr::detail::DynamicPortCollection, 0, offset + 1>>;
    GR_MAKE_REFLECTABLE(SwappedCollections, inputs, other, settings);
};

int main() { return SwappedCollections::typeDeclarations().empty() ? 1 : 0; }
