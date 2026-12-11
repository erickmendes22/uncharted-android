// SPDX-License-Identifier: GPL-2.0-or-later
// Production MemoryTracker/RegionManager/LockType, real mmap/mprotect/SIGSEGV.
// PageManager's OS boundary is supplied here for CPU-only, one-watcher pages.
// Each worker owns a disjoint 256 KiB fault window. Windows may share a tracker
// region to exercise contention without racing guest bytes or changing work.
// Physical placement uses fixed 4 MiB reference domains, independent of the
// production tracker granularity; comparing variants must not move the data.
// Concurrency, placement and operation ordering are sensitivity assumptions;
// optional input counts can be taken from a private log, never inferred traces.
// No sleeps, artificial lock holds, GPU emulation or device/FPS estimates.
// --pipeline-benchmark separates one serial uploader from N guest writers.
// N is a concurrency sensitivity, not the game's draw-preparation worker count.
#include <pthread.h>
// Exercise the Android/bionic tracker lock selection on
// Linux hosts which would otherwise select PTHREAD_MUTEX_ADAPTIVE_NP.
#undef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
#include "video_core/buffer_cache/memory_tracker.h"
#ifdef TRACKER_REAL_PAGE_MANAGER
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "core/memory.h"
#include "common/logging/log.h"
#endif

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#if !defined(__linux__)
#error "This real protection-fault test requires Linux."
#endif

#ifdef TRACKER_RUNTIME_MEMORY
#ifndef TRACKER_REAL_PAGE_MANAGER
#error "The runtime memory backend requires the production PageManager."
#endif
extern "C" {
struct RuntimeExport { const char* name; void* function; };
std::uintptr_t runtime_memory_resolve(const char* name);
void runtime_memory_gpu_protect(std::uintptr_t address, std::uint64_t size, int read, int write);
std::uintptr_t runtime_lookup(const RuntimeExport* table, std::size_t count, const char* name) {
    for (std::size_t i = 0; i != count; ++i)
        if (std::strcmp(table[i].name, name) == 0)
            return reinterpret_cast<std::uintptr_t>(table[i].function);
    return 0;
}
}
#else
extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
#endif
#ifdef TRACKER_REAL_PAGE_MANAGER
void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
namespace Common {
void SetCurrentThreadName(const char*) {}
namespace Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {
    std::abort();
}
} // namespace Log
} // namespace Common
#endif
static_assert(std::is_same_v<VideoCore::LockType, VideoCore::RegionLock>);
constexpr const char* TrackerLockName = VideoCore::RegionLockName;
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

namespace {
constexpr std::size_t Page = VideoCore::TRACKER_BYTES_PER_PAGE;
constexpr std::size_t Window = 256 * 1024;
constexpr std::size_t ReferenceRegion = 4 * 1024 * 1024;
constexpr std::uint64_t CheckKey = 0x9e3779b97f4a7c15ULL;
#ifdef TRACKER_BASELINE_NO_OBSERVER
constexpr bool HasLockObserver = false;
#else
constexpr bool HasLockObserver = true;
#endif

void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "tracker contention: %s\n", message);
        std::abort();
    }
}

