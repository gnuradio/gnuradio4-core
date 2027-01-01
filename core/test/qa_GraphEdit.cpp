#include <boost/ut.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/CircularBuffer.hpp>
#include <gnuradio-4.0/ComputeDomain.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Graph_yaml_importer.hpp>
#include <gnuradio-4.0/Message.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

namespace qa_edit {

struct Tunable : gr::Block<Tunable> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<float> gain = 1.0f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(Tunable, in, out, settings);

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.gain; }
};

// a gain the block takes between 0 and 1
struct LimitedGain : gr::Block<LimitedGain> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<float, gr::Limits<gr::Min<0.f>, gr::Max<1.f>>> gain = 0.5f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(LimitedGain, in, out, settings);

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.gain; }
};

struct Source : gr::Block<Source> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(Source, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct CountingSource : gr::Block<CountingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(CountingSource, out);

    static constexpr std::size_t kSamples = 4096UZ;

    std::size_t _nProduced = 0UZ;

    float processOne() {
        if (++_nProduced >= kSamples) {
            this->requestStop();
        }
        return 1.0f;
    }
};

struct Sink : gr::Block<Sink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(Sink, in);

    std::size_t _nReceived = 0UZ;

    void processOne(float) { _nReceived++; }
};

// a source and a sink whose ports are in the GPU domain
struct DeviceSource : gr::Block<DeviceSource> {
    gr::PortOut<float, gr::GPU> out;

    GR_MAKE_REFLECTABLE(DeviceSource, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 1.0f; }
};

struct DeviceSink : gr::Block<DeviceSink> {
    gr::PortIn<float, gr::GPU> in;

    GR_MAKE_REFLECTABLE(DeviceSink, in);

    void processOne(float) {}
};

// one connected and one deliberately unconnected optional output
struct DualSource : gr::Block<DualSource> {
    gr::PortOut<float>               out;
    gr::PortOut<float, gr::Optional> monitor;

    GR_MAKE_REFLECTABLE(DualSource, out, monitor);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan, gr::OutputSpanLike auto& monitorSpan) {
        outSpan.publish(0UZ);
        monitorSpan.publish(0UZ);
        return gr::work::Status::DONE;
    }
};

// an edge sixteen times the default buffer of a port, and a run of four such buffers
constexpr std::size_t kWideEdgeSize   = 16UZ * gr::PortOut<float>::kDefaultBufferSize;
constexpr std::size_t kWideRunSamples = 4UZ * kWideEdgeSize;

// emits kWideRunSamples samples, as many per call as its output takes, and then reports DONE
struct WideRunSource : gr::Block<WideRunSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(WideRunSource, out);

    std::size_t _nProduced = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t n = std::min(outSpan.size(), kWideRunSamples - _nProduced);
        std::ranges::fill_n(outSpan.begin(), static_cast<std::ptrdiff_t>(n), 1.0f);
        outSpan.publish(n);
        _nProduced += n;
        return _nProduced == kWideRunSamples ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

// a stage whose only stream outputs are two optional ones, beside a message output. It takes every input sample it is
// given, copies to both outputs what their spans hold, counts the calls whose output spans were shorter than the input
// span and keeps the size of the largest input span
struct OptionalOutputsStage : gr::Block<OptionalOutputsStage> {
    gr::PortIn<float>                in;
    gr::PortOut<float, gr::Optional> monitor;
    gr::PortOut<float, gr::Optional> trace;
    gr::MsgPortOut                   events;

    GR_MAKE_REFLECTABLE(OptionalOutputsStage, in, monitor, trace, events);

    std::size_t _nConsumed   = 0UZ;
    std::size_t _nPublished  = 0UZ;
    std::size_t _nShortCalls = 0UZ;
    std::size_t _largestIn   = 0UZ;

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& monitorSpan, gr::OutputSpanLike auto& traceSpan) {
        _largestIn          = std::max(_largestIn, inSpan.size());
        const std::size_t n = std::min({inSpan.size(), monitorSpan.size(), traceSpan.size()});
        if (n < inSpan.size()) {
            ++_nShortCalls;
        }
        std::ranges::copy_n(inSpan.begin(), static_cast<std::ptrdiff_t>(n), monitorSpan.begin());
        std::ranges::copy_n(inSpan.begin(), static_cast<std::ptrdiff_t>(n), traceSpan.begin());
        monitorSpan.publish(n);
        traceSpan.publish(n);
        _nConsumed += inSpan.size();
        _nPublished += n;
        return gr::work::Status::OK;
    }
};

constexpr gr::Size_t kOptionalInterpolation = 4U;

// writes each input sample kOptionalInterpolation times to its only output, an optional one
struct OptionalOutputInterpolator : gr::Block<OptionalOutputInterpolator, gr::Resampling<1U, kOptionalInterpolation, true>> {
    gr::PortIn<float>                in;
    gr::PortOut<float, gr::Optional> monitor;

    GR_MAKE_REFLECTABLE(OptionalOutputInterpolator, in, monitor);

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& monitorSpan) {
        for (std::size_t i = 0UZ; i < inSpan.size(); ++i) {
            std::ranges::fill_n(monitorSpan.begin() + static_cast<std::ptrdiff_t>(i * kOptionalInterpolation), kOptionalInterpolation, inSpan[i]);
        }
        monitorSpan.publish(inSpan.size() * kOptionalInterpolation);
        return gr::work::Status::OK;
    }
};

// resolvable only through a test-local registry, never the global one, so a lookup that
// succeeds proves which loader served it
struct LoaderCanary : gr::Block<LoaderCanary> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(LoaderCanary, out);

    [[nodiscard]] constexpr float processOne() const noexcept { return 0.0f; }
};

using TestScheduler = gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded>;

// ends its stream at its first call
struct EndingSource : gr::Block<EndingSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndingSource, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return gr::work::Status::DONE;
    }
};

constexpr std::string_view kLateFault = "the late source failed";

// reports kLateFault on its 50th call and ends its stream on its 300th
struct LateErrorSource : gr::Block<LateErrorSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(LateErrorSource, out);

    static constexpr std::size_t kCallsToError = 50UZ;
    static constexpr std::size_t kCallsToEnd   = 300UZ;

    std::size_t _nCalls = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (++_nCalls == kCallsToError) {
            this->emitErrorMessage("processBulk", kLateFault);
        }
        outSpan.publish(0UZ);
        return _nCalls >= kCallsToEnd ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

// a source with a mandatory and an optional stream output, both fed with ones, and a message output
struct EventSource : gr::Block<EventSource> {
    gr::PortOut<float>               out;
    gr::PortOut<float, gr::Optional> monitor;
    gr::MsgPortOut                   cmd;

    GR_MAKE_REFLECTABLE(EventSource, out, monitor, cmd);

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan, gr::OutputSpanLike auto& monitorSpan) {
        std::ranges::fill(outSpan, 1.0f);
        outSpan.publish(outSpan.size());
        std::ranges::fill(monitorSpan, 1.0f);
        monitorSpan.publish(monitorSpan.size());
        return gr::work::Status::OK;
    }
};

// counts the samples it takes and keeps the value of the last one, for a thread that watches the run. Its message input
// takes message edges
struct WatchedSink : gr::Block<WatchedSink> {
    gr::PortIn<float> in;
    gr::MsgPortIn     cmd;

    GR_MAKE_REFLECTABLE(WatchedSink, in, cmd);

    std::atomic<std::size_t> _nReceived{0UZ};
    std::atomic<float>       _last{0.0f};

    void processOne(float value) {
        _last.store(value);
        _nReceived.fetch_add(1UZ);
    }
};

// a source of its level
struct LevelSource : gr::Block<LevelSource> {
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<float> level = 1.0f;

        GR_MAKE_REFLECTABLE(Settings, level);
    } settings;

    GR_MAKE_REFLECTABLE(LevelSource, out, settings);

    [[nodiscard]] float processOne() const noexcept { return settings.level; }
};

// passes kPassed samples and then requests its own stop
struct EndingStage : gr::Block<EndingStage> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndingStage, in, out);

    static constexpr std::size_t kPassed = 64UZ;

    std::size_t _nPassed = 0UZ;

    [[nodiscard]] float processOne(float value) {
        if (++_nPassed >= kPassed) {
            this->requestStop();
        }
        return value;
    }
};

// publishes kSamples ones in every run, with a tag at each index of kTagged, and then nothing, without ending its stream
struct HeldSource : gr::Block<HeldSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HeldSource, out);

    static constexpr std::size_t kSamples = 64UZ;
    static constexpr std::array  kTagged{8UZ, 24UZ, 40UZ};

    std::atomic<std::size_t> _nPublished{0UZ};

    void start() { _nPublished.store(0UZ); }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t first    = _nPublished.load();
        const std::size_t nPublish = std::min(outSpan.size(), kSamples - first);
        for (const std::size_t index : kTagged) {
            if (index >= first && index < first + nPublish) {
                outSpan.publishTag(gr::property_map{{"id", static_cast<gr::Size_t>(index)}}, index - first);
            }
        }
        std::ranges::fill_n(outSpan.begin(), static_cast<std::ptrdiff_t>(nPublish), 1.0f);
        outSpan.publish(nPublish);
        _nPublished.fetch_add(nPublish);
        return gr::work::Status::OK;
    }
};

// passes its first kPassed samples and keeps every later one at its input
struct HoldingStage : gr::Block<HoldingStage> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(HoldingStage, in, out);

    static constexpr std::size_t kPassed = 16UZ;

    std::atomic<std::size_t> _nPassed{0UZ};

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        const std::size_t nPass = std::min({inSpan.size(), outSpan.size(), kPassed - _nPassed.load()});
        std::ranges::copy_n(inSpan.begin(), static_cast<std::ptrdiff_t>(nPass), outSpan.begin());
        std::ignore = inSpan.consume(nPass);
        outSpan.publish(nPass);
        _nPassed.fetch_add(nPass);
        return gr::work::Status::OK;
    }
};

// takes no sample until it is released, then counts and sums every sample and keeps each tag id with its sample index
struct HeldSink : gr::Block<HeldSink> {
    gr::PortIn<float> in;

    GR_MAKE_REFLECTABLE(HeldSink, in);

