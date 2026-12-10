// SPDX-License-Identifier: GPL-2.0-or-later
// Production MemoryTracker/RegionManager/SpinLock, real mmap/mprotect/SIGSEGV.
// PageManager's OS boundary is supplied here for CPU-only, one-watcher pages.
// Each worker owns a disjoint 256 KiB fault window. Windows may share a tracker
// region to exercise contention without racing guest bytes or changing work.
// Concurrency, placement and operation ordering are sensitivity assumptions;
// optional input counts can be taken from a private log, never inferred traces.
// No sleeps, artificial lock holds, GPU emulation or device/FPS estimates.
#include <pthread.h>
// Android/bionic selects SpinLock. Exercise that same production selection on
// Linux hosts which would otherwise select PTHREAD_MUTEX_ADAPTIVE_NP.
#undef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
#include "video_core/buffer_cache/memory_tracker.h"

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

extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
static_assert(std::is_same_v<VideoCore::LockType, Common::SpinLock>);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

namespace {
constexpr std::size_t Page = VideoCore::TRACKER_BYTES_PER_PAGE;
constexpr std::size_t Window = 256 * 1024;
constexpr std::size_t Region = VideoCore::TRACKER_HIGHER_PAGE_SIZE;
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
        // Tracker addresses are < 1 TiB. Never replace any existing mapping.
        for (std::uintptr_t i = 0; i < 32; ++i) {
            void* desired = reinterpret_cast<void*>(0x2000000000ULL + i * 0x40000000ULL);
            void* result = mmap(desired, size, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (result != MAP_FAILED) {
                Require(result == desired, "kernel did not honor MAP_FIXED_NOREPLACE");
                data = static_cast<std::uint8_t*>(result);
                return;
            }
        }
        Require(false, "cannot reserve a bounded tracker test mapping");
    }
    ~Mapping() { if (data) munmap(data, size); }
};

struct Worker {
    VideoCore::MemoryTracker* tracker{};
    std::uint8_t* source{};
    std::vector<std::uint8_t> arena = std::vector<std::uint8_t>(Window);
    std::vector<std::uint64_t> operation_ns, fault_ns;
    std::atomic<std::uint64_t> protects{}, unprotects{}, protected_pages{}, unprotected_pages{}, faults{};
    std::uint64_t uploaded_bytes{}, uploads{}, checksum{}, cpu_ns{};
    std::size_t ordinal{};
    bool benchmark{};
};
thread_local Worker* active_worker = nullptr;

void FaultHandler(int signal, siginfo_t* info, void*) {
    auto* worker = active_worker;
    const auto address = reinterpret_cast<VAddr>(info->si_addr);
    if (signal != SIGSEGV || info->si_code != SEGV_ACCERR || !worker ||
        address != reinterpret_cast<VAddr>(worker->source)) {
        _exit(201);
    }
    worker->tracker->InvalidateRegion(address, 8, [] { _exit(202); }, Window);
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
        if (address < begin || address + bytes > begin + Window) _exit(204);
        if (syscall(SYS_mprotect, reinterpret_cast<void*>(address), bytes,
                    track ? PROT_READ : PROT_READ | PROT_WRITE) != 0) _exit(205);
        auto& calls = track ? active_worker->protects : active_worker->unprotects;
        auto& pages = track ? active_worker->protected_pages : active_worker->unprotected_pages;
        calls.fetch_add(1, std::memory_order_relaxed);
        pages.fetch_add(last - first, std::memory_order_relaxed);
    }
}
} // namespace VideoCore

