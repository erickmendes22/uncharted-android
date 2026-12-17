// SPDX-License-Identifier: GPL-2.0-or-later
// Exercises the production completion counter, copy pool and owner-fault handoff.
// Optional benchmark compares the original yield loop with the real counter.
// Input sizes/delays are caller supplied; no device timing or FPS is simulated.
#include "bbport_completion.h"
#include "bbport_copy.h"
#include "video_core/renderer_vulkan/elden_delivery.h"
#include "bbport_owner_wait.h"

#include <algorithm>
#include <array>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <latch>
#include <string_view>
#include <thread>
#include <vector>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

// Only platform boundaries are replaced. The algorithms under test are linked
// from production, including the real copy-pool queue and callback epochs.
extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
namespace Common { void SetCurrentThreadName(const char*) {} }

using u64 = std::uint64_t;
using namespace std::chrono_literals;
static std::thread::id owner_id;
static bool OwnsCaches() { return std::this_thread::get_id() == owner_id; }
static u64 Clock(clockid_t id) {
    timespec value{};
    assert(clock_gettime(id, &value) == 0);
    return u64(value.tv_sec) * 1000000000ULL + u64(value.tv_nsec);
}
static void Pin(const char* variable) {
    if (const char* env = std::getenv(variable)) {
        cpu_set_t set;
        CPU_ZERO(&set);
        const int cpu = std::atoi(env);
        assert(cpu >= 0 && cpu < CPU_SETSIZE);
        CPU_SET(cpu, &set);
        assert(pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0);
    }
}

static void CounterCorrectness() {
    BbCompletion::Counter completed;
    assert(!completed.Wait(0));
    completed.Publish(1);
    assert(!completed.Wait(1));
    // Race the check, waiter registration and publication repeatedly. The
    // non-atomic payload must be visible before every wait returns.
    constexpr unsigned races = 4096;
    std::barrier boundary{2};
    u64 payload = 0;
    std::thread publisher([&] {
        for (unsigned i = 2; i < races + 2; ++i) {
            boundary.arrive_and_wait();
            if (i % 3 == 0) std::this_thread::yield();
            payload = u64(i) * 17;
            completed.Publish(i);
            boundary.arrive_and_wait();
        }
    });
    for (unsigned i = 2; i < races + 2; ++i) {
        boundary.arrive_and_wait();
        completed.Wait(i, i % 2 ? 0 : 20);
        assert(payload == u64(i) * 17);
        boundary.arrive_and_wait();
    }
    publisher.join();

    BbCompletion::Counter concurrent;
    std::array<u64, 64> values{};
    std::vector<std::thread> producers;
    for (unsigned p = 0; p < 4; ++p) {
        producers.emplace_back([&, p] {
            for (unsigned i = p; i < values.size(); i += 4) {
                values[i] = u64(i) * i + 1;
                concurrent.CompleteOne();
            }
        });
    }
    concurrent.Wait(values.size(), 0);
    for (unsigned i = 0; i < values.size(); ++i) assert(values[i] == u64(i) * i + 1);
    for (auto& thread : producers) thread.join();

    // Different target counts and simultaneous waiters must not consume each
    // other's notification or leave a larger target sleeping indefinitely.
    BbCompletion::Counter multiple;
    std::array<u64, 6> targets{2, 4, 8, 16, 32, 64};
    std::barrier start{int(targets.size() + 1)};
    std::vector<std::thread> waiters;
    std::atomic<unsigned> done{0};
    for (const auto target : targets) {
        waiters.emplace_back([&, target] {
            start.arrive_and_wait();
            multiple.Wait(target, 0);
            assert(multiple.Load() >= target);
            done.fetch_add(1, std::memory_order_relaxed);
        });
    }
    start.arrive_and_wait();
    for (u64 i = 1; i <= 64; ++i) {
        if (!(i % 4)) std::this_thread::sleep_for(50us);
        multiple.Publish(i);
    }
    for (auto& thread : waiters) thread.join();
    assert(done.load() == targets.size());
}

