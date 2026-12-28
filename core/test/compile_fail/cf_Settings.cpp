#include <gnuradio-4.0/Block.hpp>

// Each block misdeclares a setting or a settings hook in one way, which the build refuses.

template<typename TBlock>
bool declares() {
    return !gr::settings::detail::declarationTable<TBlock>().keys.empty();
}

template<typename TBlock>
bool constructs() {
    TBlock block;
    return block.get().has_value();
}

#ifdef cf_Settings_base_name_const
// without Stride<> the base block's `stride` is const, and its name is reserved
struct OwnStride : gr::Block<OwnStride> {
    struct Settings {
        gr::Size_t stride = 1U;
        GR_MAKE_REFLECTABLE(Settings, stride);
    } settings;
    GR_MAKE_REFLECTABLE(OwnStride, settings);
};
template bool declares<OwnStride>();
#endif

#ifdef cf_Settings_direct_setting
struct Direct : gr::Block<Direct> {
    float gain = 1.f;
    GR_MAKE_REFLECTABLE(Direct, gain);
};
template bool declares<Direct>();
#endif

#ifdef cf_Settings_struct_check_without_member
// the check takes `Settings`, and the block lists no member of that type
struct UnlistedStruct : gr::Block<UnlistedStruct> {
    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(UnlistedStruct);

    std::optional<gr::Refused> checkSettings(const Settings& /*s*/) const { return {}; }
};
template bool constructs<UnlistedStruct>();
#endif

#ifdef cf_Settings_hook_without_settings
struct Untaken : gr::Block<Untaken> {
    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(Untaken, settings);

    void applySettings() {}
};
template bool constructs<Untaken>();
#endif

#ifdef cf_Settings_call_name_member
// the member `check` hides the block's settings call of that name
struct CheckFlag : gr::Block<CheckFlag> {
    bool check = false;
    GR_MAKE_REFLECTABLE(CheckFlag);
};
template bool constructs<CheckFlag>();
#endif

#ifdef cf_Settings_status_setting_name
struct SharedName : gr::Block<SharedName> {
    struct Settings {
        gr::Annotated<float> gain_db = 0.f;
        GR_MAKE_REFLECTABLE(Settings, gain_db);
    } settings;
    struct Status {
        double gain_db = 0.;
        GR_MAKE_REFLECTABLE(Status, gain_db);
    } status;
    GR_MAKE_REFLECTABLE(SharedName, settings, status);
};
template bool declares<SharedName>();
#endif

#ifdef cf_Settings_notification_level_member
struct OwnLevel : gr::Block<OwnLevel> {
    struct Settings {
        gr::Annotated<float> notification_level = 0.f;
        GR_MAKE_REFLECTABLE(Settings, notification_level);
    } settings;
    GR_MAKE_REFLECTABLE(OwnLevel, settings);
};
template bool declares<OwnLevel>();
#endif

#ifdef cf_Settings_list_leaves_out_member
// no host would see `offset`
struct UnlistedMember : gr::Block<UnlistedMember> {
    struct Settings {
        gr::Annotated<float> gain   = 1.f;
        float                offset = 0.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(UnlistedMember, settings);
};
template bool declares<UnlistedMember>();
#endif

#ifdef cf_Settings_older_hook
struct OlderHook : gr::Block<OlderHook> {
    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(OlderHook, settings);

    void settingsChanged(const gr::property_map& /*oldSettings*/, const gr::property_map& /*newSettings*/) {}
};
template bool constructs<OlderHook>();
#endif

#ifdef cf_Settings_mutable_check
// the check hook is not const
struct MutableCheck : gr::Block<MutableCheck> {
    struct Settings {
        float gain = 1.f;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(MutableCheck, settings);

    std::optional<gr::Refused> checkSettings(const Settings& /*s*/) { return {}; }
};
template bool constructs<MutableCheck>();
#endif

int main() { return 0; }
