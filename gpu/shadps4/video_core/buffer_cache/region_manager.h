// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>

#include "bbport_toggles.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"

#ifdef __unix__
#include "common/adaptive_mutex.h"
#else
#include "common/spin_lock.h"
#endif
#include "common/debug.h"
#include "common/spin_lock.h"
#include "common/types.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/page_manager.h"
#ifdef __ANDROID__
#include "common/page_tracking_lock.h"
#endif

namespace VideoCore {

#if defined(__ANDROID__)
using LockType = Common::PageTrackingLock;
#elif defined(PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP)
using LockType = Common::AdaptiveMutex;
#else
using LockType = Common::SpinLock;
#endif

/**
 * Allows tracking CPU and GPU modification of pages in a contigious 16MB virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_} {
        cpu.Fill();
        gpu.Clear();
        writeable.Fill();
        readable.Fill();
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    VAddr GetCpuAddr() const {
        return cpu_addr;
    }

    static constexpr size_t SanitizeAddress(size_t address) {
        return static_cast<size_t>(std::max<s64>(static_cast<s64>(address), 0LL));
    }

    static bool MultiRegion() {
        static const bool enabled = [] {
            const auto* value = std::getenv("BB_SPIDER_CUMULATIVE");
            return value && value[0] == '1' && value[1] == 0;
        }();
        return enabled;
    }

    void ResetProofs() {
        synchronized_end = 0;
        if (MultiRegion()) proofs.Clear();
    }

    // Only while holding lock. The last synchronized GPU write had no
    // outstanding CPU uploads in these pages. A later writer clears the proof.
    bool AlreadySynchronizedForWrite(u64 offset, u64 size) const noexcept {
        if (!MultiRegion()) {
            return synchronized_end && offset / TRACKER_BYTES_PER_PAGE >= synchronized_start &&
                   Common::DivCeil(offset + size, TRACKER_BYTES_PER_PAGE) <= synchronized_end;
        }
        return proofs.AllInRange(offset / TRACKER_BYTES_PER_PAGE,
                                 Common::DivCeil(offset + size, TRACKER_BYTES_PER_PAGE));
    }

    template <Type type>
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    template <Type type>
    const RegionBits& GetRegionBits() const noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    /**
     * Change the state of a range of pages
     *
     * @param dirty_addr    Base address to mark or unmark as modified
     * @param size          Size in bytes to mark or unmark as modified
     */
    template <Type type, bool enable>
    void ChangeRegionState(u64 dirty_addr, u64 size, u64 fault_window = 0) noexcept(type == Type::GPU) {
        RENDERER_TRACE;
        const size_t offset = dirty_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::CPU && enable) {
            ResetProofs();
            CountWriteFaults(start_page, end_page);
            cpu_dirty.store(true, std::memory_order_relaxed);
        }
        if constexpr (enable) {
            if constexpr (type == Type::GPU) {
                const bool track_frames = g_track_gpu_write_frames.load(std::memory_order_relaxed);
                const u64 tick = g_gpu_write_done_tick ? g_gpu_write_done_tick() : 0;
                const bool reuse_marks = EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Precise;
                if (reuse_marks && !track_frames &&
                    (MultiRegion() ? tick == proof_tick && proofs.AllInRange(start_page, end_page)
                                   : tick == last_tick_written && synchronized_end &&
                                         start_page >= synchronized_start &&
                                         end_page <= synchronized_end)) {
                    return;
                }
                bits.SetRange(start_page, end_page);
                if (track_frames) {
                    std::fill(gpu_frame.begin() + start_page, gpu_frame.begin() + end_page,
                              g_guest_frames.load(std::memory_order_relaxed));
                }
                // Clearing a dirty bit doesn't touch the stored tick. When another binding
                // repeats this span under the same GPU fence, the tick is already exact.
                if (tick != last_tick_written || start_page < last_tick_start ||
                    end_page > last_tick_end) {
                    std::fill(gpu_tick.begin() + start_page, gpu_tick.begin() + end_page, tick);
                    last_tick_written = tick;
                    last_tick_start = static_cast<u32>(start_page);
                    last_tick_end = static_cast<u32>(end_page);
                }
                DropHotPages(start_page, end_page);
                if (reuse_marks && !MultiRegion()) {
                    synchronized_start = static_cast<u32>(start_page);
                    synchronized_end = static_cast<u32>(end_page);
                } else if (reuse_marks) {
                    if (tick != proof_tick) {
                        ResetProofs();
                        proof_tick = tick;
                    }
                    proofs.SetRange(start_page, end_page);
                }
            } else {
                bits.SetRange(start_page, end_page);
            }
        } else {
            if constexpr (type == Type::GPU) {
                ResetProofs();
            }
            bits.UnsetRange(start_page, end_page);
        }
        if constexpr (type == Type::CPU) {
            if constexpr (enable) {
                // Charge the real store only. Extend the dirty mask before
                // changing protection so both updates share a single pass.
                if (fault_window) {
                    constexpr u64 step = 256 * 1024;
                    constexpr u64 span = 4 * step;
                    if (fault_window == step) {
                        const auto start = offset & ~(step - 1);
                        const bool follows = start == next_fault_offset && start >= step &&
                            cpu.AllInRange((start-step)/TRACKER_BYTES_PER_PAGE,
                                           start/TRACKER_BYTES_PER_PAGE);
                        adjacent_faults = follows ? std::min(4u, adjacent_faults + 1u) : 1u;
                        // Only extend a proven stream at an aligned boundary.
                        // Never span a GPU-owned page or an explicit tuning override.
                        if (adjacent_faults == 4 && !(start & (span-1)) &&
                            !gpu.AnyInRange(start/TRACKER_BYTES_PER_PAGE,
                                            (start+span)/TRACKER_BYTES_PER_PAGE)) {
                            static const bool automatic = !std::getenv("BB_FAULT_WINDOW");
                            if (automatic) fault_window = span;
                        }
                        next_fault_offset = static_cast<u32>(start + fault_window);
                    }
                    const size_t first = (offset & ~(fault_window - 1)) / TRACKER_BYTES_PER_PAGE;
                    cpu |= RegionBits(~(gpu | writeable), first,
                                      first + fault_window / TRACKER_BYTES_PER_PAGE);
                }
            }
            UpdateProtection<!enable, false>();
        } else if (EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise) {
            UpdateProtection<enable, true>();
        }
    }

    /// bbport: the latest guest frame in which the GPU wrote a GPU-modified page of the range
    /// (0 when none is GPU-modified).
    u32 LatestGpuWriteFrame(VAddr addr, u64 size) const {
        const size_t offset = addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page = std::min<size_t>(
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE),
            NUM_PAGES_PER_REGION);
        u32 latest = 0;
        for (size_t page = start_page; page < end_page; ++page) {
            if (gpu.Get(page)) {
                latest = std::max(latest, gpu_frame[page]);
            }
        }
        return latest;
    }

    /// bbport: the tick the GPU reaches once every GPU-modified page of the range is written
    /// (0 when none is GPU-modified).
    u64 LatestGpuWriteTick(VAddr addr, u64 size) const {
        const size_t offset = addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page = std::min<size_t>(
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE),
            NUM_PAGES_PER_REGION);
        u64 latest = 0;
        for (size_t page = start_page; page < end_page; ++page) {
            if (gpu.Get(page)) {
                latest = std::max(latest, gpu_tick[page]);
            }
        }
        return latest;
    }

    /// bbport: after a guest write fault, also unprotects the other pages of the window that
    /// are protected for CPU writes and hold no GPU-modified data (see MarkFaultWindow).
    void ExtendWriteFault(VAddr window_addr, u64 size) {
        const size_t offset = window_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        RegionBits add(~(gpu | writeable), start_page, end_page);
        if (add.None()) {
            return;
        }
        cpu_dirty.store(true, std::memory_order_relaxed);
        ResetProofs();
        cpu |= add;
        UpdateProtection<false, false>();
    }

    /**
     * Loop over each page in the given range, turn off those bits and notify the tracker if
     * needed. Call the given function on each turned off range.
     *
     * @param query_cpu_range Base CPU address to loop over
     * @param size            Size in bytes of the CPU range to loop over
     * @param func            Function to call for each turned off region
     */
    template <Type type, bool clear>
    void ForEachModifiedRange(VAddr query_cpu_range, s64 size, auto&& func) {
        RENDERER_TRACE;
        const size_t offset = query_cpu_range - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::CPU && clear) {
            if (end_page == start_page + 1 && num_hot == 0 &&
                !BbToggle::Disabled(BbToggle::PageTrackingEarlyExit)) {
                if (!bits.Get(start_page)) {
                    return;
                }
                // CPU dirty bits and writeable agree at entry under the region
                // lock. Only this page changes, so update its watcher directly.
                bits.Unset(start_page);
                cpu_dirty.store(cpu.Any(), std::memory_order_relaxed);
                writeable.Unset(start_page);
                const VAddr page = cpu_addr + start_page * TRACKER_BYTES_PER_PAGE;
                tracker->UpdatePageWatchers<true>(page, TRACKER_BYTES_PER_PAGE);
                func(page, TRACKER_BYTES_PER_PAGE);
                return;
            }
        }
        // bbport: nothing modified in the range means nothing to clear or re-protect (CPU bits
        // always match `writeable` after a change); this runs for every buffer binding, so
        // it is checked before building the range mask.
        if (type == Type::CPU && !bits.AnyInRange(start_page, end_page) &&
            !BbToggle::Disabled(BbToggle::PageTrackingEarlyExit)) {
            return;
        }
        RegionBits mask(bits, start_page, end_page);

        if constexpr (clear) {
            bits.UnsetRange(start_page, end_page);
            if constexpr (type == Type::CPU) {
                KeepHotPagesModified(start_page, end_page);
                cpu_dirty.store(cpu.Any(), std::memory_order_relaxed);
                UpdateProtection<true, false>();
            } else {
                ResetProofs();
                if (EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Disabled) {
                    UpdateProtection<false, true>();
                }
            }
        }

        for (const auto& [start, end] : mask) {
            func(cpu_addr + start * TRACKER_BYTES_PER_PAGE, (end - start) * TRACKER_BYTES_PER_PAGE);
        }
    }

    /**
     * Returns true when a region has been modified
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] bool IsRegionModified(u64 offset, u64 size) noexcept {
        RENDERER_TRACE;
        if constexpr (type == Type::CPU) {
            if (!cpu_dirty.load(std::memory_order_relaxed)) {
                return false;
            }
        }
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return false;
        }

        const RegionBits& bits = GetRegionBits<type>();
        return bits.AnyInRange(start_page, end_page);
    }

    LockType lock;

private:
    /**
     * Notify tracker about changes in the CPU tracking state of a word in the buffer
     *
     * @param word_index   Index to the word to notify to the tracker
     * @param current_bits Current state of the word
     * @param new_bits     New state of the word
     *
     * @tparam track True when the tracker should start tracking the new pages
     */
    template <bool track, bool is_read>
    void UpdateProtection() {
        RENDERER_TRACE;
        RegionBits mask = is_read ? (~gpu ^ readable) : (cpu ^ writeable);
        if (mask.None()) {
            return;
        }
        if constexpr (is_read) {
            readable = ~gpu;
        } else {
            writeable = cpu;
        }
        tracker->UpdatePageWatchersForRegion<track, is_read>(cpu_addr, mask);
    }

    // bbport: pages the guest writes again and again (per-frame constants, skinning output)
    // cost a protection fault in the writing thread plus an mprotect with TLB shootdowns on
    // every upload. After HotFaults faults a page stays writable and counts as always CPU
    // modified, so it is uploaded on every use instead. The set is rebuilt every HotPeriod.
    // Opt-in upstream (BB_HOT_PAGES=1): in Hunter's Nightmare the set grew to ~14k pages (56 MB),
    // each re-uploaded on every binding, which cost far more than the faults (33 FPS) and
    // preceded a GPU ring timeout.
    // g2-arm64: opt-in as upstream (BB_HOT_PAGES=1), with the set capped (HotPagesMax) and
    // GPU-written pages kept out of it (DropHotPages). It was on by default for a day: U3's
    // pub had gone from 27.5 to 31-35 FPS with ~2200-3000 hot pages, but that gain was the
    // clobbering of the GPU's data (the characters' shading flickered); with GPU-written pages
    // excluded the set holds ~350 pages there and the fault rate equals the off run's
    // (2026-10-23).
    static bool HotPagesEnabled() {
        static const bool enabled = [] {
            const char* env = std::getenv("BB_HOT_PAGES");
            return env && env[0] == '1';
        }();
        return enabled && !BbToggle::Disabled(BbToggle::HotPages);
    }
    // A short period re-protects thousands of pages at once and each faults again before it is
    // hot, a fault storm (a 2 s period gave ~20k faults/s and frame spikes).
    // g2-arm64: a page is hot after its first fault and the set is rebuilt every 60 s
    // (upstream: two faults, 20 s): on U3's pub 30.2 -> 35.5 / 34.7 FPS, faults 520 -> 290/s,
    // host protections 1035 -> 600/s, no more long frames (interleaved A/B with cool-downs).
    // BB_HOT_FAULTS and BB_HOT_PERIOD (seconds) override them.
    static u8 HotFaults() {
        static const u8 faults = [] {
            const char* env = std::getenv("BB_HOT_FAULTS");
            return env ? static_cast<u8>(std::clamp(std::atoi(env), 1, 200)) : u8{1};
        }();
        return faults;
    }
    static std::chrono::seconds HotPeriod() {
        static const std::chrono::seconds period = [] {
            const char* env = std::getenv("BB_HOT_PERIOD");
            return std::chrono::seconds(env ? std::clamp(std::atoi(env), 1, 3600) : 60);
        }();
        return period;
    }
    // g2-arm64: no more hot pages than this in the whole process (BB_HOT_PAGES_MAX; 32 MB):
    // past it the set's re-uploads cost more than the faults did (Bloodborne's 14k pages).
    // U3's pub holds ~4500 with a page hot after one fault.
    static size_t HotPagesMax() {
        static const size_t max = [] {
            const char* env = std::getenv("BB_HOT_PAGES_MAX");
            return env ? static_cast<size_t>(std::strtoull(env, nullptr, 10)) : size_t{8192};
        }();
        return max;
    }

    void CountWriteFaults(size_t start_page, size_t end_page) {
        const bool hot_enabled = HotPagesEnabled();
        for (size_t page = start_page; page < end_page; ++page) {
            if (writeable.Get(page)) {
                continue; // not protected: no fault
            }
            BbStats::tracker_faults.fetch_add(1, std::memory_order_relaxed);
            if (!hot_enabled || gpu.Get(page)) {
                continue; // GPU-written data on the page: its uploads must stay fault-driven
            }
            if (write_faults[page] < HotFaults()) {
                ++write_faults[page];
                continue;
            }
            if (!hot.Get(page) &&
                BbStats::hot_pages.load(std::memory_order_relaxed) < HotPagesMax()) {
                if (num_hot == 0) {
                    hot_since = std::chrono::steady_clock::now();
                }
                hot.Set(page);
                ++num_hot;
                BbStats::hot_pages.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void KeepHotPagesModified(size_t start_page, size_t end_page) {
        if (num_hot == 0) {
            return;
        }
        if (!HotPagesEnabled() ||
            std::chrono::steady_clock::now() - hot_since > HotPeriod()) {
            // Re-protect them (on this upload) and start counting again.
            BbStats::hot_pages.fetch_sub(num_hot, std::memory_order_relaxed);
            hot.Clear();
            write_faults.fill(0);
            num_hot = 0;
            return;
        }
        cpu |= RegionBits(hot, start_page, end_page);
    }

    /// g2-arm64: pages the GPU writes leave the hot set and are protected again, and a page
    /// with GPU-written data does not become hot (CountWriteFaults). A hot page counts as
    /// CPU-modified on every use, so the next use would copy guest memory over the GPU's data
    /// (zeros where it wrote skinned vertices: no fault, nothing shadowed), and the characters'
    /// shading flickered in all three games (2026-10-23). Such a page behaves as without hot
    /// pages: a fault, a shadow of the page, an upload of the blocks the guest changed.
    void DropHotPages(size_t start_page, size_t end_page) {
        if (num_hot == 0 || !hot.AnyInRange(start_page, end_page)) {
            return;
        }
        u32 dropped = 0;
        for (size_t page = start_page; page < end_page; ++page) {
            if (hot.Get(page)) {
                hot.Unset(page);
                cpu.Unset(page); // set by KeepHotPagesModified, not by a guest write
                ++dropped;
            }
            write_faults[page] = 0;
        }
        num_hot -= dropped;
        BbStats::hot_pages.fetch_sub(dropped, std::memory_order_relaxed);
        UpdateProtection<true, false>();
    }

    std::array<u8, NUM_PAGES_PER_REGION> write_faults{};
    RegionBits hot{};
    u32 num_hot = 0;
    std::chrono::steady_clock::time_point hot_since{};

    PageManager* tracker;
    // Protected by the region lock. Keep the predictor local to one 4 MiB mapping.
    u32 next_fault_offset = 0;
    u32 adjacent_faults = 0;
    VAddr cpu_addr = 0;
    RegionBits cpu;
    // Set before enabling write access and cleared only after an upload finds the
    // entire region clean, including its persistent hot pages.
    std::atomic<bool> cpu_dirty{true};
    RegionBits gpu;
    RegionBits writeable;
    std::array<u32, NUM_PAGES_PER_REGION> gpu_frame{}; ///< bbport: g_guest_frames at the last GPU write
    std::array<u64, NUM_PAGES_PER_REGION> gpu_tick{}; ///< bbport: g_gpu_write_done_tick() then
    RegionBits readable;
    u64 last_tick_written = 0;
    u32 last_tick_start = 0;
    u32 last_tick_end = 0;
    u32 synchronized_start = 0, synchronized_end = 0;
    RegionBits proofs{};
    u64 proof_tick = 0;
};

} // namespace VideoCore
