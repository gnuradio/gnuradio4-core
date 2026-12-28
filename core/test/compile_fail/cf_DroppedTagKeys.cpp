#include <gnuradio-4.0/Graph.hpp>

// Each block misuses DroppedTagKeys in one way, which the build refuses.

template<typename TBlock>
void emplace() {
    gr::Graph flow;
    std::ignore = flow.emplaceBlock<TBlock>();
}

#ifdef cf_DroppedTagKeys_twice
// two lists on one block: the block must name every dropped key in one list
struct TwoLists : gr::Block<TwoLists, gr::DroppedTagKeys<"freq_est">, gr::DroppedTagKeys<"phase_est">> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;
    GR_MAKE_REFLECTABLE(TwoLists, in, out);

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};
template void emplace<TwoLists>();
#endif

#ifdef cf_DroppedTagKeys_leading_colon
struct LeadingColon : gr::Block<LeadingColon, gr::DroppedTagKeys<":freq_est">> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;
    GR_MAKE_REFLECTABLE(LeadingColon, in, out);

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};
template void emplace<LeadingColon>();
#endif

int main() { return 0; }
