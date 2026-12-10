// SPDX-License-Identifier: GPL-2.0-or-later
// Stateful regression check for the scene-stream budget. This uses the production
// MemoryTracker / RegionManager and budget helper. Only the PageManager OS boundary
// is replaced with an observer: it counts requested protection changes without
// installing signal handlers or touching Vulkan. No timings or FPS are modeled.
//
// Unlike the earlier disjoint-copy microbenchmark, repeated bindings retain dirty
// state on the stream path; the arena path clears real tracker bits and uploads
// page-aligned ranges. Thus the two budgets need not copy the same total bytes.
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/elden_perf.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

extern "C" {
std::uint64_t runtime_disabled_optimizations = 0;
}

namespace {
constexpr std::size_t KiB = 1024;
constexpr std::size_t Page = VideoCore::TRACKER_BYTES_PER_PAGE;
constexpr VAddr Base = 0x1000000000ULL;
constexpr std::size_t RangeBytes = 26624;
constexpr std::size_t BackingBytes = 5 * 1024 * 1024;
constexpr std::size_t FaultWindow = 256 * KiB; // BufferCache::WriteFaultWindow default

struct WatchCounts {
    std::uint64_t protect_runs{}, protect_pages{}, unprotect_runs{}, unprotect_pages{};
};
WatchCounts watches;

void Require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
} // namespace

// Link-time observer for the OS-facing boundary only. The dirty-state decisions,
// overlapping-page behavior and range enumeration remain production code.
namespace VideoCore {
struct PageManager::Impl {};
PageManager::PageManager(Vulkan::Rasterizer*) : impl{std::make_unique<Impl>()} {}
PageManager::~PageManager() = default;
template <bool track, bool is_read>
void PageManager::UpdatePageWatchersForRegion(VAddr, RegionBits& mask) const {
    Require(!is_read, "CPU-only fixture unexpectedly requested read protection");
    for (const auto& [first, end] : mask) {
        if constexpr (track) {
            ++watches.protect_runs;
            watches.protect_pages += end - first;
        } else {
            ++watches.unprotect_runs;
            watches.unprotect_pages += end - first;
        }
    }
}
} // namespace VideoCore

namespace {
struct Counts {
    std::uint64_t streamed_binds{}, streamed_bytes{}, arena_binds{}, upload_ranges{},
        upload_bytes{}, clean_arena_binds{}, merged_fault_calls{}, extended_fault_calls{},
        neighbor_invalidations{}, checksum = 14695981039346656037ULL;
    WatchCounts watch{};
};

class State {
public:
    explicit State(std::uint64_t budget_) : tracker{pages}, budget{budget_} {
        for (std::size_t i = 0; i < source.size(); ++i)
            source[i] = static_cast<std::uint8_t>((i * 131 + i / Page) & 255);
    }

    void Frame() { used = 0; }

    void Write(std::size_t offset, std::size_t bytes, unsigned value) {
        Require(offset + bytes <= source.size(), "write exceeds fixture backing");
        // Dirty marking is the notification an actual protected guest write
        // supplies; the test does not assign a fictitious cost to that fault.
        tracker.MarkRegionAsCpuModified(Base + offset, bytes);
        for (std::size_t i = 0; i < bytes; i += Page)
            source[offset + i] = static_cast<std::uint8_t>(value + i / Page);
    }

    void FaultWindowWrite(std::size_t offset, unsigned value, bool merged) {
        const auto address = Base + offset;
        const auto window = address & ~(FaultWindow - 1);
        Require(window >= Base && window - Base + FaultWindow <= source.size(),
                "fault window exceeds fixture backing");
        // A protected CPU-only page faults; an already dirty/writeable page
        // does not. Exercise both production APIs: the merged fault path and
        // the explicit ExtendWriteFault fallback. No OS fault cost is modeled.
        if (!tracker.IsRegionCpuModified(address, 1)) {
            const auto neighbor = window + 16 * KiB;
            const bool neighbor_was_clean = !tracker.IsRegionCpuModified(neighbor, 1);
            if (merged) {
                bool flushed = false;
                tracker.InvalidateRegion(address, 1, [&] { flushed = true; }, FaultWindow);
                Require(!flushed, "CPU-only fault unexpectedly required GPU readback");
                ++counts.merged_fault_calls;
            } else {
                tracker.MarkRegionAsCpuModified(address, 1);
                tracker.ExtendWriteFault(window, FaultWindow);
                ++counts.extended_fault_calls;
            }
            Require(tracker.IsRegionCpuModified(address, 1), "fault did not dirty written page");
            if (neighbor_was_clean) {
                Require(tracker.IsRegionCpuModified(neighbor, 1),
                        "fault window failed to dirty the untouched neighboring binding");
                ++counts.neighbor_invalidations;
            }
        }
        source[offset] = static_cast<std::uint8_t>(value);
    }

