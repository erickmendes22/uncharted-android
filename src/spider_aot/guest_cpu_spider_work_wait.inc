// SPDX-License-Identifier: GPL-2.0-or-later
// Included inside SpiderWait. These waits preserve the original guest retries.

// The render frame-end loop retries an object query and services the job
// queues. This site has no guest TSC budget. Never consume a result here.
constexpr Signature FrameEndLoop{0x128ddf4,0xb7,0xf4e719bffa7e9888ull};
constexpr Signature FrameEndDebug{0x12b4920,3,0x413b995021e34933ull};
constexpr uint32_t FrameEndReturn=0x128de93;
std::atomic<bool> frame_end_wait{};
constexpr Signature QueryPause{0x15a7360, 0x65, 0x0477db6004e24c88ull};
constexpr Signature QueryLoop{0x12884a0, 0x46, 0xddd3eae4f9f75e5cull};
constexpr Signature StreamLoop{0x13a7a10, 0x12, 0x30e6cc9b42ed0465ull};
constexpr Signature StreamPollLoop{0x1304190, 0x16, 0x9ff299bc811354a1ull};
constexpr Signature StreamPollThunk{0x13a7630, 0x07, 0xeac09b4f894a8156ull};
constexpr uint32_t StreamScanEntry = 0x13a73a0;
constexpr uint32_t StreamPollReturn = StreamPollLoop.offset + 5;

SpiderCpuWait::Event stream_event, query_event, stream_poll_event;
std::atomic<bool> stream_wait_enabled{false}, query_wait_enabled{false};
std::atomic<bool> stream_poll_enabled{false};
std::atomic<bool> stream_parts_installed{false};
std::atomic<bool> query_pause_installed{false};
std::atomic<pid_t> query_tid{0};

struct WorkRetry {
    SpiderCpuWait::Backoff backoff;
    std::uintptr_t key = 0;
    uint32_t observed = 0;
    unsigned parks = 0, wakes = 0;
    uint64_t last_report = 0, parked_ns = 0, max_park_ns = 0;
    unsigned timeouts = 0;
    bool parked = false;
    bool unavailable = false;
};
thread_local WorkRetry stream_retry, query_retry, stream_poll_retry;
thread_local bool stream_progress;
thread_local bool stream_poll_progress;

void WaitAfterWorkRetry(WorkRetry& retry, SpiderCpuWait::Event& event, std::uintptr_t key,
                        bool progressed, const char* name,
                        long repeated_timeout_ns = SpiderCpuWait::PollNs) {
    if (retry.unavailable) {
        return;
    }
    const uint32_t previous = retry.observed;
    const uint32_t sequence = event.Observe();
    retry.observed = sequence;
    if (key != retry.key || progressed || previous != sequence) {
        retry.key = key;
        retry.backoff = {};
        retry.parked = false;
        return;
    }
    // A timed-out waiter has already retried the original guest condition.
    // While the same job is pending, it can park again without another spin.
    if (!retry.parked && !retry.backoff.ShouldPark(sequence)) {
        return;
    }
    const auto timeout_ns = retry.parked ? repeated_timeout_ns : SpiderCpuWait::PollNs;
    const auto start = SpiderCpuWait::MonotonicNs();
    const int error = event.ParkAfter(key, sequence, timeout_ns);
    const auto elapsed = SpiderCpuWait::MonotonicNs() - start;
    retry.parked_ns += elapsed;
    retry.max_park_ns = std::max(retry.max_park_ns, elapsed);
    retry.timeouts += error == ETIMEDOUT;
    if (error == ENOSYS || error == EPERM || error == EINVAL || error == EFAULT) {
        retry.unavailable = true;
        return;
    }
    retry.parked = error == ETIMEDOUT;
    ++retry.parks;
    retry.wakes += error == 0;
    if (!retry.last_report) retry.last_report = start;
    if (start - retry.last_report >= 5'000'000'000ull) {
        std::printf("Spider-Man %s: %u parks, %u notified, %u timed out, %.3f ms parked "
                    "over %.3f s, max %.3f ms\n", name, retry.parks, retry.wakes,
                    retry.timeouts, retry.parked_ns * 1e-6,
                    (start - retry.last_report) * 1e-9, retry.max_park_ns * 1e-6);
        retry.last_report = start;
        retry.parks = retry.wakes = retry.timeouts = 0;
        retry.parked_ns = retry.max_park_ns = 0;
    }
}

uint64_t StreamRetryHook(GuestState* s, uint64_t) {
    if (stream_wait_enabled.load(std::memory_order_relaxed) && Current()->tid == main_tid) {
        // RBX is the original job. The guest reaches this instruction only with its
        // publication bit clear. No extra guest memory read is needed.
        WaitAfterWorkRetry(stream_retry, stream_event, s->gregs[RBX],
                           std::exchange(stream_progress, false), "Main streaming");
    }
    return GUEST_HOOK_CONTINUE;
}