std::uint64_t Clock(clockid_t id) {
    timespec ts{};
    Require(clock_gettime(id, &ts) == 0, "clock_gettime failed");
    return std::uint64_t(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

struct Mapping {
    std::uint8_t* data{};
    std::size_t size{};
    explicit Mapping(std::size_t bytes) : size(bytes) {
#ifdef TRACKER_RUNTIME_MEMORY
        // Guest mappings have 16 KiB granularity. Reserve a private address
        // first so the runtime's fixed placement can replace only our pages.
        size = (size + 16383) & ~std::size_t(16383);
#endif
        // Tracker addresses are < 1 TiB. Never replace any existing mapping.
        for (std::uintptr_t i = 0; i < 32; ++i) {
            void* desired = reinterpret_cast<void*>(0x2000000000ULL + i * 0x40000000ULL);
            void* result = mmap(desired, size, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (result != MAP_FAILED) {
                Require(result == desired, "kernel did not honor MAP_FIXED_NOREPLACE");
#ifdef TRACKER_RUNTIME_MEMORY
                using Map = std::int32_t (*)(void**, std::uint64_t, int, int);
                auto map = reinterpret_cast<Map>(runtime_memory_resolve("sceKernelMapFlexibleMemory"));
                Require(map && map(&result, size, 3, 0x90) == 0 && result == desired,
                        "production runtime could not map the owned reservation");
#endif
                data = static_cast<std::uint8_t*>(result);
                return;
            }
        }
        Require(false, "cannot reserve a bounded tracker test mapping");
    }
    ~Mapping() {
        if (!data) return;
#ifdef TRACKER_RUNTIME_MEMORY
        using Unmap = std::int32_t (*)(void*, std::uint64_t);
        auto unmap = reinterpret_cast<Unmap>(runtime_memory_resolve("sceKernelMunmap"));
        Require(unmap && unmap(data, size) == 0, "production runtime unmap failed");
#else
        munmap(data, size);
#endif
    }
};

Vulkan::Rasterizer* TestRasterizer(const Mapping& mapping) {
#ifdef TRACKER_REAL_PAGE_MANAGER
    // Production initializes this non-thread-safe singleton before workers run.
    // Do the same in the fixture, rather than racing its first use in Protect.
    (void)Core::Memory::Instance();
    static Vulkan::Rasterizer rasterizer;
    rasterizer.begin = reinterpret_cast<VAddr>(mapping.data);
    rasterizer.length = mapping.size;
    return &rasterizer;
#else
    (void)mapping;
    return nullptr;
#endif
}

struct Worker {
    VideoCore::MemoryTracker* tracker{};
    std::uint8_t* source{};
    std::uint8_t* shared_source{};
    std::uint8_t* independent_source{};
    std::uint8_t* expected_fault{};
    std::size_t span = Window, fault_window = Window;
    std::vector<std::uint8_t> arena = std::vector<std::uint8_t>(Window);
    std::vector<std::uint64_t> operation_ns, fault_ns;
    std::atomic<std::uint64_t> protects{}, unprotects{}, protected_pages{}, unprotected_pages{}, faults{};
    std::uint64_t uploaded_bytes{}, uploads{}, checksum{}, cpu_ns{}, nonfault_invalidations{};
    std::uint64_t shared_jobs{}, independent_jobs{};
    // One published job per writer. Producer owns these fields while false;
    // writer owns them while true. Both handoffs use release/acquire.
    std::atomic<bool> job_ready{false};
    std::uint64_t pending_job{}, pending_begin_ns{};
    std::size_t pending_bytes{};
    std::size_t ordinal{};
    bool benchmark{};
};
thread_local Worker* active_worker = nullptr;

void FaultHandler(int signal, siginfo_t* info, void*) {
    auto* worker = active_worker;
    const auto address = reinterpret_cast<VAddr>(info->si_addr);
    if (signal != SIGSEGV || info->si_code != SEGV_ACCERR || !worker ||
        address != reinterpret_cast<VAddr>(worker->expected_fault ? worker->expected_fault : worker->source)) {
        _exit(201);
    }
    worker->tracker->InvalidateRegion(address, 8, [] { _exit(202); }, worker->fault_window);
    worker->faults.fetch_add(1, std::memory_order_relaxed);
}

struct SignalScope {
    struct sigaction previous{};
    SignalScope() {
        struct sigaction action{};
        action.sa_sigaction = FaultHandler;
        action.sa_flags = SA_SIGINFO;
        sigemptyset(&action.sa_mask);
        Require(sigaction(SIGSEGV, &action, &previous) == 0, "cannot install test signal handler");
    }
    ~SignalScope() { sigaction(SIGSEGV, &previous, nullptr); }
};
} // namespace

#ifndef TRACKER_REAL_PAGE_MANAGER
namespace VideoCore {
struct PageManager::Impl {};
PageManager::PageManager(Vulkan::Rasterizer*) : impl{std::make_unique<Impl>()} {}
PageManager::~PageManager() = default;
template <bool track, bool is_read>
void PageManager::UpdatePageWatchersForRegion(VAddr base, RegionBits& mask) const {
    // Real protection syscalls, only on this thread's mmap-owned CPU window.
    // Multi-watcher permission composition belongs to PageManager, not this test.
    if (is_read || !active_worker) _exit(203);
    const auto begin = reinterpret_cast<VAddr>(active_worker->source);
    for (const auto& [first, last] : mask) {
        const auto address = base + first * Page;
        const auto bytes = (last - first) * Page;
        if (address < begin || address + bytes > begin + active_worker->span) _exit(204);
        if (syscall(SYS_mprotect, reinterpret_cast<void*>(address), bytes,
                    track ? PROT_READ : PROT_READ | PROT_WRITE) != 0) _exit(205);
        auto& calls = track ? active_worker->protects : active_worker->unprotects;
        auto& pages = track ? active_worker->protected_pages : active_worker->unprotected_pages;
        calls.fetch_add(1, std::memory_order_relaxed);
        pages.fetch_add(last - first, std::memory_order_relaxed);
    }
}
} // namespace VideoCore
#else
namespace Core {
void AddressSpace::Protect(VAddr address, u64 bytes, MemoryPermission permission) {
    Require(active_worker != nullptr, "protection without active test worker");
    const auto begin = reinterpret_cast<VAddr>(active_worker->source);
    Require(address >= begin && bytes <= active_worker->span &&
                address - begin <= active_worker->span - bytes && bytes &&
                address % Page == 0 && bytes % Page == 0,
            "production PageManager protection exceeds owned worker pages");
    const bool read = True(permission & MemoryPermission::Read);
    const bool write = True(permission & MemoryPermission::Write);
    Require(read, "CPU contention workload unexpectedly revoked reads");
#ifdef TRACKER_RUNTIME_MEMORY
    // Real VMA lookup, shared region-table lock, guest permission intersection
    // and host mprotect. No simulated lock or sleep at the OS boundary.
    runtime_memory_gpu_protect(address, bytes, read, write);
#else
    Require(syscall(SYS_mprotect, reinterpret_cast<void*>(address), bytes,
                    PROT_READ | (write ? PROT_WRITE : 0)) == 0,
            "production PageManager mprotect failed");
#endif
    auto& calls = write ? active_worker->unprotects : active_worker->protects;
    auto& pages = write ? active_worker->unprotected_pages : active_worker->protected_pages;
    calls.fetch_add(1, std::memory_order_relaxed);
    pages.fetch_add(bytes / Page, std::memory_order_relaxed);
}
} // namespace Core
#endif

namespace {
struct Input {
    std::uint64_t frames = 4;
    double faults_per_frame = 32;
    double protect_calls_per_frame = 96;
    double upload_kib_per_frame = 4096;
    double nonfault_invalidations_per_frame = 0;
    unsigned workers = 4, max_cores = 4;
    unsigned shared_percent = 100;
    enum class Placement { Shared, Paired, Spread } placement = Placement::Shared;
    std::vector<std::uint64_t> window_offsets;
    bool benchmark = false;
    bool pipeline = false;
};

double Number(const char* text) {
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(text, &end);
    Require(!errno && end != text && !*end && std::isfinite(value) && value >= 0,
            "invalid numeric argument");
    return value;
}

std::uint64_t Integer(const char* text, std::uint64_t maximum) {
    const double value = Number(text);
    Require(value >= 1 && value <= double(maximum) && std::floor(value) == value,
            "integer argument is outside its bounded domain");
    return static_cast<std::uint64_t>(value);
}

std::vector<int> Cores(unsigned max_cores) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    Require(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "cannot read CPU affinity");
    std::vector<int> cores;
    for (int cpu = 0; cpu < CPU_SETSIZE && cores.size() < max_cores; ++cpu)
        if (CPU_ISSET(cpu, &allowed)) cores.push_back(cpu);
    Require(!cores.empty(), "no allowed CPU cores");
    return cores;
}

std::uint64_t Share(std::uint64_t total, std::uint64_t count, std::uint64_t index) {
    return total * (index + 1) / count - total * index / count;
}

[[gnu::noinline]] void CopyUpload(std::uint8_t* destination, const std::uint8_t* source,
                                 std::size_t bytes) {
    std::memcpy(destination, source, bytes);
    asm volatile("" : : "g"(destination) : "memory");
}

void Upload(Worker& worker, std::size_t offset, std::size_t bytes) {
    const auto address = reinterpret_cast<VAddr>(worker.source) + offset;
    // Production read-only synchronization gathers ranges under the region lock
    // and performs UploadCopies afterwards. Do not add memcpy to the lock hold.
    std::array<std::pair<VAddr, u64>, 64> ranges{};
    std::size_t count = 0;
    worker.tracker->ForEachUploadRange(address, bytes, false,
        [&](u64 start, u64 length) {
            Require(count < ranges.size(), "unexpected fragmented upload");
            ranges[count++] = {start, length};
        }, [&] {
            for (std::size_t i = 0; i < count; ++i) {
                const auto [start, length] = ranges[i];
                const auto at = start - reinterpret_cast<VAddr>(worker.source);
                Require(at + length <= worker.span, "upload exceeds worker range");
                CopyUpload(worker.arena.data() + at, worker.source + at, length);
                worker.uploaded_bytes += length;
                ++worker.uploads;
            }
        });
    Require(!worker.tracker->IsRegionCpuModified(address, bytes), "upload did not clear dirty state");
    Require(std::memcmp(worker.arena.data() + offset, worker.source + offset, bytes) == 0,
            "upload observes different bytes");
}

void CheckTrackerLock() {
    VideoCore::LockType lock;
    Require(lock.try_lock(), "try_lock must acquire a free lock");
    Require(!lock.try_lock(), "try_lock must fail while lock is held");
    lock.unlock();
    lock.lock();
    std::atomic<bool> waiting{false};
    std::uint64_t value = 0, mirror = CheckKey;
    std::thread waiter([&] {
        waiting.store(true, std::memory_order_release);
        std::lock_guard guard{lock};
        Require(value == 71 && mirror == (71 ^ CheckKey), "waiter missed release/acquire data");
    });
    while (!waiting.load(std::memory_order_acquire)) std::this_thread::yield();
    value = 71;
    mirror = value ^ CheckKey;
    lock.unlock();
    waiter.join();
    std::array<std::thread, 8> threads;
    for (auto& thread : threads) thread = std::thread([&] {
        for (unsigned i = 0; i < 2000; ++i) {
            std::lock_guard guard{lock};
            Require(mirror == (value ^ CheckKey), "concurrent lock protected data are inconsistent");
            ++value;
            mirror = value ^ CheckKey;
        }
    });
    for (auto& thread : threads) thread.join();
    Require(value == 16071 && mirror == (value ^ CheckKey), "concurrent lock lost updates");
}

void CheckGpuExclusion(std::size_t fault_window) {
    Mapping mapping(ReferenceRegion);
    VideoCore::PageManager pages{TestRasterizer(mapping)};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    Worker worker;
    worker.tracker = tracker.get(); worker.source = mapping.data;
    worker.span = worker.fault_window = fault_window;
    worker.arena.resize(fault_window);
    active_worker = &worker;
    const auto base = reinterpret_cast<VAddr>(mapping.data);
    Upload(worker, 0, fault_window);
    const auto gpu_neighbor = base + fault_window - Page;
    tracker->ForEachUploadRange(gpu_neighbor, Page, true, [](u64, u64) {}, [] {});
    *static_cast<volatile std::uint8_t*>(worker.source) = 9;
    Require(worker.faults.load() == 1, "expected a real guest write fault");
    Require(tracker->IsRegionCpuModified(base, Page), "fault did not dirty CPU page");
    Require(tracker->IsRegionGpuModified(gpu_neighbor, Page), "fault window lost GPU ownership");
    Require(!tracker->IsRegionCpuModified(gpu_neighbor, Page), "fault window dirtied GPU-owned neighbor");
    for (std::size_t at = 0; at + Page < fault_window; at += Page)
        Require(tracker->IsRegionCpuModified(base + at, Page), "fault left a CPU-only page protected");
    Require(worker.unprotected_pages.load() == fault_window / Page - 1,
            "fault expansion changed the GPU-owned exclusion");
    active_worker = nullptr;
}

void CheckBoundary(std::size_t boundary) {
    Mapping mapping(boundary + Page);
    VideoCore::PageManager pages{TestRasterizer(mapping)};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    Worker worker;
    worker.tracker = tracker.get(); worker.source = mapping.data + boundary - Page;
    worker.span = 2 * Page; worker.fault_window = Page;
    active_worker = &worker;
    std::memset(worker.source, 57, worker.span);
    Upload(worker, 0, worker.span);
    for (std::size_t at = 0; at < worker.span; at += Page) {
        worker.expected_fault = worker.source + at;
        *static_cast<volatile std::uint8_t*>(worker.expected_fault) = 71;
        Require(tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker.expected_fault), Page),
                "boundary write lost CPU dirty state");
    }
    Require(worker.faults.load() == 2 && worker.protected_pages.load() == 2 &&
                worker.unprotected_pages.load() == 2, "boundary protection/page counts differ");
    active_worker = nullptr;
}