    void Bind(std::size_t offset, std::size_t bytes) {
        Require(offset + bytes <= source.size(), "binding exceeds fixture backing");
        const auto address = Base + offset;
        // Every fixture is a CPU-owned, read-only, non-aliased scene binding.
        // Retain the actual size, dirty and GPU ownership checks and use the
        // production budget helper, while observing synchronous output bytes.
        const bool streamed = bytes > 16 * KiB && bytes <= 64 * KiB &&
            EldenPerf::FitsSceneStream(used, bytes, budget) &&
            tracker.IsRegionCpuModified(address, bytes) &&
            !tracker.IsRegionGpuModified(address, bytes);
        if (streamed) {
            used += bytes;
            ++counts.streamed_binds;
            counts.streamed_bytes += bytes;
            stream.resize(bytes);
            std::memcpy(stream.data(), source.data() + offset, bytes);
            CheckBytes(stream.data(), offset, bytes);
            Require(tracker.IsRegionCpuModified(address, bytes),
                    "stream must not clean arena dirty state");
            return;
        }

        ++counts.arena_binds;
        const auto before = counts.upload_bytes;
        tracker.ForEachUploadRange(address, bytes, false,
            [&](u64 begin, u64 length) {
                Require(begin >= Base && begin - Base + length <= source.size(),
                        "upload range exceeds fixture backing");
                ++counts.upload_ranges;
                counts.upload_bytes += length;
                std::memcpy(arena.data() + begin - Base,
                            source.data() + begin - Base, length);
            }, [] {});
        if (counts.upload_bytes == before) ++counts.clean_arena_binds;
        Require(!tracker.IsRegionCpuModified(address, bytes),
                "arena upload must clean CPU dirty state when hot pages are off");
        CheckBytes(arena.data() + offset, offset, bytes);
    }

    Counts Result() const {
        auto result = counts;
        result.watch = watches;
        return result;
    }

private:
    void CheckBytes(const std::uint8_t* actual, std::size_t offset, std::size_t bytes) {
        Require(std::memcmp(actual, source.data() + offset, bytes) == 0,
                "binding observes stale bytes");
        // Order-sensitive checksum of data at every page and both range ends.
        // Full equality is checked above; hashing is only a compact cross-run key.
        for (std::size_t i = 0; i < bytes; i += Page) {
            counts.checksum ^= actual[i];
            counts.checksum *= 1099511628211ULL;
        }
        counts.checksum ^= actual[bytes - 1];
        counts.checksum *= 1099511628211ULL;
    }