uint64_t StreamProgressHook(GuestState*, uint64_t) {
    stream_progress = true;
    stream_poll_progress = true;
    return GUEST_HOOK_CONTINUE;
}

uint64_t StreamPublishHook(GuestState* s, uint64_t) {
    if (stream_wait_enabled.load(std::memory_order_relaxed)) {
        // Both sites follow the original locked write of the publication bit.
        stream_event.Publish(s->gregs[RBX]);
    }
    // The Main result loop pumps the streaming queues. Allow an extended
    // retry only while progress can notify the registered waiter.
    if (stream_poll_enabled.load(std::memory_order_relaxed)) {
        stream_poll_event.PublishAll();
    }
    return GUEST_HOOK_CONTINUE;
}

struct WorkWaitSite {
    uint32_t offset;
    uint8_t length;
    SlotFn callback;
};
struct WorkWaitPart {
    const char* name;
    uint32_t entry;
    unsigned count;
    WorkWaitSite sites[2];
    AotPart part{};
    ExecutableRange text{};
    std::optional<ExactWaitRoute> route;
};
constexpr Signature ArenaAlloc{0x1549560, 0x161, 0xc5dcb510ed60f742ull};
constexpr Signature ArenaRoom{0x15498a0, 0x2b, 0x43c16c7fa4050c86ull};
constexpr Signature ObjectView{0x126c000, 5, 0x52971bd69e9b0186ull};
uint64_t ArenaCold(GuestState*, uint64_t) { return GUEST_HOOK_CONTINUE; }
WorkWaitPart arena_fallback{"part-arena-v1.so", ArenaAlloc.offset, 1,
                            {{0x154959e,4,ArenaCold}}};
WorkWaitPart work_wait_parts[]{
    {"part-stream-retry-v1.so", 0x13a79d0, 1, {{0x13a7a10, 3, StreamRetryHook}}},
    {"part-stream-progress-v1.so", StreamScanEntry, 2,
     {{0x13a746b, 4, StreamProgressHook}, {0x13a758b, 4, StreamProgressHook}}},
    {"part-stream-publish-v1.so", 0x13a7f30, 2,
     {{0x13a8077, 3, StreamPublishHook}, {0x13a80c8, 7, StreamPublishHook}}},
};

bool EnterStreamScan(GuestState* state, size_t part_index) {
    const AotPart& part = parts[part_index];
    if (__atomic_load_n(&part.invalidated, __ATOMIC_ACQUIRE)) {
        return false;
    }
    // The caller pumps the streaming queues until the original result changes.
    // Every retry still scans. Only suspend repeated retries with no guest work.
    if (stream_poll_enabled.load(std::memory_order_relaxed) &&
        *reinterpret_cast<const uint64_t*>(state->gregs[RSP]) == E.base + StreamPollReturn &&
        Current()->tid == main_tid) {
        const auto key = state->gregs[R14] + 4 * state->gregs[RBX] - 4;
        WaitAfterWorkRetry(stream_poll_retry, stream_poll_event, key,
                           std::exchange(stream_poll_progress, false), "Main result polling",
                           SpiderCpuWait::ResultRetryNs);
    }
    state->rip = E.base + StreamScanEntry;
    state->_pad1 = 0;
    part.units[0].fn(state);
    return true;
}

bool RunStreamScanAtEntry(GuestState* state) {
    const auto& route = work_wait_parts[1].route;
    return !state->_pad1 && route && EnterStreamScan(state, route->part_index);
}

template <size_t Index>
void DispatchWorkWait(GuestState* state) {
    const auto& wait = work_wait_parts[Index];
    const auto route = *wait.route;
    // The table is also used to probe granular resume addresses. Only the
    // normal entry may bypass the original unit's dirty check.
    const bool entered = !state->_pad1 &&
                         (Index == 1 ? EnterStreamScan(state, route.part_index)
                                     : EnterExactWait(state, wait.entry, route.part_index));
    if (!entered) {
        E.units[route.unit_index].fn(state);
    }
}

constexpr UnitFn WorkWaitDispatch[]{
    DispatchWorkWait<0>, DispatchWorkWait<1>, DispatchWorkWait<2>
};
static_assert(std::size(WorkWaitDispatch) == std::size(work_wait_parts));

WorkWaitPart* FindWorkWaitPart(const std::string& name) {
    if (name == arena_fallback.name) return &arena_fallback;
    const auto part = std::ranges::find_if(work_wait_parts, [&](const auto& item) {
        return name == item.name;
    });
    return part == std::end(work_wait_parts) ? nullptr : part;
}

