#include <gnuradio-4.0/Block.hpp>

// A block whose struct Settings holds a member named like the scheduler's notification level.
struct OwnLevel : gr::Block<OwnLevel> {
    struct Settings {
        gr::Annotated<float> notification_level = 0.f;
        GR_MAKE_REFLECTABLE(Settings, notification_level);
    } settings;
    GR_MAKE_REFLECTABLE(OwnLevel, settings);
};

int main() { return gr::settings::detail::declarationTable<OwnLevel>().keys.empty() ? 1 : 0; }
