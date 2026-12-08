#include <boost/ut.hpp>

#include <gnuradio-4.0/meta/UnitTestHelper.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#if not defined(__EMSCRIPTEN__) && not defined(__APPLE__)
namespace {

// Tasks that hold their workers until released. Each task records the name and the affinity mask of its worker. An
// instance declared before the pool outlives the workers that read it.
struct HeldWorkers {
    struct Worker {
        std::string       name;
        std::vector<bool> mask;
    };

    std::mutex               mutex;
    std::condition_variable  changed;
    std::vector<Worker>      workers;
    std::vector<std::string> releasedNames;
    bool                     releasedAll = false;

    // Queues up to nTasks tasks and waits until each queued task holds a worker. Returns the message of the refusal
    // that stops the queueing, or an empty string when the pool takes every task.
    std::string hold(gr::thread_pool::BasicThreadPool& pool, std::size_t nTasks) {
        std::string refusal;
        std::size_t nQueued = 0UZ;
        try {
            for (; nQueued < nTasks; ++nQueued) {
                pool.execute([this] { holdWorker(); });
            }
        } catch (const std::exception& e) {
            refusal = e.what();
        }
        std::unique_lock lock(mutex);
        changed.wait(lock, [this, nQueued] { return workers.size() >= nQueued; });
        return refusal;
    }

    // The mask of the worker with the given name, or an empty mask when no task ran on that worker.
    [[nodiscard]] std::vector<bool> maskOf(std::string_view name) const {
        const auto found = std::ranges::find(workers, name, &Worker::name);
        return found == workers.end() ? std::vector<bool>{} : found->mask;
    }

    // Releases the task held by the worker with the given name.
    void release(std::string name) {
        {
            std::scoped_lock lock(mutex);
            releasedNames.push_back(std::move(name));
        }
        changed.notify_all();
    }

    void releaseAll() {
        {
            std::scoped_lock lock(mutex);
            releasedAll = true;
        }
        changed.notify_all();
    }

private:
    void holdWorker() {
        std::unique_lock  lock(mutex);
        const std::string name = gr::thread_pool::thread::getThreadName();
        workers.push_back({.name = name, .mask = gr::thread_pool::thread::getThreadAffinity()});
        changed.notify_all();
        changed.wait(lock, [this, &name] { return releasedAll || std::ranges::find(releasedNames, name) != releasedNames.end(); });
    }
};

// Two CPUs of the calling thread. The pool's mask holds both, and each stripe holds one.
struct TwoCpuMask {
    std::vector<bool>                pool;
    std::array<std::vector<bool>, 2> stripes;
};

// Returns no mask when the calling thread may run on fewer than nCallerCpus CPUs.
std::optional<TwoCpuMask> twoCpuMask(std::size_t nCallerCpus) {
    const std::vector<bool>  callerMask = gr::thread_pool::thread::getThreadAffinity();
    std::vector<std::size_t> callerCpus;
    for (std::size_t cpu = 0UZ; cpu < callerMask.size(); ++cpu) {
        if (callerMask[cpu]) {
            callerCpus.push_back(cpu);
        }
    }
    if (callerCpus.size() < nCallerCpus) {
        return std::nullopt;
    }
    TwoCpuMask mask{.pool = std::vector<bool>(callerMask.size(), false), .stripes = {}};
    mask.stripes.fill(mask.pool);
    for (std::size_t i = 0UZ; i < mask.stripes.size(); ++i) {
        mask.pool[callerCpus[i]]       = true;
        mask.stripes[i][callerCpus[i]] = true;
    }
    return mask;
}

std::string bits(const std::vector<bool>& mask) {
    std::string text;
    for (const bool cpuSet : mask) {
        text.push_back(cpuSet ? '1' : '0');
    }
    return text;
}

} // namespace
#endif

