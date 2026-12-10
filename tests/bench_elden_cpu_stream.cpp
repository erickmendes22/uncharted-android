// SPDX-License-Identifier: GPL-2.0-or-later
// Linux CPU mechanism benchmark, NOT a renderer or an Android/FPS benchmark.
// Historical disjoint-range experiment only. It cannot select the streaming
// budget: stream bindings retain CPU-dirty state, while arena synchronization
// clears it, so repeated bindings change the work itself across budgets. See
// the stateful regression test for that counterexample. This test also cannot
// validate producer/consumer scheduling or frame-time tails on a device.
// The log contains per-window averages, not a resource trace. Reconstruct bounded,
// disjoint 16--64 KiB CPU-owned ranges; the fallback optionally performs real
// mprotect + SIGSEGV recovery. Vulkan transfers, aliases, locks, window sharing,
// deferred copy threads and GPU waits are deliberately not assigned fake costs.
#include "video_core/renderer_vulkan/elden_perf.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(__linux__)
#error "This controlled protection-fault benchmark requires Linux."
#endif
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::uint64_t KiB = 1024;
constexpr std::size_t MinRange = 16 * KiB + 256;
constexpr std::size_t MaxRange = 64 * KiB;
volatile std::sig_atomic_t fault_count = 0;
// Single-threaded, process-local Linux signal recovery. The handler may only
// change the exact mmap-owned range for the write currently issued by this test.
volatile std::uintptr_t expected_begin = 0;
volatile std::size_t expected_size = 0;

void FaultHandler(int signal, siginfo_t* info, void*) {
    const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
    const std::uintptr_t begin = expected_begin;
    const std::size_t size = expected_size;
    if (signal != SIGSEGV || info->si_code != SEGV_ACCERR || !begin || !size ||
        address < begin || address - begin >= size) {
        _exit(128 + signal);
    }
    // A direct Linux syscall avoids allocation, locks, stdio and C++ exceptions
    // in a signal handler. This handler is never used by the application build.
    if (syscall(SYS_mprotect, reinterpret_cast<void*>(begin), size,
                PROT_READ | PROT_WRITE) != 0) {
        _exit(190);
    }
    fault_count = fault_count + 1;
}

void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Mapping {
    std::uint8_t* data{};
    std::size_t size{};
    explicit Mapping(std::size_t bytes) : size(bytes) {
        void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Require(p != MAP_FAILED, "mmap failed");
        data = static_cast<std::uint8_t*>(p);
    }
    ~Mapping() { if (data) munmap(data, size); }
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
};

struct Binding {
    std::size_t size{}, offset{}, protected_bytes{};
    bool read_only = true;
    bool scene = true;
    bool cpu_dirty = true;
    bool gpu_owned = false;
    bool texel = false;
    bool aliases_image = false;
};

// Models ObtainBuffer's existing eligibility checks and calls the REAL budget
// helper, with explicit budgets so the former 1 MiB policy can be compared.
bool SelectStream(const Binding& b, std::uint64_t used, std::uint64_t budget) {
    return b.scene && b.read_only && b.size > 16 * KiB && b.size <= MaxRange &&
           b.cpu_dirty && !b.gpu_owned && !(b.texel && b.aliases_image) &&
           EldenPerf::FitsSceneStream(used, b.size, budget);
}

unsigned CheckGuards() {
    Binding b{26624};
    unsigned n = 0;
    auto check = [&](bool condition) { Require(condition, "eligibility/budget guard failed"); ++n; };
    check(SelectStream(b, 0, KiB * 1024));
    check(SelectStream(b, KiB * 1024 - b.size, KiB * 1024));
    check(!SelectStream(b, KiB * 1024 - b.size + 1, KiB * 1024));
    check(!SelectStream(b, 0, 0));
    check(!SelectStream(b, UINT64_MAX, KiB * 1024));
    check(!EldenPerf::FitsSceneStream(UINT64_MAX, 1, UINT64_MAX));
    b.gpu_owned = true; check(!SelectStream(b, 0, KiB * 8192)); b.gpu_owned = false;
    b.read_only = false; check(!SelectStream(b, 0, KiB * 8192)); b.read_only = true;
    b.cpu_dirty = false; check(!SelectStream(b, 0, KiB * 8192)); b.cpu_dirty = true;
    b.texel = true; b.aliases_image = true;
    check(!SelectStream(b, 0, KiB * 8192)); b.texel = false;
    check(SelectStream(b, 0, KiB * 8192)); b.aliases_image = false;
    b.scene = false; check(!SelectStream(b, 0, KiB * 8192)); b.scene = true;
    b.size = 16 * KiB; check(!SelectStream(b, 0, KiB * 8192));
    b.size = 64 * KiB + 1; check(!SelectStream(b, 0, KiB * 8192));
    b.size = 64 * KiB; check(SelectStream(b, 0, KiB * 8192));
    return n;
}

