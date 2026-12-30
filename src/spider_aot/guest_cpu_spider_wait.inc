// SPDX-License-Identifier: GPL-2.0-or-later
// Included by the Android AOT runtime after the dirty-unit helpers.
namespace SpiderWait {

constexpr uint32_t PauseEntry = 0x15a7330;
constexpr uint32_t RenderReturn = 0x128d872;
constexpr uint32_t MainReturn = 0x128e28c;
constexpr uint32_t RenderState = 0x4f35da8;
constexpr uint32_t RenderCondition = RenderState + 0x10;
constexpr uint32_t RenderEntry = 0x128d610;
constexpr uint32_t RenderPublished = 0x128dcd5;
constexpr uint32_t RenderPublishedLength = 7;
constexpr uint32_t ReadyForMain = 4;

enum Role : unsigned { Render = 1, Main = 2 };

struct Signature {
    uint32_t offset, size;
    uint64_t hash;
};
constexpr Signature Pause{PauseEntry, 0x29, 0x70624430f758def0ull};
constexpr Signature RenderLoop{0x128d83e, 0x48, 0x8a921ad452d67f7aull};
constexpr Signature PollRenderJobs{0x13a7ad0, 0x49, 0x812f8d46242c96f6ull};
constexpr Signature MainLoop{0x128e260, 0x3a, 0x116a94f88480ab34ull};
constexpr Signature MainCaller{0x135d059, 0x05, 0x208740da0b71e2ebull};
constexpr Signature PublishRenderJob{0x128e354, 0x30, 0x19748ba7dcbebe01ull};
constexpr Signature PublishRenderDone{0x128dcca, 0x12, 0x3687bc3efce4b69dull};
AotPart render_wake_part{};
struct ExecutableRange {
    uintptr_t begin = 0, end = 0;
};
ExecutableRange FindExecutableRange(uintptr_t entry) {
    struct Lookup {
        uintptr_t entry;
        ExecutableRange range;
    } lookup{entry, {}};
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* arg) {
        auto& text = *static_cast<Lookup*>(arg);
        for (size_t i = 0; i < info->dlpi_phnum; ++i) {
            const auto& phdr = info->dlpi_phdr[i];
            const auto start = info->dlpi_addr + phdr.p_vaddr;
            if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_X) &&
                text.entry >= start && text.entry - start < phdr.p_memsz) {
                text.range = {start, start + phdr.p_memsz};
                return 1;
            }
        }
        return 0;
    }, &lookup);
    return lookup.range;
}
std::atomic<uintptr_t> wake_text_begin{0}, wake_text_end{0};

bool InRenderWakeText(uintptr_t pc) {
    const auto end = wake_text_end.load(std::memory_order_acquire);
    return pc < end && pc >= wake_text_begin.load(std::memory_order_relaxed);
}
constexpr Signature NotifyCondition{0x15ab660, 0x15, 0x4c49f98ea598b044ull};

// The loader registers these after protecting the ELF segments. Gaps in the
// image are inaccessible, including when an unfamiliar game revision is used.
std::vector<std::pair<uint64_t, uint64_t>> readable_segments;
std::atomic<unsigned> roles{0};
std::atomic<bool> native_pause{false};
pid_t main_tid;
bool wait_stats;
bool cpu_samples;

bool ReadImage(uint32_t offset, void* data, size_t size) {
    if (offset >= E.size || size > E.size - offset) {
        return false;
    }
    const auto segment = std::ranges::find_if(readable_segments, [offset, size](const auto& r) {
        return offset >= r.first && offset + size <= r.second;
    });
    if (segment == readable_segments.end()) {
        return false;
    }
    std::memcpy(data, reinterpret_cast<const void*>(E.base + offset), size);
    return true;
}

bool Matches(Signature sig) {
    unsigned char bytes[0x180];
    if (sig.size > sizeof(bytes) || !ReadImage(sig.offset, bytes, sig.size)) {
        return false;
    }
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < sig.size; ++i) {
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    }
    return hash == sig.hash;
}