namespace {
struct Input {
    std::uint64_t frames = 4;
    double faults_per_frame = 32;
    double protect_calls_per_frame = 96;
    double upload_kib_per_frame = 4096;
    unsigned workers = 4, max_cores = 4;
    enum class Placement { Shared, Paired, Spread } placement = Placement::Shared;
    bool benchmark = false;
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
                Require(at + length <= Window, "upload exceeds worker window");
                CopyUpload(worker.arena.data() + at, worker.source + at, length);
                worker.uploaded_bytes += length;
                ++worker.uploads;
            }
        });
    Require(!worker.tracker->IsRegionCpuModified(address, bytes), "upload did not clear dirty state");
    Require(std::memcmp(worker.arena.data() + offset, worker.source + offset, bytes) == 0,
            "upload observes different bytes");
}

void CheckSpinLock() {
    Common::SpinLock lock;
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

void CheckGpuExclusion() {
    Mapping mapping(Region);
    VideoCore::PageManager pages{nullptr};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    Worker worker;
    worker.tracker = tracker.get(); worker.source = mapping.data;
    active_worker = &worker;
    const auto base = reinterpret_cast<VAddr>(mapping.data);
    tracker->ForEachUploadRange(base + Page, Page, true, [](u64, u64) {}, [] {});
    Upload(worker, 0, Page);
    *static_cast<volatile std::uint8_t*>(worker.source) = 9;
    Require(worker.faults.load() == 1, "expected a real guest write fault");
    Require(tracker->IsRegionCpuModified(base, Page), "fault did not dirty CPU page");
    Require(tracker->IsRegionGpuModified(base + Page, Page), "fault window lost GPU ownership");
    Require(!tracker->IsRegionCpuModified(base + Page, Page), "fault window dirtied GPU-owned neighbor");
    active_worker = nullptr;
}

double Percentile(std::vector<std::uint64_t> values, double q) {
    Require(!values.empty(), "missing latency samples");
    std::sort(values.begin(), values.end());
    return double(values[std::size_t(q * double(values.size() - 1))]) / 1000;
}

void Run(const Input& input) {
    const bool observer_enabled = HasLockObserver && BbStats::TrackerLockStatsEnabled();
    const auto faults = std::uint64_t(std::llround(input.frames * input.faults_per_frame));
    const auto calls = std::uint64_t(std::llround(input.frames * input.protect_calls_per_frame));
    const auto upload_pages = std::uint64_t(std::llround(input.frames * input.upload_kib_per_frame * 1024 / Page));
    Require(faults >= input.workers && calls >= 2 * faults, "need >=2 protection calls per fault");
    Require(upload_pages >= calls - faults && upload_pages <= faults * (Window / Page),
            "uploaded pages must fit one fault window per operation and its upload splits");
    const auto upload_calls = calls - faults;
    auto cores = Cores(std::min(input.max_cores, input.workers));
    const unsigned windows_per_region = input.placement == Input::Placement::Shared ? 8
        : input.placement == Input::Placement::Paired ? 2 : 1;
    const char* placement = input.placement == Input::Placement::Shared ? "shared"
        : input.placement == Input::Placement::Paired ? "paired" : "spread";
    Mapping mapping(((input.workers + windows_per_region - 1) / windows_per_region) * Region);
    VideoCore::PageManager pages{nullptr};
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(pages);
    std::vector<std::unique_ptr<Worker>> workers;
    for (unsigned i = 0; i < input.workers; ++i) {
        auto worker = std::make_unique<Worker>();
        worker->tracker = tracker.get(); worker->ordinal = i; worker->benchmark = input.benchmark;
        worker->source = mapping.data + (i / windows_per_region) * Region +
                         (i % windows_per_region) * Window;
        worker->operation_ns.reserve(faults / input.workers + 1);
        worker->fault_ns.reserve(faults / input.workers + 1);
        for (std::size_t at = 0; at < Window; ++at)
            worker->source[at] = std::uint8_t((at * 131 + at / Page) & 255);
        Require(tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker->source), Window),
                "new tracker region is not initially dirty");
        workers.push_back(std::move(worker));
    }
    BbStats::fault_buffer_lock_calls.store(0);
    BbStats::fault_buffer_lock_waits.store(0);
    BbStats::t_fault_buffer_lock_wait.store(0);
    std::barrier start(static_cast<std::ptrdiff_t>(input.workers + 1));
    std::vector<std::thread> threads;
    for (auto& owner : workers) threads.emplace_back([&, worker = owner.get()] {
        active_worker = worker;
        cpu_set_t affinity;
        CPU_ZERO(&affinity); CPU_SET(cores[worker->ordinal % cores.size()], &affinity);
        Require(pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity) == 0,
                "cannot pin test worker");
        start.arrive_and_wait();
        const auto cpu_begin = Clock(CLOCK_THREAD_CPUTIME_ID);
        for (std::uint64_t job = worker->ordinal; job < faults; job += input.workers) {
            const auto op_begin = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
            const auto chunks = Share(upload_calls, faults, job);
            const auto pages_this_job = Share(upload_pages, faults, job);
            Require(chunks && chunks <= pages_this_job, "invalid upload splitting");
            std::size_t offset = 0;
            for (std::uint64_t chunk = 0; chunk < chunks; ++chunk) {
                const auto bytes = Share(pages_this_job, chunks, chunk) * Page;
                Upload(*worker, offset, bytes);
                offset += bytes;
            }
            worker->checksum += (std::uint64_t(worker->arena[0]) + job * CheckKey) ^ offset;
            const auto fault_begin = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
            *static_cast<volatile std::uint8_t*>(worker->source) = std::uint8_t(job % 251 + 1);
            const auto finished = input.benchmark ? Clock(CLOCK_MONOTONIC) : 0;
            Require(worker->tracker->IsRegionCpuModified(reinterpret_cast<VAddr>(worker->source), offset),
                    "fault did not preserve dirty state");
            if (input.benchmark) {
                worker->operation_ns.push_back(finished - op_begin);
                worker->fault_ns.push_back(finished - fault_begin);
            }
        }
        worker->cpu_ns = Clock(CLOCK_THREAD_CPUTIME_ID) - cpu_begin;
        active_worker = nullptr;
    });
    const auto wall_begin = Clock(CLOCK_MONOTONIC);
    const auto cpu_begin = Clock(CLOCK_PROCESS_CPUTIME_ID);
    start.arrive_and_wait();
    for (auto& thread : threads) thread.join();
    const auto cpu_elapsed = Clock(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin;
    const auto wall_elapsed = Clock(CLOCK_MONOTONIC) - wall_begin;
    std::uint64_t seen_faults = 0, protects = 0, unprotects = 0, bytes = 0, thread_cpu = 0,
                  protected_pages = 0, unprotected_pages = 0, seen_uploads = 0, checksum = 0;
    std::vector<std::uint64_t> operation_ns, fault_ns;
    for (const auto& worker : workers) {
        seen_faults += worker->faults.load(); protects += worker->protects.load();
        unprotects += worker->unprotects.load(); protected_pages += worker->protected_pages.load();
        unprotected_pages += worker->unprotected_pages.load(); bytes += worker->uploaded_bytes;
        seen_uploads += worker->uploads; checksum += worker->checksum; thread_cpu += worker->cpu_ns;
        operation_ns.insert(operation_ns.end(), worker->operation_ns.begin(), worker->operation_ns.end());
        fault_ns.insert(fault_ns.end(), worker->fault_ns.begin(), worker->fault_ns.end());
    }
    Require(seen_faults == faults && protects == upload_calls && unprotects == faults,
            "fault/protection counts changed from requested logical work");
    Require(protected_pages == upload_pages && unprotected_pages == upload_pages &&
                bytes == upload_pages * Page && seen_uploads == upload_calls,
            "page/upload counts changed from requested logical work");
    Require(BbStats::fault_buffer_lock_calls.load() == (observer_enabled ? faults : 0),
            "production lock observer count differs from its opt-in policy");
    if (input.benchmark) {
        std::printf("{\"frames\":%llu,\"workers\":%u,\"placement\":\"%s\",\"pinned_cores\":[",
                    (unsigned long long)input.frames, input.workers, placement);
        for (std::size_t i = 0; i < cores.size(); ++i) std::printf("%s%d", i ? "," : "", cores[i]);
        std::printf("],\"stats_enabled\":%s,\"lock_observer\":%s,\"faults\":%llu,\"protect_calls\":%llu,"
                    "\"unprotect_calls\":%llu,\"protected_pages\":%llu,\"unprotected_pages\":%llu,"
                    "\"uploaded_bytes\":%llu,\"checksum\":\"%016llx\",\"process_cpu_ms\":%.6f,"
                    "\"worker_cpu_ms\":%.6f,\"elapsed_ms\":%.6f,\"operation_median_us\":%.3f,"
                    "\"operation_p99_us\":%.3f,\"fault_median_us\":%.3f,\"fault_p99_us\":%.3f,"
                    "\"invalidation_lock_calls\":%llu,\"invalidation_lock_waits\":%llu,"
                    "\"invalidation_lock_wait_ms\":%.6f}\n",
                    BbStats::Enabled() ? "true" : "false", observer_enabled ? "true" : "false",
                    (unsigned long long)seen_faults,
                    (unsigned long long)protects, (unsigned long long)unprotects,
                    (unsigned long long)protected_pages, (unsigned long long)unprotected_pages,
                    (unsigned long long)bytes, (unsigned long long)checksum,
                    cpu_elapsed / 1e6, thread_cpu / 1e6, wall_elapsed / 1e6,
                    Percentile(operation_ns, 0.5), Percentile(operation_ns, 0.99),
                    Percentile(fault_ns, 0.5), Percentile(fault_ns, 0.99),
                    (unsigned long long)BbStats::fault_buffer_lock_calls.load(),
                    (unsigned long long)BbStats::fault_buffer_lock_waits.load(),
                    BbStats::t_fault_buffer_lock_wait.load() / 1e6);
    }
}
} // namespace