    std::atomic<bool>                                _released{false};
    std::atomic<std::size_t>                         _nReceived{0UZ};
    float                                            _sum = 0.0f;
    std::vector<std::pair<std::size_t, std::size_t>> _tags; // sample index, id

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan) {
        const std::size_t nTake = _released.load() ? inSpan.size() : 0UZ;
        for (const auto& [relIndex, map] : inSpan.tags(nTake)) {
            if (const auto id = map.get().find("id"); id != map.get().end()) {
                _tags.emplace_back(_nReceived.load() + static_cast<std::size_t>(relIndex), id->second.value_or(gr::Size_t{0U}));
            }
        }
        _sum        = std::accumulate(inSpan.begin(), inSpan.begin() + static_cast<std::ptrdiff_t>(nTake), _sum);
        std::ignore = inSpan.consume(nTake);
        _nReceived.fetch_add(nTake);
        return gr::work::Status::OK;
    }
};

// ends its stream at its first call. Its start() throws from the second start on
struct OneRunSource : gr::Block<OneRunSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(OneRunSource, out);

    std::size_t _nStarts = 0UZ;

    void start() {
        if (++_nStarts > 1UZ) {
            throw gr::exception("the source starts once");
        }
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return gr::work::Status::DONE;
    }
};

// passes its input to its output. Its start() always throws
struct NeverStartingStage : gr::Block<NeverStartingStage> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(NeverStartingStage, in, out);

    void start() { throw gr::exception("the stage never starts"); }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

// publishes nothing until its gate opens, then kSamples samples, and then nothing, without ending its stream
struct GatedSource : gr::Block<GatedSource> {
    gr::PortOut<float> out;

    GR_MAKE_REFLECTABLE(GatedSource, out);

    static constexpr std::size_t kSamples = 1024UZ;

    std::atomic<bool> _open{false};
    std::size_t       _nPublished = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t nPublish = _open.load() ? std::min(outSpan.size(), kSamples - _nPublished) : 0UZ;
        std::ranges::fill_n(outSpan.begin(), static_cast<std::ptrdiff_t>(nPublish), 1.0f);
        outSpan.publish(nPublish);
        _nPublished += nPublish;
        return gr::work::Status::OK;
    }
};

void registerTestBlocks() {
    static const bool registered = [] {
        std::ignore = gr::globalBlockRegistry().insert<Tunable>();
        std::ignore = gr::globalBlockRegistry().insert<LimitedGain>();
        std::ignore = gr::globalBlockRegistry().insert<Source>();
        std::ignore = gr::globalBlockRegistry().insert<Sink>();
        std::ignore = gr::globalBlockRegistry().insert<DeviceSink>();
        std::ignore = gr::globalBlockRegistry().insert<NeverStartingStage>();
        return true;
    }();
    std::ignore = registered;
}

constexpr std::string_view kTwoThreads = "qa_edit_two_threads";

// registers a new pool of two threads under kTwoThreads. A multi-threaded run on it has two job lists
std::shared_ptr<gr::thread_pool::ThreadPoolWrapper> makePoolOfTwoThreads() {
    auto pool = std::make_shared<gr::thread_pool::ThreadPoolWrapper>(std::make_unique<gr::thread_pool::BasicThreadPool>(kTwoThreads, gr::thread_pool::TaskType::CPU_BOUND, 2U, 2U), "CPU");
    gr::thread_pool::Manager::instance().replacePool(std::string(kTwoThreads), pool);
    return pool;
}

// formats a port as the edge formatter prints it; the '/' keeps one block name from matching inside a longer one
[[nodiscard]] std::string portOf(std::string_view blockName, std::string_view port) { return std::format("{}/{}", blockName, port); }

template<typename TPredicate>
[[nodiscard]] bool awaitCondition(TPredicate satisfied) {
    for (std::size_t i = 0UZ; i < 3000UZ; ++i) {
        if (satisfied()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return satisfied();
}

// true once the sink takes a sample after the call
[[nodiscard]] bool receivesMore(const WatchedSink& sink) {
    const std::size_t before = sink._nReceived.load();
    return awaitCondition([&sink, before] { return sink._nReceived.load() > before; });
}

[[nodiscard]] std::shared_ptr<gr::BlockModel> blockModel(const gr::Graph& graph, std::string_view uniqueName) {
    const auto block = std::ranges::find_if(graph.blocks(), [uniqueName](const std::shared_ptr<gr::BlockModel>& candidate) { return candidate->uniqueName() == uniqueName; });
    return block == graph.blocks().end() ? nullptr : *block;
}

// the unique names of the graph's blocks in insertion order, comma separated
[[nodiscard]] std::string blockNames(const gr::Graph& graph) {
    std::string names;
    for (const std::shared_ptr<gr::BlockModel>& block : graph.blocks()) {
        names += std::format("{}{}", names.empty() ? "" : ", ", block->uniqueName());
    }
    return names;
}

// the two blocks of each listed edge, comma separated
[[nodiscard]] std::string edgeNames(const gr::Graph& graph) {
    std::string names;
    for (const gr::Edge& edge : graph.edges()) {
        names += std::format("{}{} -> {}", names.empty() ? "" : ", ", edge.sourceBlock()->uniqueName(), edge.destinationBlock()->uniqueName());
    }
    return names;
}

struct CountingResource : std::pmr::memory_resource {
    std::size_t nAllocations = 0UZ;

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        ++nAllocations;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override { std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment); }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

// a compute-domain provider whose resource outlives every buffer bound to it
std::pmr::memory_resource* domainResource(const gr::ComputeDomain&, void*) {
    static CountingResource resource;
    return &resource;
}

// the data of a RemoveEdge request for the edge from the source's "out" to the destination's "in"
[[nodiscard]] gr::property_map removeEdgeRequest(std::string_view sourceBlock, std::string_view destinationBlock) {
    using namespace gr::serialization_fields;
    return {{std::pmr::string(EDGE_SOURCE_BLOCK), std::string(sourceBlock)}, {std::pmr::string(EDGE_SOURCE_PORT), std::string("out")}, //
        {std::pmr::string(EDGE_DESTINATION_BLOCK), std::string(destinationBlock)}, {std::pmr::string(EDGE_DESTINATION_PORT), std::string("in")}};
}

// the data of an EmplaceEdge request
[[nodiscard]] gr::property_map edgeRequest(std::string_view sourceBlock, std::string_view destinationBlock, gr::pmt::Value weight = std::int32_t{0}, std::string_view sourcePort = "out", std::string_view destinationPort = "in") {
    using namespace gr::serialization_fields;
    return {{std::pmr::string(EDGE_SOURCE_BLOCK), std::string(sourceBlock)}, {std::pmr::string(EDGE_SOURCE_PORT), std::string(sourcePort)}, //
        {std::pmr::string(EDGE_DESTINATION_BLOCK), std::string(destinationBlock)}, {std::pmr::string(EDGE_DESTINATION_PORT), std::string(destinationPort)}, {std::pmr::string(EDGE_MIN_BUFFER_SIZE), gr::undefined_Size}, {std::pmr::string(EDGE_WEIGHT), std::move(weight)}, {std::pmr::string(EDGE_NAME), std::string("requested")}};
}

// the unique names that a reply lists under the key, sorted, empty when the reply lacks the list
[[nodiscard]] std::vector<std::string> listedNames(const gr::property_map& reply, std::string_view key) {
    std::vector<std::string> names;
    if (const auto it = reply.find(std::pmr::string(key)); it != reply.end()) {
        if (const auto* list = it->second.get_if<gr::Tensor<gr::pmt::Value>>(); list != nullptr) {
            for (std::size_t i = 0UZ; i < list->size(); ++i) {
                names.push_back((*list)[i].value_or(std::string()));
            }
        }
    }
    std::ranges::sort(names);
    return names;
}

[[nodiscard]] std::vector<std::string> sorted(std::vector<std::string> names) {
    std::ranges::sort(names);
    return names;
}

// the reason that a reply gives for the refused restart of the block, empty when it lists none
[[nodiscard]] std::string refusedRestart(const gr::property_map& reply, std::string_view uniqueName) {
    const auto  entry   = reply.find("refusedRestarts");
    const auto* refused = entry != reply.end() ? entry->second.get_if<gr::property_map>() : nullptr;
    if (refused == nullptr) {
        return {};
    }
    const auto reason = refused->find(std::pmr::string(uniqueName));
    return reason != refused->end() ? reason->second.value_or(std::string()) : std::string();
}

[[nodiscard]] std::string uniqueNameIn(const gr::property_map& reply) {
    const auto it = reply.find(std::pmr::string(gr::serialization_fields::BLOCK_UNIQUE_NAME));
    return it != reply.end() ? it->second.value_or(std::string()) : std::string();
}

// A scheduler that holds a graph, and a program that sends it requests and reads the replies. run() runs the graph on a
// thread of its own. While no such thread runs, the program's thread handles the requests
template<typename TScheduler>
struct EditSession {
    TScheduler               scheduler;
    gr::MsgPortOut           toScheduler;
    gr::MsgPortIn            fromScheduler;
    std::vector<gr::Message> received;
    std::vector<std::string> requests; // the line and the endpoint of each request
    std::thread              runner;

    explicit EditSession(gr::Graph&& flow, gr::property_map settings = {}) : scheduler(std::move(settings)) {
        using namespace boost::ut;
        expect(scheduler.exchange(std::move(flow)).has_value()) << fatal;
        expect(toScheduler.connect(scheduler.msgIn).has_value()) << fatal;
        expect(scheduler.msgOut.connect(fromScheduler).has_value()) << fatal;
    }

    EditSession(const EditSession&)            = delete;
    EditSession& operator=(const EditSession&) = delete;

    ~EditSession() { stop(); }

    void run() {
        runner = std::thread([this] { std::ignore = scheduler.runAndWait(); });
        boost::ut::expect(awaitCondition([this] { return scheduler.state() == gr::lifecycle::State::RUNNING; })) << "the graph does not run" << boost::ut::fatal;
    }

    void stop() {
        if (runner.joinable()) {
            std::ignore = scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP);
            runner.join();
        }
    }

    void receive() {
        auto messages = fromScheduler.streamReader().get();
        received.insert(received.end(), messages.begin(), messages.end());
        std::ignore = messages.consume(messages.size());
    }

    // sends a request to the named block, the scheduler by default, and returns the first message with the request's id
    [[nodiscard]] gr::Message ask(std::string_view endpoint, gr::property_map data, gr::message::Command cmd = gr::message::Command::Set, std::string_view block = {}, std::source_location location = std::source_location::current()) {
        const std::string id = std::format("request {}", requests.size());
        requests.push_back(std::format("line {}: {}", location.line(), endpoint));
        const std::string to = block.empty() ? std::string(scheduler.unique_name) : std::string(block);
        if (cmd == gr::message::Command::Get) {
            gr::sendMessage<gr::message::Command::Get>(toScheduler, to, endpoint, std::move(data), id);
        } else {
            gr::sendMessage<gr::message::Command::Set>(toScheduler, to, endpoint, std::move(data), id);
        }
        if (!runner.joinable()) {
            scheduler.processScheduledMessages();
        }
        auto reply  = received.end();
        std::ignore = awaitCondition([this, &id, &reply] {
            receive();
            reply = std::ranges::find(received, id, &gr::Message::clientRequestID);
            return reply != received.end();
        });
        boost::ut::expect(reply != received.end()) << std::format("line {}: no reply to {} with its id", location.line(), endpoint) << boost::ut::fatal;
        return *reply;
    }

    // the answer to an edit, which is Final and comes under replyEndpoint
    [[nodiscard]] std::expected<gr::property_map, gr::Error> edit(std::string_view endpoint, std::string_view replyEndpoint, gr::property_map data, gr::message::Command cmd = gr::message::Command::Set, std::source_location location = std::source_location::current()) {
        gr::Message reply = ask(endpoint, std::move(data), cmd, {}, location);
        boost::ut::expect(reply.cmd == gr::message::Command::Final) << std::format("line {}: the reply to {} is not Final", location.line(), endpoint);
        boost::ut::expect(boost::ut::eq(reply.endpoint, std::string(replyEndpoint))) << std::format("line {}: the reply to {} has another endpoint", location.line(), endpoint);
        return std::move(reply.data);
    }

    gr::property_map accept(std::string_view endpoint, std::string_view replyEndpoint, gr::property_map data, std::source_location location = std::source_location::current()) {
        const auto reply = edit(endpoint, replyEndpoint, std::move(data), gr::message::Command::Set, location);
        boost::ut::expect(reply.has_value()) << std::format("line {}: {} is refused: {}", location.line(), endpoint, reply.has_value() ? std::string() : reply.error().message) << boost::ut::fatal;
        return *reply;
    }

    // the reason of a refusal, which leaves the blocks and the edges of the graph as they were
    std::string refuse(std::string_view endpoint, std::string_view replyEndpoint, gr::property_map data, std::source_location location = std::source_location::current()) {
        const std::string blocksBefore = blockNames(scheduler.graph());
        const std::string edgesBefore  = edgeNames(scheduler.graph());
        const auto        reply        = edit(endpoint, replyEndpoint, std::move(data), gr::message::Command::Set, location);
        boost::ut::expect(!reply.has_value()) << std::format("line {}: {} is accepted", location.line(), endpoint);
        boost::ut::expect(boost::ut::eq(blockNames(scheduler.graph()), blocksBefore)) << std::format("line {}: the refused edit changed the blocks", location.line());
        boost::ut::expect(boost::ut::eq(edgeNames(scheduler.graph()), edgesBefore)) << std::format("line {}: the refused edit changed the edges", location.line());
        return reply.has_value() ? std::string() : reply.error().message;
    }

    // reads what the scheduler has sent since and compares the count of replies with the count of requests
    void expectOneReplyEach() {
        receive();
        for (std::size_t i = 0UZ; i < requests.size(); ++i) {
            boost::ut::expect(boost::ut::eq(std::ranges::count(received, std::format("request {}", i), &gr::Message::clientRequestID), std::ptrdiff_t{1})) << requests[i] << "has another number of replies";
        }
    }
};

} // namespace qa_edit

