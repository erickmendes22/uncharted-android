// SPDX-License-Identifier: GPL-2.0-or-later
// Compile the REAL page_manager.cpp, MemoryTracker, RegionManager and their locks.
// Only the renderer and AddressSpace boundary are supplied by this test. The
// latter calls real mprotect on mmap-owned pages. No GPU, timings or trace data.
// /proc/self/maps verifies effective OS permissions independently of call shape.
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "core/memory.h"
#include "core/signals.h"
#include "common/logging/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#if !defined(__linux__)
#error "PageManager protection gate requires Linux mmap/mprotect and /proc/self/maps"
#endif

extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
static_assert(std::is_same_v<VideoCore::LockType, Common::SpinLock>);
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

namespace {
constexpr std::size_t Page = VideoCore::TRACKER_BYTES_PER_PAGE;
constexpr std::size_t MiB = 1024 * 1024;
constexpr std::size_t Bytes = 8 * MiB;
constexpr std::size_t Pages = Bytes / Page;
constexpr std::size_t Region = VideoCore::TRACKER_HIGHER_PAGE_SIZE;
static_assert(Page == 4096);
static_assert(Region == 4 * MiB);

void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "page manager watchers: %s\n", message);
        std::abort();
    }
}

struct Mapping {
    std::uint8_t* data{};
    Mapping() {
        for (unsigned slot = 0; slot != 32; ++slot) {
            void* wanted = reinterpret_cast<void*>(0x2000000000ULL + slot * 0x10000000ULL);
            void* result = mmap(wanted, Bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (result == MAP_FAILED) continue;
            Require(result == wanted, "MAP_FIXED_NOREPLACE not honored");
            data = static_cast<std::uint8_t*>(result);
            return;
        }
        Require(false, "cannot reserve bounded test memory below 1 TiB");
    }
    ~Mapping() { if (data) munmap(data, Bytes); }
    VAddr Base() const { return reinterpret_cast<VAddr>(data); }
};

struct State { unsigned writes{}, reads{}; };
struct ProtectionCall {
    std::uint64_t offset{}, bytes{};
    int permissions{};
    bool operator==(const ProtectionCall&) const = default;
};
struct Boundary {
    Mapping* mapping{};
    std::atomic<std::uint64_t> calls{};
    std::atomic<std::uint64_t> last_address{}, last_bytes{};
    // Fixed storage also records Protect calls made from the real fault handler.
    // No allocation, mutex or formatted output is introduced on that path.
    std::array<ProtectionCall, 8192> trace{};
} boundary;

void ExpectProtection(std::uint64_t before, std::initializer_list<ProtectionCall> expected) {
    Require(boundary.calls.load() == before + expected.size(),
            "protection call count changed");
    std::size_t index = 0;
    for (const auto& call : expected) {
        const auto& actual = boundary.trace[before + index++];
        if (actual != call) {
            std::fprintf(stderr, "Protect offset=%llu bytes=%llu perms=%d; expected %llu/%llu/%d\n",
                         static_cast<unsigned long long>(actual.offset),
                         static_cast<unsigned long long>(actual.bytes), actual.permissions,
                         static_cast<unsigned long long>(call.offset),
                         static_cast<unsigned long long>(call.bytes), call.permissions);
            Require(false, "protection address, size or permissions changed");
        }
    }
}

// Independent permission specification; it does not reproduce PageManager's
// range coalescing or lock algorithm. Check reads kernel permissions, not this
// boundary's bookkeeping.
struct Oracle {
    std::array<State, Pages> pages{};
    void Range(std::size_t first, std::size_t count, int delta, bool read = false) {
        Require(first <= Pages && count <= Pages - first, "oracle range overflow");
        for (std::size_t p = first; p != first + count; ++p) {
            auto& value = read ? pages[p].reads : pages[p].writes;
            Require(delta > 0 || value > 0, "unbalanced watcher removal");
            value = unsigned(int(value) + delta);
            Require(pages[p].reads <= 1 && pages[p].writes <= 127,
                    "test exceeded production watcher capacity");
            Require(!pages[p].reads || pages[p].writes, "invalid write-only state");
        }
    }
    void Check(const Mapping& mapping) const {
        std::array<int, Pages> actual;
        actual.fill(-1);
        FILE* maps = std::fopen("/proc/self/maps", "r");
        Require(maps, "cannot read kernel mappings");
        char line[1024];
        while (std::fgets(line, sizeof(line), maps)) {
            unsigned long long a{}, b{};
            char permissions[5]{};
            if (std::sscanf(line, "%llx-%llx %4s", &a, &b, permissions) != 3) continue;
            const auto begin = std::max<VAddr>(a, mapping.Base());
            const auto end = std::min<VAddr>(b, mapping.Base() + Bytes);
            if (end <= begin) continue;
            Require((begin % Page) == 0 && (end % Page) == 0, "unaligned kernel range");
            for (auto addr = begin; addr != end; addr += Page)
                actual[(addr - mapping.Base()) / Page] =
                    (permissions[0] == 'r' ? 1 : 0) | (permissions[1] == 'w' ? 2 : 0);
        }
        std::fclose(maps);
        for (std::size_t p = 0; p != Pages; ++p) {
            const int expected = (pages[p].reads ? 0 : 1) | (pages[p].writes ? 0 : 2);
            if (actual[p] != expected) {
                std::fprintf(stderr, "page %zu: OS permissions %d, expected %d\n",
                             p, actual[p], expected);
                Require(false, "effective protection differs from independent watcher counts");
            }
        }
    }
};

template<bool track, bool read = false>
void Mask(VideoCore::PageManager& manager, const Mapping& mapping, Oracle& oracle,
          const std::vector<std::size_t>& selected) {
    std::map<VAddr, VideoCore::RegionBits> masks;
    for (const auto p : selected) {
        Require(p < Pages, "selected page outside mapping");
        oracle.Range(p, 1, track ? 1 : -1, read);
        const VAddr address = mapping.Base() + p * Page;
        const auto base = address & ~(Region - 1);
        auto [it, added] = masks.try_emplace(base);
        if (added) it->second.Clear();
        it->second.SetRange((address - base) / Page, (address - base) / Page + 1);
    }
    for (auto& [base, mask] : masks)
        manager.UpdatePageWatchersForRegion<track, read>(base, mask);
    oracle.Check(mapping);
}

void WatcherCases(VideoCore::PageManager& manager, const Mapping& mapping, Oracle& oracle) {
    const auto direct = [&]<bool track>(std::size_t first, std::size_t count) {
        oracle.Range(first, count, track ? 1 : -1);
        manager.UpdatePageWatchers<track>(mapping.Base() + first * Page, count * Page);
        oracle.Check(mapping);
    };
    // Cross the maximum fault-window and tracker-region boundaries.
    for (const auto boundary_bytes : {MiB, 4 * MiB}) {
        const auto first = boundary_bytes / Page - 2;
        const auto initial = boundary.calls.load();
        direct.operator()<true>(first, 6);
        ExpectProtection(initial, {{first * Page, 6 * Page, PROT_READ}});
        const auto calls = boundary.calls.load();
        direct.operator()<true>(first, 6);
        direct.operator()<true>(first + 1, 3);
        Require(boundary.calls == calls, "extra watcher caused redundant protection");
        direct.operator()<false>(first + 1, 3);
        direct.operator()<false>(first, 6);
        Require(boundary.calls == calls, "non-final watcher removal unprotected memory");
        direct.operator()<false>(first, 6);
        ExpectProtection(calls, {{first * Page, 6 * Page, PROT_READ | PROT_WRITE}});

        // A contiguous region mask takes the same range implementation. A mask
        // crossing a tracker-region boundary is necessarily two API calls.
        std::vector<std::size_t> contiguous;
        for (std::size_t p = first; p != first + 6; ++p) contiguous.push_back(p);
        auto start = boundary.calls.load();
        Mask<true>(manager, mapping, oracle, contiguous);
        if (boundary_bytes == MiB) {
            ExpectProtection(start, {{first * Page, 6 * Page, PROT_READ}});
        } else {
            ExpectProtection(start, {{first * Page, 2 * Page, PROT_READ},
                                     {boundary_bytes, 4 * Page, PROT_READ}});
        }
        start = boundary.calls.load();
        Mask<false>(manager, mapping, oracle, contiguous);
        if (boundary_bytes == MiB) {
            ExpectProtection(start, {{first * Page, 6 * Page, PROT_READ | PROT_WRITE}});
        } else {
            ExpectProtection(start, {{first * Page, 2 * Page, PROT_READ | PROT_WRITE},
                                     {boundary_bytes, 4 * Page, PROT_READ | PROT_WRITE}});
        }

        // A protected hole can be included in a single Protect even when it
        // crosses a lock domain. Splitting at the domain would add syscalls.
        const std::vector<std::size_t> ends{first, first + 3};
        direct.operator()<true>(first + 1, 2);
        start = boundary.calls.load();
        Mask<true>(manager, mapping, oracle, ends);
        if (boundary_bytes == MiB) {
            ExpectProtection(start, {{first * Page, 4 * Page, PROT_READ}});
        } else {
            ExpectProtection(start, {{first * Page, Page, PROT_READ},
                                     {(first + 3) * Page, Page, PROT_READ}});
        }
        start = boundary.calls.load();
        Mask<false>(manager, mapping, oracle, ends);
        ExpectProtection(start, {{first * Page, Page, PROT_READ | PROT_WRITE},
                                 {(first + 3) * Page, Page, PROT_READ | PROT_WRITE}});
        direct.operator()<false>(first + 1, 2);

        // Unprotected gaps must stay writable. Read ownership composes with
        // two write watchers and must outlive a non-final write-watcher removal.
        start = boundary.calls.load();
        Mask<true>(manager, mapping, oracle, ends);
        ExpectProtection(start, {{first * Page, Page, PROT_READ},
                                 {(first + 3) * Page, Page, PROT_READ}});
        start = boundary.calls.load();
        Mask<true>(manager, mapping, oracle, ends);
        ExpectProtection(start, {});
        Mask<true, true>(manager, mapping, oracle, ends);
        ExpectProtection(start, {{first * Page, Page, PROT_NONE},
                                 {(first + 3) * Page, Page, PROT_NONE}});
        start = boundary.calls.load();
        Mask<false>(manager, mapping, oracle, ends);
        ExpectProtection(start, {});
        Mask<false, true>(manager, mapping, oracle, ends);
        ExpectProtection(start, {{first * Page, Page, PROT_READ},
                                 {(first + 3) * Page, Page, PROT_READ}});
        start = boundary.calls.load();
        Mask<false>(manager, mapping, oracle, ends);
        if (boundary_bytes == MiB) {
            ExpectProtection(start, {{first * Page, 4 * Page, PROT_READ | PROT_WRITE}});
        } else {
            ExpectProtection(start, {{first * Page, Page, PROT_READ | PROT_WRITE},
                                     {(first + 3) * Page, Page, PROT_READ | PROT_WRITE}});
        }
    }

    // A discontinuous mask can start after the first lock domain and still
    // span several more. Its final writable coalescing includes all gap pages.
    const std::size_t middle = MiB / Page + 1;
    const std::size_t far = 3 * MiB / Page + 2;
    auto start = boundary.calls.load();
    Mask<true>(manager, mapping, oracle, {middle, far});
    ExpectProtection(start, {{middle * Page, Page, PROT_READ}, {far * Page, Page, PROT_READ}});
    start = boundary.calls.load();
    Mask<false>(manager, mapping, oracle, {middle, far});
    ExpectProtection(start, {{middle * Page, (far - middle + 1) * Page, PROT_READ | PROT_WRITE}});
    // Unaligned nonempty input touches exactly three pages.
    oracle.Range(7, 3, 1);
    manager.UpdatePageWatchers<true>(mapping.Base() + 7 * Page + 7, 3 * Page - 14);
    oracle.Check(mapping);
    oracle.Range(7, 3, -1);
    manager.UpdatePageWatchers<false>(mapping.Base() + 7 * Page + 7, 3 * Page - 14);
    oracle.Check(mapping);

    // Including an already-protected hole in one syscall is safe; including an
    // unprotected hole would not be. Exercise both production branches.
    direct.operator()<true>(1, 1);
    const auto before = boundary.calls.load();
    Mask<true>(manager, mapping, oracle, {0, 2});
    Require(boundary.calls == before + 1 && boundary.last_address == mapping.Base() &&
            boundary.last_bytes == 3 * Page, "protected inclusion did not coalesce correctly");
    Mask<false>(manager, mapping, oracle, {0, 2});
    direct.operator()<false>(1, 1);
    Mask<true>(manager, mapping, oracle, {4, 6});
    Mask<false>(manager, mapping, oracle, {4, 6});

    std::vector<std::size_t> selected{0, 2, 3, 31, 63, 64, 65, MiB/Page-1, MiB/Page,
        MiB/Page+2, 4*MiB/Page-1, 4*MiB/Page, 4*MiB/Page+5, Pages-1};
    Mask<true>(manager, mapping, oracle, selected);
    Mask<true>(manager, mapping, oracle, selected); // buffer + texture watchers
    Mask<true, true>(manager, mapping, oracle, selected); // GPU denies reads too
    Mask<false>(manager, mapping, oracle, selected); // keep GPU/buffer watcher
    Mask<false, true>(manager, mapping, oracle, selected);
    Mask<false>(manager, mapping, oracle, selected);

    // Two independent owners overlap a boundary. Real production range locks
    // must retain protection until both owners retire. This is correctness only.
    const std::size_t first = MiB / Page - 2;
    std::barrier gate{3};
    auto owner = [&] {
        manager.UpdatePageWatchers<true>(mapping.Base() + first * Page, 4 * Page);
        gate.arrive_and_wait();
        gate.arrive_and_wait();
        manager.UpdatePageWatchers<false>(mapping.Base() + first * Page, 4 * Page);
        gate.arrive_and_wait();
    };
    std::thread a{owner}, b{owner};
    gate.arrive_and_wait();
    oracle.Range(first, 4, 1); oracle.Range(first, 4, 1); oracle.Check(mapping);
    gate.arrive_and_wait();
    gate.arrive_and_wait();
    a.join(); b.join();
    oracle.Range(first, 4, -1); oracle.Range(first, 4, -1); oracle.Check(mapping);

    // The same two-owner race through the discontinuous-mask path must cover
    // both sides of the lock boundary while keeping the hole writable.
    const std::array<std::size_t, 2> ends{first, first + 3};
    auto mask_owner = [&] {
        VideoCore::RegionBits mask;
        mask.Clear();
        for (const auto p : ends) mask.SetRange(p, p + 1);
        manager.UpdatePageWatchersForRegion<true>(mapping.Base(), mask);
        gate.arrive_and_wait();
        gate.arrive_and_wait();
        manager.UpdatePageWatchersForRegion<false>(mapping.Base(), mask);
        gate.arrive_and_wait();
    };
    a = std::thread{mask_owner}; b = std::thread{mask_owner};
    gate.arrive_and_wait();
    for (const auto p : ends) { oracle.Range(p, 1, 1); oracle.Range(p, 1, 1); }
    oracle.Check(mapping);
    gate.arrive_and_wait(); gate.arrive_and_wait();
    a.join(); b.join();
    for (const auto p : ends) { oracle.Range(p, 1, -1); oracle.Range(p, 1, -1); }
    oracle.Check(mapping);
}

VideoCore::MemoryTracker* active_tracker{};
VideoCore::PageManager* active_manager{};
std::size_t fault_window = Page;
std::atomic<unsigned> faults{}, flushes{};
VAddr extra_watch_page{};
std::atomic<unsigned> extra_watchers{};

bool OnWrite(VAddr address, bool) {
    if (!active_tracker) return false;
    active_tracker->InvalidateRegion(address, 8, [=] {
        // Supply ownership resolution at the renderer boundary. No device/GPU
        // data is simulated: only the real tracker read/write state is tested.
        const auto page = address & ~(Page - 1);
        active_tracker->UnmarkRegionAsGpuModified(page, Page);
        active_tracker->MarkRegionAsCpuModified(address, 8);
        ++flushes;
    }, fault_window);
    if (extra_watchers && (address & ~(Page - 1)) == extra_watch_page) {
        while (extra_watchers) {
            active_manager->UpdatePageWatchers<false>(extra_watch_page, Page);
            --extra_watchers;
        }
    }
    ++faults;
    return true;
}

void Signal(int signal, siginfo_t* info, void* context) {
    if (signal != SIGSEGV || info->si_code != SEGV_ACCERR ||
        !Core::Signals::Instance()->DispatchAccessViolation(context, info->si_addr)) _exit(201);
}

std::uint64_t DirtyCases(VideoCore::PageManager& manager, const Mapping& mapping,
                         Oracle& oracle, Vulkan::Rasterizer& rasterizer) {
    std::memset(mapping.data, 0x5a, Bytes);
    auto tracker = std::make_unique<VideoCore::MemoryTracker>(manager);
    active_tracker = tracker.get(); active_manager = &manager;
    rasterizer.write_fault = OnWrite;
    std::vector<std::uint8_t> uploaded(Bytes);
    const auto upload = [&] {
        std::size_t bytes = 0;
        tracker->ForEachUploadRange(mapping.Base(), Bytes, false, [&](VAddr addr, u64 size) {
            Require(addr >= mapping.Base() && size <= Bytes && addr-mapping.Base() <= Bytes-size,
                    "upload outside mapping");
            std::memcpy(uploaded.data() + addr - mapping.Base(), reinterpret_cast<void*>(addr), size);
            bytes += size;
        }, [] {});
        Require(!tracker->IsRegionCpuModified(mapping.Base(), Bytes), "upload lost clean transition");
        return bytes;
    };
    Require(upload() == Bytes, "initial dirty pages not all uploaded");
    oracle.Range(0, Pages, 1); oracle.Check(mapping);
    auto calls = boundary.calls.load();
    Require(upload() == 0 && boundary.calls == calls, "clean upload changed protection");

    struct sigaction previous{}, action{};
    action.sa_sigaction = Signal; action.sa_flags = SA_SIGINFO; sigemptyset(&action.sa_mask);
    Require(sigaction(SIGSEGV, &action, &previous) == 0, "sigaction failed");
    unsigned serial = 0;
    for (const auto window : {Page, 256 * 1024UL, MiB}) {
        fault_window = window;
        for (const auto offset : {MiB-8, MiB, 4*MiB-8, 4*MiB, Bytes-8}) {
            const auto address = mapping.Base() + offset;
            const auto first = (address & ~(window-1)) - mapping.Base();
            const auto old_faults = faults.load();
            *reinterpret_cast<volatile std::uint64_t*>(address) = 0x1234000000000000ULL + ++serial;
            Require(faults == old_faults + 1, "write did not pass through real signal handler");
            for (std::size_t p = 0; p != Pages; ++p)
                Require(tracker->IsRegionCpuModified(mapping.Base()+p*Page, Page) ==
                        (p*Page >= first && p*Page < first+window), "fault-window dirty coverage changed");
            Require(upload() == window, "fault window upload coverage changed");
            oracle.Check(mapping);
            Require(std::memcmp(mapping.data, uploaded.data(), Bytes) == 0, "dirty bytes lost");
        }
    }

    // The buffer watcher and two texture watchers all retire in one real write
    // fault. The dirty bit must survive until the next upload/re-protection.
    fault_window = Page; extra_watch_page = mapping.Base() + 4 * MiB;
    extra_watchers = 2;
    manager.UpdatePageWatchers<true>(extra_watch_page, Page);
    manager.UpdatePageWatchers<true>(extra_watch_page, Page);
    oracle.Range(4*MiB/Page, 1, 1); oracle.Range(4*MiB/Page, 1, 1); oracle.Check(mapping);
    *reinterpret_cast<volatile std::uint64_t*>(extra_watch_page) = 0x9876543210ULL;
    Require(!extra_watchers && tracker->IsRegionCpuModified(extra_watch_page, Page),
            "multiwatcher fault lost dirty state");
    oracle.Range(4*MiB/Page, 1, -1); oracle.Range(4*MiB/Page, 1, -1);
    Require(upload() == Page, "multiwatcher fault did not upload exactly one page");
    oracle.Check(mapping);

    // GPU/read-owned pages are excluded from a neighbouring CPU fault window.
    const VAddr gpu = mapping.Base() + 4 * MiB + 16 * Page;
    tracker->ForEachUploadRange(gpu, 2 * Page, true, [](VAddr, u64) {}, [] {});
    oracle.Range((gpu-mapping.Base())/Page, 2, 1, true); oracle.Check(mapping);
    fault_window = MiB;
    *reinterpret_cast<volatile std::uint64_t*>(mapping.Base() + 4*MiB) = 0x13579bdfULL;
    Require(tracker->IsRegionGpuModified(gpu, 2*Page) &&
            !tracker->IsRegionCpuModified(gpu, 2*Page), "CPU fault consumed GPU-owned pages");
    Require(upload() == MiB - 2*Page, "GPU exclusion changed fault-window upload");
    oracle.Check(mapping);
    const auto old_flushes = flushes.load();
    *reinterpret_cast<volatile std::uint64_t*>(gpu) = 0x2468ace0ULL;
    Require(flushes == old_flushes + 1 && !tracker->IsRegionGpuModified(gpu, Page) &&
            tracker->IsRegionGpuModified(gpu+Page, Page), "GPU fault ownership resolution escaped page");
    oracle.Range((gpu-mapping.Base())/Page, 1, -1, true);
    Require(upload() == MiB - Page, "GPU-owned fault window lost neighbouring dirty data");
    oracle.Check(mapping);
    tracker->UnmarkRegionAsGpuModified(gpu+Page, Page);
    oracle.Range((gpu-mapping.Base())/Page+1, 1, -1, true); oracle.Check(mapping);
    Require(std::memcmp(mapping.data, uploaded.data(), Bytes) == 0, "final upload checksum mismatch");
    tracker->MarkRegionAsCpuModified(mapping.Base(), Bytes);
    oracle.Range(0, Pages, -1); oracle.Check(mapping);
    Require(sigaction(SIGSEGV, &previous, nullptr) == 0, "cannot restore signal action");
    active_tracker = nullptr; active_manager = nullptr; rasterizer.write_fault = nullptr;
    std::uint64_t checksum = 1469598103934665603ULL;
    for (const auto value : uploaded) checksum = (checksum ^ value) * 1099511628211ULL;
    return checksum;
}
} // namespace

