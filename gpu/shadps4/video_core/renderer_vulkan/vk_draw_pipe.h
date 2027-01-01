// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: two-stage draw pipeline (docs/parallel_gpu.md, "Two-stage draw pipeline").
//
// The GPU command thread (stage A) decodes PM4, keeps the register file and selects pipelines;
// for a direct draw it writes a packet (the register blocks changed since the previous packet,
// the stages' user data, the draw parameters) into this ring and goes on decoding. The draw
// recording thread (stage B) owns the caches, the barriers and the command recording while
// packets are in flight: it applies each packet to its own copy of the registers and runs the
// rest of the draw. Anything else stage A does on that state waits for stage B to run dry
// (Drain) and then runs on stage A as before.

#pragma once

#include <cstdlib>
#if defined(__linux__)
#include <cerrno>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include "bbport_threads.h"
#include "video_core/amdgpu/retirement_event.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include "bbport_tsc.h"
#ifdef __ANDROID__
#include <pthread.h>
#include "bbport_toggles.h"
#endif

#include "common/assert.h"
#include "common/thread.h"
#include "common/types.h"

namespace Vulkan {

class DrawPipe {
public:
    /// Runs a packet on stage B.
    using Handler = void (*)(void* context, const u8* packet, u32 size);

    DrawPipe(Handler handler_, void* context_, bool sleep_on_backlog_ = false)
        : handler{handler_}, context{context_}, sleep_on_backlog{sleep_on_backlog_} {
        ring = std::make_unique<u8[]>(Capacity);
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

    ~DrawPipe() {
        Drain();
        thread.request_stop();
        published.fetch_add(0, std::memory_order_seq_cst);
        wake.fetch_add(1, std::memory_order_seq_cst);
        NotifySequence(wake);
    }

    /// True on the draw recording thread.
    [[nodiscard]] static bool OnStageB() noexcept {
        return stage_b_thread.IsCurrent();
    }

    [[nodiscard]] u32 StageBThreadId() const noexcept {
        return stage_b_tid.load(std::memory_order_acquire);
    }

    /// Stage A: space for a packet of `size` bytes (8-byte aligned), valid until Commit().
    u8* Begin(u32 size) {
        size = Align(size + sizeof(Header));
        ASSERT(size <= Capacity / 4);
        u64 at = head;
        const u64 offset = at % Capacity;
        if (offset + size > Capacity) {
            // Wrap: the rest of the ring is skipped (a header with zero size marks it).
            WaitForSpace(at, Capacity - offset);
            reinterpret_cast<Header*>(ring.get() + offset)->size = 0;
            at += Capacity - offset;
            head = at;
            published.store(at, std::memory_order_release);
        }
        WaitForSpace(at, size);
        pending_size = size;
        auto* header = reinterpret_cast<Header*>(ring.get() + at % Capacity);
        header->size = size;
        return reinterpret_cast<u8*>(header + 1);
    }

    /// Stage A: hands the packet from Begin() to stage B.
    void Commit(u32 payload_size) {
        reinterpret_cast<Header*>(ring.get() + head % Capacity)->payload = payload_size;
        head += pending_size;
        published.store(head, std::memory_order_seq_cst);
        ++packets;
        // Claim the wake before notifying. If the recorder is runnable but has not been
        // scheduled yet, the next commits can publish without repeating its futex wake.
        // The consumer arms it before rechecking published, both in the same SC order.
        if (sleeping.load(std::memory_order_seq_cst)) {
            // Only a timed waiter may coalesce notifications. Each packet is
            // still published immediately and independently of notifications.
            const auto target = group_target.load(std::memory_order_seq_cst);
            if (!target || packets >= target) NotifyRecorder();
        }
    }

    /// Why stage A drained (statistics): a PM4 opcode, or one of these.
    enum Reason : u32 {
        ReasonConstRam = 256,
        ReasonCommands,
        ReasonCompute,
        ReasonSubmissionEnd,
        ReasonDraw,
        ReasonRasterizer,
        NumReasons,
    };
    std::array<u64, NumReasons> drains_by_reason{};
    std::array<u64, NumReasons> cycles_by_reason{};

    /// Stage A: waits until stage B has run every committed packet (and recorded the work it
    /// held back, SetHeld).
    // For transient gaps only. There is still exactly one producer and
    // Stage B keeps ownership. Leave held work to the ordinary drain.
    template<class Closing, class Ready>
    bool JoinQueuedBatch(Closing closing, Ready ready) {
        // A short batch may have a successor already queued. Avoid forcing
        // an idle transition in this case, but never park on a shallow queue.
        const auto pending = PendingPackets();
        if (!pending || closing()) return false;
        if (pending < 16) return ready() && !closing() && !Reached(head);
        if (sleeping.load(std::memory_order_seq_cst)) NotifyRecorder();
        join_target.store(head, std::memory_order_seq_cst);
        const bool resume = BbRetire::progress.Resume(
            [&]{ return consumed.load(std::memory_order_seq_cst) != head; },
            closing, ready);
        join_target.store(0, std::memory_order_seq_cst);
        return resume;
    }

    void Drain(u32 reason = ReasonRasterizer) {
        if (consumed.load(std::memory_order_acquire) == head &&
            !held_work.load(std::memory_order_acquire)) {
            return;
        }
        drain_requested.store(true, std::memory_order_seq_cst);
        if (sleeping.load(std::memory_order_seq_cst)) NotifyRecorder();
        ++drains;
        const u32 slot = reason < NumReasons ? reason : ReasonRasterizer;
        ++drains_by_reason[slot];
        const u64 start = bb_rdtsc();
        // g2-arm64: spin (wfe) for BB_DRAIN_SPIN_US, then sleep until stage B has run the
        // drain's last packet (WakeDrain). A drain at a submission's end waits ~5 ms (U2: 48/s,
        // a quarter of stage A's time), and a spinning stage A held its core meanwhile.
        static const u64 spin_us = [] {
            const char* env = std::getenv("BB_DRAIN_SPIN_US");
            return env ? static_cast<u64>(std::max(0, std::atoi(env))) : u64{50};
        }();
        // On a deep queue, the producer burning CPU cannot complete the drain.
        // Give the draw recorder that time and keep spinning on small handoffs.
        const auto pending = sleep_on_backlog ? PendingPackets() : 0;
        // Park when the queued work can cover a wake. A stall in one of
        // the last packets must not spin the producer for the whole budget.
        static const bool automatic = !std::getenv("BB_DRAIN_SPIN_US");
        const bool ordered = sleep_on_backlog && automatic;
        const bool backlog = pending >= (ordered ? 8u : 16u);
        bool polled_tail = false;
        const BbSpinDeadline spin_until{backlog ? 0 : ordered ? 9 : spin_us};
        for (u32 spins = 0;; ++spins) {
            const u64 at = consumed.load(std::memory_order_seq_cst);
            if (at == head && !held_work.load(std::memory_order_seq_cst)) {
                break;
            }
            if (backlog || ((bb_wfe_enabled() || !(spins & 255)) && spin_until.Passed())) {
                // Seen, then the flag, then the condition again (seq_cst): stage B either sees
                // the flag after its last store or this check sees that store.
                const u32 seen = drain_wake.load(std::memory_order_seq_cst);
                drain_target.store(head, std::memory_order_relaxed);
                drain_packet.store(backlog && !polled_tail ? packets - (ordered ? 2 : 3) : ~u64{0},
                                   std::memory_order_relaxed);
                drain_sleeping.store(true, std::memory_order_seq_cst);
                if (!(consumed.load(std::memory_order_seq_cst) == head &&
                      !held_work.load(std::memory_order_seq_cst))) {
                    ++drain_sleeps;
                    ParkSequence(drain_wake, seen, true);
                    // A hint from the final group is not completion. Cover its
                    // short tail once, then use the normal held-work protocol.
                    if (backlog && !polled_tail && spin_us &&
                        consumed.load(std::memory_order_acquire) != head &&
                        PendingPackets() <= 3) {
                        polled_tail = true;
                        const BbSpinDeadline end{std::min<u64>(spin_us, 18)};
                        while (consumed.load(std::memory_order_acquire) != head && !end.Passed())
                            bb_cpu_relax();
                    }
                }
                drain_sleeping.store(false, std::memory_order_relaxed);
                continue;
            }
            // g2-arm64: wakes on stage B's next write to the line (consumed, held_work).
            if (sleep_on_backlog && at == head) {
                // The cursor is already final. The outstanding store changes
                // held_work, so monitor that exact address instead of consumed.
                bb_wait_word(&held_work, true);
            } else if (bb_wfe_enabled()) {
                bb_wait_word(&consumed, at);
            } else if (spins < 4096) {
                bb_cpu_relax();
            } else {
                std::this_thread::yield();
            }
        }
        drain_requested.store(false, std::memory_order_relaxed);
        const u64 waited = bb_rdtsc() - start;
        drain_cycles += waited;
        cycles_by_reason[slot] += waited;
    }

    /// g2-arm64: stage B work held back between packets (the skinning batch,
    /// vk_skin_batch.cpp). The handler records it; stage B runs it when stage A drains and
    /// before it sleeps (any other packet records it first itself). Set before packets flow.
    using IdleHandler = void (*)(void* context);
    void SetIdleHandler(IdleHandler idle) noexcept {
        idle_handler = idle;
    }
    /// Stage B: whether work is held back (set while running the packet, before its position
    /// is published, so a drain sees it).
    void SetHeld(bool held) noexcept {
        held_work.store(held, std::memory_order_seq_cst);
        if (!held) {
            WakeDrain();
        }
    }

    /// Stage A: position after the last committed packet; Reached(position) once B ran it.
    [[nodiscard]] u64 Head() const noexcept {
        return head;
    }
    [[nodiscard]] bool Reached(u64 position) const noexcept {
        return consumed.load(std::memory_order_acquire) >= position;
    }

    /// Stage A (statistics): packets committed that stage B has not run yet.
    [[nodiscard]] u64 PendingPackets() const noexcept {
        return packets - packets_run.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool Idle() const noexcept {
        return consumed.load(std::memory_order_acquire) == head &&
               !held_work.load(std::memory_order_acquire);
    }

    /// Statistics (stage A): packets, drains that had to wait, cycles waited, cycles stage B
    /// spent running packets.
    u64 packets = 0, drains = 0, drain_cycles = 0, drain_sleeps = 0;
    alignas(64) std::atomic<u64> busy_cycles{0}; ///< stage B writes


private:
    struct Header {
        u32 size;    ///< bytes to the next packet (0: wrap to the ring start)
        u32 payload; ///< bytes written by the producer
    };
    static constexpr u64 Capacity = 16ull << 20;

    static constexpr u32 Align(u32 size) {
        return (size + 63) & ~63u;
    }

    // This pipe has one consumer and a 32-bit wake sequence. After the
    // bounded poll, avoid another library spin/yield phase. Preserve the
    // SC publication check and re-read the cursor on every return.
    void NotifyRecorder() {
        if (sleeping.exchange(false, std::memory_order_seq_cst)) {
            wake.fetch_add(1, std::memory_order_seq_cst);
            NotifySequence(wake);
        }
    }

    void ParkSequence(std::atomic<u32>& word, u32 seen, bool draining, bool group = false) {
#if defined(__linux__)
        if (private_park) {
            static_assert(sizeof(wake) == sizeof(u32) && decltype(wake)::is_always_lock_free);
            const int saved = errno;
            // A drain has outstanding work. Recheck its completion periodically,
            // without timing out an idle recorder or retiring a pending packet.
            constexpr timespec limit{0, 2000000};
            constexpr timespec partial{0, 40000};
            syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, seen,
                    draining ? &limit : group ? &partial : nullptr, nullptr, 0);
            errno = saved;
            return;
        }
#endif
        word.wait(seen, std::memory_order_seq_cst);
    }

    void NotifySequence(std::atomic<u32>& word) {
#if defined(__linux__)
        if (private_park) {
            const int saved = errno;
            syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
            errno = saved;
            return;
        }
#endif
        word.notify_one();
    }

    void WaitForSpace(u64 at, u64 size) {
        // A previous acquire already covers this space. A stale cursor
        // can only underestimate free space, including across ring wrap.
        while (at + size - known_consumed > Capacity) {
            if (sleeping.load(std::memory_order_seq_cst)) NotifyRecorder();
            known_consumed = consumed.load(std::memory_order_acquire);
            if (at + size - known_consumed > Capacity) {
                bb_wait_word(&consumed, known_consumed);
            }
        }
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("bb:DrawRec");
#ifdef __ANDROID__
        if (clockid_t clock; pthread_getcpuclockid(pthread_self(), &clock) == 0) {
            BbStats::draw_record_clock.store(static_cast<int>(clock), std::memory_order_relaxed);
        }
#endif
        stage_b_thread.SetCurrent();
        stage_b_tid.store(static_cast<u32>(gettid()), std::memory_order_release);
        const bool pipe_stats = std::getenv("BB_FRAME_STATS") != nullptr;
#ifdef __ANDROID__
        u32 rng = 0x7901b00du;
        const auto cpu_time = []() -> u64 {
            timespec ts{};
            if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
            return u64(ts.tv_sec) * 1'000'000'000ull + ts.tv_nsec;
        };
#endif
        // After consecutive parks, limit speculative polling until the producer
        // delivers a packet inside the poll window. Do not alter manual settings.
        const bool adaptive = sleep_on_backlog && !short_poll && !std::getenv("BB_PIPE_SPIN_US");
        // Estimate empty-queue frequency over completed packets. A slow
        // producer should not burn the recording CPU between every two draws.
        unsigned window = 0, gaps = 0;
        bool sparse = false;
        unsigned consecutive_parks = 0;
        u64 at = 0;
        while (true) {
            // Packets follow each other within microseconds while a frame is decoded: spin,
            // and sleep only after a longer pause (between frames).
            u64 available = published.load(std::memory_order_acquire);
            if (adaptive && ++window == 65) {
                if (gaps >= 12) sparse = true;
                else if (gaps <= 4) sparse = false;
                gaps = 0;
                window = 1;
            }
            if (available == at) {
                ++gaps;
                // WFE on the cursor alone cannot enforce a short deadline.
                // Use the existing futex handshake after a bounded poll.
                const bool bounded = adaptive &&
                    (sparse || drain_requested.load(std::memory_order_acquire));
#ifdef __ANDROID__
                // Sample empty intervals on the thread clock. Time asleep in
                // futex and work flushed by the idle handler do not count.
                u64 begin = 0, idle = 0;
                if (sleep_on_backlog) {
                    BbStats::spider_idle_gaps.fetch_add(1, std::memory_order_relaxed);
                    rng ^= rng << 13;
                    rng ^= rng >> 17;
                    rng ^= rng << 5;
                    if ((rng & 15) == 0) begin = cpu_time();
                }
                const auto flush_idle = [&] {
                    if (begin) {
                        const auto end = cpu_time();
                        if (end >= begin) idle += end - begin;
                        else begin = 0;
                    }
                    idle_handler(context);
                    if (begin) begin = cpu_time();
                };
#else
                const auto flush_idle = [&] { idle_handler(context); };
#endif
                // With few hardware threads (Steam Deck: 8) a long spin takes time from the
                // game's own threads. BB_PIPE_SPIN_US overrides.
                // Keep the original wake protocol. Limit polling between
                // Spider-Man packets without changing explicit overrides.
                static thread_local const u64 spin_us = [backlog = sleep_on_backlog] {
                    if (const char* env = std::getenv("BB_PIPE_SPIN_US")) {
                        return static_cast<u64>(std::max(0, std::atoi(env)));
                    }
                    return u64{backlog ? 32u : (BbThreads::Available() >= 12 ? 200u : 50u)};
                }();
                // g2-arm64: the counter, not a steady_clock call each time the pipe runs dry;
                // with wfe (bb_wait_word) the core idles until stage A writes the line
                // (published, drain_requested).
                // On the cumulative path, bound short polling even when WFE
                // has no event pending. Preserve the drain and wake protocol.
                const BbSpinDeadline spin_until{bounded ? (sparse ? 2 : 8) : short_poll ? std::min<u64>(private_park ? 4 : 2, spin_us) :
                    (consecutive_parks >= 2 ? std::min<u64>(8, spin_us) : spin_us)};
                bool parked = false;
                for (u32 spins = 1; available == at; ++spins) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    // g2-arm64: held work goes out at once when stage A drains.
                    if (held_work.load(std::memory_order_relaxed) &&
                        drain_requested.load(std::memory_order_acquire)) {
                        flush_idle();
                    }
                    // A drain can request the held batch without publishing a
                    // new packet. Do not arm WFE on an unchanged packet cursor
                    // after the request has already been signalled.
                    if (bounded || short_poll || (sleep_on_backlog && held_work.load(std::memory_order_relaxed))) {
                        bb_cpu_relax();
                    } else {
                        bb_wait_word(&published, at);
                    }
                    if (((bounded || short_poll) ? !(spins & 7) : (bb_wfe_enabled() || !(spins & 255))) &&
                        spin_until.Passed()) {
                        if (held_work.load(std::memory_order_relaxed)) {
                            flush_idle(); // not across a sleep
                        }
                        const u32 seen = wake.load(std::memory_order_seq_cst);
                        // Limit the timeout to one attempt, then use normal idle
                        // sleep if nothing arrived. Never defer an untimed wake.
                        bool group = false;
#if defined(__linux__)
                        group = sparse && !parked && private_park;
#endif
                        group_target.store(group ? packets_run.load(std::memory_order_relaxed) + 6 : 0,
                                           std::memory_order_seq_cst);
                        sleeping.store(true, std::memory_order_seq_cst);
                        if (published.load(std::memory_order_seq_cst) == at &&
                            !stop.stop_requested()) {
#ifdef __ANDROID__
                            if (sleep_on_backlog) {
                                BbStats::spider_idle_sleeps.fetch_add(1, std::memory_order_relaxed);
                            }
#endif
                            parked = adaptive;
                            ParkSequence(wake, seen, false, group);
                        }
                        sleeping.store(false, std::memory_order_relaxed);
                    }
                    available = published.load(std::memory_order_acquire);
                }
                consecutive_parks = parked ? std::min(2u, consecutive_parks + 1) : 0;
#ifdef __ANDROID__
                if (begin) {
                    const auto end = cpu_time();
                    if (end >= begin) {
                        BbStats::spider_idle_cpu_ns.fetch_add(idle + end - begin,
                                                             std::memory_order_relaxed);
                        BbStats::spider_idle_samples.fetch_add(1, std::memory_order_release);
                    }
                }
#endif
            }
            const auto* header = reinterpret_cast<const Header*>(ring.get() + at % Capacity);
            if (header->size == 0) {
                at += Capacity - at % Capacity;
                consumed.store(at, std::memory_order_seq_cst);
                WakeDrain();
                continue;
            }
            // Hide the producer wake latency under the last three handlers. The
            // producer still checks consumed and held_work after each wake.
            if (sleep_on_backlog && drain_sleeping.load(std::memory_order_acquire) &&
                packets_run.load(std::memory_order_relaxed) == drain_packet.load(std::memory_order_relaxed) &&
                drain_sleeping.exchange(false, std::memory_order_seq_cst)) {
                // Claim one wake. The producer rearms before checking completion again.
                drain_wake.fetch_add(1, std::memory_order_seq_cst);
                NotifySequence(drain_wake);
            }
            const u64 start = pipe_stats ? bb_rdtsc() : 0;
            handler(context, reinterpret_cast<const u8*>(header + 1), header->payload);
            if (pipe_stats) {
                busy_cycles.fetch_add(bb_rdtsc() - start, std::memory_order_relaxed);
            }
            at += header->size;
            packets_run.store(packets_run.load(std::memory_order_relaxed) + 1,
                              std::memory_order_relaxed);
            consumed.store(at, std::memory_order_seq_cst);
            WakeDrain();
        }
    }