const boost::ut::suite<"graph editing"> graphEditTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // emplacement by name resolves the type through the registry

    "a subgraph emplaced by name inherits its parent's plugin loader"_test = [] {
        gr::BlockRegistry     localRegistry;
        gr::SchedulerRegistry localSchedulers;
        std::ignore = localRegistry.insert<qa_edit::LoaderCanary>();
        gr::PluginLoader localLoader(localRegistry, localSchedulers, {});

        const std::string canaryType{gr::meta::type_name<qa_edit::LoaderCanary>()};
        expect(gr::globalPluginLoader().instantiate(canaryType) == nullptr) << "the canary resolves globally, so this test cannot discriminate the loaders";

        gr::Graph  flow(localLoader);
        const auto wrapped = flow.emplaceBlock("gr::Graph", {{"name", std::string("inner")}});
        expect(fatal(wrapped.has_value()));
        expect(eq(std::string{(*wrapped)->name()}, std::string{"inner"})) << "the emplaced subgraph dropped its settings";

        gr::Graph* inner = (*wrapped)->graph();
        expect(fatal(inner != nullptr));
        expect(inner->emplaceBlock(canaryType, {}).has_value()) << "a type the parent's loader resolves must resolve inside the subgraph";

        auto& toReplace = flow.emplaceBlock<qa_edit::Source>();
        expect(flow.replaceBlock(toReplace.unique_name, canaryType, {}).has_value()) << "replaceBlock must consult the graph's own loader";
    };

    "a block emplaced by name with a setting it does not declare stays out of the graph"_test = [] {
        qa_edit::registerTestBlocks();
        const std::string tunableType{gr::meta::type_name<qa_edit::Tunable>()};

        gr::Graph flow;
        std::ignore                     = flow.emplaceBlock<qa_edit::Source>();
        const std::size_t nBlocksBefore = flow.blocks().size();
        const std::string namesBefore   = qa_edit::blockNames(flow);

        const auto refused = flow.emplaceBlock(tunableType, {{"gian", 2.0f}});
        expect(fatal(!refused.has_value())) << "a setting the block does not declare was accepted";
        expect(refused.error().message.contains("gian")) << "the error must name the setting, got: " << refused.error().message;
        expect(eq(flow.blocks().size(), nBlocksBefore)) << "the refused block stayed in the graph";
        expect(eq(qa_edit::blockNames(flow), namesBefore)) << "the graph holds other blocks after the refusal";

        const auto accepted = flow.emplaceBlock(tunableType, {{"gain", 2.0f}});
        expect(fatal(accepted.has_value())) << "a block with settings it declares was refused";
        expect(eq(flow.blocks().size(), nBlocksBefore + 1UZ)) << "a block with settings it declares must join the graph";
        const std::expected<float, gr::settings::Rejected> gain = (*accepted)->get<float>("gain");
        expect(fatal(gain.has_value())) << "the accepted block reports no gain setting";
        expect(eq(gain.value_or(0.0f), 2.0f)) << "the accepted block must apply its settings";
    };
#endif

#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // replacement by name resolves the type through the registry
    "a block whose input span is held is not replaced"_test = [] {
        constexpr std::size_t kQueued = 5UZ;
        qa_edit::registerTestBlocks();

        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::Source>();
        auto&     stage  = flow.emplaceBlock<qa_edit::Tunable>();
        expect(flow.connect<"out", "in">(source, stage).has_value());
        expect(fatal(flow.connectPendingEdges())) << "the graph did not connect";
        {
            auto written = source.out.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(kQueued);
            std::ranges::fill(written, 1.0f);
        }

        const auto held = stage.in.streamReader().get<gr::SpanReleasePolicy::ProcessNone>(kQueued);
        expect(!flow.replaceBlock(stage.unique_name, gr::meta::type_name<qa_edit::Tunable>(), {}).has_value()) << "the block was replaced under its held span";
        expect(eq(flow.edges()[0UZ].destinationBlock()->uniqueName(), std::string_view(stage.unique_name))) << "a refused replacement repointed the edge";
        expect(eq(stage.in.streamReader().available(), kQueued)) << "a refused replacement moved the queued samples";
    };
#endif

    "an exported output with interior consumers feeds both sides of the boundary"_test = [] {
        gr::Graph flow;
        auto      wrapper   = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto&     inner     = *wrapper->graph();
        auto&     producer  = inner.emplaceBlock<qa_edit::CountingSource>();
        auto&     innerSink = inner.emplaceBlock<qa_edit::Sink>();
        expect(inner.connect<"out", "in">(producer, innerSink).has_value());

        const std::shared_ptr<gr::BlockModel>& subgraph = flow.addBlock(wrapper);
        expect(wrapper->exportPort(true, producer.unique_name, gr::PortDirection::OUTPUT, "out", "out").has_value());
        std::ignore = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect(subgraph, gr::PortDefinition{"out"}, flow.blocks()[1], gr::PortDefinition{"in"}).has_value());

        expect(flow.edges()[0].hasSameSourcePort(inner.edges()[0])) << "the exported alias and the interior edge reference the same port and must compare equal";

        // the wiring order a scheduler uses: the top-level graph's edges, then the subgraph's
        expect(flow.connectPendingEdges());
        expect(inner.connectPendingEdges());

        expect(eq(producer.out.nReaders(), 2UZ)) << "the boundary split the fan-out across two buffers, so one consumer starves";
    };

    "an edge from an exported output reports its port's readers after later exports grow the subgraph's port list"_test = [] {
        gr::Graph                             flow;
        auto                                  wrapper  = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto&                                 inner    = *wrapper->graph();
        auto&                                 producer = inner.emplaceBlock<qa_edit::Source>();
        const std::shared_ptr<gr::BlockModel> subgraph = flow.addBlock(wrapper);
        expect(fatal(wrapper->exportPort(true, producer.unique_name, gr::PortDirection::OUTPUT, "out", "first").has_value()));
        std::ignore = flow.emplaceBlock<qa_edit::Sink>();
        expect(fatal(flow.connect(subgraph, gr::PortDefinition{"first"}, flow.blocks()[1], gr::PortDefinition{"in"}).has_value()));
        expect(fatal(flow.connectPendingEdges()));

        for (std::size_t i = 1UZ; i <= 16UZ; ++i) {
            auto& later = inner.emplaceBlock<qa_edit::Source>();
            expect(fatal(wrapper->exportPort(true, later.unique_name, gr::PortDirection::OUTPUT, "out", std::format("later{}", i)).has_value()));
        }
        expect(eq(flow.edges()[0].nReaders(), 1UZ)) << "the edge reports the one reader of its own port";
    };

    "an unconnected optional output is sized with its connected sibling"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::DualSource>();
        auto&     sink   = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        expect(flow.connectPendingEdges());
        expect(eq(source.monitor.bufferSize(), source.out.bufferSize())) << "a span request past the default capacity returns empty with nothing signaled";
    };

    "a block whose only stream outputs are unconnected optional ones takes chunks of its whole input edge"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::WideRunSource>();
        auto&     stage  = flow.emplaceBlock<qa_edit::OptionalOutputsStage>();
        auto&     sink   = flow.emplaceBlock<qa_edit::WatchedSink>();
        expect(flow.connect<"out", "in">(source, stage, gr::EdgeParameters{.minBufferSize = qa_edit::kWideEdgeSize}).has_value());
        expect(flow.connect<"out", "in">(source, sink, gr::EdgeParameters{.minBufferSize = qa_edit::kWideEdgeSize}).has_value());
        expect(flow.connect<"events", "cmd">(stage, sink).has_value()); // a message output with a reader sizes no stream output

        gr::scheduler::Simple<> scheduler;
        expect(fatal(scheduler.exchange(std::move(flow)).has_value()));
        expect(fatal(scheduler.runAndWait().has_value()));

        expect(gt(stage._largestIn, gr::PortOut<float>::kDefaultBufferSize)) << "no input span was larger than the default buffer";
        expect(eq(stage._nShortCalls, 0UZ)) << "a call got an output span shorter than its input";
        expect(eq(stage._nConsumed, qa_edit::kWideRunSamples));
        expect(eq(stage._nPublished, stage._nConsumed)) << "samples were taken from the input and never written";
    };

    "an interpolating block's unconnected optional output holds its input edge times the ratio"_test = [] {
        gr::Graph flow;
        auto&     source       = flow.emplaceBlock<qa_edit::Source>();
        auto&     interpolator = flow.emplaceBlock<qa_edit::OptionalOutputInterpolator>();
        expect(flow.connect<"out", "in">(source, interpolator).has_value());
        expect(flow.connectPendingEdges());
        expect(ge(interpolator.monitor.bufferSize(), interpolator.in.bufferSize() * qa_edit::kOptionalInterpolation)) << "the output cannot take one call's output for a full input buffer";
    };

    "an edge that names no memory resource gets the double-mapped ring"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::Source>();
        auto&     sink   = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(source, sink).has_value());
        expect(flow.connectPendingEdges());
        if constexpr (gr::has_posix_mmap_interface) {
            expect(source.out.buffer().streamBuffer.isMmapAllocated()) << "the ring of a default edge copies every sample";
        }
    };

