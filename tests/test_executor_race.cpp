// Focused stress test for the ClientThreadExecutor scheduling pattern.
//
// Uses the REAL LeviLamina container code (header-only, no game needed):
//   ll::data::ConcurrentPriorityQueue + ll::data::CancellableCallback
// and replicates ClientThreadExecutor::update() exactly:
//   - one pump thread loops try_pop_if (predicate: due => moveTo + run)
//   - N poster threads emplace tasks concurrently (the cross-thread pattern
//     the compose hook used before the watch-tick handoff; all other mod
//     posts originate on the pump thread itself)
// Failure = a posted task never runs, or runs more than once. A correct
// concurrent queue must never lose or duplicate tasks regardless of timing,
// so the pass criterion is exact (no wall-clock assumptions, only a generous
// overall timeout to avoid hanging CI on a stall).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include <ll/api/data/CancellableCallback.h>
#include <ll/api/data/ConcurrentPriorityQueue.h>

namespace {

struct RaceWork {
    uint64_t                                             time;
    std::shared_ptr<ll::data::CancellableCallback>       callback;
};

struct RaceWorkCmp {
    bool operator()(RaceWork const& x, RaceWork const& y) const { return x.time > y.time; }
};

using RaceQueue = ll::data::concurrent_priority_queue<RaceWork, RaceWorkCmp>;

struct RaceState {
    RaceQueue*              queue;
    std::atomic<uint64_t>*  frame;
    std::vector<std::atomic<int>>* seen; // per-id execution counts
    std::atomic<long long>* executed;
    std::atomic<bool>*      stop;
};

// Mirrors ClientThreadExecutor::Impl::SharedImpl::update (pop loop + frame++).
void racePump(RaceState* s) {
    for (;;) {
        if (s->stop->load(std::memory_order_relaxed)) return;
        auto now = s->frame->load(std::memory_order_relaxed);
        while (s->queue->try_pop_if([&](RaceWork& w) {
            if (w.time <= now) {
                w.callback->moveTo([&](auto&& fn) {
                    fn();
                    return true;
                });
                return true;
            }
            return false;
        })) {
        }
        s->frame->fetch_add(1, std::memory_order_relaxed);
    }
}

bool runOneRound(int posters, int perPoster, uint64_t horizon, int alreadyDueEvery) {
    RaceQueue                      queue;
    std::atomic<uint64_t>          frame{0};
    std::atomic<bool>              stop{false};
    std::atomic<long long>         executed{0};
    std::atomic<long long>         emplaced{0};
    std::atomic<bool>              posterFailed{false};
    const long long                total = (long long)posters * perPoster;
    std::vector<std::atomic<int>>  seen((size_t)total);
    for (auto& c : seen) c.store(0, std::memory_order_relaxed);

    RaceState st{&queue, &frame, &seen, &executed, &stop};
    std::thread pump(racePump, &st);

    auto poster = [&](int base) {
        try {
            for (int i = 0; i < perPoster; ++i) {
                long long const id = (long long)base + i;
                uint64_t now = frame.load(std::memory_order_relaxed);
                // Mix of already-due and near-future tasks (hits the
                // fresh-push back-branch as well as the heapified top).
                uint64_t t = (alreadyDueEvery > 0 && (i % alreadyDueEvery) == 0)
                               ? 0
                               : now + (uint64_t)(i % (int)horizon);
                auto cb = std::make_shared<ll::data::CancellableCallback>(
                    [&, id] {
                        seen[(size_t)id].fetch_add(1, std::memory_order_relaxed);
                        executed.fetch_add(1, std::memory_order_relaxed);
                    }
                );
                queue.emplace(t, cb);
                emplaced.fetch_add(1, std::memory_order_relaxed);
            }
        } catch (...) {
            posterFailed.store(true, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    for (int p = 0; p < posters; ++p) threads.emplace_back(poster, p * perPoster);
    for (auto& th : threads) th.join();

    // Wait for the pump to drain everything (bounded so a stall fails loudly).
    auto const deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (executed.load(std::memory_order_relaxed) < total
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_relaxed);
    pump.join();

    if (posterFailed.load()) {
        std::printf("  race: poster thread threw\n");
        return false;
    }
    if (emplaced.load() != total) {
        std::printf("  race: emplaced=%lld expected=%lld\n", emplaced.load(), total);
        return false;
    }
    if (executed.load() != total) {
        std::printf(
            "  race: LOST TASKS executed=%lld posted=%lld\n", executed.load(), total
        );
        return false;
    }
    for (long long i = 0; i < total; ++i) {
        int n = seen[(size_t)i].load(std::memory_order_relaxed);
        if (n != 1) {
            std::printf("  race: task %lld ran %d times\n", i, n);
            return false;
        }
    }
    return true;
}

} // namespace

// Entry point called from the ppo_tests suite. Returns true on pass.
bool runExecutorRaceTests() {
    // Round 1: heavy cross-thread churn, mixed due/future times.
    if (!runOneRound(4, 3000, 64, 7)) return false;
    // Round 2: poster threads racing a fast pump with mostly immediately-due
    // tasks (maximizes same-batch push+pop overlap).
    if (!runOneRound(4, 2000, 4, 1)) return false;
    // Round 3: single poster, all future — sanity baseline.
    if (!runOneRound(1, 2000, 256, 0)) return false;
    return true;
}
