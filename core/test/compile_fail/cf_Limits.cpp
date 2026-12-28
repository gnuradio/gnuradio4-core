#include <gnuradio-4.0/annotated.hpp>

#include <cstdint>

// Each setting misuses Limits in one way, which the build refuses.

enum class Taper { rectangular, hann, hamming };
enum class Mode { automatic, manual };

#ifdef cf_Limits_type_cannot_hold
// an 8-bit setting holds at most 255
gr::Annotated<std::uint8_t, gr::Limits<gr::Max<300>>> typeCannotHold = std::uint8_t{1};
#endif

#ifdef cf_Limits_short_form
// two numbers where Limits takes predicates
gr::Annotated<std::uint8_t, gr::Limits<0, 200>> shortForm = std::uint8_t{1};
#endif

#ifdef cf_Limits_two_lower_ends
gr::Annotated<int, gr::Limits<gr::Min<1>, gr::Over<0>>> twoLowerEnds = 1;
#endif

#ifdef cf_Limits_two_upper_ends
gr::Annotated<int, gr::Limits<gr::Max<9>, gr::Under<10>>> twoUpperEnds = 1;
#endif

#ifdef cf_Limits_ends_out_of_order
// equal ends of which one excludes its value: no value passes both
gr::Annotated<float, gr::Limits<gr::Over<1.f>, gr::Max<1.f>>> endsOutOfOrder = 1.f;
#endif

#ifdef cf_Limits_oneof_repeated
// 2 twice, once as an integer and once as a float
gr::Annotated<float, gr::Limits<gr::OneOf<1.f, 2, 2.f>>> oneOfRepeated = 1.f;
#endif

#ifdef cf_Limits_oneof_excluded
// OneOf lists 1, which Min<2> excludes
gr::Annotated<int, gr::Limits<gr::Min<2>, gr::OneOf<1, 2, 4>>> oneOfExcluded = 2;
#endif

#ifdef cf_Limits_enum_end
// an enumeration has no order a host may rely on
gr::Annotated<Taper, gr::Limits<gr::Min<1>>> enumEnd = Taper::hann;
#endif

#ifdef cf_Limits_enum_other_type
gr::Annotated<Taper, gr::Limits<gr::OneOf<Mode::manual>>> enumOtherType = Taper::hann;
#endif

int main() { return 0; }