int main(int argc, char** argv) {
    Require(sysconf(_SC_PAGESIZE) == long(Page), "test requires 4 KiB host pages");
    unsetenv("BB_HOT_PAGES");
    setenv("BB_READBACKS", "1", 1);
    Input input;
    if (argc != 1) {
        Require(argc == 9 && std::string_view(argv[1]) == "--benchmark",
            "usage: test_tracker_contention [--benchmark frames faults_per_frame protect_calls_per_frame upload_kib_per_frame workers shared|paired|spread max_cores]");
        input.frames = Integer(argv[2], 10000); input.faults_per_frame = Number(argv[3]);
        input.protect_calls_per_frame = Number(argv[4]); input.upload_kib_per_frame = Number(argv[5]);
        input.workers = unsigned(Integer(argv[6], 8)); input.max_cores = unsigned(Integer(argv[8], 8));
        const std::string_view placement{argv[7]};
        Require(placement == "shared" || placement == "paired" || placement == "spread",
                "placement must be shared, paired or spread");
        input.placement = placement == "shared" ? Input::Placement::Shared
            : placement == "paired" ? Input::Placement::Paired : Input::Placement::Spread;
        input.benchmark = true;
    }
    Require(input.frames > 0 && input.frames <= 10000 && input.faults_per_frame > 0 &&
                input.faults_per_frame <= 1000 && input.protect_calls_per_frame <= 16000 &&
                input.upload_kib_per_frame <= 256000 && input.workers > 0 && input.workers <= 8 &&
                input.max_cores > 0 && input.max_cores <= 8, "input exceeds bounded test limits");
    SignalScope signals;
    if (!input.benchmark) { CheckSpinLock(); CheckGpuExclusion(); }
    Run(input);
    if (!input.benchmark)
        std::puts("PASS: production spin lock handoff/try_lock/concurrent state; real tracker upload/fault/GPU exclusion and exact mprotect counts");
}