static void OwnerHandoff() {
    owner_id = std::this_thread::get_id();
    BbOwnerWait::owns_caches = OwnsCaches;
    BbCompletion::Counter completed;
    std::function<void()> queued;
    std::latch enqueued{1};
    unsigned runs = 0;
    std::thread helper([&] {
        BbOwnerWait::helper_thread = true;
        BbOwnerWait::RunFromHelper([&] { ++runs; }, [&](auto command) {
            queued = std::move(command);
            enqueued.count_down();
        });
        completed.Publish(1);
    });
    enqueued.wait();
    {
        BbOwnerWait::Scope owner_wait;
        completed.Wait(1, 0);
    }
    helper.join();
    assert(runs == 1);
    queued(); // The old command remains queued but must not repeat the work.
    assert(runs == 1);
    BbOwnerWait::owns_caches = nullptr;
}

static void PoolCorrectness() {
    const bool enabled = BbCopy::Enabled();
    constexpr unsigned count = 1024;
    std::vector<u64> source(count), destination(count);
    for (unsigned i = 0; i < count; ++i) source[i] = u64(i) * 1949 + 7;
    auto copy = [](const BbCopy::Item& item) {
        std::memcpy(reinterpret_cast<void*>(item.destination),
                    reinterpret_cast<const void*>(item.source), item.size);
    };
    std::vector<unsigned> callbacks;
    for (unsigned i = 0; i < count; ++i) {
        BbCopy::QueueCopy({copy, nullptr, reinterpret_cast<u64>(&source[i]),
                           reinterpret_cast<u64>(&destination[i]), sizeof(u64), 0});
        if ((i + 1) % 128 == 0) {
            const unsigned end = i + 1;
            BbCopy::AfterCopies([&, end] {
                for (unsigned k = 0; k < end; ++k) assert(source[k] == destination[k]);
                callbacks.push_back(end);
            });
        }
    }
    BbCopy::WaitAsync();
    assert(source == destination && callbacks.size() == 8);
    for (unsigned i = 0; i < callbacks.size(); ++i) assert(callbacks[i] == (i + 1) * 128);
    std::atomic<unsigned> parallel{0};
    BbCopy::ParallelFor(128, [&](std::size_t) { parallel.fetch_add(1); });
    assert(parallel == 128);
    if (!enabled) return;

    // Run with BB_COPY_THREADS=2: both workers hold existing tasks. Newly
    // submitted work must wake WaitAll so its caller can help and unblock them.
    std::latch occupied{2};
    std::latch release{1};
    for (unsigned i = 0; i < 2; ++i) BbCopy::Async([&] {
        occupied.count_down(); release.wait();
    });
    occupied.wait();
    std::latch entering{1};
    std::atomic<bool> returned{false};
    std::thread waiter([&] {
        entering.count_down();
        BbCopy::WaitAsync();
        returned.store(true);
    });
    entering.wait();
    std::this_thread::sleep_for(2ms);
    assert(!returned.load());
    BbCopy::Async([&] { release.count_down(); });
    waiter.join();
    assert(returned.load());

    // A draining callback is part of completion. Do not return merely because
    // the task count reached zero; callbacks may enqueue the next epoch too.
    std::latch task_started{1}, allow_task{1};
    unsigned callback_stage = 0;
    BbCopy::Async([&] { task_started.count_down(); allow_task.wait(); });
    task_started.wait();
    BbCopy::AfterCopies([&] {
        std::this_thread::sleep_for(1ms);
        callback_stage = 1;
        BbCopy::Async([&] { destination[0] = 42; });
        BbCopy::AfterCopies([&] {
            assert(destination[0] == 42);
            callback_stage = 2;
        });
    });
    allow_task.count_down();
    BbCopy::WaitAsync();
    assert(callback_stage == 2);
}