std::size_t RoundUp(std::size_t bytes, std::size_t alignment) {
    return (bytes + alignment - 1) / alignment * alignment;
}

std::vector<Binding> MakeBindings(std::size_t accepted, std::size_t denied,
                                  std::size_t denied_count, std::size_t page) {
    std::vector<Binding> ranges;
    // 26 KiB is the stream size explicitly reported in the capture. The final
    // accepted range absorbs a small remainder so every candidate stays >16 KiB.
    while (accepted) {
        const auto count = std::max<std::size_t>(1, accepted / 26624);
        const auto bytes = RoundUp(accepted / count, 256);
        Require(bytes >= MinRange && bytes <= MaxRange, "invalid accepted reconstruction");
        const auto take = std::min(accepted, bytes);
        ranges.push_back(Binding{take}); accepted -= take;
    }
    Require(denied_count && denied >= denied_count * MinRange &&
            denied <= denied_count * MaxRange, "invalid denied reconstruction");
    std::vector<std::size_t> sizes(denied_count, denied / denied_count / 256 * 256);
    std::size_t remainder = denied;
    for (auto size : sizes) remainder -= size;
    for (std::size_t i = 0; remainder; i = (i + 1) % sizes.size()) {
        const auto step = std::min<std::size_t>(256, remainder);
        sizes[i] += step; remainder -= step;
    }
    // Deterministic variation around the measured mean, not a claimed trace.
    for (std::size_t i = 1; i < sizes.size(); i += 2) {
        const auto shift = std::min({std::size_t{8192}, sizes[i] - MinRange,
                                     MaxRange - sizes[i - 1]});
        sizes[i] -= shift; sizes[i - 1] += shift;
    }
    for (auto size : sizes) ranges.push_back(Binding{size});
    std::size_t offset = 0;
    for (auto& b : ranges) {
        Require(b.size >= MinRange && b.size <= MaxRange, "range outside production limits");
        b.offset = offset; b.protected_bytes = RoundUp(b.size, page);
        // A writable guard page separates disjoint synthetic ranges and prevents
        // recovery from implicitly unprotecting a neighbor's source.
        offset += b.protected_bytes + page;
    }
    return ranges;
}

std::uint64_t Number(const char* text) {
    errno = 0; char* end{};
    const auto value = std::strtoull(text, &end, 10);
    Require(!errno && end != text && *end == '\0' && text[0] != '-', "invalid numeric argument");
    return value;
}
} // namespace

