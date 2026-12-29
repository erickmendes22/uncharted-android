// Production registry correctness. --benchmark isolates lookup plus identical payload
// consumption; it does not execute FEX, guest code, a Vulkan call, or a game frame.
#include "guest_host_registry.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <limits>
#include <mutex>
#include <thread>
#include <time.h>
#include <vector>

#define CHECK(value) do { if (!(value)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #value); std::abort(); \
} } while (false)

namespace {
static_assert(sizeof(GuestHost::Function) == 32,
              "This gate compares the 64-bit FEX HostFunction layout");
constexpr uintptr_t Base = 0x10000;
struct Key { uint64_t value; };

void BoundsDedupAndFailure() {
    GuestHost::Registry<7, 4> registry;
    std::array<Key, 8> keys{};
    unsigned allocations = 0;
    const auto allocate = [&](uint32_t id) { ++allocations; return Base + id * 16; };
    CHECK(!registry.Find(0));
    CHECK(!registry.Find(std::numeric_limits<uint64_t>::max()));
    CHECK(!registry.Register(nullptr, "null", GUEST_ABI_SYSV, allocate));
    CHECK(registry.Size() == 0 && allocations == 0);
    CHECK(!registry.Register(&keys[0], "fail", GUEST_ABI_SYSV,
                             [](uint32_t id) { CHECK(id == 0); return uintptr_t{}; }));
    CHECK(registry.Size() == 0 && !registry.Find(0));
    const auto* first = registry.Register(&keys[0], "first", GUEST_ABI_SYSV, allocate);
    CHECK(first && first == registry.Find(0));
    CHECK(first->fn == &keys[0] && first->veneer == Base);
    CHECK(registry.Register(&keys[0], "second name", GUEST_ABI_SYSV, allocate) == first);
    CHECK(std::strcmp(first->name, "first") == 0 && allocations == 1);
    const auto* ms = registry.Register(&keys[0], "ms", GUEST_ABI_MS, allocate);
    CHECK(ms != first && ms == registry.Find(1));
    for (uint32_t id = 2; id < 7; ++id) {
        const auto* entry = registry.Register(&keys[id], "other", GUEST_ABI_SYSV, allocate);
        CHECK(entry == registry.Find(id) && entry->veneer == Base + 16 * id);
        CHECK(registry.Find(0) == first && first->fn == &keys[0]);
    }
    CHECK(registry.Size() == 7 && allocations == 7);
    CHECK(!registry.Register(&keys[7], "full", GUEST_ABI_SYSV, allocate));
    CHECK(registry.Register(&keys[0], "dedup while full", GUEST_ABI_MS, allocate) == ms);
    CHECK(allocations == 7);
    errno = ERANGE;
    CHECK(registry.Find(0) == first && !registry.Find(7));
    CHECK(!registry.Find(std::numeric_limits<uint32_t>::max()));
    CHECK(!registry.Find(std::numeric_limits<uint64_t>::max()) && errno == ERANGE);
}

using PublicationRegistry = GuestHost::Registry<9, 4>;
std::atomic<PublicationRegistry*> signal_registry{};
std::atomic<unsigned> signal_checks{};
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<PublicationRegistry*>::is_always_lock_free);

void SignalRead(int) {
    const int saved_errno = errno;
    const auto* registry = signal_registry.load(std::memory_order_relaxed);
    const auto* entry = registry->Find(0);
    const bool valid = entry && entry->veneer == Base && !registry->Find(1) &&
                       registry->Size() == 1 && errno == saved_errno;
    signal_checks.store(valid ? 1u : 2u, std::memory_order_relaxed);
}