static void ScopedCopyFenceCorrectness() {
    unsigned value = 0;
    BbCopy::Async([&] { value = 17; });
    BbCopy::WaitFence(BbCopy::CaptureFence());
    assert(value == 17);
    if (!BbCopy::Enabled()) return;
    for (int i = 0; i < 250; ++i) {
        std::latch old_start{1}, old_release{1}, late_start{1}, late_release{1};
        unsigned old = 0, callback = 0;
        BbCopy::Async([&] { old_start.count_down(); old_release.wait(); old = 17; });
        old_start.wait();
        BbCopy::AfterCopies([&] { assert(old == 17); callback = 42; });
        const auto fence = BbCopy::CaptureFence();
        BbCopy::Async([&] { late_start.count_down(); late_release.wait(); });
        late_start.wait();
        std::thread waiter([&] {
            assert(BbCopy::WaitFence(fence));
            assert(old == 17 && callback == 42);
        });
        old_release.count_down();
        waiter.join();
        late_release.count_down();
        BbCopy::WaitAsync();
    }
}

struct YieldCounter {
    std::atomic<u64> value{0};
    void Publish(u64 target) { value.store(target, std::memory_order_release); }
    bool Wait(u64 target) {
        while (value.load(std::memory_order_acquire) < target) std::this_thread::yield();
        return false;
    }
};