double Percentile(std::vector<std::uint64_t> values, double q) {
    Require(!values.empty(), "missing latency samples");
    std::sort(values.begin(), values.end());
    return double(values[std::size_t(q * double(values.size() - 1))]) / 1000;
}

// A contiguous upload can cross several tracker regions. Measure the actual
// extra protection syscalls and copies as well as identical guest bytes/pages;
// do not normalize those additional calls away when comparing granularities.
void RunLargeRange(std::uint64_t rounds, std::size_t bytes, std::size_t offset, bool benchmark) {
    Require(rounds > 0 && rounds <= 10000 && bytes >= Window && bytes <= 16 * 1024 * 1024 &&
                bytes % Window == 0 && offset <= ReferenceRegion && offset % Window == 0,
            "large range must fit bounded aligned windows");
    Mapping mapping(offset + bytes);
    VideoCore::PageManager pages{TestRasterizer(mapping)};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    Worker worker;
    worker.tracker = tracker.get(); worker.source = mapping.data + offset;
    worker.span = bytes; worker.arena.resize(bytes); worker.benchmark = benchmark;
    worker.operation_ns.reserve(rounds);
    worker.fault_ns.reserve(rounds * (bytes / Window));
    active_worker = &worker;
    for (std::size_t at = 0; at < bytes; ++at)
        worker.source[at] = std::uint8_t((at * 131 + at / Page) & 255);
    // Populate managers before timing, just as the multi-worker case does.
    for (std::size_t at = 0; at < bytes; at += Page)
        Require(tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker.source + at), Page),
                "large range must start dirty");
    if (benchmark) {
        const auto cores = Cores(1);
        cpu_set_t affinity;
        CPU_ZERO(&affinity); CPU_SET(cores.front(), &affinity);
        Require(pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity) == 0,
                "cannot pin large range worker");
    }
    BbStats::fault_buffer_lock_calls.store(0);
    BbStats::fault_buffer_lock_waits.store(0);
    BbStats::t_fault_buffer_lock_wait.store(0);
    const auto wall_begin = Clock(CLOCK_MONOTONIC);
    const auto cpu_begin = Clock(CLOCK_PROCESS_CPUTIME_ID);
    for (std::uint64_t round = 0; round < rounds; ++round) {
        const auto op_begin = benchmark ? Clock(CLOCK_MONOTONIC) : 0;
        Upload(worker, 0, bytes);
        for (std::size_t at = 0; at < bytes; at += Window) {
            worker.checksum += (std::uint64_t(worker.arena[at]) + round * CheckKey) ^ at;
            worker.expected_fault = worker.source + at;
            const auto fault_begin = benchmark ? Clock(CLOCK_MONOTONIC) : 0;
            *static_cast<volatile std::uint8_t*>(worker.expected_fault) = std::uint8_t(round % 251 + 1);
            if (benchmark) worker.fault_ns.push_back(Clock(CLOCK_MONOTONIC) - fault_begin);
        }
        if (benchmark) worker.operation_ns.push_back(Clock(CLOCK_MONOTONIC) - op_begin);
    }
    const auto cpu_elapsed = Clock(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin;
    const auto wall_elapsed = Clock(CLOCK_MONOTONIC) - wall_begin;
    for (std::size_t at = 0; at < bytes; at += Page)
        Require(tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker.source + at), Page),
                "large range fault left a clean CPU page");
    const auto expected_pages = rounds * (bytes / Page);
    const auto expected_faults = rounds * (bytes / Window);
    const auto expected_uploads = rounds * ((offset % VideoCore::TRACKER_HIGHER_PAGE_SIZE + bytes +
        VideoCore::TRACKER_HIGHER_PAGE_SIZE - 1) / VideoCore::TRACKER_HIGHER_PAGE_SIZE);
    Require(worker.faults.load() == expected_faults && worker.unprotects.load() == expected_faults &&
                worker.protects.load() == expected_uploads && worker.uploads == expected_uploads,
            "large range split changed actual faults/protection/upload counts");
    Require(worker.protected_pages.load() == expected_pages &&
                worker.unprotected_pages.load() == expected_pages && worker.uploaded_bytes == rounds * bytes,
            "large range lost pages or copied bytes");
    const bool observer = HasLockObserver && BbStats::TrackerLockStatsEnabled();
    Require(BbStats::fault_buffer_lock_calls.load() == (observer ? expected_faults : 0),
            "large range observer count differs from opt-in policy");
    active_worker = nullptr;
    if (benchmark) {
        std::printf("{\"case\":\"contiguous-range\",\"rounds\":%llu,\"range_bytes\":%llu,\"offset_bytes\":%llu,"
                    "\"lock_algorithm\":\"%s\","
                    "\"mapping_base\":\"%llx\","
                    "\"tracker_region_bytes\":%llu,\"lock_observer\":%s,\"faults\":%llu,\"protect_calls\":%llu,"
                    "\"unprotect_calls\":%llu,\"protected_pages\":%llu,\"unprotected_pages\":%llu,"
                    "\"uploaded_bytes\":%llu,\"uploads\":%llu,\"checksum\":\"%016llx\","
                    "\"process_cpu_ms\":%.6f,\"elapsed_ms\":%.6f,\"operation_median_us\":%.3f,"
                    "\"operation_p99_us\":%.3f,\"fault_p99_us\":%.3f}\n",
                    (unsigned long long)rounds, (unsigned long long)bytes, (unsigned long long)offset,
                    TrackerLockName,
                    (unsigned long long)reinterpret_cast<VAddr>(mapping.data),
                    (unsigned long long)VideoCore::TRACKER_HIGHER_PAGE_SIZE, observer ? "true" : "false",
                    (unsigned long long)worker.faults.load(), (unsigned long long)worker.protects.load(),
                    (unsigned long long)worker.unprotects.load(), (unsigned long long)expected_pages,
                    (unsigned long long)expected_pages, (unsigned long long)worker.uploaded_bytes,
                    (unsigned long long)worker.uploads, (unsigned long long)worker.checksum,
                    cpu_elapsed / 1e6, wall_elapsed / 1e6, Percentile(worker.operation_ns, 0.5),
                    Percentile(worker.operation_ns, 0.99), Percentile(worker.fault_ns, 0.99));
    }
}

