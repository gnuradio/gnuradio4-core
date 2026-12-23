#include <algorithm>
#include <cstddef>
#include <memory>
#include <print>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

/**
 * A program that keeps its scheduler in a global pointer. main() fills the pointer, so the memory resource of the stream
 * rings is made after it, and the graph releases its rings when the static objects are destroyed. The test is the
 * program's exit: an abort there fails it.
 */
namespace qa_graph_at_exit {

struct Ones : gr::Block<Ones> {
    gr::PortOut<float> out;
    std::size_t        _left = 100'000UZ;

    GR_MAKE_REFLECTABLE(Ones, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        const std::size_t n = std::min(output.size(), _left);
        std::ranges::fill_n(output.begin(), static_cast<std::ptrdiff_t>(n), 1.0f);
        output.publish(n);
        _left -= n;
        return _left == 0UZ ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

struct Count : gr::Block<Count> {
    gr::PortIn<float> in;
    std::size_t       _n = 0UZ;

    GR_MAKE_REFLECTABLE(Count, in);

    void processOne(float) { ++_n; }
};

static std::unique_ptr<gr::scheduler::Simple<>> globalScheduler;

} // namespace qa_graph_at_exit

int main() {
    using namespace qa_graph_at_exit;

    gr::Graph graph;
    auto&     source = graph.emplaceBlock<Ones>();
    auto&     sink   = graph.emplaceBlock<Count>();
    if (!graph.connect<"out", "in">(source, sink).has_value()) {
        std::println(stderr, "the blocks do not connect");
        return 1;
    }

    globalScheduler = std::make_unique<gr::scheduler::Simple<>>();
    if (!globalScheduler->exchange(std::move(graph)).has_value() || !globalScheduler->runAndWait().has_value()) {
        std::println(stderr, "the graph does not run");
        return 1;
    }
    if (sink._n != 100'000UZ) {
        std::println(stderr, "the sink received {} samples", sink._n);
        return 1;
    }
    return 0;
}