// A case declares the state that its tasks use before the pool, whose destructor joins the workers before that state
// ends. A task whose state ends before its pool holds that state through a shared pointer.
const boost::ut::suite<"gr::thread_pool GR4 default"> defaultThreadPool = [] {
    using namespace boost::ut;

#if not defined(__EMSCRIPTEN__) && not defined(__APPLE__)

    "ThreadPool: readers and new workers see only the masks and policies that another thread sets"_test = [] {
        using namespace gr::thread_pool;

        const std::optional<TwoCpuMask> mask = twoCpuMask(2UZ);
        if (!mask) {
            boost::ut::log << "skipped: the calling thread may run on fewer than two CPUs";
            return;
        }

        // One thread sets the two stripes in turn, each followed by the default scheduling policy. Meanwhile the
        // calling thread reads the pool's mask and policy and makes the pool start four workers. An IO-bound worker
        // runs on the whole mask. Each worker therefore runs on one of the stripes.
        constexpr std::size_t kRounds = 200UZ;
        constexpr std::size_t kReads  = 100UZ;
        HeldWorkers           held;
        BasicThreadPool       pool("ConcurrentMaskTest", TaskType::IO_BOUND, 0U, 4U);
        pool.setAffinityMask(mask->stripes[0]);
        std::atomic<bool> setterDone{false};
        std::string       setterFailure;
        std::jthread      setter([&pool, &mask, &setterDone, &setterFailure] {
            try {
                for (std::size_t round = 0UZ; round < kRounds; ++round) {
                    pool.setAffinityMask(mask->stripes[round % mask->stripes.size()]);
                    pool.setThreadSchedulingPolicy(thread::Policy::OTHER, 0);
                    std::this_thread::yield();
                }
            } catch (const std::exception& e) {
                setterFailure = e.what();
            }
            setterDone = true;
        });

        const auto  isStripe    = [&mask](const std::vector<bool>& candidate) { return std::ranges::find(mask->stripes, candidate) != mask->stripes.end(); };
        std::size_t nReads      = 0UZ;
        std::size_t nUnsetReads = 0UZ;
        const auto  readBack    = [&] {
            const bool setValues = isStripe(pool.getAffinityMask()) && pool.getSchedulingPolicy() == thread::Policy::OTHER && pool.getSchedulingPriority() == 0;
            nUnsetReads += setValues ? 0UZ : 1UZ;
            ++nReads;
        };
        for (std::size_t read = 0UZ; read < kReads; ++read) {
            readBack();
        }
        const std::string refusal = held.hold(pool, 4UZ);
        while (!setterDone) {
            readBack();
        }
        setter.join();
        held.releaseAll();

        expect(setterFailure.empty()) << std::format("setting the mask or the policy failed: {}", setterFailure);
        expect(refusal.empty()) << std::format("a worker was refused: {}", refusal);
        expect(eq(nUnsetReads, 0UZ)) << std::format("{} of {} reads returned a mask or a policy that no call set", nUnsetReads, nReads);
        expect(eq(held.workers.size(), 4UZ)) << "a task did not start";
        for (const HeldWorkers::Worker& worker : held.workers) {
            expect(isStripe(worker.mask)) << std::format("worker {} runs on '{}', which is neither stripe", worker.name, bits(worker.mask));
        }
    };

#endif

    "ThreadPool: a task submitted to an idle worker never waits for the keep-alive"_test = [] {
        using namespace gr::thread_pool;
        using Clock = std::chrono::steady_clock;

        std::binary_semaphore started{0};
        // the pool starts its only worker at the first task, after the keep-alive is set
        BasicThreadPool pool("IdleWakeUpTest", TaskType::IO_BOUND, 0U, 1U);
        pool.keepAliveDuration = std::chrono::seconds(1);

        // the delays sweep the moment the idle worker blocks on the condition variable
        constexpr std::size_t kSubmissions = 50'000UZ;
        Clock::duration       longestWait{};
        bool                  allStarted = true;
        for (std::size_t i = 0UZ; i < kSubmissions; ++i) {
            const Clock::time_point submitAfter = Clock::now() + std::chrono::nanoseconds((i * 37UZ) % 20'000UZ);
            while (Clock::now() < submitAfter) {
            }
            const Clock::time_point submitted = Clock::now();
            pool.execute([&started] { started.release(); });
            // The wait is bounded. A task that never starts fails the case.
            if (!started.try_acquire_for(2 * pool.keepAliveDuration)) {
                allStarted = false;
                break;
            }
            longestWait = std::max(longestWait, Clock::now() - submitted);
        }
        const auto longestWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(longestWait).count();
        expect(allStarted) << "a task did not start";
        expect(lt(longestWaitMs, (pool.keepAliveDuration / 2).count())) << "a task waited for the worker's keep-alive timeout";
    };

    "ThreadPool: tasks submitted at once from several threads each start on a worker of their own"_test = [] {
        using namespace gr::thread_pool;
        using Clock = std::chrono::steady_clock;

        // Each task waits until every task of its round has started. A task queued behind a busy worker while the pool
        // could still add one does not start within the round.
        constexpr std::size_t kRounds = 500UZ;
        for (const std::size_t nSubmitters : {4UZ, 8UZ}) {
            std::size_t firstStuckRound = kRounds;
            for (std::size_t round = 0UZ; round < kRounds && firstStuckRound == kRounds; ++round) {
                std::atomic<std::size_t> nStarted{0UZ};
                std::atomic<bool>        go{false};
                std::atomic<bool>        stuck{false};
                BasicThreadPool          pool("ConcurrentSubmitTest", TaskType::IO_BOUND, 1U, static_cast<std::uint32_t>(nSubmitters));
                pool.waitUntilInitialised();
                std::vector<std::thread> submitters;
                for (std::size_t i = 0UZ; i < nSubmitters; ++i) {
                    submitters.emplace_back([&] {
                        // the submitters spin on the flag and reach execute() together
                        while (!go.load(std::memory_order_acquire)) {
                        }
                        pool.execute([&] {
                            nStarted.fetch_add(1UZ);
                            const Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);
                            while (nStarted.load() < nSubmitters) {
                                if (Clock::now() > deadline) {
                                    stuck = true;
                                    break;
                                }
                                std::this_thread::yield();
                            }
                        });
                    });
                }
                go.store(true, std::memory_order_release);
                for (std::thread& submitter : submitters) {
                    submitter.join();
                }
                const Clock::time_point deadline = Clock::now() + std::chrono::seconds(10);
                while (nStarted.load() < nSubmitters && !stuck.load() && Clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (stuck.load() || nStarted.load() < nSubmitters) {
                    firstStuckRound = round;
                }
            }
            expect(eq(firstStuckRound, kRounds)) << std::format("with {} submitters a task did not start in round {}", nSubmitters, firstStuckRound);
        }
    };

    "ThreadPool: a task submitted as the idle worker's keep-alive expires still runs"_test = [] {
        using namespace gr::thread_pool;
        using Clock = std::chrono::steady_clock;

        // with no minimum, the pool's only worker leaves at its keep-alive and the next task starts a new one
        BasicThreadPool pool("KeepAliveExitTest", TaskType::IO_BOUND, 0U, 1U);
        pool.keepAliveDuration = std::chrono::milliseconds(1);

        // the delays after each task sweep the end of the worker's keep-alive
        constexpr std::size_t kSubmissions = 2'000UZ;
        bool                  allStarted   = true;
        std::size_t           maxHeld      = 0UZ;
        for (std::size_t i = 0UZ; i < kSubmissions; ++i) {
            auto started = std::make_shared<std::promise<void>>();
            auto future  = started->get_future();
            pool.execute([started] { started->set_value(); });
            if (future.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
                allStarted = false;
                break;
            }
            // a worker that left and is not yet joined still holds its thread
            maxHeld = std::max(maxHeld, pool.numThreadsHeld());

            const Clock::time_point submitAfter = Clock::now() + pool.keepAliveDuration - std::chrono::microseconds(30) + std::chrono::nanoseconds((i * 61UZ) % 120'000UZ);
            while (Clock::now() < submitAfter) {
            }
        }
        expect(allStarted) << "a task queued as the worker left was never started";
        expect(le(maxHeld, static_cast<std::size_t>(pool.maxThreads()))) << "the pool held more threads than its maximum";
        expect(eq(pool.numTasksQueued(), 0UZ));
    };
};

#ifndef GR_MAX_WASM_THREAD_COUNT
#define GR_MAX_WASM_THREAD_COUNT 60 // fallback
#endif

const boost::ut::suite<"gr::thread_pool Manager WASM"> _wasm = [] {
    using namespace boost::ut;
    using namespace gr::thread_pool;

    "Manager: WASM exhausting available threads"_test = [] {
        Manager& manager = Manager::instance();
#ifdef __EMSCRIPTEN__
        const std::size_t poolMaxThreads = gr::thread_pool::thread::getThreadLimit();
        const auto        taskSleep      = std::chrono::seconds(20);
#else
        const std::size_t poolMaxThreads = std::min<std::size_t>(50UZ, gr::thread_pool::thread::getThreadLimit());
        const auto        taskSleep      = std::chrono::seconds(2);
#endif
        // replace IO pool to unlimited upper bound
        manager.replacePool(std::string(kDefaultIoPoolId), std::make_shared<ThreadPoolWrapper>(std::make_unique<BasicThreadPool>(kDefaultIoPoolId, TaskType::IO_BOUND, 1U, static_cast<std::uint32_t>(poolMaxThreads)), "CPU"));
        std::shared_ptr<TaskExecutor> pool = manager.get(gr::thread_pool::kDefaultIoPoolId);

        std::println("HW threads = {} - max wasm threads: {} actual: {} - pool max size: {}", //
            std::thread::hardware_concurrency(), gr::thread_pool::thread::getThreadLimit(), gr::thread_pool::getTotalThreadCount(), pool->maxThreads());
        std::atomic<std::size_t> unexpectedExceptions{0UZ};
        std::atomic<std::size_t> expectedExceptions{0UZ};
        for (std::size_t i = 0UZ; i < poolMaxThreads + 10UZ; ++i) {
            if (i >= (poolMaxThreads - 10UZ)) {
                std::println("start thread {}", i);
            }
            try {
                pool->execute([taskSleep] {
                    std::this_thread::sleep_for(taskSleep); // purposeful sleep
                });
            } catch (std::exception& e) {
                std::println("exception thrown: {} for {} threads", e, gr::thread_pool::getTotalThreadCount());
                expectedExceptions.fetch_add(1UZ, std::memory_order_relaxed);
            } catch (...) {
                std::println("unknown exception thrown for {} threads", gr::thread_pool::getTotalThreadCount());
                unexpectedExceptions.fetch_add(1UZ, std::memory_order_relaxed);
            }
            if ((expectedExceptions.load() + unexpectedExceptions.load()) >= 10UZ) {
                break;
            }
        }
        std::println("number of exceptions thrown: {} unexpeced: {}", expectedExceptions.load(), unexpectedExceptions.load());
#ifdef __EMSCRIPTEN__
        expect(gt(expectedExceptions.load(), 0UZ)) << fatal << "creating more threads than kThreadLimit should throw with expected exception";
#endif
        expect(eq(unexpectedExceptions.load(), 0UZ)) << fatal << "caught unexpected exception";
    };
};