std::uint64_t Run(const Input& input) {
    const bool observer_enabled = HasLockObserver && BbStats::TrackerLockStatsEnabled();
    const auto faults = std::uint64_t(std::llround(input.frames * input.faults_per_frame));
    const auto calls = std::uint64_t(std::llround(input.frames * input.protect_calls_per_frame));
    const auto upload_pages = std::uint64_t(std::llround(input.frames * input.upload_kib_per_frame * 1024 / Page));
    const auto nonfault_invalidations = std::uint64_t(std::llround(
        input.frames * input.nonfault_invalidations_per_frame));
    Require(faults >= input.workers && calls >= 2 * faults, "need >=2 protection calls per fault");
    Require(upload_pages >= calls - faults && upload_pages <= faults * (Window / Page),
            "uploaded pages must fit one fault window per operation and its upload splits");
    const auto upload_calls = calls - faults;
    auto cores = Cores(std::min(input.max_cores, input.workers + unsigned(input.pipeline)));
    const unsigned windows_per_region = input.placement == Input::Placement::Shared ? 8
        : input.placement == Input::Placement::Paired ? 2 : 1;
    const char* placement = input.placement == Input::Placement::Shared ? "shared"
        : input.placement == Input::Placement::Paired ? "paired" : "spread";
    auto offsets = input.window_offsets;
    if (offsets.empty()) {
        for (unsigned i = 0; i < input.workers; ++i)
            offsets.push_back((i / windows_per_region) * ReferenceRegion +
                              (i % windows_per_region) * Window);
    }
    Require(offsets.size() == input.workers, "need one physical window offset per worker");
    for (unsigned i = 0; i < offsets.size(); ++i) {
        Require(offsets[i] % Window == 0 && offsets[i] <= 64 * 1024 * 1024,
                "window offset is outside its aligned bounded domain");
        for (unsigned j = 0; j < i; ++j)
            Require(offsets[i] != offsets[j], "workers must have disjoint physical windows");
    }
    std::size_t mapping_size = *std::max_element(offsets.begin(), offsets.end()) + Window;
    std::vector<std::uint64_t> independent_offsets;
    if (input.shared_percent < 100) {
        const auto first_independent = (mapping_size + ReferenceRegion - 1) / ReferenceRegion * ReferenceRegion;
        for (unsigned i = 0; i < input.workers; ++i)
            independent_offsets.push_back(first_independent + i * ReferenceRegion);
        mapping_size = independent_offsets.back() + Window;
    }
    Mapping mapping(mapping_size);
    VideoCore::PageManager pages{TestRasterizer(mapping)};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    std::vector<std::unique_ptr<Worker>> workers;
    for (unsigned i = 0; i < input.workers; ++i) {
        auto worker = std::make_unique<Worker>();
        worker->tracker = tracker.get(); worker->ordinal = i; worker->benchmark = input.benchmark;
        worker->shared_source = mapping.data + offsets[i];
        worker->independent_source = independent_offsets.empty() ? worker->shared_source
            : mapping.data + independent_offsets[i];
        worker->source = worker->shared_source;
        worker->operation_ns.reserve(faults / input.workers + 1);
        worker->fault_ns.reserve(faults / input.workers + 1);
        for (auto* source : {worker->shared_source, worker->independent_source}) {
            for (std::size_t at = 0; at < Window; ++at)
                source[at] = std::uint8_t((at * 131 + at / Page) & 255);
            Require(tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(source), Window),
                    "new tracker region is not initially dirty");
        }
        workers.push_back(std::move(worker));
    }
    BbStats::fault_buffer_lock_calls.store(0);
    BbStats::fault_buffer_lock_waits.store(0);
    BbStats::t_fault_buffer_lock_wait.store(0);
    // Same bytes, chunks, ordering within each writer and checksum in both
    // modes. Only which thread uploads and the cross-writer scheduling differ.
    auto upload_job = [&](Worker& worker, std::uint64_t job) {
        const auto worker_jobs = (faults + input.workers - 1 - worker.ordinal) / input.workers;
        const auto target_shared_jobs = worker_jobs * input.shared_percent / 100;
        const auto local_job = (job - worker.ordinal) / input.workers;
        const bool shared = Share(target_shared_jobs, worker_jobs, local_job) != 0;
        worker.source = shared ? worker.shared_source : worker.independent_source;
        if (shared) ++worker.shared_jobs;
        else ++worker.independent_jobs;
        const auto chunks = Share(upload_calls, faults, job);
        const auto pages_this_job = Share(upload_pages, faults, job);
        Require(chunks && chunks <= pages_this_job, "invalid upload splitting");
        std::size_t offset = 0;
        for (std::uint64_t chunk = 0; chunk < chunks; ++chunk) {
            const auto bytes = Share(pages_this_job, chunks, chunk) * Page;
            Upload(worker, offset, bytes);
            offset += bytes;
        }
        worker.checksum += (std::uint64_t(worker.arena[0]) + job * CheckKey) ^ offset;
        return offset;
    };
    auto fault_job = [&](Worker& worker, std::uint64_t job, std::size_t bytes,
                         std::uint64_t op_begin) {
        const auto fault_begin = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
        *static_cast<volatile std::uint8_t*>(worker.source) = std::uint8_t(job % 251 + 1);
        const auto fault_finished = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
        // These optional extra invalidations are a sensitivity assumption,
        // placed after the fault on dirty bytes without another syscall.
        for (std::uint64_t extra = 0; extra < Share(nonfault_invalidations, faults, job); ++extra) {
            worker.tracker->InvalidateRegion(reinterpret_cast<VAddr>(worker.source), 8,
                [] { _exit(202); }, Window);
            ++worker.nonfault_invalidations;
        }
        const auto finished = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
        Require(worker.tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker.source), bytes),
                "fault did not preserve dirty state");
        if (input.benchmark) {
            // Pipeline operation latency includes upload and ready handoff.
            // Total process/wall timing also includes completion handoff/join.
            worker.operation_ns.push_back(finished - op_begin);
            worker.fault_ns.push_back(fault_finished - fault_begin);
        }
    };
    std::atomic<std::uint64_t> completed{0};
    std::barrier start(static_cast<std::ptrdiff_t>(input.workers + 1));
    std::vector<std::thread> threads;
    for (auto& owner : workers) threads.emplace_back([&, worker = owner.get()] {
        active_worker = worker;
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(cores[(worker->ordinal + unsigned(input.pipeline)) % cores.size()], &affinity);
        Require(pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity) == 0,
                "cannot pin test worker");
        start.arrive_and_wait();
        const auto cpu_begin = Clock(CLOCK_THREAD_CPUTIME_ID);
        for (std::uint64_t job = worker->ordinal; job < faults; job += input.workers) {
            if (input.pipeline) {
                worker->job_ready.wait(false, std::memory_order_acquire);
                Require(worker->pending_job == job, "pipeline lost or reordered a writer job");
                fault_job(*worker, job, worker->pending_bytes, worker->pending_begin_ns);
                worker->job_ready.store(false, std::memory_order_release);
                completed.fetch_add(1, std::memory_order_release);
                completed.notify_one();
            } else {
                const auto op_begin = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
                const auto bytes = upload_job(*worker, job);
                fault_job(*worker, job, bytes, op_begin);
            }
        }
        worker->cpu_ns = Clock(CLOCK_THREAD_CPUTIME_ID) - cpu_begin;
        active_worker = nullptr;
    });
    cpu_set_t original_affinity;
    if (input.pipeline) {
        Require(pthread_getaffinity_np(pthread_self(), sizeof(original_affinity), &original_affinity) == 0,
                "cannot save uploader affinity");
        cpu_set_t affinity;
        CPU_ZERO(&affinity); CPU_SET(cores.front(), &affinity);
        Require(pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity) == 0,
                "cannot pin serial uploader");
    }
    std::vector<std::uint64_t> next_job(input.workers);
    for (unsigned i = 0; i < input.workers; ++i) next_job[i] = i;
    const auto wall_begin = Clock(CLOCK_MONOTONIC);
    const auto cpu_begin = Clock(CLOCK_PROCESS_CPUTIME_ID);
    const auto uploader_cpu_begin = input.pipeline ? Clock(CLOCK_THREAD_CPUTIME_ID) : 0;
    start.arrive_and_wait();
    if (input.pipeline) {
        std::uint64_t dispatched = 0;
        while (dispatched < faults) {
            // Snapshot before scanning to avoid losing a completion between
            // the last busy slot and wait(). Advance every available writer;
            // block only if no slot can accept another job.
            const auto observed = completed.load(std::memory_order_acquire);
            bool advanced = false;
            for (unsigned i = 0; i < input.workers; ++i) {
                auto& worker = *workers[i];
                if (next_job[i] >= faults || worker.job_ready.load(std::memory_order_acquire))
                    continue;
                active_worker = &worker;
                worker.pending_job = next_job[i];
                worker.pending_begin_ns = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
                worker.pending_bytes = upload_job(worker, next_job[i]);
                next_job[i] += input.workers;
                ++dispatched;
                advanced = true;
                worker.job_ready.store(true, std::memory_order_release);
                worker.job_ready.notify_one();
            }
            if (!advanced && dispatched < faults)
                completed.wait(observed, std::memory_order_acquire);
        }
        active_worker = nullptr;
    }
    for (auto& thread : threads) thread.join();
    const auto uploader_cpu = input.pipeline ? Clock(CLOCK_THREAD_CPUTIME_ID) - uploader_cpu_begin : 0;
    const auto cpu_elapsed = Clock(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin;
    const auto wall_elapsed = Clock(CLOCK_MONOTONIC) - wall_begin;
    if (input.pipeline) {
        Require(completed.load(std::memory_order_acquire) == faults,
                "pipeline did not acknowledge every writer job");
        Require(pthread_setaffinity_np(pthread_self(), sizeof(original_affinity), &original_affinity) == 0,
                "cannot restore uploader affinity");
    }
    std::uint64_t seen_faults = 0, protects = 0, unprotects = 0, bytes = 0, thread_cpu = 0,
                  protected_pages = 0, unprotected_pages = 0, seen_uploads = 0, checksum = 0,
                  seen_nonfaults = 0, shared_jobs = 0, independent_jobs = 0;
    std::vector<std::uint64_t> operation_ns, fault_ns;
    for (const auto& worker : workers) {
        seen_faults += worker->faults.load(); protects += worker->protects.load();
        unprotects += worker->unprotects.load(); protected_pages += worker->protected_pages.load();
        unprotected_pages += worker->unprotected_pages.load(); bytes += worker->uploaded_bytes;
        seen_uploads += worker->uploads; checksum += worker->checksum; thread_cpu += worker->cpu_ns;
        seen_nonfaults += worker->nonfault_invalidations;
        const auto worker_jobs = (faults + input.workers - 1 - worker->ordinal) / input.workers;
        Require(worker->shared_jobs == worker_jobs * input.shared_percent / 100 &&
                    worker->shared_jobs + worker->independent_jobs == worker_jobs,
                "mixed placement did not preserve requested logical job distribution");
        shared_jobs += worker->shared_jobs; independent_jobs += worker->independent_jobs;
        operation_ns.insert(operation_ns.end(), worker->operation_ns.begin(), worker->operation_ns.end());
        fault_ns.insert(fault_ns.end(), worker->fault_ns.begin(), worker->fault_ns.end());
    }
    Require(seen_faults == faults && protects == upload_calls && unprotects == faults,
            "fault/protection counts changed from requested logical work");
    Require(protected_pages == upload_pages && unprotected_pages == upload_pages &&
                bytes == upload_pages * Page && seen_uploads == upload_calls,
            "page/upload counts changed from requested logical work");
    Require(seen_nonfaults == nonfault_invalidations, "non-fault invalidation count differs");
    Require(BbStats::fault_buffer_lock_calls.load() == (observer_enabled ? faults + nonfault_invalidations : 0),
            "production lock observer count differs from its opt-in policy");
    if (input.benchmark) {
        std::printf("{\"frames\":%llu,\"workers\":%u,\"mode\":\"%s\",\"uploader_core\":%d,\"placement\":\"%s\",\"lock_algorithm\":\"%s\",\"mapping_base\":\"%llx\",\"pinned_cores\":[",
                    (unsigned long long)input.frames, input.workers,
                    input.pipeline ? "serial-uploader-writers" : "per-worker-upload-fault",
                    input.pipeline ? cores.front() : -1, placement, TrackerLockName,
                    (unsigned long long)reinterpret_cast<VAddr>(mapping.data));
        for (std::size_t i = 0; i < cores.size(); ++i) std::printf("%s%d", i ? "," : "", cores[i]);
        std::printf("],\"tracker_region_bytes\":%llu,\"window_offsets\":[",
                    (unsigned long long)VideoCore::TRACKER_HIGHER_PAGE_SIZE);
        for (std::size_t i = 0; i < offsets.size(); ++i)
            std::printf("%s%llu", i ? "," : "", (unsigned long long)offsets[i]);
        std::printf("],\"independent_window_offsets\":[");
        for (std::size_t i = 0; i < independent_offsets.size(); ++i)
            std::printf("%s%llu", i ? "," : "", (unsigned long long)independent_offsets[i]);
        std::printf("],\"stats_enabled\":%s,\"lock_observer\":%s,\"faults\":%llu,\"protect_calls\":%llu,"
                    "\"unprotect_calls\":%llu,\"protected_pages\":%llu,\"unprotected_pages\":%llu,"
                    "\"uploaded_bytes\":%llu,\"checksum\":\"%016llx\",\"process_cpu_ms\":%.6f,"
                    "\"worker_cpu_ms\":%.6f,\"uploader_cpu_ms\":%.6f,\"elapsed_ms\":%.6f,\"operation_median_us\":%.3f,"
                    "\"operation_p99_us\":%.3f,\"fault_median_us\":%.3f,\"fault_p99_us\":%.3f,"
                    "\"nonfault_invalidations\":%llu,"
                    "\"shared_percent_requested\":%u,\"shared_jobs\":%llu,\"independent_jobs\":%llu,"
                    "\"invalidation_lock_calls\":%llu,\"invalidation_lock_waits\":%llu,"
                    "\"invalidation_lock_wait_ms\":%.6f}\n",
                    BbStats::Enabled() ? "true" : "false", observer_enabled ? "true" : "false",
                    (unsigned long long)seen_faults,
                    (unsigned long long)protects, (unsigned long long)unprotects,
                    (unsigned long long)protected_pages, (unsigned long long)unprotected_pages,
                    (unsigned long long)bytes, (unsigned long long)checksum,
                    cpu_elapsed / 1e6, thread_cpu / 1e6, uploader_cpu / 1e6, wall_elapsed / 1e6,
                    Percentile(operation_ns, 0.5), Percentile(operation_ns, 0.99),
                    Percentile(fault_ns, 0.5), Percentile(fault_ns, 0.99),
                    (unsigned long long)seen_nonfaults,
                    input.shared_percent, (unsigned long long)shared_jobs, (unsigned long long)independent_jobs,
                    (unsigned long long)BbStats::fault_buffer_lock_calls.load(),
                    (unsigned long long)BbStats::fault_buffer_lock_waits.load(),
                    BbStats::t_fault_buffer_lock_wait.load() / 1e6);
    }
    return checksum;
}
} // namespace