template <typename T>
T Load(uint32_t offset) {
    return __atomic_load_n(reinterpret_cast<const T*>(E.base + offset), __ATOMIC_ACQUIRE);
}

const uint32_t* StateWord() {
    return reinterpret_cast<const uint32_t*>(E.base + RenderState);
}

uint64_t RenderPublishedHook(GuestState*, uint64_t) {
    if ((roles.load(std::memory_order_acquire) & Main) &&
        Load<uint32_t>(RenderState) == ReadyForMain) {
        SpiderCpuWait::Wake(StateWord());
    }
    return GUEST_HOOK_CONTINUE;
}

bool PrepareRenderWake(void* so, AotPart& part) {
    const auto* count = static_cast<const uint64_t*>(dlsym(so, "bbr_hook_count"));
    const auto* site = static_cast<const HookSiteRec*>(dlsym(so, "bbr_hook_sites"));
    auto** slot = static_cast<void**>(dlsym(so, "bbr_hook_slot"));
    if (!count || *count != 1 || !site || !slot ||
        site->vaddr != RenderPublished || site->len != RenderPublishedLength ||
        (site->flags & (HookCompiled | HookSkip | HookRegs)) != (HookCompiled | HookRegs) ||
        part.function.start != RenderEntry || part.function.count != 1 ||
        part.units[0].vaddr != RenderEntry || !Matches(PublishRenderDone)) {
        return false;
    }
    *slot = reinterpret_cast<void*>(static_cast<SlotFn>(RenderPublishedHook));
    render_wake_part = std::move(part);
    return true;
}

struct ExactWaitRoute {
    size_t part_index;
    uint32_t unit_index;
};

bool EnterExactWait(GuestState* state, uint64_t entry, size_t part_index) {
    const AotPart& part = parts[part_index];
    if (__atomic_load_n(&part.invalidated, __ATOMIC_ACQUIRE)) {
        return false;
    }
    state->rip = E.base + entry;
    state->_pad1 = 0;
    part.units[0].fn(state);
    return true;
}

std::optional<ExactWaitRoute> render_wake_route;

void DispatchRenderWake(GuestState* state) {
    const auto route = *render_wake_route;
    if (state->_pad1 || !EnterExactWait(state, RenderEntry, route.part_index)) {
        E.units[route.unit_index].fn(state);
    }
}

bool EnableRenderWake() {
    if (!render_wake_part.units) {
        return false;
    }
    const auto end = E.units + E.count;
    const auto* unit = std::lower_bound(E.units, end, RenderEntry,
        [](const UnitEntry& item, uint32_t offset) { return item.vaddr < offset; });
    if (unit == end || unit->vaddr != RenderEntry) {
        return false;
    }
    const uint64_t index = unit - E.units;
    const auto end_offset = render_wake_part.function.end;
    if (E.dirty[index] || E.extra[index] || (index + 1 < E.count && E.extra[index + 1]) ||
        UnitEnd(index) != end_offset || std::ranges::any_of(parts, [end_offset](const AotPart& part) {
            return part.function.start < end_offset && part.function.end > RenderEntry;
        })) {
        return false;
    }
    const auto range = FindExecutableRange(reinterpret_cast<uintptr_t>(render_wake_part.units[0].fn));
    if (!range.end) {
        return false;
    }
    wake_text_begin.store(range.begin, std::memory_order_relaxed);
    wake_text_end.store(range.end, std::memory_order_release);
    render_wake_part.replaces_dirty = true;
    render_wake_route = ExactWaitRoute{parts.size(), uint32_t(index)};
    parts.push_back(render_wake_part);
    DirtyOne(index);
    SetUnitFn(index, DispatchRenderWake);
    return true;
}

bool short_render_retry = false;