void PublicationBoundaryAndSignal() {
    PublicationRegistry registry;
    std::array<Key, 2> keys{};
    const auto* first = registry.Register(&keys[0], "first", GUEST_ABI_SYSV,
                                         [](uint32_t id) { return Base + 16 * id; });
    std::latch factory_entered{1}, complete_factory{1};
    std::thread writer([&] {
        const auto* entry = registry.Register(&keys[1], "second", GUEST_ABI_MS,
            [&](uint32_t id) {
                CHECK(id == 1);
                factory_entered.count_down();
                complete_factory.wait();
                return Base + 16 * id;
            });
        CHECK(entry && entry->abi == GUEST_ABI_MS);
    });
    factory_entered.wait();
    // Registration holds its mutex, but cannot publish an entry before its veneer exists.
    CHECK(registry.Size() == 1 && registry.Find(0) == first && !registry.Find(1));
    struct sigaction action{}, previous{};
    action.sa_handler = SignalRead;
    sigemptyset(&action.sa_mask);
    signal_registry.store(&registry, std::memory_order_relaxed);
    CHECK(sigaction(SIGUSR1, &action, &previous) == 0);
    CHECK(raise(SIGUSR1) == 0);
    CHECK(signal_checks.load(std::memory_order_relaxed) == 1);
    CHECK(sigaction(SIGUSR1, &previous, nullptr) == 0);
    signal_registry.store(nullptr, std::memory_order_relaxed);
    complete_factory.count_down();
    writer.join();
    const auto* second = registry.Find(1);
    CHECK(registry.Size() == 2 && second && second->fn == &keys[1]);
    CHECK(second->veneer == Base + 16 && std::strcmp(second->name, "second") == 0);
    CHECK(registry.Find(0) == first);
}