int main(int argc, char** argv) try {
    Require(argc == 10, "usage: bench profile budget_kib copy|fault frames warmup accepted_bytes rejected_bytes rejected_count reserved_zero");
    const std::string profile = argv[1], mode = argv[3];
    Require(profile.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos,
            "invalid profile name");
    const auto budget = Number(argv[2]) * KiB;
    const auto frames = Number(argv[4]), warmup = Number(argv[5]);
    Require(budget <= 8192 * KiB && frames > 0 && frames <= 100000 && warmup <= 10000,
            "benchmark bounds exceeded");
    Require(mode == "copy" || mode == "fault", "invalid mode");
    Require(Number(argv[9]) == 0, "reserved argument must be zero");
    const auto guard_checks = CheckGuards();
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    Require(page && (page & (page - 1)) == 0, "unexpected host page size");
    auto ranges = MakeBindings(Number(argv[6]), Number(argv[7]), Number(argv[8]), page);
    const auto bytes = ranges.back().offset + ranges.back().protected_bytes + page;
    Mapping source(bytes), output(bytes);
    std::vector<bool> streamed;
    std::uint64_t used = 0, all_bytes = 0, fallback_bytes = 0, fallback_count = 0;
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        const auto& b = ranges[i];
        const bool selected = SelectStream(b, used, budget);
        streamed.push_back(selected);
        if (selected) used += b.size;
        else { fallback_bytes += b.size; ++fallback_count; }
        all_bytes += b.size;
        for (std::size_t j = 0; j < b.size; ++j)
            source.data[b.offset + j] = static_cast<std::uint8_t>((j * 131 + i * 17) & 255);
    }
    Require((frames + warmup) * fallback_count < std::numeric_limits<std::sig_atomic_t>::max(),
            "fault counter would overflow");
    struct sigaction previous{}, action{};
    action.sa_sigaction = FaultHandler; action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    Require(sigaction(SIGSEGV, &action, &previous) == 0, "sigaction failed");
    auto protect = [](std::uint8_t* p, std::size_t count) {
        Require(mprotect(p, count, PROT_READ) == 0, "mprotect failed");
    };
    if (mode == "fault") {
        for (std::size_t i = 0; i < ranges.size(); ++i)
            if (!streamed[i]) protect(source.data + ranges[i].offset, ranges[i].protected_bytes);
    }
    std::uint64_t observed_streamed = 0;
    auto frame = [&](std::uint64_t number) {
        std::uint64_t frame_streamed = 0;
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            const auto& b = ranges[i];
            const bool selected = SelectStream(b, frame_streamed, budget);
            if (selected) frame_streamed += b.size;
            auto* src = source.data + b.offset;
            expected_begin = reinterpret_cast<std::uintptr_t>(src);
            expected_size = b.protected_bytes;
            // Real guest-style writes: one byte in each source page. One fault
            // per fallback range is recovered by unprotecting that range only.
            for (std::size_t j = 0; j < b.size; j += page)
                static_cast<volatile std::uint8_t*>(src)[j] =
                    static_cast<std::uint8_t>((number + i + j / page) & 255);
            expected_begin = 0; expected_size = 0;
            std::memcpy(output.data + b.offset, src, b.size);
            if (mode == "fault" && !selected) protect(src, b.protected_bytes);
        }
        observed_streamed += frame_streamed;
    };
    for (std::uint64_t n = 0; n < warmup; ++n) frame(n);
    fault_count = 0;
    timespec cpu_start{}, cpu_end{};
    Require(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_start) == 0, "CPU clock failed");
    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t n = warmup; n < warmup + frames; ++n) frame(n);
    const auto end = std::chrono::steady_clock::now();
    Require(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_end) == 0, "CPU clock failed");
    Require(observed_streamed == used * (frames + warmup), "per-frame budget decision changed");
    const auto faults = static_cast<std::uint64_t>(fault_count);
    Require(faults == (mode == "fault" ? fallback_count * frames : 0), "unexpected fault count");
    Require(mprotect(source.data, source.size, PROT_READ | PROT_WRITE) == 0, "cleanup protection failed");
    Require(sigaction(SIGSEGV, &previous, nullptr) == 0, "restoring signal handler failed");
    std::uint64_t checksum = 14695981039346656037ull;
    for (const auto& b : ranges) {
        Require(std::memcmp(source.data + b.offset, output.data + b.offset, b.size) == 0,
                "copied data differ");
        for (std::size_t j = 0; j < b.size; ++j) {
            checksum ^= output.data[b.offset + j]; checksum *= 1099511628211ull;
        }
    }
    const double us = std::chrono::duration<double, std::micro>(end - start).count();
    const double cpu_us = (cpu_end.tv_sec - cpu_start.tv_sec) * 1000000.0 +
                          (cpu_end.tv_nsec - cpu_start.tv_nsec) / 1000.0;
    std::printf("{\"profile\":\"%s\",\"mode\":\"%s\",\"budget_kib\":%llu,"
                "\"frames\":%llu,\"warmup\":%llu,\"candidate_count\":%zu,"
                "\"candidate_bytes\":%llu,\"streamed_bytes\":%llu,"
                "\"fallback_count\":%llu,\"fallback_bytes\":%llu,"
                "\"faults\":%llu,\"protect_syscalls\":%llu,\"guard_checks\":%u,"
                "\"checksum\":\"%016llx\",\"us_per_frame\":%.6f,\"total_ms\":%.6f,"
                "\"cpu_us_per_frame\":%.6f,\"page_bytes\":%zu}\n",
                profile.c_str(), mode.c_str(), static_cast<unsigned long long>(budget / KiB),
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(warmup),
                ranges.size(), static_cast<unsigned long long>(all_bytes),
                static_cast<unsigned long long>(used), static_cast<unsigned long long>(fallback_count),
                static_cast<unsigned long long>(fallback_bytes), static_cast<unsigned long long>(faults),
                static_cast<unsigned long long>(mode == "fault" ? fallback_count * frames + faults : 0),
                guard_checks, static_cast<unsigned long long>(checksum), us / frames, us / 1000,
                cpu_us / frames, page);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "benchmark error: %s\n", e.what());
    return 1;
}