bool RenderJobsPending() {
    // These are the early-out comparisons in the job helper called before
    // each Render Thread pause. Keep servicing it while its queue has work.
    if (!Load<uint8_t>(0x503e6f0)) {
        return false;
    }
    return Load<int32_t>(0x503e6f8) < Load<int32_t>(0x503e66c) ||
           Load<int32_t>(0x503e6f4) < Load<int32_t>(0x503e4cc);
}

bool Enabled(const char* name) {
    const char* setting = std::getenv(name);
    return !setting || setting[0] != '0';
}

#include "guest_cpu_spider_work_wait.inc"
#include "spider_render.inc"

bool RunExactWaitPart(GuestState* state, uint64_t entry) {
    if (entry != RenderEntry) {
        for (const auto& wait : work_wait_parts) {
            if (entry == wait.entry) {
                return wait.route && EnterExactWait(state, entry, wait.route->part_index);
            }
        }
        return false;
    }
    return render_wake_route &&
           EnterExactWait(state, entry, render_wake_route->part_index);
}

// Indirect calls to the two validated PAUSE units can enter the same
// handlers as direct calls without taking a second dirty-entry branch.
// Keep the original function for resume entries and code invalidations.
bool PauseIfKnown(GuestState* s, uint64_t vaddr);
UnitFn saved_pause{}, saved_query_pause{};
void DispatchPause(GuestState* s) {
    if (s->_pad1 || !PauseIfKnown(s, PauseEntry)) saved_pause(s);
}
void DispatchQueryPause(GuestState* s) {
    if (s->_pad1 || !QueryPauseIfKnown(s, QueryPause.offset)) saved_query_pause(s);
}
void RoutePause(uint64_t index, UnitFn target, UnitFn& saved) {
    if (!E.dirty_flags || !E.dirty[index] || E.extra[index] || !E.units[index].fn ||
        CurrentUnitFn(index) != E.units[index].fn) return;
    saved = E.units[index].fn;
    SetUnitFn(index, target);
}

void Install() {
    main_tid = pid_t(syscall(SYS_gettid));
    InstallWorkWaits();
    InstallRenderLeaves();
    InstallPollBatch();
    if (query_pause_installed.load(std::memory_order_acquire)) {
        const auto end = E.units + E.count;
        const auto* q = std::lower_bound(E.units, end, QueryPause.offset,
            [](const UnitEntry& item, uint32_t addr) { return item.vaddr < addr; });
        if (q != end && q->vaddr == QueryPause.offset)
            RoutePause(q - E.units, DispatchQueryPause, saved_query_pause);
    }
    if (!E.dirty_flags || !E.ehashes || E.text_end <= PauseEntry || !Matches(Pause) ||
        !Matches(NotifyCondition)) {
        return;
    }
    const auto* end = E.units + E.count;
    const auto* unit = std::lower_bound(E.units, end, PauseEntry,
        [](const UnitEntry& item, uint32_t addr) { return item.vaddr < addr; });
    if (unit == end || unit->vaddr != PauseEntry) {
        return;
    }
    const uint64_t index = unit - E.units;
    if (E.dirty[index] || E.extra[index] || UnitEnd(index) != Pause.offset + Pause.size) {
        return;
    }
    uint32_t state = 0, marker = 0;
    if (!ReadImage(RenderState, &state, sizeof(state))) {
        return;
    }
    unsigned enabled = 0;
    if (Enabled("BB_SPIDER_RENDER_WAIT") && Matches(RenderLoop) && Matches(PollRenderJobs) &&
        Matches(PublishRenderJob) &&
        ReadImage(0x503e6f8, &marker, sizeof(marker)) &&
        ReadImage(0x503e66c, &marker, sizeof(marker)) &&
        ReadImage(0x503e4cc, &marker, sizeof(marker))) {
        enabled |= Render;
    }
    if (Enabled("BB_SPIDER_MAIN_WAIT") && Matches(MainLoop) && Matches(MainCaller) &&
        EnableRenderWake()) {
        enabled |= Main;
    }
    if (enabled == 0) {
        return;
    }
    const auto* cumulative = std::getenv("BB_SPIDER_CUMULATIVE");
    // Only the signature-checked idle loop may coalesce retries.
    short_render_retry = !cumulative || std::strcmp(cumulative, "1") == 0;
    wait_stats = Enabled("BB_SPIDER_WAIT_STATS");
    cpu_samples = Enabled("BB_SPIDER_CPU_SAMPLES");
    // Direct calls in the existing cache also pass through its dirty-entry check.
    // The PAUSE-only unit has no alternate entry or live register effects.
    DirtyOne(index);
    native_pause.store(true, std::memory_order_release);
    roles.store(enabled, std::memory_order_release);
    RoutePause(index, DispatchPause, saved_pause);
    std::printf("Spider-Man CPU waits: Render Thread %s, Main Thread %s\n",
                enabled & Render ? "adaptive" : "original", enabled & Main ? "adaptive" : "original");
}