bool PrepareWorkWait(void* so, AotPart& part, WorkWaitPart& item) {
    const auto* count = static_cast<const uint64_t*>(dlsym(so, "bbr_hook_count"));
    const auto* sites = static_cast<const HookSiteRec*>(dlsym(so, "bbr_hook_sites"));
    auto** slots = static_cast<void**>(dlsym(so, "bbr_hook_slot"));
    if (!count || *count != item.count || !sites || !slots || part.function.start != item.entry ||
        part.function.count != 1 || part.units[0].vaddr != item.entry) {
        return false;
    }
    for (size_t i = 0; i < item.count; ++i) {
        if (sites[i].vaddr != item.sites[i].offset || sites[i].len != item.sites[i].length ||
            (sites[i].flags & (HookCompiled | HookSkip | HookRegs)) != (HookCompiled | HookRegs)) {
            return false;
        }
    }
    item.text = FindExecutableRange(reinterpret_cast<uintptr_t>(part.units[0].fn));
    if (!item.text.end) {
        return false;
    }
    for (size_t i = 0; i < item.count; ++i) {
        slots[i] = reinterpret_cast<void*>(item.sites[i].callback);
    }
    item.part = std::move(part);
    return true;
}

std::optional<uint64_t> ExactOriginalUnit(uint32_t start, uint32_t end) {
    const auto* last = E.units + E.count;
    const auto* unit = std::lower_bound(E.units, last, start,
        [](const UnitEntry& item, uint32_t addr) { return item.vaddr < addr; });
    if (unit == last || unit->vaddr != start) {
        return {};
    }
    const uint64_t index = unit - E.units;
    if (E.dirty[index] || E.extra[index] || UnitEnd(index) != end ||
        std::ranges::any_of(parts, [=](const AotPart& part) {
            return part.function.start < end && part.function.end > start;
        })) {
        return {};
    }
    return index;
}

void InstallWorkWaits() {
    if (!E.dirty_flags || !E.ehashes) {
        return;
    }
    if (Enabled("BB_SPIDER_STREAM_WAIT") && Matches(StreamLoop)) {
        std::array<std::optional<uint64_t>, std::size(work_wait_parts)> units;
        for (size_t i = 0; i < units.size(); ++i) {
            const auto& item = work_wait_parts[i];
            if (item.part.units) {
                units[i] = ExactOriginalUnit(item.entry, item.part.function.end);
            }
        }
        if (std::ranges::all_of(units, [](const auto& unit) { return unit.has_value(); })) {
            const bool poll = Enabled("BB_SPIDER_STREAM_POLL_WAIT") &&
                              Matches(StreamPollLoop) && Matches(StreamPollThunk);
            for (size_t i = 0; i < units.size(); ++i) {
                auto& part = work_wait_parts[i].part;
                part.replaces_dirty = true;
                work_wait_parts[i].route = ExactWaitRoute{parts.size(), uint32_t(*units[i])};
                parts.push_back(part);
                DirtyOne(*units[i]);
                SetUnitFn(*units[i], WorkWaitDispatch[i]);
            }
            stream_parts_installed.store(true, std::memory_order_release);
            stream_wait_enabled.store(true, std::memory_order_release);
            stream_poll_enabled.store(poll, std::memory_order_release);
            std::puts("Spider-Man CPU waits: Main streaming event enabled");
        }
    }
    if (Enabled("BB_SPIDER_QUERY_WAIT") && Matches(QueryPause) && Matches(QueryLoop)) {
        if (const auto unit = ExactOriginalUnit(QueryPause.offset, QueryPause.offset + QueryPause.size)) {
            DirtyOne(*unit);
            query_wait_enabled.store(true, std::memory_order_release);
            frame_end_wait.store(Enabled("BB_SPIDER_FRAME_END_WAIT") &&
                Matches(FrameEndLoop) && Matches(FrameEndDebug) && Matches(PollRenderJobs) &&
                Matches(ObjectView),std::memory_order_release);
            query_pause_installed.store(true, std::memory_order_release);
            std::puts("Spider-Man CPU waits: Render occlusion event enabled for untimed query");
        }
    }
}

uint32_t WorkWaitEntryAt(uintptr_t pc) {
    if (pc >= arena_fallback.text.begin && pc < arena_fallback.text.end)
        return ArenaAlloc.offset;
    if (stream_parts_installed.load(std::memory_order_acquire)) {
        for (const auto& item : work_wait_parts) {
            if (pc >= item.text.begin && pc < item.text.end) return item.entry;
        }
    }
    return 0;
}