void ConcurrentWritersAndReaders() {
    constexpr size_t Keys = 128, Writers = 4, Readers = 4;
    GuestHost::Registry<Keys * 2, 16> registry;
    std::array<Key, Keys> keys{};
    for (size_t i = 0; i < Keys; ++i) keys[i].value = i;
    std::atomic<uint32_t> allocations{}, complete{};
    std::barrier start{Writers + Readers};
    std::vector<std::thread> threads;
    for (size_t worker = 0; worker < Writers; ++worker) {
        threads.emplace_back([&, worker] {
            start.arrive_and_wait();
            for (size_t i = 0; i < Keys; ++i) {
                const size_t key = (i * 73 + worker * 17) % Keys;
                for (GuestAbi abi : {GUEST_ABI_SYSV, GUEST_ABI_MS}) {
                    const auto* entry = registry.Register(&keys[key],
                        abi == GUEST_ABI_SYSV ? "sysv" : "ms", abi,
                        [&](uint32_t id) {
                            CHECK(allocations.fetch_add(1, std::memory_order_relaxed) == id);
                            return Base + 16 * id;
                        });
                    CHECK(entry && entry->fn == &keys[key] && entry->abi == abi);
                }
            }
            complete.fetch_add(1, std::memory_order_release);
        });
    }
    for (size_t worker = 0; worker < Readers; ++worker) {
        threads.emplace_back([&, worker] {
            start.arrive_and_wait();
            do {
                const uint32_t size = registry.Size();
                for (uint32_t i = 0; i < size; ++i) {
                    const uint32_t id = (i + worker) % size;
                    const auto* entry = registry.Find(id);
                    CHECK(entry && entry->veneer == Base + 16 * id);
                    const auto* key = static_cast<const Key*>(entry->fn);
                    CHECK(key->value < Keys && key == &keys[key->value]);
                    CHECK(std::strcmp(entry->name, entry->abi == GUEST_ABI_SYSV ? "sysv" : "ms") == 0);
                }
            } while (complete.load(std::memory_order_acquire) != Writers);
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(registry.Size() == Keys * 2 && allocations.load() == Keys * 2);
    std::array<std::array<bool, 2>, Keys> seen{};
    for (uint32_t id = 0; id < registry.Size(); ++id) {
        const auto* entry = registry.Find(id);
        const auto key = static_cast<const Key*>(entry->fn)->value;
        CHECK(!seen[key][entry->abi]);
        seen[key][entry->abi] = true;
    }
    for (const auto& key : seen) CHECK(key[0] && key[1]);
}

// The replaced lookup, including its original vector copy under a global mutex.
struct Legacy {
    std::mutex mutex;
    std::vector<GuestHost::Function> entries;
    GuestHost::Function Find(uint32_t id) {
        std::scoped_lock lock{mutex};
        CHECK(id < entries.size());
        return entries[id];
    }
};

uint64_t Nanoseconds(clockid_t clock) {
    timespec time{};
    CHECK(clock_gettime(clock, &time) == 0);
    return static_cast<uint64_t>(time.tv_sec) * 1000000000 + time.tv_nsec;
}

uint64_t Number(const char* text, uint64_t limit) {
    char* end{};
    errno = 0;
    const auto value = std::strtoull(text, &end, 10);
    CHECK(!errno && end != text && *end == '\0' && value && value <= limit && text[0] != '-');
    return value;
}

template<bool Published>
void Benchmark(size_t workers, size_t lookups, size_t entries) {
    GuestHost::Registry<65536> registry;
    Legacy legacy;
    std::vector<Key> keys(entries);
    for (size_t i = 0; i < entries; ++i) {
        keys[i].value = i * 37 + 11;
        const auto* entry = registry.Register(&keys[i], "benchmark",
            i % 2 ? GUEST_ABI_MS : GUEST_ABI_SYSV,
            [](uint32_t id) { return Base + 16 * id; });
        CHECK(entry);
        legacy.entries.push_back(*entry);
    }
    std::latch ready{static_cast<ptrdiff_t>(workers)}, go{1};
    std::vector<uint64_t> sums(workers);
    std::vector<std::thread> threads;
    for (size_t worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            ready.count_down();
            go.wait();
            uint64_t sum = 0;
            for (size_t i = 0; i < lookups; ++i) {
                const auto id = static_cast<uint32_t>((i * 17 + worker * 23) % entries);
                if constexpr (Published) {
                    const auto* entry = registry.Find(id);
                    CHECK(entry);
                    sum += static_cast<const Key*>(entry->fn)->value ^ entry->abi;
                } else {
                    const auto entry = legacy.Find(id);
                    sum += static_cast<const Key*>(entry.fn)->value ^ entry.abi;
                }
            }
            sums[worker] = sum;
        });
    }
    ready.wait();
    const auto cpu_start = Nanoseconds(CLOCK_PROCESS_CPUTIME_ID);
    const auto wall_start = Nanoseconds(CLOCK_MONOTONIC);
    go.count_down();
    for (auto& thread : threads) thread.join();
    const auto wall = Nanoseconds(CLOCK_MONOTONIC) - wall_start;
    const auto cpu = Nanoseconds(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
    uint64_t checksum = 0;
    for (size_t worker = 0; worker < workers; ++worker) {
        uint64_t expected = 0;
        for (size_t i = 0; i < lookups; ++i) {
            const auto id = (i * 17 + worker * 23) % entries;
            expected += keys[id].value ^ (id % 2);
        }
        CHECK(sums[worker] == expected);
        checksum += sums[worker];
    }
    std::printf("{\"mode\":\"%s\",\"workers\":%zu,\"entries\":%zu,\"lookups\":%zu,"
                "\"cpu_ms\":%.6f,\"wall_ms\":%.6f,\"checksum\":%llu}\n",
                Published ? "published" : "legacy", workers, entries, workers * lookups,
                cpu / 1e6, wall / 1e6, static_cast<unsigned long long>(checksum));
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 6 && std::strcmp(argv[1], "--benchmark") == 0) {
        const auto workers = Number(argv[3], 64);
        const auto lookups = Number(argv[4], 1000000000);
        const auto entries = Number(argv[5], 65536);
        if (std::strcmp(argv[2], "legacy") == 0) Benchmark<false>(workers, lookups, entries);
        else { CHECK(std::strcmp(argv[2], "published") == 0); Benchmark<true>(workers, lookups, entries); }
        return 0;
    }
    CHECK(argc == 1);
    BoundsDedupAndFailure();
    PublicationBoundaryAndSignal();
    ConcurrentWritersAndReaders();
    std::puts("guest host registry: PASS bounds, dedup/ABI, allocation failure, stable entries, "
              "release/acquire publication, concurrent writers/readers and signal lookup (no FEX execution)");
}