bool Touches(uint64_t lo, uint64_t hi, Signature sig) {
    return lo < sig.offset + sig.size && hi > sig.offset;
}

void CodeChanged(uint64_t lo, uint64_t hi) {
    InvalidateWorkWaits(lo, hi);
    for (unsigned i = 0; i < std::size(leaves); ++i)
        if (Touches(lo, hi, leaves[i])) leaf_mask.fetch_and(~(1u << i), std::memory_order_release);
    if (!native_pause.load(std::memory_order_relaxed)) {
        return;
    }
    if (Touches(lo, hi, Pause)) {
        native_pause.store(false, std::memory_order_release);
        roles.store(0, std::memory_order_release);
        return;
    }
    if (Touches(lo, hi, NotifyCondition)) {
        roles.store(0, std::memory_order_release);
        return;
    }
    if (Touches(lo, hi, RenderLoop) || Touches(lo, hi, PollRenderJobs) ||
        Touches(lo, hi, PublishRenderJob)) {
        roles.fetch_and(~Render, std::memory_order_release);
    }
    if (Touches(lo, hi, MainLoop) || Touches(lo, hi, MainCaller) ||
        (render_wake_part.units && lo < render_wake_part.function.end && hi > RenderEntry)) {
        roles.fetch_and(~Main, std::memory_order_release);
    }
}

struct WaitStats {
    unsigned posix_busy = 0, sce_busy = 0, job_parks = 0, job_timeouts = 0;
    uint64_t began = 0, parked_ns = 0;
    unsigned parks = 0, woken = 0, timeouts = 0, repeated = 0;
};

struct WaitState {
    SpiderCpuWait::Backoff backoff;
    SpiderCpuWait::RenderRetry retry;
    WaitStats stats;
    uint64_t imports_at_report = 0;
    bool unavailable = false;
    bool profile_tried = false;
};

thread_local WaitState render_wait, main_wait;

std::string SampleLocation(uintptr_t pc, std::unordered_map<uintptr_t, unsigned>& cpu_bins) {
    char label[144];
    if (InRenderWakeText(pc)) {
        std::snprintf(label, sizeof(label), "render-wake:+0x%x", RenderEntry);
        return label;
    }
    if (const auto entry = WorkWaitEntryAt(pc)) {
        std::snprintf(label, sizeof(label), "stream-wait:+0x%x", entry);
        return label;
    }
    if (pc >= E.so_lo && pc < E.so_hi) {
        const auto at = std::upper_bound(E.by_address.begin(), E.by_address.end(), pc,
            [](uintptr_t address, const Engine::Where& unit) { return address < unit.fn; });
        if (at != E.by_address.begin()) {
            std::snprintf(label, sizeof(label), "guest:+0x%x", (at - 1)->vaddr);
            return label;
        }
    }
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(pc), &info) || !info.dli_fbase) {
        return "unknown";
    }
    const char* name = info.dli_fname ? info.dli_fname : "native";
    if (const char* slash = std::strrchr(name, '/')) {
        name = slash + 1;
    }
    // dladdr may report the preceding export for a hidden helper. Retain
    // module-relative buckets so the unstripped build can disambiguate it.
    if (std::strcmp(name, "libbbcpu.so") == 0) {
        ++cpu_bins[(pc - reinterpret_cast<uintptr_t>(info.dli_fbase)) & ~uintptr_t{63}];
    }
    if (info.dli_sname && info.dli_saddr && pc - reinterpret_cast<uintptr_t>(info.dli_saddr) < 4096) {
        std::snprintf(label, sizeof(label), "%s:%s", name, info.dli_sname);
    } else {
        // Group nearby PCs without logging absolute process addresses.
        const auto offset = (pc - reinterpret_cast<uintptr_t>(info.dli_fbase)) & ~uintptr_t{0xff};
        std::snprintf(label, sizeof(label), "%s:+0x%llx", name,
                      static_cast<unsigned long long>(offset));
    }
    return label;
}