void InvalidateWorkWaits(uint64_t lo, uint64_t hi) {
    const auto touches = [=](Signature site) {
        return lo < site.offset + site.size && hi > site.offset;
    };
    if (touches(FrameEndLoop) || touches(FrameEndDebug) || touches(PollRenderJobs) ||
        touches(ObjectView) || touches(QueryPause)) frame_end_wait.store(false,std::memory_order_release);
    if (touches(QueryPause)) {
        query_pause_installed.store(false, std::memory_order_release);
        query_wait_enabled.store(false, std::memory_order_release);
    } else if (touches(QueryLoop)) {
        query_wait_enabled.store(false, std::memory_order_release);
    }
    if (touches(StreamPollLoop) || touches(StreamPollThunk)) {
        stream_poll_enabled.store(false, std::memory_order_release);
    }
    if (std::ranges::any_of(work_wait_parts, [=](const auto& item) {
            return item.part.units && lo < item.part.function.end && hi > item.entry;
        })) {
        stream_wait_enabled.store(false, std::memory_order_release);
        stream_poll_enabled.store(false, std::memory_order_release);
    }
}

bool QueryPauseIfKnown(GuestState* s, uint64_t vaddr) {
    if (vaddr != QueryPause.offset || !query_pause_installed.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t sp = s->gregs[RSP];
    const uint64_t ret = *reinterpret_cast<const uint64_t*>(sp);
    const uint64_t offset = ret - E.base;
    if (offset == FrameEndReturn && frame_end_wait.load(std::memory_order_acquire) &&
        short_render_retry && (roles.load(std::memory_order_acquire) & Render) &&
        s->gregs[R13] == E.base + RenderState && s->gregs[R12] == E.base + 0x4f45e80) {
        static thread_local SpiderCpuWait::Backoff backoff;
        static thread_local SpiderCpuWait::RenderRetry retry;
        static thread_local uint32_t last_sequence{};
        // The release sequence is sampled before testing both queue heads.
        // A concurrent producer cancels the futex wait. The short upper bound
        // also covers fence writes without an explicit event.
        const auto seen = job_unlock.Observe();
        // Only extend a repeated timeout on the same untimed frame-end wait.
        // A new job or readback still wakes the waiter via job_unlock.
        const bool repeated = retry.Pending() && last_sequence == seen &&
                              retry.Due(1, SpiderCpuWait::MonotonicNs());
        if (RenderJobsPending()) {
            backoff = {};
            retry = {};
        } else if (repeated || backoff.ShouldPark(seen, 2'000)) {
            const int error = job_unlock.ParkAfter(1, seen,
                repeated ? 250000L : SpiderCpuWait::PollNs);
            retry.Completed(error, SpiderCpuWait::MonotonicNs());
            last_sequence = seen;
            if (!retry.Pending()) backoff = {};
            if (error!=ETIMEDOUT && error!=EAGAIN && error!=EINTR && error!=0)
                frame_end_wait.store(false,std::memory_order_release);
        }
        asm volatile(".rept 4\n\tyield\n\t.endr" ::: "memory");
        s->gregs[RSP] = sp + 8;
        s->rip = ret;
        return true;
    }
    // The other callers use a guest TSC deadline. A futex timeout can exceed
    // that budget and change which result the guest sees.
    if (offset == 0x12884c6 && query_wait_enabled.load(std::memory_order_relaxed)) {
        const pid_t tid = Current()->tid;
        pid_t owner = query_tid.load(std::memory_order_relaxed);
        if (owner == tid || (owner == 0 &&
                            query_tid.compare_exchange_strong(owner, tid,
                                                              std::memory_order_relaxed))) {
            // The untimed query has its own publication event. Keep its short
            // first retry and allow more sleep only after a timeout on the same query.
            WaitAfterWorkRetry(query_retry, query_event, 1, false, "Render occlusion",
                               SpiderCpuWait::OcclusionRetryNs);
            // Only this signature-checked, untimed caller has a publication
            // event. Return to its real condition after a short retry hint.
            // Timed callers below retain the original 50 YIELDs.
            asm volatile(".rept 4\n\tyield\n\t.endr" ::: "memory");
            s->gregs[RSP] = sp + 8;
            s->rip = ret;
            return true;
        }
    }
    asm volatile(".rept 50\n\tyield\n\t.endr" ::: "memory");
    s->gregs[RSP] = sp + 8;
    s->rip = ret;
    return true;
}

void QueryPublished() {
    if (query_wait_enabled.load(std::memory_order_relaxed)) {
        query_event.Publish(1);
    }
}

void ReadbackPublished() {
    if (frame_end_wait.load(std::memory_order_acquire)) job_unlock.PublishAll();
    if (stream_poll_enabled.load(std::memory_order_relaxed)) {
        stream_poll_event.PublishAll();
    }
}
