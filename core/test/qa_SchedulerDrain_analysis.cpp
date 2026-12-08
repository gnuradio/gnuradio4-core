#include <boost/ut.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <utility>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

namespace qa_drain {

struct CountingSink : gr::Block<CountingSink> {
    gr::PortIn<int> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    std::size_t _nReceived = 0UZ;

    void processOne(int) { _nReceived++; }
};

constexpr gr::Size_t kDecimation = 4U;

// keeps the first sample of each chunk. Its epilogue makes one sample from the partial chunk when its span has room.
struct TailDecimator : gr::Block<TailDecimator, gr::Resampling<kDecimation, 1U, true>> {
    gr::PortIn<int>  in;
    gr::PortOut<int> out;

    GR_MAKE_REFLECTABLE(TailDecimator, in, out);

    std::size_t _epilogueSpan = 0UZ; // the output span the epilogue was handed

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        for (std::size_t i = 0UZ; i < outSpan.size(); ++i) {
            outSpan[i] = inSpan[i * kDecimation];
        }
        return gr::work::Status::OK;
    }

    gr::work::Status processEpilogue(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        _epilogueSpan = outSpan.size();
        if (inSpan.size() > 0UZ && outSpan.size() > 0UZ) {
            outSpan[0UZ] = inSpan[0UZ];
            outSpan.publish(1UZ);
        } else {
            outSpan.publish(0UZ);
        }
        return gr::work::Status::OK;
    }
};

// publishes its output ring and one sample more as fast as the ring takes them, then ends its stream
struct RingPlusOneSource : gr::Block<RingPlusOneSource> {
    gr::PortOut<int> out;

    GR_MAKE_REFLECTABLE(RingPlusOneSource, out);

    std::size_t _nItems     = 0UZ;
    std::size_t _nPublished = 0UZ;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        if (_nItems == 0UZ) {
            _nItems = out.bufferSize() + 1UZ;
        }
        const std::size_t n = std::min(outSpan.size(), _nItems - _nPublished);
        for (std::size_t i = 0UZ; i < n; ++i) {
            outSpan[i] = static_cast<int>(_nPublished + i);
        }
        outSpan.publish(n);
        _nPublished += n;
        return _nPublished == _nItems ? gr::work::Status::DONE : gr::work::Status::OK;
    }
};

// forwards the first sample it is handed and declines every later one. Its epilogue copies as much of its tail as its
// span holds.
struct FirstSampleRelay : gr::Block<FirstSampleRelay> {
    gr::PortIn<int>  in;
    gr::PortOut<int> out;

    GR_MAKE_REFLECTABLE(FirstSampleRelay, in, out);

    bool        _forwarded    = false;
    std::size_t _epilogueTail = 0UZ; // the input span the epilogue was handed
    std::size_t _epilogueSpan = 0UZ; // the output span the epilogue was handed

    gr::work::Status processBulk(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        if (_forwarded || inSpan.size() == 0UZ || outSpan.size() == 0UZ) {
            std::ignore = inSpan.consume(0UZ);
            outSpan.publish(0UZ);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        _forwarded   = true;
        outSpan[0UZ] = inSpan[0UZ];
        std::ignore  = inSpan.consume(1UZ);
        outSpan.publish(1UZ);
        return gr::work::Status::OK;
    }

    gr::work::Status processEpilogue(gr::InputSpanLike auto& inSpan, gr::OutputSpanLike auto& outSpan) {
        _epilogueTail       = inSpan.size();
        _epilogueSpan       = outSpan.size();
        const std::size_t n = std::min(inSpan.size(), outSpan.size());
        for (std::size_t i = 0UZ; i < n; ++i) {
            outSpan[i] = inSpan[i];
        }
        outSpan.publish(n);
        return gr::work::Status::OK;
    }
};

constexpr std::size_t kDrainStallCalls = 1024UZ; // idle calls after which a block with its input's end in view ends

constexpr auto kRunBound = std::chrono::seconds(5);

// runAndWait() on its own thread with a deadline, so a graph that fails to end fails the assertion
// instead of hanging ctest
template<typename TScheduler>
[[nodiscard]] bool runWithin(TScheduler& scheduler, std::chrono::milliseconds bound) {
    std::mutex              mutex;
    std::condition_variable finished;
    bool                    returned = false;

    std::thread runner([&scheduler, &mutex, &finished, &returned] {
        std::ignore = scheduler.runAndWait();
        {
            std::lock_guard lock(mutex);
            returned = true;
        }
        finished.notify_one();
    });

    bool inTime = false;
    {
        std::unique_lock lock(mutex);
        inTime = finished.wait_for(lock, bound, [&returned] { return returned; });
    }
    if (!inTime) {
        scheduler.requestStop(); // release the run loop so the process can still exit
    }
    runner.join();
    return inTime;
}

// The relay holds its full input ring at the end of its stream. The decimator holds the relay's first sample, less than
// one chunk. The relay's output then has room for one sample less than the relay's tail. Its epilogue waits for that
// room until the wait stalls and is then handed the room the output has.
template<typename TScheduler>
void expectEpilogueWaitEndsUnderScheduler() {
    using namespace boost::ut;
    gr::Graph flow;
    auto&     source    = flow.emplaceBlock<RingPlusOneSource>();
    auto&     relay     = flow.emplaceBlock<FirstSampleRelay>();
    auto&     decimator = flow.emplaceBlock<TailDecimator>();
    auto&     sink      = flow.emplaceBlock<CountingSink>();
    expect(flow.connect<"out", "in">(source, relay).has_value());
    expect(flow.connect<"out", "in">(relay, decimator).has_value());
    expect(flow.connect<"out", "in">(decimator, sink).has_value());

    TScheduler scheduler;
    // a worker parked once per waiting call would take longer than the bound
    const std::size_t parkedWaitMs = std::size_t{scheduler.settings.timeout_ms.value} * kDrainStallCalls;
    const std::size_t boundMs      = static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(kRunBound).count());
    expect(fatal(gt(parkedWaitMs, boundMs)));
    expect(scheduler.exchange(std::move(flow)).has_value());
    expect(runWithin(scheduler, std::chrono::duration_cast<std::chrono::milliseconds>(kRunBound))) << "the epilogue's wait for room held the graph open";

    const std::size_t ring = relay.out.bufferSize();
    expect(eq(relay._epilogueTail, source.out.bufferSize())) << "the relay's input ring was not full at its end";
    expect(eq(relay._epilogueSpan, ring - 1UZ)) << "the epilogue was not handed the room the output has";
    const std::size_t nDecimated = 1UZ + relay._epilogueSpan;
    expect(eq(sink._nReceived, (nDecimated + kDecimation - 1UZ) / kDecimation)) << "the samples the relay wrote did not all reach the sink";
}

} // namespace qa_drain

const boost::ut::suite<"end-of-stream drain"> drainTests = [] {
    using namespace boost::ut;
    using enum gr::lifecycle::State;

    "a block whose epilogue waits for room ends its stream within the bound under single_threaded_blocking"_test = [] { qa_drain::expectEpilogueWaitEndsUnderScheduler<gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded_blocking>>(); };

    "a block whose epilogue waits for room ends its stream within the bound under multi_threaded_blocking"_test = [] { qa_drain::expectEpilogueWaitEndsUnderScheduler<gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multi_threaded_blocking>>(); };
};