    /// Stage B, after it advanced consumed or released held work: wakes a sleeping drain whose
    /// condition now holds (one flag load per packet otherwise).
    std::atomic<u64> join_target{};
    void WakeDrain() noexcept {
        if (const u64 end = join_target.load(std::memory_order_seq_cst);
            end && consumed.load(std::memory_order_relaxed) == end) {
            BbRetire::progress.Publish();
        }
        if (!drain_sleeping.load(std::memory_order_seq_cst)) {
            return;
        }
        if (consumed.load(std::memory_order_relaxed) == drain_target.load(std::memory_order_relaxed) &&
            !held_work.load(std::memory_order_seq_cst)) {
            drain_sleeping.store(false, std::memory_order_relaxed);
            drain_wake.fetch_add(1, std::memory_order_seq_cst);
            NotifySequence(drain_wake);
        }
    }

    // g2-arm64: the draw recording thread's identity (a thread_local here went through the
    // dynamic TLS resolver: libbbgpu is loaded with dlopen).
    static inline BbThreadSlot stage_b_thread;
    // g2-arm64: cache lines by writer: stage A wrote head and its statistics next to what
    // stage B reads for every packet.
    alignas(64) Handler handler; ///< read-only while packets flow
    void* context;
    const bool sleep_on_backlog;
    const bool short_poll = sleep_on_backlog && [] {
        const char* flag = std::getenv("BB_SPIDER_CUMULATIVE");
        return flag && flag[0] == '1' && !flag[1];
    }();
    const bool private_park = sleep_on_backlog && !std::getenv("BB_PIPE_STD_WAIT");
    std::unique_ptr<u8[]> ring;
    IdleHandler idle_handler = nullptr;
    alignas(64) u64 head = 0; ///< stage A's write position
    u64 known_consumed = 0; ///< lower bound acquired by stage A only
    u32 pending_size = 0;
    // Stage A writes this line, stage B waits on it.
    alignas(64) std::atomic<u64> published{0};
    std::atomic<bool> drain_requested{false};
    // Stage B writes this line, stage A waits on it.
    alignas(64) std::atomic<u64> consumed{0};
    std::atomic<bool> held_work{false};
    std::atomic<u64> packets_run{0}; ///< statistics
    alignas(64) std::atomic<u32> wake{0};
    std::atomic<bool> sleeping{false};
    std::atomic<u64> group_target{0};
    // g2-arm64: a drain asleep (stage A) until consumed reaches drain_target.
    alignas(64) std::atomic<u32> drain_wake{0};
    std::atomic<bool> drain_sleeping{false};
    std::atomic<u64> drain_target{0}, drain_packet{~u64{0}};
    std::atomic<u32> stage_b_tid{0};
    std::jthread thread;
};

} // namespace Vulkan