namespace Core {
void AddressSpace::Protect(VAddr address, u64 size, MemoryPermission permission) {
    const auto base = boundary.mapping->Base();
    Require(address >= base && size <= Bytes && address-base <= Bytes-size &&
            address % Page == 0 && size % Page == 0 && size, "protection outside owned pages");
    int prot = 0;
    if (True(permission & MemoryPermission::Read)) prot |= PROT_READ;
    if (True(permission & MemoryPermission::Write)) prot |= PROT_WRITE;
    Require(syscall(SYS_mprotect, reinterpret_cast<void*>(address), size, prot) == 0,
            "real mprotect failed");
    const auto index = boundary.calls.fetch_add(1, std::memory_order_relaxed);
    Require(index < boundary.trace.size(), "protection trace capacity exceeded");
    boundary.trace[index] = {address - base, size, prot};
    boundary.last_address.store(address); boundary.last_bytes.store(size);
}
} // namespace Core

int main(int argc, char** argv) {
    const bool trace = argc == 2 && std::strcmp(argv[1], "--trace-protect") == 0;
    Require(argc == 1 || trace, "usage: test_page_manager_watchers [--trace-protect]");
    Require(setenv("BB_UFFD", "0", 1) == 0 && setenv("BB_READBACKS", "2", 1) == 0 &&
            setenv("BB_HOT_PAGES", "0", 1) == 0, "cannot configure deterministic signal gate");
    Mapping mapping;
    boundary.mapping = &mapping;
    Vulkan::Rasterizer rasterizer;
    rasterizer.begin = mapping.Base(); rasterizer.length = Bytes;
    auto manager = std::make_unique<VideoCore::PageManager>(&rasterizer);
    Oracle oracle;
    oracle.Check(mapping);
    WatcherCases(*manager, mapping, oracle);
    const auto checksum = DirtyCases(*manager, mapping, oracle, rasterizer);
    Core::Signals::Instance()->RemoveHandlers();
    std::printf("page manager watchers: PASS region=%zu pages=%zu faults=%u flushes=%u checksum=%llu\n",
                Region, Pages, faults.load(), flushes.load(), static_cast<unsigned long long>(checksum));
    if (trace) {
        for (std::uint64_t i = 0; i != boundary.calls.load(); ++i) {
            const auto& call = boundary.trace[i];
            std::printf("Protect %llu %llu %d\n", static_cast<unsigned long long>(call.offset),
                        static_cast<unsigned long long>(call.bytes), call.permissions);
        }
    }
}