void ReportCpuSamples(SpiderCpuSamples::Role role, const char* name) {
    std::array<SpiderCpuSamples::Sample, SpiderCpuSamples::Capacity> samples;
    const size_t count = SpiderCpuSamples::Drain(role, samples);
    if (count == 0) {
        return;
    }
    std::unordered_map<std::string, unsigned> hits;
    std::unordered_map<uintptr_t, unsigned> cpu_bins;
    std::array<unsigned, CPU_SETSIZE> cores{};
    for (size_t i = 0; i < count; ++i) {
        ++hits[SampleLocation(samples[i].pc, cpu_bins)];
        if (samples[i].cpu >= 0 && samples[i].cpu < CPU_SETSIZE) {
            ++cores[samples[i].cpu];
        }
    }
    std::vector<std::pair<unsigned, std::string>> ranked;
    ranked.reserve(hits.size());
    for (const auto& [location, samples] : hits) {
        ranked.emplace_back(samples, location);
    }
    std::ranges::sort(ranked, std::greater{});
    std::string top;
    for (size_t i = 0; i < std::min(size_t{8}, ranked.size()); ++i) {
        const auto& [samples, location] = ranked[i];
        top += " | ";
        top += std::to_string(samples);
        top += ' ';
        top += location;
    }
    std::printf("Spider-Man CPU samples %s: %zu samples%s\n", name, count, top.c_str());
    if (!cpu_bins.empty()) {
        std::vector<std::pair<unsigned, uintptr_t>> bins;
        for (const auto& [offset, n] : cpu_bins) bins.emplace_back(n, offset);
        std::ranges::sort(bins, std::greater{});
        std::string line;
        for (size_t i = 0; i < std::min(size_t{12}, bins.size()); ++i) {
            char entry[64];
            std::snprintf(entry, sizeof(entry), " +0x%llx=%u",
                          static_cast<unsigned long long>(bins[i].second), bins[i].first);
            line += entry;
        }
        std::printf("Spider-Man libbbcpu.so %s (64-byte PC buckets):%s\n", name, line.c_str());
    }
    std::string placement;
    for (size_t cpu = 0; cpu < cores.size(); ++cpu) {
        if (cores[cpu]) {
            placement += " cpu" + std::to_string(cpu) + '=' + std::to_string(cores[cpu]);
        }
    }
    if (!placement.empty()) {
        std::printf("Spider-Man CPU residency samples %s:%s\n", name, placement.c_str());
    }
}

std::mutex sample_mutex;
std::condition_variable_any sample_wake;
std::once_flag sample_report_once;
std::jthread sample_report;