    VideoCore::PageManager pages{nullptr};
    VideoCore::MemoryTracker tracker;
    std::uint64_t budget{}, used{};
    std::vector<std::uint8_t> source = std::vector<std::uint8_t>(BackingBytes);
    std::vector<std::uint8_t> arena = std::vector<std::uint8_t>(BackingBytes);
    std::vector<std::uint8_t> stream;
    Counts counts;
};

enum class Workload { ReuseUnchanged, WritePerFrame, WritePerDraw, SharedPages,
                      DisjointOnce, MidFrameWrite, CrossRegion, FaultWindowShared };
constexpr std::array Cases{
    std::pair{Workload::ReuseUnchanged, "reuse_unchanged"},
    std::pair{Workload::WritePerFrame, "write_per_frame"},
    std::pair{Workload::WritePerDraw, "write_per_draw"},
    std::pair{Workload::SharedPages, "shared_pages"},
    std::pair{Workload::DisjointOnce, "disjoint_once"},
    std::pair{Workload::MidFrameWrite, "mid_frame_write"},
    std::pair{Workload::CrossRegion, "cross_region"},
    std::pair{Workload::FaultWindowShared, "fault_window_shared"},
};

Counts Run(Workload workload, std::uint64_t budget) {
    watches = {};
    // MemoryTracker has a sizable fixed page index; keep it off the thread stack.
    auto state = std::make_unique<State>(budget);
    // A non-stream-eligible upload makes the window clean/protected in both
    // variants before single-byte writes invalidate neighboring shared pages.
    if (workload == Workload::FaultWindowShared) state->Bind(0, FaultWindow);
    for (unsigned frame = 0; frame < 4; ++frame) {
        state->Frame();
        if (workload == Workload::WritePerFrame)
            state->Write(0, RangeBytes, frame + 11);
        if (workload == Workload::SharedPages)
            state->Write(0, RangeBytes + 16 * KiB, frame + 23);
        for (unsigned draw = 0; draw < 128; ++draw) {
            std::size_t offset = 0;
            if (workload == Workload::DisjointOnce) offset = draw * 32 * KiB;
            if (workload == Workload::SharedPages || workload == Workload::FaultWindowShared)
                offset = (draw % 2) * 16 * KiB;
            if (workload == Workload::CrossRegion)
                offset = VideoCore::TRACKER_HIGHER_PAGE_SIZE - 3 * Page;
            if (workload == Workload::WritePerDraw)
                state->Write(offset, RangeBytes, frame * 131 + draw);
            if (workload == Workload::MidFrameWrite && draw == 64)
                state->Write(offset, RangeBytes, frame + 47);
            if (workload == Workload::FaultWindowShared && (draw == 0 || draw == 64))
                state->FaultWindowWrite(0, frame * 17 + draw, draw == 0);
            state->Bind(offset, RangeBytes);
        }
    }
    return state->Result();
}

void Report(const char* name, unsigned kib, const Counts& counts) {
    std::printf("%s budget_KiB=%u streamed_binds=%llu streamed_bytes=%llu "
                "arena_binds=%llu upload_ranges=%llu upload_bytes=%llu "
                "clean_arena_binds=%llu protect_runs=%llu protect_pages=%llu "
                "unprotect_runs=%llu unprotect_pages=%llu merged_fault_calls=%llu "
                "extended_fault_calls=%llu neighbor_invalidations=%llu checksum=%016llx\n",
        name, kib, static_cast<unsigned long long>(counts.streamed_binds),
        static_cast<unsigned long long>(counts.streamed_bytes),
        static_cast<unsigned long long>(counts.arena_binds),
        static_cast<unsigned long long>(counts.upload_ranges),
        static_cast<unsigned long long>(counts.upload_bytes),
        static_cast<unsigned long long>(counts.clean_arena_binds),
        static_cast<unsigned long long>(counts.watch.protect_runs),
        static_cast<unsigned long long>(counts.watch.protect_pages),
        static_cast<unsigned long long>(counts.watch.unprotect_runs),
        static_cast<unsigned long long>(counts.watch.unprotect_pages),
        static_cast<unsigned long long>(counts.merged_fault_calls),
        static_cast<unsigned long long>(counts.extended_fault_calls),
        static_cast<unsigned long long>(counts.neighbor_invalidations),
        static_cast<unsigned long long>(counts.checksum));
}
} // namespace

int main(int argc, char** argv) try {
    Require(argc == 1 || (argc == 2 && std::string_view{argv[1]} == "--report"),
            "usage: test_elden_stream_state [--report]");
    unsetenv("BB_HOT_PAGES");
    for (const auto& [workload, name] : Cases) {
        const auto small = Run(workload, 1024 * KiB);
        const auto large = Run(workload, 4096 * KiB);
        Require(small.checksum == large.checksum, "budgets observe different binding data");
        if (workload == Workload::ReuseUnchanged) {
            Require(small.clean_arena_binds > large.clean_arena_binds,
                    "fixture failed to exercise persistent arena reuse");
            Require(large.streamed_bytes + large.upload_bytes >
                        small.streamed_bytes + small.upload_bytes,
                    "repeated bindings must expose unequal copy traffic");
        }
        if (workload == Workload::WritePerDraw)
            Require(small.watch.protect_runs > large.watch.protect_runs,
                    "adversarial writes must expose the protection tradeoff");
        if (workload == Workload::CrossRegion)
            Require(small.upload_ranges >= 2,
                    "fixture must exercise both production tracker regions");
        if (workload == Workload::FaultWindowShared) {
            Require(small.merged_fault_calls > 0 && small.extended_fault_calls > 0,
                    "fixture must exercise merged and extended production fault paths");
            Require(small.neighbor_invalidations > large.neighbor_invalidations,
                    "fault-window shared pages must retain budget-dependent dirty state");
        }
        if (argc == 2) { Report(name, 1024, small); Report(name, 4096, large); }
    }
    std::puts("PASS: production tracker state across 8 reuse/write/shared-page/fault-window workloads; equal binding bytes, variable copy traffic and protection tradeoffs");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "stream state regression: %s\n", error.what());
    return 1;
}