#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // a graph file resolves its block ids through the registry
    "an edge whose graph file names a memory resource keeps it"_test = [] {
        qa_edit::registerTestBlocks();
        gr::ComputeRegistry::instance().register_provider("qa-edit-graph-file", &qa_edit::domainResource);
        auto&             resource        = static_cast<qa_edit::CountingResource&>(*qa_edit::domainResource({}, nullptr));
        const std::size_t nAllocationsOld = resource.nAllocations;

        const std::string graphFile = std::format("blocks:\n"
                                                  "  - id: {}\n"
                                                  "    parameters:\n"
                                                  "      name: source\n"
                                                  "      compute_domain: \"gpu:qa-edit-graph-file\"\n"
                                                  "  - id: {}\n"
                                                  "    parameters:\n"
                                                  "      name: sink\n"
                                                  "connections:\n"
                                                  "  - [source, out, sink, in]\n",
            gr::meta::type_name<qa_edit::Source>(), gr::meta::type_name<qa_edit::Sink>());
        auto              flow      = gr::loadGrc(gr::globalPluginLoader(), graphFile);
        expect(fatal(eq(flow->edges().size(), 1UZ)));
        expect(flow->connectPendingEdges());

        const gr::Edge& edge = flow->edges()[0];
        expect(edge._dataResource == &resource) << "the resource the graph file's compute domain names must reach the edge";
        expect(edge._tagResource == &resource) << "the resource the graph file's compute domain names must reach the edge";
        auto& source = *static_cast<qa_edit::Source*>(edge._sourceBlock->raw());
        expect(source.out.dataResource() == &resource) << "the port's buffer must come from the named resource";
        expect(gt(resource.nAllocations, nAllocationsOld)) << "the named resource must have served the buffer";
    };