struct Options { u64 bytes = 65536, items = 16, rounds = 32, hold_us = 0; };
template <class Counter>
static void Benchmark(const Options& options, const char* mode) {
    assert(options.bytes && options.items && options.items <= options.bytes);
    assert(options.rounds && options.rounds <= 4096 && options.hold_us <= 100000);
    std::vector<unsigned char> source(options.bytes), destination(options.bytes);
    for (u64 i = 0; i < options.bytes; ++i) source[i] = (i * 17 + 3) % 251;
    Counter completed;
    std::barrier boundary{2};
    u64 producer_cpu = 0, ready_ns = 0;
    constexpr u64 warmup = 8;
    std::thread producer([&] {
        Pin("BB_TEST_PRODUCER_CPU");
        for (u64 r = 0; r < options.rounds + warmup; ++r) {
            boundary.arrive_and_wait();
            const u64 cpu_start = Clock(CLOCK_THREAD_CPUTIME_ID);
            if (options.hold_us) std::this_thread::sleep_for(std::chrono::microseconds(options.hold_us));
            for (u64 i = 0; i < options.items; ++i) {
                const u64 begin = options.bytes * i / options.items;
                const u64 end = options.bytes * (i + 1) / options.items;
                std::memcpy(destination.data() + begin, source.data() + begin, end - begin);
                if (i + 1 == options.items) ready_ns = Clock(CLOCK_MONOTONIC);
                completed.Publish(r * options.items + i + 1);
            }
            producer_cpu = Clock(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
            boundary.arrive_and_wait();
        }
    });
    Pin("BB_TEST_WAITER_CPU");
    std::printf("mode,round,bytes,items,hold_us,wait_wall_ns,wait_cpu_ns,producer_cpu_ns,wake_ns,parked,checksum\n");
    for (u64 r = 0; r < options.rounds + warmup; ++r) {
        boundary.arrive_and_wait();
        const u64 wall_start = Clock(CLOCK_MONOTONIC), cpu_start = Clock(CLOCK_THREAD_CPUTIME_ID);
        const bool parked = completed.Wait((r + 1) * options.items);
        const u64 wall_end = Clock(CLOCK_MONOTONIC), cpu_end = Clock(CLOCK_THREAD_CPUTIME_ID);
        boundary.arrive_and_wait();
        assert(source == destination);
        u64 checksum = 0;
        for (u64 i = 0; i < options.bytes; i += 4096) checksum = checksum * 131 + destination[i];
        if (r >= warmup) std::printf("%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%llu\n", mode,
            (unsigned long long)(r - warmup), (unsigned long long)options.bytes,
            (unsigned long long)options.items, (unsigned long long)options.hold_us,
            (unsigned long long)(wall_end - wall_start), (unsigned long long)(cpu_end - cpu_start),
            (unsigned long long)producer_cpu, (unsigned long long)(wall_end - ready_ns),
            parked, (unsigned long long)checksum);
    }
    producer.join();
}

static void OrderedDelivery() {
    using namespace EldenDelivery;
    static_assert(KeepGraphics(true, true, false, 3, 1280, 720));
    static_assert(!KeepGraphics(false, true, false, 3, 1280, 720));
    static_assert(!KeepGraphics(true, false, false, 3, 1280, 720));
    static_assert(!KeepGraphics(true, true, true, 3, 1280, 720));
    static_assert(!KeepGraphics(true, true, false, 2, 1280, 720));
    static_assert(!KeepGraphics(true, true, false, 3, 1280, 719));

    assert(!CanPublish(true, true, 1, 1, 0, 0));
    assert(!CanPublish(true, false, 0, 1, 0, 0));
    assert(!CanPublish(false, false, 1, 1, 0, 0));
    assert(CanPublish(true, false, 1, 1, 0, 0));
    assert(!CanPublish(true, false, 1, 1, 2, 3));
    BbCopy::WaitAsync();
    assert(BbCopy::TryIdleSignal());
    if (BbCopy::Enabled()) {
        std::latch release{1};
        BbCopy::Async([&] { release.wait(); });
        assert(!BbCopy::TryIdleSignal());
        release.count_down();
        BbCopy::WaitAsync();
        assert(BbCopy::TryIdleSignal());
    }
    // Delay the recorder relative to the producer. Mix recorder-only
    // copies, pool work and direct labels. No label may pass either kind.
    constexpr unsigned n = 4096;
    std::vector<unsigned> copied(n), recorded(n);
    std::atomic<unsigned> next{};
    BbCompletion::Counter done;
    std::vector<std::function<void()>> delayed;
    for (unsigned i = 0; i < n; ++i) {
        BbCopy::Async([&, i] { copied[i] = i + 1; });
        const bool pending = i % 7 == 5;
        auto label = [&, i, pending] {
            assert(copied[i] == i + 1);
            assert(!pending || recorded[i] == i + 1);
            const auto previous = next.fetch_add(1);
            assert(previous == i);
            done.CompleteOne();
        };
        if (CanPublish(true, i % 11 == 6, !pending, 1, done.Load(), i) && BbCopy::TryIdleSignal()) {
            assert(delayed.empty());
            label();
        } else {
            delayed.emplace_back([&, i, label = std::move(label)] {
                recorded[i] = i + 1;
                BbCopy::AfterCopies(label);
            });
            assert(!CanPublish(true, false, 1, 1, done.Load(), i + 1));
        }
        if (i % 17 == 16 || i + 1 == n) {
            for (auto& task : delayed) task();
            delayed.clear();
        }
    }
    BbCopy::WaitAsync();
    done.Wait(n);
    assert(next == n);
}

int main(int argc, char** argv) {
    alarm(40); // A lost wakeup or owner/helper deadlock fails the test.
    if (argc > 1) {
        assert(argc >= 3 && std::string_view(argv[1]) == "--benchmark");
        const std::string_view mode = argv[2];
        Options options;
        for (int i = 3; i < argc; i += 2) {
            assert(i + 1 < argc);
            const auto value = std::strtoull(argv[i + 1], nullptr, 10);
            const std::string_view name = argv[i];
            if (name == "--bytes") options.bytes = value;
            else if (name == "--items") options.items = value;
            else if (name == "--rounds") options.rounds = value;
            else if (name == "--hold-us") options.hold_us = value;
            else std::abort();
        }
        if (mode == "yield") Benchmark<YieldCounter>(options, "yield");
        else if (mode == "park") Benchmark<BbCompletion::Counter>(options, "park");
        else std::abort();
        return 0;
    }
    // Make the worker-occupation test deterministic. Separate invocations cover
    // the inline path by setting this variable to zero before process startup.
    if (!std::getenv("BB_COPY_THREADS")) assert(setenv("BB_COPY_THREADS", "2", 1) == 0);
    assert(std::atoi(std::getenv("BB_COPY_THREADS")) == 0 ||
           std::atoi(std::getenv("BB_COPY_THREADS")) == 2);
    CounterCorrectness();
    OwnerHandoff();
    PoolCorrectness();
    ScopedCopyFenceCorrectness();
    OrderedDelivery();
    std::puts("completion counter, owner handoff and production copy pool: PASS");
}