void StartCpuSamples(WaitState& wait, Role role) {
    wait.profile_tried = true;
    const auto sample_role = role == Render ? SpiderCpuSamples::Role::Render
                                            : SpiderCpuSamples::Role::Main;
    const char* name = role == Render ? "Render Thread" : "Main Thread";
    const int error = SpiderCpuSamples::Start(sample_role, Current()->tid);
    if (error) {
        std::printf("Spider-Man CPU samples %s unavailable (errno %d)\n", name, error);
        return;
    }
    std::printf("Spider-Man CPU samples %s active\n", name);
    std::call_once(sample_report_once, [] {
        sample_report = std::jthread([](std::stop_token stop) {
            pthread_setname_np(pthread_self(), "bb:CpuSamples");
            std::unique_lock lock{sample_mutex};
            while (!stop.stop_requested()) {
                sample_wake.wait_for(lock, stop, std::chrono::seconds(8), [] { return false; });
                if (!stop.stop_requested()) {
                    ReportCpuSamples(SpiderCpuSamples::Role::Render, "Render Thread");
                    ReportCpuSamples(SpiderCpuSamples::Role::Main, "Main Thread");
                }
            }
        });
    });
}

void NotePark(WaitState& wait, Role role, uint64_t begin, int error) {
    auto& stats = wait.stats;
    const uint64_t end = SpiderCpuWait::MonotonicNs();
    if (stats.began == 0) {
        stats.began = begin;
        auto* thread = Current();
        thread->spider_wait_stats = true;
        wait.imports_at_report = thread->host_calls;
    }
    ++stats.parks;
    stats.woken += error == 0;
    stats.timeouts += error == ETIMEDOUT;
    stats.parked_ns += end - begin;
    if (end - stats.began >= 5'000'000'000ull) {
        const auto imports = Current()->host_calls;
        std::printf("Spider-Man %s polling: %u parks, %u notified, %u timed out, "
                    "%.2f ms parked over %.2f s, %llu native imports, %u native rechecks\n",
                    role == Render ? "Render Thread" : "Main Thread",
                    stats.parks, stats.woken, stats.timeouts, stats.parked_ns / 1e6,
                    (end - stats.began) / 1e9,
                    static_cast<unsigned long long>(imports >= wait.imports_at_report
                                                        ? imports - wait.imports_at_report : 0), stats.repeated);
        if (role == Render) {
            std::printf("Spider-Man Render job mutex: posix_busy=%u sce_busy=%u parks=%u timeouts=%u\n",
                        stats.posix_busy, stats.sce_busy, stats.job_parks, stats.job_timeouts);
        }
        stats = {};
    }
}