#endif

    "an edge naming only its tag resource keeps it while the compute domain fills the data resource"_test = [] {
        gr::ComputeRegistry::instance().register_provider("qa-edit-mixed", &qa_edit::domainResource);
        auto&                     domainPool = static_cast<qa_edit::CountingResource&>(*qa_edit::domainResource({}, nullptr));
        qa_edit::CountingResource tagPool;
        gr::Graph                 flow;
        auto&                     source = flow.emplaceBlock<qa_edit::Source>({{"compute_domain", std::string("gpu:qa-edit-mixed")}});
        auto&                     sink   = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(source, sink, gr::EdgeParameters{.tagResource = &tagPool}).has_value());
        expect(flow.connectPendingEdges());

        const gr::Edge& edge = flow.edges()[0];
        expect(edge._tagResource == &tagPool) << "a tag resource the caller named must stay as named";
        expect(source.out.tagResource() == &tagPool) << "the port's tag ring must come from the named resource";
        expect(edge._dataResource == &domainPool) << "the compute domain must fill the data resource nobody named";
        expect(source.out.dataResource() == &domainPool) << "the port's stream ring must come from the compute domain's resource";
    };

    "a fan-out mixing typed and dynamic connects feeds every consumer"_test = [] {
        auto runMixedFanOut = [](bool typedFirst) {
            const std::string order = typedFirst ? "typed edge first" : "dynamic edge first";

            gr::Graph flow;
            auto&     source      = flow.emplaceBlock<qa_edit::CountingSource>();
            auto&     typedSink   = flow.emplaceBlock<qa_edit::Sink>();
            auto&     dynamicSink = flow.emplaceBlock<qa_edit::Sink>();

            const auto connectTyped   = [&] { return flow.connect<"out", "in">(source, typedSink).has_value(); };
            const auto connectDynamic = [&] { return flow.connect(source, gr::PortDefinition("out"), dynamicSink, gr::PortDefinition("in")).has_value(); };

            if (typedFirst) {
                expect(connectTyped()) << order << ": the typed edge was not accepted";
                expect(connectDynamic()) << order << ": the dynamic edge was not accepted";
            } else {
                expect(connectDynamic()) << order << ": the dynamic edge was not accepted";
                expect(connectTyped()) << order << ": the typed edge was not accepted";
            }

            gr::scheduler::Simple<> scheduler;
            expect(fatal(scheduler.exchange(std::move(flow)).has_value()));

            std::thread runner([&scheduler] { std::ignore = scheduler.runAndWait(); });
            for (std::size_t i = 0UZ; i < 2000UZ && (typedSink._nReceived == 0UZ || dynamicSink._nReceived == 0UZ); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::ignore = scheduler.changeStateTo(REQUESTED_STOP);
            runner.join();

            expect(gt(typedSink._nReceived, 0UZ)) << order << ": the index-addressed consumer of the fan-out received nothing";
            expect(gt(dynamicSink._nReceived, 0UZ)) << order << ": the name-addressed consumer of the fan-out received nothing";
        };

        runMixedFanOut(true);
        runMixedFanOut(false);
    };

    "an emplaced edge sizes the open optional outputs of both its blocks"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::DualSource>();
        auto&     stage  = flow.emplaceBlock<qa_edit::OptionalOutputsStage>();
        expect(source.out.resizeBuffer(qa_edit::kWideEdgeSize).has_value()) << fatal;
        expect(flow.emplaceEdge(source.unique_name, "out", stage.unique_name, "in", gr::undefined_size, 0, "added").has_value()) << fatal;

        expect(gt(stage.in.bufferSize(), gr::PortOut<float>::kDefaultBufferSize)) << "the edge is not wider than the default buffer";
        expect(eq(source.monitor.bufferSize(), source.out.bufferSize())) << "the source's open optional output is not sized with its connected sibling";
        expect(ge(stage.monitor.bufferSize(), stage.in.bufferSize())) << "an open optional output cannot take one call for a full input buffer";
        expect(ge(stage.trace.bufferSize(), stage.in.bufferSize())) << "an open optional output cannot take one call for a full input buffer";
    };

    "removing an edge or its source block drops the samples queued at the input, and a kept sibling processes its own once"_test = [] {
        using enum gr::lifecycle::State;
        constexpr std::size_t kQueued = 100UZ;

        gr::Graph flow;
        auto&     source  = flow.emplaceBlock<qa_edit::Source>();
        auto&     removed = flow.emplaceBlock<qa_edit::Sink>();
        auto&     kept    = flow.emplaceBlock<qa_edit::Sink>();
        auto&     held    = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(source, removed).has_value());
        expect(flow.connect<"out", "in">(source, kept).has_value());
        expect(flow.connect<"out", "in">(source, held).has_value());
        expect(fatal(flow.connectPendingEdges()));
        auto queueSamples = [&source] {
            auto written = source.out.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(kQueued);
            std::ranges::fill(written, 1.0f);
        };
        auto callThreeTimes = [](gr::BlockModel& sink) {
            for (std::size_t call = 0UZ; call < 3UZ; ++call) {
                std::ignore = sink.work(std::numeric_limits<std::size_t>::max());
            }
        };
        queueSamples();
        expect(fatal(eq(removed.in.streamReader().available(), kQueued)));

        expect(fatal(flow.removeEdgeBySourcePort(source.unique_name, "out", removed.unique_name, "in").has_value()));
        for (const auto& sink : {qa_edit::blockModel(flow, removed.unique_name), qa_edit::blockModel(flow, kept.unique_name)}) {
            expect(sink->changeStateTo(INITIALISED).has_value());
            expect(sink->changeStateTo(RUNNING).has_value());
            callThreeTimes(*sink);
        }
        expect(eq(removed._nReceived, 0UZ)) << "the sink processed samples of the removed edge";
        expect(eq(kept._nReceived, kQueued)) << "the kept sibling did not process each queued sample once";

        const std::shared_ptr<gr::BlockModel> heldBlock = qa_edit::blockModel(flow, held.unique_name);
        const std::size_t                     nReaders  = source.out.nReaders();
        expect(fatal(flow.removeBlockByName(held.unique_name).has_value()));
        expect(eq(source.out.nReaders(), nReaders - 1UZ)) << "a removed block that the program still holds keeps its reader of the source";

        queueSamples();
        expect(fatal(eq(kept.in.streamReader().available(), kQueued)));
        expect(fatal(flow.removeBlockByName(source.unique_name).has_value()));
        callThreeTimes(*qa_edit::blockModel(flow, kept.unique_name));
        expect(eq(kept._nReceived, kQueued)) << "the sink processed samples of the removed source";
    };

    "removing a message edge counts its unread message as dropped"_test = [] {
        gr::Graph flow;
        auto&     source = flow.emplaceBlock<qa_edit::EventSource>();
        auto&     sink   = flow.emplaceBlock<qa_edit::WatchedSink>();
        expect(flow.connect<"cmd", "cmd">(source, sink).has_value());
        expect(fatal(flow.connectPendingEdges()));
        gr::sendMessage<gr::message::Command::Notify>(source.cmd, "", "unread", gr::property_map{});
        expect(fatal(eq(sink.cmd.streamReader().available(), 1UZ)));

        const std::size_t nDropped = gr::message::droppedMessageCount().load();
        expect(fatal(flow.removeEdgeBySourcePort(source.unique_name, "cmd", sink.unique_name, "cmd").has_value()));
        expect(!sink.cmd.isConnected()) << "the removed message edge still reads its source";
        expect(eq(gr::message::droppedMessageCount().load() - nDropped, 1UZ)) << "the unread message of the removed edge is not counted as dropped";
    };

    // addEdge() lists an edge into an input that another edge feeds, without a check. The input keeps its source
    "removing an edge that never connected, or its source block, leaves the sink the samples of its own source"_test = [] {
        constexpr std::size_t kQueued = 16UZ;

        gr::Graph flow;
        auto&     source  = flow.emplaceBlock<qa_edit::Source>();
        auto&     removed = flow.emplaceBlock<qa_edit::Source>();
        auto&     fed     = flow.emplaceBlock<qa_edit::Sink>();
        auto&     own     = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(source, fed).has_value());
        expect(fatal(flow.connectPendingEdges()));
        auto listSecondEdge = [&] { return flow.addEdge(gr::Edge(qa_edit::blockModel(flow, removed.unique_name), "out", qa_edit::blockModel(flow, fed.unique_name), "in", gr::undefined_size, 0, "second")).has_value(); };
        expect(fatal(listSecondEdge()));
        expect(fatal(flow.emplaceEdge(removed.unique_name, "out", own.unique_name, "in", gr::undefined_size, 0, "own").has_value()));
        {
            auto written = source.out.streamWriter().reserve<gr::SpanReleasePolicy::ProcessAll>(kQueued);
            std::ranges::fill(written, 1.0f);
        }

        expect(fatal(flow.removeEdgeBySourcePort(removed.unique_name, "out", fed.unique_name, "in").has_value()));
        expect(fatal(fed.in.isConnected())) << "the removed edge took the sink's own source with it";
        expect(eq(fed.in.streamReader().available(), kQueued)) << "the sink lost the samples of its own source to the removed edge";

        // the edge that never connected is listed first: the removal reaches it while the block still has its own reader
        expect(fatal(flow.removeEdgeBySourcePort(removed.unique_name, "out", own.unique_name, "in").has_value()));
        expect(fatal(listSecondEdge()));
        expect(fatal(flow.emplaceEdge(removed.unique_name, "out", own.unique_name, "in", gr::undefined_size, 0, "own").has_value()));
        expect(fatal(flow.removeBlockByName(removed.unique_name).has_value()));
        expect(fatal(fed.in.isConnected())) << "the removed block took the sink's own source with it";
        expect(eq(fed.in.streamReader().available(), kQueued)) << "the sink lost the samples of its own source";
        expect(!own.in.isConnected()) << "a sink still reads the removed block";
    };

    "an edge sized by duration follows the sample rate"_test = [] {
        using gr::graph::edgeBufferSizeFor;
        using gr::graph::kDefaultEdgeBufferSeconds;
        using gr::graph::kMaxEdgeBufferSize;
        using gr::graph::kMinEdgeBufferSize;

        constexpr double rates[] = {8.0e3, 48.0e3, 96.0e3, 240.0e3, 2.4e6, 25.0e6, 61.44e6};
        for (const double rate : rates) {
            const std::size_t nSamples = edgeBufferSizeFor(rate);
            expect(eq(nSamples, std::bit_ceil(nSamples))) << rate << ": the ring is not a power of two";
            expect(ge(nSamples, kMinEdgeBufferSize)) << rate << ": the ring is below the floor";
            expect(le(nSamples, kMaxEdgeBufferSize)) << rate << ": the ring is above the ceiling";
            if (nSamples > kMinEdgeBufferSize && nSamples < kMaxEdgeBufferSize) {
                expect(ge(static_cast<double>(nSamples) / rate, kDefaultEdgeBufferSeconds)) << rate << ": the ring holds less than the stated duration";
                expect(lt(static_cast<double>(nSamples) / rate, 2.0 * kDefaultEdgeBufferSeconds)) << rate << ": rounding is the only excess allowed";
            }
        }

        expect(gt(edgeBufferSizeFor(25.0e6), edgeBufferSizeFor(2.4e6))) << "ten times the rate must not give the same ring, which is what a fixed count does";
        expect(eq(edgeBufferSizeFor(48.0e3), kMinEdgeBufferSize)) << "a rate too low to fill the smallest ring must get the smallest ring";
        expect(eq(edgeBufferSizeFor(61.44e6), kMaxEdgeBufferSize)) << "a rate asking for more than the ceiling must be held at it";
        expect(eq(edgeBufferSizeFor(0.0), kMinEdgeBufferSize)) << "an unknown rate must get the smallest ring, not an empty one";
        expect(eq(edgeBufferSizeFor(-1.0), kMinEdgeBufferSize)) << "a negative rate must get the smallest ring, not an empty one";
        expect(eq(edgeBufferSizeFor(1.0e12), kMaxEdgeBufferSize)) << "a rate asking for hundreds of megabytes must be held at the ceiling";
        expect(eq(edgeBufferSizeFor(2.4e6, 0.001), kMinEdgeBufferSize)) << "a shorter duration must reach the floor at a rate the default does not";

        expect(eq(kMinEdgeBufferSize, gr::PortOut<float>::kDefaultBufferSize)) << "the floor is the default size of a port's buffer";
        expect(eq(edgeBufferSizeFor(8.0e3), kMinEdgeBufferSize)) << "8 kHz: 400 samples, raised to the floor";
        expect(eq(edgeBufferSizeFor(48.0e3), kMinEdgeBufferSize)) << "48 kHz: 2400 samples, raised to the floor";
        expect(eq(edgeBufferSizeFor(96.0e3), 8192UZ)) << "96 kHz: 4800 rounded up";
        expect(eq(edgeBufferSizeFor(240.0e3), 16384UZ)) << "240 kHz: 12000 rounded up";
        expect(eq(edgeBufferSizeFor(81920.0), kMinEdgeBufferSize)) << "the lower knee is the floor over the seconds, and the floor still answers it";
        expect(eq(edgeBufferSizeFor(81940.0), 2UZ * kMinEdgeBufferSize)) << "one sample past the knee the rate takes over";
        expect(eq(edgeBufferSizeFor(83886080.0), kMaxEdgeBufferSize)) << "the upper knee is the ceiling over the seconds";
    };

    "an output connects only to an input of its own domain, whichever way the edge is made"_test = [] {
        gr::Graph flow;
        auto&     deviceSource = flow.emplaceBlock<qa_edit::DeviceSource>();
        auto&     deviceSink   = flow.emplaceBlock<qa_edit::DeviceSink>();
        auto&     byName       = flow.emplaceBlock<qa_edit::Sink>(); // the call a graph file's connection makes
        auto&     byEdit       = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(deviceSource, deviceSink).has_value());
        expect(flow.connect(deviceSource, gr::PortDefinition("out"), byName, gr::PortDefinition("in")).has_value());

        expect(!flow.connectPendingEdges()) << "the edge into the host sink connected";
        expect(fatal(eq(flow.edges().size(), 2UZ)));
        expect(flow.edges()[0].state() == gr::Edge::EdgeState::Connected) << "the edge within the device domain did not connect";
        expect(flow.edges()[1].state() == gr::Edge::EdgeState::IncompatiblePorts) << "the edge by port name into the host was not refused";
        expect(deviceSink.in.isConnected()) << "the device sink does not read the device source";
        expect(!byName.in.isConnected()) << "a host sink reads the device source's ring";

        const auto emplaced = flow.emplaceEdge(deviceSource.unique_name, "out", byEdit.unique_name, "in", gr::undefined_size, 0, "edit");
        expect(!emplaced.has_value()) << "an edge emplaced into the host was accepted";
        expect(!byEdit.in.isConnected()) << "a host sink reads the device source's ring";

#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // replacement by name resolves the type through the registry
        qa_edit::registerTestBlocks();
        auto& hostSource = flow.emplaceBlock<qa_edit::Source>();
        auto& hostSink   = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(hostSource, hostSink).has_value());
        expect(fatal(flow.connectPendingEdges())) << "the host edge did not connect";
        expect(!flow.replaceBlock(hostSink.unique_name, gr::meta::type_name<qa_edit::DeviceSink>(), {}).has_value()) << "a device sink took over the host source's edge";
        expect(hostSink.in.isConnected()) << "a refused replacement released the host sink's input";
#endif
    };
};

const boost::ut::suite<"messages after a job list ends"> laterMessageTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    // no reader is connected to msgOut, so a child's error ends the run. The first job list ends at once, and the
    // source in the second one reports its error later
    "a child's error after the first job list has ended fails runAndWait()"_test = [] {
        qa_edit::makePoolOfTwoThreads();

        gr::Graph flow;
        auto&     ending      = flow.emplaceBlock<qa_edit::EndingSource>();
        auto&     endingSink  = flow.emplaceBlock<qa_edit::Sink>();
        auto&     failing     = flow.emplaceBlock<qa_edit::LateErrorSource>();
        auto&     failingSink = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(ending, endingSink).has_value());
        expect(flow.connect<"out", "in">(failing, failingSink).has_value());
        const std::string failingName{failing.unique_name};
        const auto*       failingBlock = &failing;

        qa_edit::TestScheduler scheduler({{"poolName", std::string(qa_edit::kTwoThreads)}});
        expect(scheduler.exchange(std::move(flow)).has_value());

        const std::expected<void, gr::Error> result = scheduler.runAndWait();

        expect(fatal(!result.has_value())) << "runAndWait() reported success";
        expect(result.error().message.find(failingName) != std::string::npos) << "the error must name the block: " << result.error().message;
        expect(result.error().message.find(qa_edit::kLateFault) != std::string::npos) << "the error must carry the block's reason: " << result.error().message;
        expect(scheduler.state() == ERROR) << "the run did not end in ERROR";
        expect(lt(failingBlock->_nCalls, qa_edit::LateErrorSource::kCallsToEnd)) << "the run went on to the source's own end";
    };
};