int main(int argc, char** argv) {
    Require(sysconf(_SC_PAGESIZE) == long(Page), "test requires 4 KiB host pages");
    unsetenv("BB_HOT_PAGES");
    setenv("BB_UFFD", "0", 1);
    setenv("BB_READBACKS", "1", 1);
    SignalScope signals;
    if (argc > 1 && std::string_view(argv[1]) == "--range-benchmark") {
        Require(argc == 5, "usage: test_tracker_contention --range-benchmark rounds range_kib offset_kib");
        const auto rounds = Integer(argv[2], 10000);
        const auto bytes = Integer(argv[3], 16 * 1024) * 1024;
        const auto offset_kib = Number(argv[4]);
        Require(offset_kib <= 4096 && std::floor(offset_kib) == offset_kib,
                "range offset must be a bounded integer KiB value");
        RunLargeRange(rounds, bytes, static_cast<std::size_t>(offset_kib) * 1024, true);
        return 0;
    }
    Input input;
    if (argc != 1) {
        input.pipeline = std::string_view(argv[1]) == "--pipeline-benchmark";
        Require((argc >= 9 && argc <= 12) &&
                    (input.pipeline || std::string_view(argv[1]) == "--benchmark"),
            "usage: test_tracker_contention [--benchmark|--pipeline-benchmark frames faults_per_frame protect_calls_per_frame upload_kib_per_frame workers shared|paired|spread max_cores [window_offsets_kib_csv [nonfault_invalidations_per_frame [shared_percent]]]]");
        input.frames = Integer(argv[2], 10000); input.faults_per_frame = Number(argv[3]);
        input.protect_calls_per_frame = Number(argv[4]); input.upload_kib_per_frame = Number(argv[5]);
        input.workers = unsigned(Integer(argv[6], 8)); input.max_cores = unsigned(Integer(argv[8], 8));
        const std::string_view placement{argv[7]};
        Require(placement == "shared" || placement == "paired" || placement == "spread",
                "placement must be shared, paired or spread");
        input.placement = placement == "shared" ? Input::Placement::Shared
            : placement == "paired" ? Input::Placement::Paired : Input::Placement::Spread;
        if (argc >= 10) {
            std::string_view list{argv[9]};
            do {
                const auto comma = list.find(',');
                const std::string value{list.substr(0, comma)};
                const double kib = Number(value.c_str());
                Require(kib <= 64 * 1024 && std::floor(kib) == kib,
                        "window offset must be a bounded integer KiB value");
                input.window_offsets.push_back(static_cast<std::uint64_t>(kib) * 1024);
                if (comma == std::string_view::npos) break;
                list.remove_prefix(comma + 1);
            } while (true);
        }
        if (argc >= 11) input.nonfault_invalidations_per_frame = Number(argv[10]);
        if (argc == 12) {
            const double percent = Number(argv[11]);
            Require(percent <= 100 && std::floor(percent) == percent,
                    "shared_percent must be an integer from 0 to 100");
            input.shared_percent = static_cast<unsigned>(percent);
        }
        input.benchmark = true;
    }
    Require(input.frames > 0 && input.frames <= 10000 && input.faults_per_frame > 0 &&
                input.faults_per_frame <= 1000 && input.protect_calls_per_frame <= 16000 &&
                input.upload_kib_per_frame <= 256000 && input.workers > 0 && input.workers <= 8 &&
                input.nonfault_invalidations_per_frame <= 1000 &&
                input.max_cores > 0 && input.max_cores <= 8, "input exceeds bounded test limits");
    if (!input.benchmark) {
        CheckTrackerLock();
        CheckGpuExclusion(Window);
        CheckGpuExclusion(1024 * 1024);
        CheckBoundary(1024 * 1024);
        CheckBoundary(ReferenceRegion);
        RunLargeRange(2, 2 * Window, 3 * Window, false);
        RunLargeRange(2, ReferenceRegion, Window, false);
        input.nonfault_invalidations_per_frame = 8;
    }
    Run(input);
    if (!input.benchmark) {
        Input mixed = input;
        mixed.shared_percent = 35;
        const auto mixed_checksum = Run(mixed);
        mixed.pipeline = true;
        Require(Run(mixed) == mixed_checksum, "pipeline changed the stress-mode data checksum");
        std::printf("PASS: production tracker lock (%s) handoff/try_lock/concurrent state; real tracker upload/fault/GPU exclusion, mixed placement, serial-uploader handoff, boundaries and exact mprotect counts\n", TrackerLockName);
    }
}