bool MaybePark(WaitState& wait, Role role) {
    if (cpu_samples && !wait.profile_tried) {
        StartCpuSamples(wait, role);
    }
    if (wait.unavailable) {
        return false;
    }
    const auto state = Load<uint32_t>(RenderState);
    const bool still_waiting = role == Render ? state == 1 : state == 2 || state == 3;
    const bool retry = role == Render && wait.retry.Pending() &&
                       wait.retry.Due(state, SpiderCpuWait::MonotonicNs());
    if (role == Render && short_render_retry) {
        // The caller validates the return address and R13. The next iteration
        // can only poll again when the producer state and both queues are idle.
        const auto idle = [] {
            return (roles.load(std::memory_order_acquire) & Render) &&
                   Load<uint32_t>(RenderState) == 1 && !RenderJobsPending();
        };
        unsigned attempts = 0;
        int last_error = 0;
        const auto sleep = [&] {
            const auto begin = wait_stats ? SpiderCpuWait::MonotonicNs() : 0;
            // Queue publication can leave RenderState unchanged. Observe the
            // generation before the final idle check, so an intervening
            // producer unlock either changes the predicate or cancels futex.
            const auto generation = job_unlock.Observe();
            if (!idle()) return EAGAIN;
            const int error = job_unlock.ParkAfter(1, generation);
            last_error = error;
            if (error == ENOSYS || error == EPERM || error == EINVAL || error == EFAULT) {
                wait.unavailable = true;
                return error;
            }
            if (wait_stats) {
                wait.stats.repeated += attempts++ != 0;
                NotePark(wait, Render, begin, error);
            }
            return error;
        };
        const unsigned parks = SpiderCpuWait::RenderIdleBurst(idle, [] {
            asm volatile("yield" ::: "memory");
        }, sleep, retry);
        if (parks == 4 && last_error == ETIMEDOUT && idle()) {
            wait.retry.Completed(ETIMEDOUT, SpiderCpuWait::MonotonicNs());
        }
        return !wait.unavailable;
    }
    if (!still_waiting || (!retry && !wait.backoff.ShouldPark(state)) ||
        (role == Render && RenderJobsPending())) {
        return false;
    }
    const auto begin = wait_stats ? SpiderCpuWait::MonotonicNs() : 0;
    const int error = SpiderCpuWait::Park(StateWord(), state,
                                        role == Render ? SpiderCpuWait::PollNs : 250'000);
    if (error == ENOSYS || error == EPERM || error == EINVAL || error == EFAULT) {
        wait.unavailable = true;
        return false;
    }
    if (wait_stats) {
        NotePark(wait, role, begin, error);
    }
    return false;
}

bool PauseIfKnown(GuestState* s, uint64_t vaddr) {
    if (vaddr != PauseEntry || !native_pause.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t sp = s->gregs[RSP];
    const uint64_t ret = *reinterpret_cast<const uint64_t*>(sp);
    const auto enabled = roles.load(std::memory_order_acquire);
    const uint64_t offset = ret - E.base;
    if (offset == RenderReturn && (enabled & Render) && s->gregs[R13] == E.base + RenderState) {
        // Do not delay a successful job or an uncontended attempt. Only
        // the original PAUSE following repeated EBUSY may sleep on unlock.
        static thread_local SpiderCpuWait::JobRetry retry;
        const auto result = std::exchange(job_error, 0u);
        const bool busy = SpiderCpuWait::JobBusy(result);
        if (busy && wait_stats) {
            if (result == 16) ++render_wait.stats.posix_busy;
            else ++render_wait.stats.sce_busy;
        }
        if (short_render_retry && !render_wait.unavailable &&
            retry.ShouldPark(busy, busy && Load<uint32_t>(RenderState) == 1)) {
            const auto begin = wait_stats ? SpiderCpuWait::MonotonicNs() : 0;
            const int error = job_unlock.ParkAfter(1, job_ticket, SpiderCpuWait::PollNs);
            if (wait_stats) {
                ++render_wait.stats.job_parks;
                render_wait.stats.job_timeouts += error == ETIMEDOUT;
                NotePark(render_wait, Render, begin, error);
            }
            retry.Completed(error);
            if (error == ENOSYS || error == EPERM || error == EINVAL || error == EFAULT)
                render_wait.unavailable = true;
            s->gregs[RSP] = sp + 8;
            s->rip = ret;
            return true;
        }
        if (MaybePark(render_wait, Render)) {
            s->gregs[RSP] = sp + 8;
            s->rip = ret;
            if (!busy) BatchReadyJobs(s, sp, ret);
            return true;
        }
    } else if (offset == MainReturn && (enabled & Main) && s->gregs[RBX] == E.base + RenderState) {
        if (Current()->tid == main_tid) {
            MaybePark(main_wait, Main);
        }
    }
    // Match the normal AOT unit even for its unrelated callers and short waits.
    asm volatile(".rept 20\n\tyield\n\t.endr" ::: "memory");
    s->gregs[RSP] = sp + 8;
    s->rip = ret;
    return true;
}

void CondSignaled(uintptr_t cond) {
    const auto enabled = roles.load(std::memory_order_acquire);
    if (enabled == 0) {
        return;
    }
    const uint64_t offset = cond - E.base;
    if ((enabled & Render) && offset == RenderCondition) {
        // A phase transition and a queue unlock both end the idle wait.
        // Keep StateWord for the original wait policy and the main thread.
        if (short_render_retry) job_unlock.PublishAll();
        SpiderCpuWait::Wake(StateWord());
    }
}

} // namespace SpiderWait