#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // emplacement and replacement by name resolve the type through the registry
const boost::ut::suite<"edits by message"> messageEditTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;
    using namespace gr::scheduler::property;
    using namespace gr::serialization_fields;
    using enum gr::scheduler::ExecutionPolicy;
    using qa_edit::edgeRequest;
    using qa_edit::listedNames;
    using qa_edit::removeEdgeRequest;
    using Names = std::vector<std::string>;

    // The chain held -> stage -> heldSink keeps samples and tags queued at both ports of the stage until the case
    // releases the sink. The sources first and second take turns at the input of the sink `taken`
    "edits on a running chain take effect, and each request has one reply"_test = []<typename TPolicy>() {
        qa_edit::registerTestBlocks();
        const std::string tunable{gr::meta::type_name<qa_edit::Tunable>()};
        const std::string limitedGain{gr::meta::type_name<qa_edit::LimitedGain>()};

        gr::Graph flow;
        auto&     held        = flow.emplaceBlock<qa_edit::HeldSource>();
        auto&     stage       = flow.emplaceBlock<qa_edit::HoldingStage>();
        auto&     heldSink    = flow.emplaceBlock<qa_edit::HeldSink>();
        auto&     removedSink = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&     first       = flow.emplaceBlock<qa_edit::EventSource>({{"name", std::string("first")}});
        auto&     second      = flow.emplaceBlock<qa_edit::EventSource>({{"name", std::string("second")}});
        auto&     taken       = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&     monitorSink = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&     addedSink   = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&     lone        = flow.emplaceBlock<qa_edit::Source>();
        auto&     loneStage   = flow.emplaceBlock<qa_edit::Tunable>();
        expect(flow.connect<"out", "in">(held, stage).has_value());
        expect(flow.connect<"out", "in">(stage, heldSink).has_value());
        expect(flow.connect<"out", "in">(held, removedSink).has_value());
        expect(flow.connect<"out", "in">(first, taken).has_value());
        expect(flow.connect<"cmd", "cmd">(first, taken).has_value());
        expect(flow.connect<"monitor", "in">(second, monitorSink).has_value());
        expect(flow.connect<"out", "in">(lone, loneStage).has_value());
        const std::string stageName{stage.unique_name};
        const std::string firstName{first.unique_name};
        const std::string secondName{second.unique_name};
        const std::string takenName{taken.unique_name};
        const std::string addedSinkName{addedSink.unique_name};

        const std::string listedEdges = qa_edit::edgeNames(flow);
        for (const auto& [port, input] : {std::pair{"out", "in"}, std::pair{"cmd", "cmd"}}) {
            const std::expected<void, gr::Error> refused = flow.connect(second, gr::PortDefinition(port), taken, gr::PortDefinition(input));
            expect(!refused.has_value()) << "a second edge into the input " << input << " is accepted" << fatal;
            expect(refused.error().message.contains(qa_edit::portOf("second", port)) && refused.error().message.contains("first/")) << "the refusal does not name both edges: " << refused.error().message;
        }
        expect(eq(qa_edit::edgeNames(flow), listedEdges)) << "a refused edge changed the edges";

        qa_edit::EditSession<typename TPolicy::type> session(std::move(flow));
        const gr::Graph&                             graph    = session.scheduler.graph(); // until the exchange at the end
        auto                                         nRemoved = [](const gr::property_map& reply) { return reply.contains("nEdgesRemoved") ? reply.at("nEdgesRemoved").value_or(gr::Size_t{0U}) : gr::Size_t{0U}; };
        expect(eq(nRemoved(session.accept(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(held.unique_name, removedSink.unique_name))), gr::Size_t{1U}));

        session.run();
        expect(qa_edit::awaitCondition([&held, &stage] { return held._nPublished.load() == qa_edit::HeldSource::kSamples && stage._nPassed.load() == qa_edit::HoldingStage::kPassed; })) << "the stage does not hold samples at both its ports" << fatal;
        expect(qa_edit::receivesMore(taken)) << "the first source does not feed the sink";

        // blocks from yaml
        const std::string blocksBefore = qa_edit::blockNames(graph);
        const std::string added        = qa_edit::uniqueNameIn(session.accept(kEmplaceBlock, kBlockEmplaced, {{"yaml", std::format("id: {}\nparameters:\n  gain: !!float32 4.5\n", tunable)}}));
        {
            const std::shared_ptr<gr::BlockModel> addedBlock = qa_edit::blockModel(graph, added);
            expect(addedBlock != nullptr) << "the emplaced block is not in the graph" << fatal;
            expect(eq(addedBlock->template get<float>("gain").value_or(0.0f), 4.5f)) << "the emplaced block does not have the value of its yaml";
        }
        const std::array refusedYaml{std::pair{std::format("id: {}\nparameters:\n  gain: !!float32 2\n", limitedGain), "gain"}, //
            std::pair{std::format("id: {}\nparameters:\n  gian: !!float32 0.25\n", limitedGain), "gian"},                       //
            std::pair{std::format("id: SUBGRAPH\nparameters:\n  name: group\ngraph:\n  blocks:\n    - id: {}\n      parameters:\n        name: inner\n        gain: !!float32 2\n", limitedGain), "gain"}};
        for (const auto& [yaml, key] : refusedYaml) {
            const std::string reason = session.refuse(kEmplaceBlock, kBlockEmplaced, {{"yaml", yaml}});
            expect(reason.contains(key)) << "the refusal does not name the key " << key << ": " << reason;
        }
        const std::string group = qa_edit::uniqueNameIn(session.accept(kEmplaceBlock, kBlockEmplaced, {{"yaml", std::format("id: SUBGRAPH\nparameters:\n  name: group\ngraph:\n  blocks:\n    - id: {}\n      parameters:\n        name: inner\n        gain: !!float32 0.25\n", limitedGain)}}));
        expect(qa_edit::blockModel(graph, group) != nullptr) << "the emplaced subgraph is not in the graph";
        std::ignore = session.accept(kRemoveBlock, kBlockRemoved, {{"uniqueName", group}});

        // a fan-out grows and shrinks beside its sibling
        std::ignore = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(firstName, added));
        expect(!session.accept(kRemoveBlock, kBlockRemoved, {{"uniqueName", added}}).contains("sourcesWithoutReader")) << "the reply names a source that keeps a reader";
        expect(eq(qa_edit::blockNames(graph), blocksBefore)) << "the removed block is in the graph";
        std::ignore = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(firstName, addedSinkName));
        expect(qa_edit::receivesMore(addedSink)) << "the added edge carries nothing";
        expect(!session.accept(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(firstName, addedSinkName)).contains("sourcesWithoutReader")) << "the reply names a source that keeps a reader";
        expect(eq(first.out.nReaders(), 1UZ) && !addedSink.in.isConnected()) << "the removed edge connects its ports";
        expect(qa_edit::receivesMore(taken)) << "the sibling of the removed edge receives nothing";
        expect(listedNames(session.accept(kRemoveBlock, kBlockRemoved, {{"uniqueName", std::string(loneStage.unique_name)}}), "sourcesWithoutReader") == Names{std::string(lone.unique_name)}) << "the reply does not name the source left without a reader";

        // an input changes its source. An optional or a message output with a reader does not keep a source running
        const std::size_t      nEdges      = graph.edges().size();
        const gr::property_map displacing  = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(secondName, takenName));
        const auto*            displaced   = displacing.at("displacedEdges").template get_if<gr::property_map>();
        const auto*            displacedBy = displaced != nullptr && displaced->size() == 1UZ ? displaced->begin()->second.template get_if<gr::property_map>() : nullptr;
        expect(displacedBy != nullptr) << "the reply does not list one displaced edge" << fatal;
        expect(eq(displacedBy->at(std::pmr::string(EDGE_SOURCE_BLOCK)).value_or(std::string()), firstName));
        expect(eq(displacedBy->at(std::pmr::string(EDGE_DESTINATION_BLOCK)).value_or(std::string()), takenName));
        expect(listedNames(displacing, "sourcesWithoutReader") == Names{firstName}) << "the reply does not name the displaced source";
        expect(eq(graph.edges().size(), nEdges)) << "the displaced edge stays listed";
        expect(eq(first.out.nReaders(), 0UZ)) << "the displaced source feeds the input";
        expect(qa_edit::receivesMore(taken)) << "the second source does not feed the sink";
        const std::string reason = session.refuse(kEmplaceEdge, kEdgeEmplaced, edgeRequest(secondName, takenName, std::int32_t{0}, "cmd", "cmd"));
        expect(reason.contains(qa_edit::portOf("second", "cmd")) && reason.contains("first/")) << "the refusal does not name both message edges: " << reason;
        expect(eq(first.cmd.nReaders(), 1UZ) && eq(second.cmd.nReaders(), 0UZ)) << "the refused message edge changed the readers";
        expect(listedNames(session.accept(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(secondName, takenName)), "sourcesWithoutReader") == Names{secondName}) << "the reply does not name the source left without a reader";
        const gr::property_map rewired = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(firstName, takenName));
        expect(rewired.at("displacedEdges").template get_if<gr::property_map>()->empty()) << "an edge into the freed input displaced another";
        expect(qa_edit::receivesMore(taken)) << "the first source does not feed the freed input";

        // the replacement takes over what is queued at the ports of the stage
        std::ignore = session.refuse(kReplaceBlock, kBlockReplaced, {{"uniqueName", stageName}, {"type", gr::meta::type_name<qa_edit::Source>()}});
        std::ignore = session.accept(kReplaceBlock, kBlockReplaced, {{"uniqueName", stageName}, {"type", tunable}, {"properties", gr::property_map{{"gain", 2.0f}}}});
        heldSink._released.store(true);
        expect(qa_edit::awaitCondition([&heldSink] { return heldSink._nReceived.load() >= qa_edit::HeldSource::kSamples; })) << "the replacement lost samples";

        // requests that cannot be carried out
        std::ignore    = session.refuse(kEmplaceBlock, kBlockEmplaced, {});
        std::ignore    = session.refuse(kEmplaceBlock, kBlockEmplaced, {{"type", std::string("qa_edit::Absent")}});
        std::ignore    = session.refuse(kEmplaceBlock, kBlockEmplaced, {{"type", tunable}, {"_targetGraph", std::string("absent")}});
        std::ignore    = session.refuse(kEmplaceBlock, kBlockEmplaced, {{"yaml", std::string()}});
        std::ignore    = session.refuse(kRemoveBlock, kBlockRemoved, {});
        std::ignore    = session.refuse(kRemoveBlock, kBlockRemoved, {{"uniqueName", std::string("absent")}});
        std::ignore    = session.refuse(kRemoveEdge, kEdgeRemoved, {});
        std::ignore    = session.refuse(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(firstName, "absent"));
        std::ignore    = session.refuse(kEmplaceEdge, kEdgeEmplaced, {});
        std::ignore    = session.refuse(kEmplaceEdge, kEdgeEmplaced, edgeRequest("absent", takenName));
        std::ignore    = session.refuse(kEmplaceEdge, kEdgeEmplaced, edgeRequest(firstName, addedSinkName, std::string("heavy")));
        std::ignore    = session.refuse(kReplaceBlock, kBlockReplaced, {{"uniqueName", firstName}});
        std::ignore    = session.refuse(kReplaceBlock, kBlockReplaced, {{"uniqueName", std::string("absent")}, {"type", tunable}});
        std::ignore    = session.refuse(kGraphGRC, kGraphGRC, {});
        std::ignore    = session.refuse(kGraphGRC, kGraphGRC, {{"value", std::string()}});
        const auto grc = session.edit(kGraphGRC, kGraphGRC, {}, gr::message::Command::Get);
        expect(grc.has_value() && !grc->at("value").value_or(std::string()).empty()) << "the graph is not in the reply";
        session.stop();

        // the edges removed in the run, and one removed after it, stay removed in the next run
        expect(eq(nRemoved(session.accept(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(firstName, takenName))), gr::Size_t{1U}));
        session.run();
        expect(qa_edit::awaitCondition([&heldSink] { return heldSink._nReceived.load() >= 2UZ * qa_edit::HeldSource::kSamples; })) << "the edited chain does not run again";
        expect(eq(first.out.nReaders(), 0UZ) && !addedSink.in.isConnected() && !taken.in.isConnected()) << "the next run connected a removed edge";
        session.stop();
        expect(eq(heldSink._nReceived.load(), 2UZ * qa_edit::HeldSource::kSamples)) << "the sink received a sample twice";
        constexpr std::size_t kAtGainTwo = 2UZ * qa_edit::HeldSource::kSamples - qa_edit::HoldingStage::kPassed;
        expect(eq(heldSink._sum, static_cast<float>(qa_edit::HoldingStage::kPassed + 2UZ * kAtGainTwo))) << "the replacement did not scale the samples queued at its input";
        const std::vector<std::pair<std::size_t, std::size_t>> kTags{{8UZ, 8UZ}, {24UZ, 24UZ}, {40UZ, 40UZ}, {72UZ, 8UZ}, {88UZ, 24UZ}, {104UZ, 40UZ}};
        expect(heldSink._tags == kTags) << std::format("the tags arrived as (index, id) {}", heldSink._tags);
        expect(eq(removedSink._nReceived.load(), 0UZ)) << "an edge removed before the first run carried samples";

        std::ignore = session.accept(kGraphGRC, kGraphGRC, {{"value", gr::saveGrc(gr::globalPluginLoader(), gr::Graph{})}});
        expect(session.scheduler.graph().blocks().empty()) << "the graph of the request did not replace the scheduler's";
        session.expectOneReplyEach();
    } | std::tuple<std::type_identity<gr::scheduler::Simple<single_threaded>>, std::type_identity<gr::scheduler::Simple<single_threaded_blocking>>, std::type_identity<gr::scheduler::Simple<multi_threaded>>, std::type_identity<gr::scheduler::Simple<multi_threaded_blocking>>>{};

    // On two threads the level source and the chain that disconnects on done are the first job list, which ends. The
    // sink of the other chain keeps its input when its stage ends
    "edits after blocks have ended restart what they connect"_test = []<typename TPolicy>() {
        qa_edit::registerTestBlocks();
        constexpr bool kMultiThreaded = std::same_as<typename TPolicy::type, qa_edit::TestScheduler>;
        const auto     pool           = qa_edit::makePoolOfTwoThreads();

        gr::Graph              flow;
        const gr::property_map keepInputs{{"disconnect_on_done", false}};
        auto&                  level         = flow.emplaceBlock<qa_edit::LevelSource>();
        auto&                  source        = flow.emplaceBlock<qa_edit::Source>();
        auto&                  stage         = flow.emplaceBlock<qa_edit::EndingStage>();
        auto&                  sink          = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&                  runningSource = flow.emplaceBlock<qa_edit::Source>();
        auto&                  runningSink   = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&                  keptSource    = flow.emplaceBlock<qa_edit::Source>(keepInputs);
        auto&                  keptStage     = flow.emplaceBlock<qa_edit::EndingStage>(keepInputs);
        auto&                  keptSink      = flow.emplaceBlock<qa_edit::WatchedSink>(keepInputs);
        expect(flow.connect<"out", "in">(source, stage).has_value());
        expect(flow.connect<"out", "in">(stage, sink).has_value());
        expect(flow.connect<"out", "in">(runningSource, runningSink).has_value());
        expect(flow.connect<"out", "in">(keptSource, keptStage).has_value());
        expect(flow.connect<"out", "in">(keptStage, keptSink).has_value());
        const std::string levelName{level.unique_name};
        const std::string stageName{stage.unique_name};
        const std::string keptStageName{keptStage.unique_name};

        qa_edit::EditSession<typename TPolicy::type> session(std::move(flow), {{"poolName", std::string(qa_edit::kTwoThreads)}});
        session.run();
        auto stopped = [](const auto&... blocks) { return ((blocks.state() == STOPPED) && ...); };
        expect(qa_edit::awaitCondition([&] { return stopped(level, source, stage, sink, keptStage, keptSink); })) << "the chains did not end" << fatal;
        if constexpr (kMultiThreaded) {
            expect(qa_edit::awaitCondition([&pool] { return pool->numTasksRunning() == 1UZ; })) << "the first job list did not end" << fatal;
        }

        // An added source has no reader and stops at its first call. The scheduler chooses the job list by the block's
        // address, and four blocks try several addresses
        for (std::size_t i = 0UZ; i < 4UZ; ++i) {
            const std::string added = qa_edit::uniqueNameIn(session.accept(kEmplaceBlock, kBlockEmplaced, {{"type", gr::meta::type_name<qa_edit::Source>()}}));
            const auto        block = qa_edit::blockModel(session.scheduler.graph(), added);
            expect(block != nullptr && qa_edit::awaitCondition([&block] { return block->state() == STOPPED; })) << "the added block never ran";
        }

        gr::sendMessage<gr::message::Command::Set>(session.toScheduler, levelName, gr::block::property::kSetting, {{"level", 2.0f}});
        if constexpr (kMultiThreaded) { // no worker is left to read it
            expect(qa_edit::awaitCondition([&level] { return level.msgIn.available() > 0UZ; })) << "the setting does not wait at the stopped source" << fatal;
        }
        const gr::property_map joined = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(levelName, runningSink.unique_name));
        expect(listedNames(joined, "restartedBlocks") == Names{levelName}) << "the reply does not name the restarted source";
        expect(listedNames(joined, "sourcesWithoutReader") == Names{std::string(runningSource.unique_name)}) << "the reply does not name the displaced source";
        expect(qa_edit::awaitCondition([&runningSink] { return runningSink._last.load() == 2.0f; })) << "the restarted source does not run with the setting it was sent while it was stopped";

        const std::string      tunable{gr::meta::type_name<qa_edit::Tunable>()};
        const std::size_t      nBefore  = sink._nReceived.load();
        const gr::property_map replaced = session.accept(kReplaceBlock, kBlockReplaced, {{"uniqueName", stageName}, {"type", tunable}});
        expect(listedNames(replaced, "restartedBlocks") == qa_edit::sorted({std::string(source.unique_name), std::string(sink.unique_name)})) << "the reply does not name the source and the sink of the replaced stage";
        expect(qa_edit::awaitCondition([&sink, nBefore] { return sink._nReceived.load() > nBefore; })) << "no sample passes the replacement";

        const std::size_t nKept = keptSink._nReceived.load();
        expect(listedNames(session.accept(kReplaceBlock, kBlockReplaced, {{"uniqueName", keptStageName}, {"type", tunable}}), "restartedBlocks") == Names{std::string(keptSink.unique_name)}) << "the reply does not name the restarted sink";
        expect(qa_edit::awaitCondition([&] { return stopped(keptSink); })) << "the sink does not stop again at the end-of-stream tag of its input";
        expect(eq(keptSink._nReceived.load(), nKept)) << "the sink took a sample past the end-of-stream tag";

        session.stop();
        session.expectOneReplyEach();
    } | std::tuple<std::type_identity<gr::scheduler::Simple<single_threaded>>, std::type_identity<qa_edit::TestScheduler>>{};

    // the run ends by itself, and the scheduler stays RUNNING with no worker left
    "edits after every worker has left are answered with the reason that nothing runs"_test = []<typename TPolicy>() {
        qa_edit::registerTestBlocks();
        const auto pool = qa_edit::makePoolOfTwoThreads();

        gr::Graph flow;
        auto&     ending = flow.emplaceBlock<qa_edit::EndingSource>();
        auto&     sink   = flow.emplaceBlock<qa_edit::Sink>();
        auto&     spare  = flow.emplaceBlock<qa_edit::EndingSource>();
        expect(flow.connect<"out", "in">(ending, sink).has_value());
        const std::string sinkName{sink.unique_name};
        const std::string spareName{spare.unique_name};

        qa_edit::EditSession<typename TPolicy::type> session(std::move(flow), {{"poolName", std::string(qa_edit::kTwoThreads)}});
        expect(session.scheduler.changeStateTo(INITIALISED).has_value());
        expect(session.scheduler.changeStateTo(RUNNING).has_value());
        expect(qa_edit::awaitCondition([&] { return ending.state() == STOPPED && sink.state() == STOPPED && spare.state() == STOPPED && pool->numTasksRunning() == 0UZ; })) << "the workers did not leave" << fatal;
        expect(session.scheduler.state() == RUNNING) << fatal;

        const auto emplaced = session.edit(kEmplaceBlock, kBlockEmplaced, {{"type", gr::meta::type_name<qa_edit::Source>()}});
        expect(!emplaced.has_value() && !emplaced.error().message.empty()) << "the reply says that the block runs";
        const gr::property_map joined = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(spareName, sinkName));
        expect(listedNames(joined, "restartedBlocks").empty()) << "the reply names a restarted block";
        for (const std::string& name : {spareName, sinkName}) {
            expect(!qa_edit::refusedRestart(joined, name).empty()) << "the reply gives no reason for " << name;
        }

        expect(session.scheduler.changeStateTo(REQUESTED_STOP).has_value());
        expect(qa_edit::awaitCondition([&session] { return session.scheduler.state() == STOPPED; })) << "the scheduler did not stop";
        session.expectOneReplyEach();
    } | std::tuple<std::type_identity<gr::scheduler::Simple<single_threaded>>, std::type_identity<qa_edit::TestScheduler>>{};

    "edits inside a subgraph and at its exported output reach the blocks inside"_test = [] {
        qa_edit::registerTestBlocks();

        gr::Graph flow;
        auto      wrapper     = std::make_shared<gr::GraphWrapper<gr::Graph>>();
        auto&     inner       = *wrapper->graph();
        auto&     innerSource = inner.emplaceBlock<qa_edit::Source>();
        auto&     innerStage  = inner.emplaceBlock<qa_edit::Tunable>();
        auto&     innerSink   = inner.emplaceBlock<qa_edit::WatchedSink>();
        auto&     interior    = inner.emplaceBlock<qa_edit::Source>();
        expect(inner.connect<"out", "in">(innerSource, innerStage).has_value());
        expect(inner.connect<"out", "in">(innerStage, innerSink).has_value());
        expect(wrapper->exportPort(true, interior.unique_name, gr::PortDirection::OUTPUT, "out", "out").has_value());
        const std::shared_ptr<gr::BlockModel> subgraph  = flow.addBlock(wrapper);
        auto&                                 sink      = flow.emplaceBlock<qa_edit::WatchedSink>();
        const std::shared_ptr<gr::BlockModel> sinkBlock = flow.blocks().back();
        auto&                                 spare     = flow.emplaceBlock<qa_edit::Source>();
        auto&                                 lastSink  = flow.emplaceBlock<qa_edit::WatchedSink>();
        expect(flow.connect(subgraph, gr::PortDefinition{"out"}, sinkBlock, gr::PortDefinition{"in"}).has_value());
        expect(flow.connect<"out", "in">(spare, lastSink).has_value());
        const std::string subgraphName{subgraph->uniqueName()};
        const std::string lastSinkName{lastSink.unique_name};
        const Names       interiorName{std::string(interior.unique_name)};

        qa_edit::EditSession<qa_edit::TestScheduler> session(std::move(flow));
        session.run();

        std::ignore = session.accept(kReplaceBlock, kBlockReplaced, {{"uniqueName", std::string(innerStage.unique_name)}, {"type", gr::meta::type_name<qa_edit::Tunable>()}, {"properties", gr::property_map{{"gain", 2.0f}}}, {"_targetGraph", subgraphName}});
        expect(qa_edit::awaitCondition([&innerSink] { return innerSink._last.load() == 2.0f; })) << "the replacement in the subgraph does not run";

        expect(qa_edit::receivesMore(sink)) << "the exported output does not feed the sink";
        expect(listedNames(session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(spare.unique_name, sink.unique_name)), "sourcesWithoutReader") == interiorName) << "the EmplaceEdge reply does not name the interior source";
        expect(qa_edit::awaitCondition([&interior] { return interior.state() == STOPPED; })) << "the interior source without a reader does not stop" << fatal;

        const gr::property_map joined = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(subgraphName, lastSinkName));
        expect(listedNames(joined, "restartedBlocks") == interiorName) << "the reply does not name the restarted interior source";
        expect(!joined.contains("sourcesWithoutReader")) << "the reply names a source that keeps a reader";
        expect(qa_edit::receivesMore(lastSink)) << "the restarted interior source does not feed the sink";

        expect(listedNames(session.accept(kRemoveEdge, kEdgeRemoved, removeEdgeRequest(subgraphName, lastSinkName)), "sourcesWithoutReader") == interiorName) << "the RemoveEdge reply does not name the interior source";
        std::ignore = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(subgraphName, lastSinkName));
        expect(listedNames(session.accept(kRemoveBlock, kBlockRemoved, {{"uniqueName", lastSinkName}}), "sourcesWithoutReader") == interiorName) << "the RemoveBlock reply does not name the interior source";

        const gr::Message exported = session.ask(gr::graph::property::kSubgraphExportPort, {{"uniqueBlockName", interiorName.front()}, {"portDirection", std::string("output")}, {"portName", std::string("out")}, {"exportFlag", std::string("yes")}}, gr::message::Command::Set, subgraphName);
        expect(!exported.data.has_value()) << "an exportFlag that is not a bool is accepted";

        // a block whose port is exported is deleted once the export is withdrawn, and what is left runs
        const gr::property_map removal{{"uniqueName", interiorName.front()}, {"_targetGraph", subgraphName}};
        std::ignore = session.refuse(kRemoveBlock, kBlockRemoved, removal);
        expect(qa_edit::blockModel(inner, interiorName.front()) != nullptr && subgraph->dynamicOutputPort("out").has_value()) << "the refused removal changed the subgraph";
        const gr::Message withdrawn = session.ask(gr::graph::property::kSubgraphExportPort, {{"uniqueBlockName", interiorName.front()}, {"portDirection", std::string("output")}, {"portName", std::string("out")}, {"exportFlag", false}}, gr::message::Command::Set, subgraphName);
        expect(withdrawn.data.has_value()) << "the export is not withdrawn";
        std::ignore = session.accept(kRemoveBlock, kBlockRemoved, removal);
        expect(qa_edit::blockModel(inner, interiorName.front()) == nullptr) << "the removed block is in the subgraph";
        expect(qa_edit::receivesMore(innerSink)) << "the rest of the subgraph does not run";
        session.stop();
        session.run();
        expect(qa_edit::receivesMore(innerSink)) << "the subgraph does not run again";

        session.stop();
        session.expectOneReplyEach();
    };

    // The source `ended` and the source `lone` stop at their first call, and a second start of either throws
    "a block that an edit cannot start is named with the reason and releases its input"_test = [] {
        qa_edit::registerTestBlocks();
        const std::string tunable{gr::meta::type_name<qa_edit::Tunable>()};

        gr::Graph flow;
        auto&     gated      = flow.emplaceBlock<qa_edit::GatedSource>();
        auto&     gatedStage = flow.emplaceBlock<qa_edit::Tunable>();
        auto&     stageSink  = flow.emplaceBlock<qa_edit::Sink>();
        auto&     gatedSink  = flow.emplaceBlock<qa_edit::WatchedSink>();
        auto&     ended      = flow.emplaceBlock<qa_edit::OneRunSource>({{"disconnect_on_done", false}});
        auto&     endedStage = flow.emplaceBlock<qa_edit::Tunable>();
        auto&     endedSink  = flow.emplaceBlock<qa_edit::Sink>();
        auto&     lone       = flow.emplaceBlock<qa_edit::OneRunSource>();
        auto&     loneSink   = flow.emplaceBlock<qa_edit::Sink>();
        expect(flow.connect<"out", "in">(gated, gatedStage).has_value());
        expect(flow.connect<"out", "in">(gatedStage, stageSink).has_value());
        expect(flow.connect<"out", "in">(gated, gatedSink).has_value());
        expect(flow.connect<"out", "in">(ended, endedStage).has_value());
        expect(flow.connect<"out", "in">(endedStage, endedSink).has_value());
        const std::string gatedStageName{gatedStage.unique_name};
        const std::string endedName{ended.unique_name};
        const std::string endedStageName{endedStage.unique_name};
        const std::string loneName{lone.unique_name};

        qa_edit::EditSession<qa_edit::TestScheduler> session(std::move(flow));
        session.run();
        expect(qa_edit::awaitCondition([&] { return ended.state() == STOPPED && endedStage.state() == STOPPED && endedSink.state() == STOPPED && lone.state() == STOPPED && ended.out.nReaders() == 0UZ; })) << "the ending blocks did not stop" << fatal;
        expect(qa_edit::awaitCondition([&gated] { return gated.out.nReaders() == 2UZ; })) << "the stage and the sink do not both read the source" << fatal;

        const gr::property_map joined = session.accept(kEmplaceEdge, kEdgeEmplaced, edgeRequest(loneName, loneSink.unique_name));
        expect(listedNames(joined, "restartedBlocks").empty()) << "the reply names the source as restarted";
        expect(!qa_edit::refusedRestart(joined, loneName).empty()) << "the reply gives no reason for the source";

        const gr::property_map replaced = session.accept(kReplaceBlock, kBlockReplaced, {{"uniqueName", endedStageName}, {"type", tunable}});
        expect(listedNames(replaced, "restartedBlocks") == Names{std::string(endedSink.unique_name)}) << "the reply does not name the restarted sink alone";
        expect(!qa_edit::refusedRestart(replaced, endedName).empty()) << "the reply gives no reason for the source";
        expect(eq(ended.out.nReaders(), 0UZ)) << "the replacement reads a source that did not start";

        const auto refused = session.edit(kReplaceBlock, kBlockReplaced, {{"uniqueName", gatedStageName}, {"type", gr::meta::type_name<qa_edit::NeverStartingStage>()}});
        expect(!refused.has_value()) << "a replacement that did not start is accepted";
        expect(eq(gated.out.nReaders(), 1UZ)) << "a replacement that did not start reads the source";
        gated._open.store(true);
        expect(qa_edit::awaitCondition([&gatedSink] { return gatedSink._nReceived.load() == qa_edit::GatedSource::kSamples; })) << "the other reader of the source does not receive every sample";
        expect(qa_edit::awaitCondition([&gated] { return gated.out.available() == gated.out.bufferSize(); })) << "the source's ring stays held";

        session.stop();
        session.expectOneReplyEach();
    };
};
#endif
