// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: Android Dynamic Performance Framework hints and a thermal readout (bbport_adpf.h).
//
// Work duration of a frame: the time critical threads actually wanted the CPU between two
// submitted frames, from /proc/self/task/<tid>/schedstat (running time
// plus run-queue wait: a thread descheduled on a busy phone is the case the hint is for; sleeping
// in the frame limiter, on a vblank or on a semaphore is neither), else from the thread's CPU
// clock. Use the longest duration across the measured threads. For Spider-Man, also sample
// the guest render thread and the stage that records the draw calls.
#include "bbport_adpf.h"
#include "bbport_android_cpu.h"
#include "spider_render_relief.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "core/emulator_settings.h"

#include <dlfcn.h>
#include <dirent.h>
#include <pthread.h>
#include <fcntl.h>
#include <cerrno>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

extern "C" void runtime_spider_sync_window() __attribute__((weak));

namespace BbAdpf {
namespace {
using u64 = std::uint64_t;
using i64 = std::int64_t;

struct HintManager;
struct HintSession;
struct ThermalManager;

struct Api {
    HintManager* (*get_manager)() = nullptr;
    HintSession* (*create_session)(HintManager*, const std::int32_t*, std::size_t, i64) = nullptr;
    int (*update_target)(HintSession*, i64) = nullptr;
    int (*report_actual)(HintSession*, i64) = nullptr;
    void (*close_session)(HintSession*) = nullptr;
    int (*set_threads)(HintSession*, const std::int32_t*, std::size_t) = nullptr;           // API 34
    int (*set_prefer_power_efficiency)(HintSession*, bool) = nullptr;                       // API 35
    ThermalManager* (*thermal_acquire)() = nullptr;                                         // API 30
    int (*thermal_status)(ThermalManager*) = nullptr;                                       // API 30
    float (*thermal_headroom)(ThermalManager*, int) = nullptr;                              // API 31
};

bool EnvOff(const char* name) {
    const char* v = std::getenv(name);
    return v && v[0] == '0';
}

/// A thread whose scheduling time is measured per frame.
struct Probe {
    int tid = -1;
    int fd = -1;
    bool valid = false;
    u64 last_run = 0, last_wait = 0;
    u64 slices = 0, last_slices = 0, window_slices = 0, worst_queue = 0;
    u64 queue_over_10 = 0;
    u64 voluntary = 0, forced = 0;
    bool switches_valid = false;
    u64 window_run = 0, window_wait = 0, window_frames = 0;
    u64 affinity_run = 0, affinity_wait = 0, affinity_frames = 0;
    u64 baseline_run = 0, baseline_wait = 0;
    cpu_set_t preferred_affinity{}, original_affinity{};
    bool affinity_tried = false, affinity_trial = false, affinity_confirmed = false;
};

struct DrawPlacement {
    static constexpr unsigned WindowFrames = 90;
    enum class Phase { Observe, Trial, Verify, Keep, Disabled };
    Phase phase = Phase::Observe;
    BbAndroidCpu::RenderLoad baseline{}, trial{}, sum{};
    BbAndroidCpu::PlacementGuard guard{};
    cpu_set_t guest_original{}, recorder_original{};
    BbAndroidCpu::RenderLanes masks{};
    struct SupportAffinity {
        int tid;
        cpu_set_t original, narrowed;
    };
    std::vector<SupportAffinity> support;
    size_t support_applied = 0;
    bool exchanging = false;
    static constexpr unsigned RenderFrames = 24;
    unsigned control_frames = WindowFrames;
    std::array<u64, WindowFrames> frame_times{};
    u64 previous_draws = 0, previous_dispatches = 0, previous_upload_bytes = 0;
    unsigned cooldown = 0, settle = 0, bad_windows = 0;
    unsigned frames = 0;
};

struct State {
    std::mutex lock;
    bool enabled = false;
    bool failed = false;     ///< the session cannot be made: off for good
    std::atomic<bool> dlopen_done{false};
    Api api;
    HintManager* manager = nullptr;
    HintSession* session = nullptr;
    std::vector<std::int32_t> tids;
    std::vector<int> copy_tids;
    std::array<int, 2> recorder_tids{};
    int readback_tid = -1;
    std::size_t session_threads = 0; ///< threads the session has now
    std::atomic<bool> dirty{false};  ///< a thread joined since the session was made
    int priority_tid = -1;
    int recorder_priority_tid = -1;
    int command_priority_tid = -1;
    Probe main_probe, gpu_probe, draw_probe, render_probe;
    DrawPlacement draw_placement;
    BbAndroidCpu::FixedLayout fixed_layout{};
    unsigned fixed_retry = 0;
    cpu_set_t secondary{};
    u64 next_cpu_report = 0;
    BbAndroidCpu::RenderLoad slowest{};
    u64 slow_draws{}, slow_dispatches{}, slow_bytes{}, slow_fences{};
    u64 previous_fences{}, peak_fences{};
    int recorders = 0, preparers = 0;
    bool have_main = false, have_gpu = false, have_draw = false, have_render = false;
    i64 target_ns = 0;
    u64 last_frame_ns = 0;
    int attempts = 0;
    u64 next_attempt_ns = 0;
    bool measure_logged = false;
    std::once_flag once;
};
State& S() {
    static State state;
    return state;
}

u64 ReadCoreValue(unsigned parent_cpu, const char* field) {
    char path[128];
    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/%s", parent_cpu, field);
    auto* file = std::fopen(path, "r");
    if (!file) {
        return 0;
    }
    unsigned long long value = 0;
    const bool valid = std::fscanf(file, "%llu", &value) == 1;
    std::fclose(file);
    return valid ? value : 0;
}

std::vector<BbAndroidCpu::Core> ReadCores(const cpu_set_t& allowed) {
    std::vector<BbAndroidCpu::Core> ranks;
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            ranks.push_back({cpu, ReadCoreValue(cpu, "cpu_capacity"),
                             ReadCoreValue(cpu, "cpufreq/cpuinfo_max_freq")});
        }
    }
    return ranks;
}

bool ReserveRenderCores() {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_SPIDER_RESERVE_PRIMES");
        // Leave the command thread free to use both primes during the default trial.
        // The exclusive reservation transferred recorder queue time to GPU command.
        return value && value[0] == '1';
    }();
    return enabled;
}

bool FixedSpiderProfile() {
    static const bool fixed = [] {
        const char* flag = std::getenv("BB_SPIDER_AOT_LANES");
        if (!flag) flag = std::getenv("BB_SPIDER_CUMULATIVE");
        const char* manual = std::getenv("BB_RENDER_CPUS");
        return flag && std::strcmp(flag, "1") == 0 && !(manual && *manual);
    }();
    return fixed;
}

void PrepareSpiderManAffinity(Probe& probe) {
    if (FixedSpiderProfile()) return;
    const char* placement = std::getenv("BB_SPIDERMAN_CPU_AFFINITY");
    const char* explicit_mask = std::getenv("BB_RENDER_CPUS");
    if (probe.fd < 0 || !placement || std::strcmp(placement, "1") != 0 ||
        (explicit_mask && *explicit_mask)) {
        return;
    }
    cpu_set_t allowed{};
    if (sched_getaffinity(probe.tid, sizeof(allowed), &allowed) != 0) {
        return;
    }
    auto ranks = ReadCores(allowed);
    if (ReserveRenderCores()) {
        const auto lanes = BbAndroidCpu::SplitRenderLanes(ranks);
        if (CPU_COUNT(&lanes.guest) != 0) {
            // The paired render trial measures the command thread in the same window.
            return;
        }
    }
    probe.preferred_affinity = BbAndroidCpu::RenderMask(ranks);
    if (CPU_COUNT(&probe.preferred_affinity) == 0) {
        std::printf("Spider-Man CPU placement: Android/ADPF on %d available cores; "
                    "no separate fast set for GPU command\n", CPU_COUNT(&allowed));
    } else {
        std::puts("Spider-Man CPU placement: measuring GPU command with Android/ADPF first");
    }
}

bool SetDrawMask(int tid, const cpu_set_t& mask) {
    cpu_set_t applied{};
    return sched_setaffinity(tid, sizeof(mask), &mask) == 0 &&
           sched_getaffinity(tid, sizeof(applied), &applied) == 0 &&
           CPU_EQUAL(&mask, &applied);
}

int LastCpu(int tid) {
    char path[64], buffer[1024];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t count = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (count <= 0) return -1;
    buffer[count] = '\0';
    // comm is parenthesized and may contain spaces and right parentheses.
    const char* field = std::strrchr(buffer, ')');
    if (!field || field[1] != ' ') return -1;
    field += 2;
    for (unsigned index = 3; index < 39; ++index) {
        field = std::strchr(field, ' ');
        if (!field) return -1;
        ++field;
    }
    char* end = nullptr;
    const long cpu = std::strtol(field, &end, 10);
    return end != field && cpu >= 0 && cpu < CPU_SETSIZE ? static_cast<int>(cpu) : -1;
}

// Include unnamed driver and Java workers, including late children of a pinned
// thread. Keep narrower secondary masks. The kernel still enforces cpusets.
static int ExcludeRenderPair(int render_tid, int draw_tid, int render, int draw,
                             cpu_set_t secondary, int command_tid = -1, int main_tid = -1,
                             std::array<int, 2> recorders = {}, int readback = -1) {
    CPU_CLR(render, &secondary);
    CPU_CLR(draw, &secondary);
    // Reserve CPU 5 only on the verified 0-5 + 6/7 topology, after the
    // command thread has registered and its effective mask is confirmed.
    cpu_set_t command{}, target{};
    CPU_SET(5, &target);
    const bool dedicated = render == 6 && draw == 7 && CPU_COUNT(&secondary) == 6 &&
        CPU_ISSET(0, &secondary) && CPU_ISSET(1, &secondary) && CPU_ISSET(2, &secondary) &&
        CPU_ISSET(3, &secondary) && CPU_ISSET(4, &secondary) &&
        CPU_ISSET(5, &secondary) && command_tid > 0 &&
        sched_getaffinity(command_tid, sizeof(command), &command) == 0 &&
        CPU_ISSET(5, &command) &&
        (CPU_EQUAL(&command, &target) || SetDrawMask(command_tid, target));
    if (dedicated) CPU_CLR(5, &secondary);
    // Leave CPU 4 available to the recorder and readback workers too.
    // Never force an unavailable CPU on Main.
    cpu_set_t main_mask{}, main_target{};
    CPU_SET(4, &main_target);
    const bool main_lane = dedicated && main_tid > 0 && main_tid != command_tid &&
        sched_getaffinity(main_tid, sizeof(main_mask), &main_mask) == 0 &&
        CPU_ISSET(4, &main_mask) &&
        (CPU_EQUAL(&main_mask, &main_target) || SetDrawMask(main_tid, main_target));
    auto workers = secondary;
    if (dedicated) CPU_CLR(4, &workers);
    if (!CPU_COUNT(&workers)) return -1;
    DIR* tasks = opendir("/proc/self/task");
    if (!tasks) return -1;
    int missed = 0;
    while (true) {
        errno = 0;
        const auto* entry = readdir(tasks);
        if (!entry) {
            if (errno) ++missed;
            break;
        }
        const int tid = std::atoi(entry->d_name);
        if (tid <= 0 || tid == render_tid || tid == draw_tid ||
            (dedicated && tid == command_tid)) continue;
        cpu_set_t mask{};
        if (sched_getaffinity(tid, sizeof(mask), &mask) != 0) {
            if (errno != ESRCH) ++missed;
            continue;
        }
        const bool auxiliary = dedicated && tid != main_tid && tid != readback &&
                               tid != recorders[0] && tid != recorders[1];
        const bool reserve_command = dedicated;
        if (!CPU_ISSET(render, &mask) && !CPU_ISSET(draw, &mask) &&
            !(reserve_command && CPU_ISSET(5, &mask)) &&
            !(auxiliary && CPU_ISSET(4, &mask))) continue;
        if (auxiliary) CPU_CLR(4, &mask);
        if (reserve_command) CPU_CLR(5, &mask);
        CPU_CLR(render, &mask);
        CPU_CLR(draw, &mask);
        if (!CPU_COUNT(&mask)) mask = auxiliary ? workers : secondary;
        if (sched_setaffinity(tid, sizeof(mask), &mask) != 0 && errno != ESRCH) ++missed;
    }
    closedir(tasks);
    if (command_tid > 0 && render == 6 && draw == 7 && !dedicated) ++missed;
    if (dedicated && main_tid > 0 && !main_lane) ++missed;
    return missed;
}

// Called under State::lock. Scene transitions and frame times never change
// placement. Recheck effective masks periodically, including after resume.
void MaintainFixedPlacement(State& s) {
    using namespace BbAndroidCpu;
    if (s.fixed_retry) {
        --s.fixed_retry;
        return;
    }
    const std::array tids{s.main_probe.tid, s.gpu_probe.tid, s.render_probe.tid, s.draw_probe.tid};
    if (tids[GuestRender] <= 0 || tids[Recorder] <= 0) return;
    s.fixed_retry = 59;
    std::array<cpu_set_t, RenderRoleCount> current{};
    for (auto i : {GuestRender, Recorder}) {
        if (sched_getaffinity(tids[i], sizeof(cpu_set_t), &current[i]) != 0) return;
    }
    auto& plan = s.fixed_layout;
    const bool first = plan.render < 0;
    if (first) {
        cpu_set_t shared{};
        CPU_AND(&shared, &current[GuestRender], &current[Recorder]);
        auto cores = ReadCores(shared);
        plan = FixedRenderLayout(cores, current);
        if (plan.render < 0) {
            std::puts("Spider-Man CPU fixed: dual primes unavailable, retrying");
            return;
        }
        s.secondary = shared;
        CPU_CLR(plan.render, &s.secondary);
        CPU_CLR(plan.draw, &s.secondary);
        if (!CPU_COUNT(&s.secondary)) {
            plan = {};
            return;
        }
    }
    bool updated = first;
    for (auto role : {GuestRender, Recorder}) {
        if (CPU_EQUAL(&current[role], &plan.masks[role])) continue;
        if (!SetDrawMask(tids[role], plan.masks[role])) {
            std::printf("Spider-Man CPU fixed: mask unavailable for role %u, retrying\n",
                        unsigned(role));
            return;
        }
        updated = true;
    }
    const int missed = ExcludeRenderPair(tids[GuestRender], tids[Recorder],
                                         plan.render, plan.draw, s.secondary, tids[Command], tids[Main],
                                         s.recorder_tids, s.readback_tid);
    if (missed) std::printf("Spider-Man CPU exclusion incomplete (%d)\n", missed);
    const auto boost = [&](int tid, int& last_tid, const char* role) {
        if (tid != last_tid) {
            last_tid = tid;
            const char* manual = std::getenv("BB_NICE");
            errno = 0;
            const int before = getpriority(PRIO_PROCESS, tid);
            int error = errno;
            if (!error && !(manual && *manual) && before > -12) {
                for (const int value : {-12, -10, -8, -6, -4}) {
                    if (value >= before) break;
                    if (setpriority(PRIO_PROCESS, tid, value) == 0) {
                        error = 0;
                        break;
                    }
                    error = errno;
                    if (error != EACCES && error != EPERM) break;
                }
            }
            const int actual = getpriority(PRIO_PROCESS, tid);
            std::printf("Spider-Man %s priority: tid=%d nice=%d effective=%d error=%d\n",
                        role, tid, before, actual, error);
        }
    };
    boost(tids[GuestRender], s.priority_tid, "Render");
    boost(tids[Recorder], s.recorder_priority_tid, "DrawRec");
    // The command producer supplies all DrawRec packets. Give it the same
    // scheduling weight without pinning it or changing the Main thread.
    if (tids[Command] > 0) boost(tids[Command], s.command_priority_tid, "GPU Command");
    if (updated) {
        std::printf("Spider-Man fixed lanes: Render prime=%d eligible=%d DrawRec=%d, other threads excluded from pair, errors=%d\n",
                    plan.render, CPU_COUNT(&plan.masks[GuestRender]), plan.draw, missed);
    }
}

bool RestoreDrawPlacement(State& s, const char* reason) {
    auto& place = s.draw_placement;
    const bool guest = SetDrawMask(s.render_probe.tid, place.guest_original);
    const bool recorder = SetDrawMask(s.draw_probe.tid, place.recorder_original);
    bool restored = guest && recorder;
    while (place.support_applied != 0) {
        const auto& lane = place.support[--place.support_applied];
        restored = SetDrawMask(lane.tid, lane.original) && restored;
    }
    place.phase = restored ? DrawPlacement::Phase::Observe : DrawPlacement::Phase::Disabled;
    place.settle = 12;
    place.cooldown = (place.exchanging ? 1 : 4) * DrawPlacement::WindowFrames;
    std::printf("Spider-Man CPU placement: guest render and draw %s (%s)\n",
                restored ? "restored" : "restore incomplete", reason);
    return restored;
}

bool ApplyDrawPlacement(State& s) {
    auto& place = s.draw_placement;
    place.guard = {};
    if (!SetDrawMask(s.render_probe.tid, place.masks.guest) ||
        !SetDrawMask(s.draw_probe.tid, place.masks.recorder)) {
        RestoreDrawPlacement(s, "split mask unavailable");
        place.phase = DrawPlacement::Phase::Disabled;
        return false;
    }
    for (const auto& lane : place.support) {
        ++place.support_applied;
        if (!SetDrawMask(lane.tid, lane.narrowed)) {
            RestoreDrawPlacement(s, "support mask unavailable");
            place.phase = DrawPlacement::Phase::Disabled;
            return false;
        }
    }
    place.settle = 12;
    return true;
}

bool TryGuestPrimes(const BbAndroidCpu::RenderLoad& load) {
    const char* value = std::getenv("BB_SPIDER_GUEST_PRIMES");
    return (!value || std::strcmp(value, "1") == 0) && !ReserveRenderCores() &&
           BbAndroidCpu::GuestLimited(load);
}

bool TryDrawPlacement(State& s) {
    auto& place = s.draw_placement;
    if (sched_getaffinity(s.render_probe.tid, sizeof(cpu_set_t), &place.guest_original) != 0 ||
        sched_getaffinity(s.draw_probe.tid, sizeof(cpu_set_t), &place.recorder_original) != 0) {
        return false;
    }
    cpu_set_t shared{};
    CPU_AND(&shared, &place.guest_original, &place.recorder_original);
    auto ranks = ReadCores(shared);
    const int render_cpu = LastCpu(s.render_probe.tid);
    const int draw_cpu = LastCpu(s.draw_probe.tid);
    place.masks = BbAndroidCpu::SplitRenderLanes(ranks, render_cpu);
    const auto& masks = place.masks;
    if (CPU_COUNT(&masks.guest) == 0 || CPU_COUNT(&masks.recorder) == 0) {
        std::printf("Spider-Man CPU placement: split unavailable in the %d shared CPUs\n",
                    CPU_COUNT(&shared));
        return false;
    }
    // Preserve each thread's unshared CPUs as well. The trial only removes
    // its partner's prime from the original mask.
    place.masks.guest = place.guest_original;
    place.masks.recorder = place.recorder_original;
    CPU_CLR(masks.recorder_prime, &place.masks.guest);
    CPU_CLR(masks.guest_prime, &place.masks.recorder);
    place.support.clear();
    const bool shared_primes = !ReserveRenderCores() && BbAndroidCpu::RecorderLimited(place.baseline);
    const bool guest_primes = TryGuestPrimes(place.baseline);
    place.exchanging = false;
    BbAndroidCpu::RenderExchange exchange{};
    if (guest_primes && render_cpu >= 0 && unsigned(render_cpu) != masks.guest_prime &&
        unsigned(render_cpu) != masks.recorder_prime) {
        using namespace BbAndroidCpu;
        const std::array tids{s.main_probe.tid, s.gpu_probe.tid, s.render_probe.tid, s.draw_probe.tid};
        const std::array last{LastCpu(tids[Main]), LastCpu(tids[Command]), render_cpu, draw_cpu};
        std::array<cpu_set_t, RenderRoleCount> allowed{};
        allowed[GuestRender] = place.guest_original;
        allowed[Recorder] = place.recorder_original;
        for (auto role : {Main, Command}) {
            if (sched_getaffinity(tids[role], sizeof(cpu_set_t), &allowed[role]) != 0) return false;
        }
        exchange = PlanRenderExchange(place.baseline, masks, last, allowed);
        if (exchange.target >= 0) {
            place.exchanging = true;
            place.masks.guest = exchange.masks[GuestRender];
            place.masks.recorder = exchange.masks[Recorder];
            for (auto role : {Main, Command}) {
                if (!CPU_EQUAL(&allowed[role], &exchange.masks[role]))
                    place.support.push_back({tids[role], allowed[role], exchange.masks[role]});
            }
        }
    }
    if (guest_primes && !place.exchanging) {
        // Both CPUs were selected from the intersection of the original masks.
        CPU_ZERO(&place.masks.guest);
        CPU_SET(masks.guest_prime, &place.masks.guest);
        CPU_SET(masks.recorder_prime, &place.masks.guest);
        place.masks.recorder = place.recorder_original;
    } else if (shared_primes) {
        // Try both prime CPUs without evicting the main, guest or command threads.
        place.masks.guest = place.guest_original;
        CPU_ZERO(&place.masks.recorder);
        CPU_SET(masks.guest_prime, &place.masks.recorder);
        CPU_SET(masks.recorder_prime, &place.masks.recorder);
    } else if (ReserveRenderCores()) {
        const bool reserve_guest = place.baseline.draws >= 2600;
        if (reserve_guest) {
            CPU_ZERO(&place.masks.guest);
            CPU_SET(masks.guest_prime, &place.masks.guest);
        }
        CPU_ZERO(&place.masks.recorder);
        CPU_SET(masks.recorder_prime, &place.masks.recorder);
        const auto reserve = [&](int tid) {
            DrawPlacement::SupportAffinity lane{.tid = tid};
            if (sched_getaffinity(tid, sizeof(lane.original), &lane.original) != 0) return;
            lane.narrowed = lane.original;
            if (reserve_guest) {
                CPU_CLR(masks.guest_prime, &lane.narrowed);
            }
            CPU_CLR(masks.recorder_prime, &lane.narrowed);
            if (CPU_COUNT(&lane.narrowed) >= 2 && !CPU_EQUAL(&lane.narrowed, &lane.original)) {
                place.support.push_back(lane);
            }
        };
        reserve(s.main_probe.tid);
        reserve(s.gpu_probe.tid);
        for (const int tid : s.copy_tids) reserve(tid);
    }
    if (!ApplyDrawPlacement(s)) {
        return false;
    }
    if (place.exchanging) {
        constexpr const char* names[]{"Main", "GpuComm", "Render", "DrawRec", "none"};
        std::printf("Spider-Man CPU exchange: Render %d -> %d, displaced %s, destination %d, "
                    "render CPU %.2f ms/frame\n", exchange.source, exchange.target,
                    names[exchange.displaced],
                    exchange.displaced == BbAndroidCpu::RenderRoleCount ? -1 : exchange.source,
                    place.baseline.cpu[BbAndroidCpu::GuestRender].run * 1e-6);
        return true;
    }
    if (guest_primes) {
        std::printf("Spider-Man CPU placement: Render trial on shared CPUs %u/%u, "
                    "other masks unchanged, render CPU %.2f ms/frame\n",
                    masks.guest_prime, masks.recorder_prime,
                    place.baseline.cpu[BbAndroidCpu::GuestRender].run * 1e-6);
        return true;
    }
    if (shared_primes) {
        std::printf("Spider-Man CPU placement: DrawRec trial on shared CPUs %u/%u, "
                    "other masks unchanged, draw CPU %.2f ms/frame\n",
                    masks.guest_prime, masks.recorder_prime,
                    place.baseline.cpu[BbAndroidCpu::Recorder].run * 1e-6);
        return true;
    }
    std::printf("Spider-Man CPU placement: render prime %u, draw prime %u; "
                "%d + %d available CPUs, last CPUs before trial %d/%d\n",
                masks.guest_prime, masks.recorder_prime, CPU_COUNT(&masks.guest),
                CPU_COUNT(&masks.recorder), render_cpu, draw_cpu);
    return true;
}

void ReportDrawPlacement(const char* label, const BbAndroidCpu::RenderLoad& control,
                         const BbAndroidCpu::RenderLoad& split) {
    using namespace BbAndroidCpu;
    constexpr double ms = 1e-6, mib = 1.0 / (1024 * 1024);
    std::printf("Spider-Man CPU placement: %s control -> split; "
                "frame %.2f -> %.2f ms (p95 %.2f -> %.2f); "
                "draw queue %.2f -> %.2f, other queues main %.2f -> %.2f, "
                "guest render %.2f -> %.2f, GPU command %.2f -> %.2f ms/frame; "
                "draws %llu -> %llu, dispatches %llu -> %llu, upload %.2f -> %.2f MiB/frame\n",
                label, control.frame_ns * ms, split.frame_ns * ms,
                control.frame_p95_ns * ms, split.frame_p95_ns * ms,
                control.cpu[Recorder].wait * ms, split.cpu[Recorder].wait * ms,
                control.cpu[Main].wait * ms, split.cpu[Main].wait * ms,
                control.cpu[GuestRender].wait * ms, split.cpu[GuestRender].wait * ms,
                control.cpu[Command].wait * ms, split.cpu[Command].wait * ms,
                static_cast<unsigned long long>(control.draws),
                static_cast<unsigned long long>(split.draws),
                static_cast<unsigned long long>(control.dispatches),
                static_cast<unsigned long long>(split.dispatches),
                control.upload_bytes * mib, split.upload_bytes * mib);
}

void CheckDrawPlacement(State& s, BbAndroidCpu::RenderLoad frame) {
    using namespace BbAndroidCpu;
    using Phase = DrawPlacement::Phase;
    auto& place = s.draw_placement;
    if (place.phase == Phase::Disabled) {
        return;
    }
    static const bool enabled = [] {
        const char* setting = std::getenv("BB_SPIDERMAN_CPU_AFFINITY");
        const char* explicit_mask = std::getenv("BB_RENDER_CPUS");
        return setting && std::strcmp(setting, "1") == 0 && !(explicit_mask && *explicit_mask);
    }();
    if (!enabled || CPU_COUNT(&s.gpu_probe.preferred_affinity) != 0) {
        if (place.phase == Phase::Trial || place.phase == Phase::Keep) {
            RestoreDrawPlacement(s, "another CPU placement is active");
        }
        place.phase = Phase::Disabled;
        return;
    }
    if (s.draw_probe.fd < 0 || s.render_probe.fd < 0 || s.main_probe.fd < 0 ||
        s.gpu_probe.fd < 0) {
        if (place.phase == Phase::Trial || place.phase == Phase::Keep) {
            RestoreDrawPlacement(s, "schedstat unavailable");
            place.phase = Phase::Disabled;
        }
        return;
    }

    const u64 draws = BbStats::draws.load(std::memory_order_relaxed);
    const u64 dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
    const u64 upload_bytes = BbStats::image_upload_bytes.load(std::memory_order_relaxed);
    frame.draws = draws - std::exchange(place.previous_draws, draws);
    frame.dispatches = dispatches - std::exchange(place.previous_dispatches, dispatches);
    frame.upload_bytes = upload_bytes - std::exchange(place.previous_upload_bytes, upload_bytes);
    if (frame.frame_ns == 0) {
        return;
    }
    if ((place.phase == Phase::Trial || place.phase == Phase::Keep) &&
        place.guard.Revert(place.baseline, frame)) {
        place.sum = {};
        place.frames = 0;
        RestoreDrawPlacement(s, "queue delay or draw load changed on at least five of eight frames");
        return;
    }
    if (place.settle > 0) {
        --place.settle;
        return;
    }
    if (place.phase == Phase::Observe && place.cooldown > 0) {
        --place.cooldown;
        // A failed DrawRec trial should not suppress a subsequent render-bound scene.
        if (place.exchanging || !TryGuestPrimes(frame)) {
            place.frames = 0;
            place.sum = {};
            return;
        }
    }
    auto& sum = place.sum;
    sum.frame_ns += frame.frame_ns;
    for (unsigned role = 0; role < RenderRoleCount; ++role) {
        sum.cpu[role].run += frame.cpu[role].run;
        sum.cpu[role].wait += frame.cpu[role].wait;
    }
    sum.draws += frame.draws;
    sum.dispatches += frame.dispatches;
    sum.upload_bytes += frame.upload_bytes;
    place.frame_times[place.frames] = frame.frame_ns;
    ++place.frames;
    const unsigned window = place.phase == Phase::Observe ? DrawPlacement::WindowFrames
                                                          : place.control_frames;
    if (place.phase == Phase::Observe && place.frames == DrawPlacement::RenderFrames) {
        auto early = sum;
        early.frame_ns /= place.frames;
        early.draws /= place.frames;
        for (auto& cost : early.cpu) {
            cost.run /= place.frames;
            cost.wait /= place.frames;
        }
        if (!TryGuestPrimes(early)) return;
    } else if (place.frames != window) {
        return;
    }
    const auto n = std::exchange(place.frames, 0);
    auto mean = std::exchange(sum, {});
    mean.frame_ns /= n;
    mean.draws /= n;
    mean.dispatches /= n;
    mean.upload_bytes /= n;
    for (auto& cpu : mean.cpu) {
        cpu.run /= n;
        cpu.wait /= n;
    }
    mean.frame_p95_ns = FrameP95(std::span{place.frame_times}.first(n));

    switch (place.phase) {
    case Phase::Observe:
        if (TryGuestPrimes(mean) || RecorderLimited(mean) || RenderContended(mean)) {
            place.baseline = mean;
            place.control_frames = n;
            place.phase = TryDrawPlacement(s) ? Phase::Trial : Phase::Disabled;
        }
        return;
    case Phase::Trial:
        ReportDrawPlacement("first", place.baseline, mean);
        if (SplitImproved(place.baseline, mean)) {
            place.trial = mean;
            if (RestoreDrawPlacement(s, "checking gain with the original CPU masks")) {
                place.phase = Phase::Verify;
            }
        } else {
            RestoreDrawPlacement(s, "split did not improve this window; will retry under load");
        }
        return;
    case Phase::Verify:
        ReportDrawPlacement("second", mean, place.trial);
        if (ConfirmRenderSplit(place.baseline, place.trial, mean) && ApplyDrawPlacement(s)) {
            place.baseline = mean;
            place.bad_windows = 0;
            place.phase = Phase::Keep;
            std::puts("Spider-Man CPU placement: split confirmed against both controls");
        } else if (place.phase != Phase::Disabled) {
            place.phase = Phase::Observe;
            std::puts("Spider-Man CPU placement: split did not repeat its gain; will retry under load");
        }
        return;
    case Phase::Keep: {
        const bool comparable = ComparableRenderLoad(place.baseline, mean);
        if (comparable && SplitRegressed(place.baseline, mean)) {
            RestoreDrawPlacement(s, "frame or thread cost regressed");
            return;
        }
        const bool lost_gain = comparable && !SplitImproved(place.baseline, mean);
        if (comparable && !lost_gain) {
            place.bad_windows = 0;
        } else if (++place.bad_windows >= 3) {
            RestoreDrawPlacement(s, comparable ? "lost the frame or queue improvement"
                                              : "workload changed; will measure a new control");
        }
        return;
    }
    case Phase::Disabled:
        return;
    }
}

bool TrySpiderManAffinity(Probe& p) {
    cpu_set_t current{}, chosen{}, effective{};
    if (sched_getaffinity(p.tid, sizeof(current), &current) != 0) {
        return false;
    }
    CPU_AND(&chosen, &p.preferred_affinity, &current);
    if (CPU_COUNT(&chosen) < 3 || CPU_COUNT(&current) - CPU_COUNT(&chosen) < 2 ||
        sched_setaffinity(p.tid, sizeof(chosen), &chosen) != 0) {
        return false;
    }
    p.original_affinity = current;
    if (sched_getaffinity(p.tid, sizeof(effective), &effective) != 0 ||
        !CPU_EQUAL(&chosen, &effective)) {
        return false;
    }
    std::printf("Spider-Man CPU placement: GPU command trial CPUs");
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &effective)) {
            std::printf(" %u", cpu);
        }
    }
    std::printf("\n");
    return true;
}

void RestoreSpiderManAffinity(Probe& p, const char* reason) {
    if (sched_setaffinity(p.tid, sizeof(p.original_affinity), &p.original_affinity) == 0) {
        CPU_ZERO(&p.original_affinity);
        std::printf("Spider-Man CPU placement: GPU command restored (%s)\n", reason);
    }
}

void CheckSpiderManAffinity(Probe& p, u64 run_ns, u64 wait_ns) {
    const bool narrowed = CPU_COUNT(&p.original_affinity) != 0;
    if (narrowed && p.fd < 0) {
        RestoreSpiderManAffinity(p, "schedstat unavailable");
        return;
    }
    if (p.fd < 0 || CPU_COUNT(&p.preferred_affinity) == 0 || (p.affinity_tried && !narrowed)) {
        return;
    }
    p.affinity_run += run_ns;
    p.affinity_wait += wait_ns;
    const auto frames = ++p.affinity_frames;
    if (frames < (narrowed ? 60 : 120)) {
        return;
    }
    const auto run = p.affinity_run / frames;
    const auto wait = p.affinity_wait / frames;
    const bool contended = BbAndroidCpu::RenderCoresContended(p.affinity_run, p.affinity_wait,
                                                              frames);
    p.affinity_run = p.affinity_wait = p.affinity_frames = 0;
    if (!narrowed) {
        if (contended) {
            p.affinity_tried = true;
            p.baseline_run = run;
            p.baseline_wait = wait;
            p.affinity_trial = TrySpiderManAffinity(p);
            if (!p.affinity_trial) {
                if (CPU_COUNT(&p.original_affinity) != 0) {
                    RestoreSpiderManAffinity(p, "mask unavailable");
                } else {
                    std::puts("Spider-Man CPU placement: GPU command keeps Android/ADPF");
                }
            }
        }
    } else if (p.affinity_trial) {
        p.affinity_trial = false;
        std::printf("Spider-Man CPU placement: GPU command run/queue %.2f/%.2f -> %.2f/%.2f ms/frame\n",
                    p.baseline_run * 1e-6, p.baseline_wait * 1e-6, run * 1e-6, wait * 1e-6);
        p.affinity_confirmed = BbAndroidCpu::PlacementImproved(p.baseline_run, p.baseline_wait,
                                                               run, wait);
        if (!p.affinity_confirmed) {
            RestoreSpiderManAffinity(p, "no gain at comparable load");
        }
    } else if (contended || !p.affinity_confirmed) {
        RestoreSpiderManAffinity(p, contended ? "run-queue contention" : "trial ended");
    }
}

u64 NowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
}

/// libandroid's symbols, once. Without APerformanceHint (API < 33) the hints stay off; the thermal
/// readout needs only AThermal (API 30).
void LoadApi() {
    State& s = S();
    s.enabled = !EnvOff("BB_ADPF");
    if (!s.enabled) {
        return;
    }
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) {
        s.enabled = false;
        return;
    }
    const auto sym = [&](const char* name) { return dlsym(lib, name); };
    Api& a = s.api;
    a.get_manager = reinterpret_cast<decltype(a.get_manager)>(sym("APerformanceHint_getManager"));
    a.create_session =
        reinterpret_cast<decltype(a.create_session)>(sym("APerformanceHint_createSession"));
    a.update_target = reinterpret_cast<decltype(a.update_target)>(
        sym("APerformanceHint_updateTargetWorkDuration"));
    a.report_actual = reinterpret_cast<decltype(a.report_actual)>(
        sym("APerformanceHint_reportActualWorkDuration"));
    a.close_session =
        reinterpret_cast<decltype(a.close_session)>(sym("APerformanceHint_closeSession"));
    a.set_threads = reinterpret_cast<decltype(a.set_threads)>(sym("APerformanceHint_setThreads"));
    a.set_prefer_power_efficiency = reinterpret_cast<decltype(a.set_prefer_power_efficiency)>(
        sym("APerformanceHint_setPreferPowerEfficiency"));
    a.thermal_acquire =
        reinterpret_cast<decltype(a.thermal_acquire)>(sym("AThermal_acquireManager"));
    a.thermal_status =
        reinterpret_cast<decltype(a.thermal_status)>(sym("AThermal_getCurrentThermalStatus"));
    a.thermal_headroom =
        reinterpret_cast<decltype(a.thermal_headroom)>(sym("AThermal_getThermalHeadroom"));
    s.dlopen_done.store(true, std::memory_order_release);
}

void Init() {
    std::call_once(S().once, LoadApi);
}

bool HintsAvailable(const Api& a) {
    return a.get_manager && a.create_session && a.update_target && a.report_actual &&
           a.close_session;
}

i64 TargetNs() {
    const unsigned limit = EmulatorSettings.GetFrameLimit();
    return 1000000000ll / (limit ? limit : std::max(BbDisplayRefreshHz(),60u));
}

// schedstat reports runnable delay but cannot distinguish voluntary
// handoffs from preemption. Read counters at the reporting cadence only.
void ReadThreadSwitches(Probe& p, const char* role) {
    char path[96];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", p.tid);
    auto* file = std::fopen(path, "r");
    if (!file) {
        p.switches_valid = false;
        return;
    }
    char line[256];
    unsigned long long voluntary = 0, forced = 0;
    bool v = false, f = false;
    while (std::fgets(line, sizeof(line), file)) {
        if (line[0] == 'v' && std::sscanf(line, "voluntary_ctxt_switches: %llu", &voluntary) == 1) v = true;
        if (line[0] == 'n' && std::sscanf(line, "nonvoluntary_ctxt_switches: %llu", &forced) == 1) f = true;
    }
    std::fclose(file);
    if (role && v && f && p.switches_valid && p.window_frames &&
        voluntary >= p.voluntary && forced >= p.forced) {
        std::printf("Spider-Man switches %s: voluntary/frame=%.2f involuntary/frame=%.2f\n",
                    role, double(voluntary - p.voluntary) / p.window_frames,
                    double(forced - p.forced) / p.window_frames);
    }
    p.switches_valid = v && f;
    p.voluntary = voluntary;
    p.forced = forced;
}

void OpenProbe(Probe& p, int tid) {
    p.tid = tid;
    ReadThreadSwitches(p, nullptr);
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    p.fd = open(path, O_RDONLY | O_CLOEXEC);
    p.valid = false;
}

/// The thread's running and run-queue waiting times, ns.
bool Sample(Probe& p, u64& run_ns, u64& wait_ns) {
    if (p.tid < 0) {
        return false;
    }
    if (p.fd >= 0) {
        char buf[96];
        const ssize_t n = pread(p.fd, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = 0;
            char* end = nullptr;
            run_ns = std::strtoull(buf, &end, 10);
            wait_ns = std::strtoull(end, &end, 10);
            p.slices = std::strtoull(end, nullptr, 10);
            return true;
        }
        close(p.fd);
        p.fd = -1;
        p.valid = false;
    }
    // CPU-time clock of the thread: the clock id the kernel gives (~tid << 3 | SCHED | PERTHREAD).
    timespec ts;
    const clockid_t clock = clockid_t((~static_cast<unsigned>(p.tid)) << 3) | 6;
    if (clock_gettime(clock, &ts) == 0) {
        run_ns = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
        wait_ns = 0;
        return true;
    }
    p.tid = -1;
    return false;
}

/// The session with every thread known now (State::lock held): made, or its threads replaced.
void EnsureSession() {
    State& s = S();
    if (s.failed || !s.enabled || s.tids.empty()) {
        return;
    }
    const u64 now = NowNs();
    if (!s.session) {
        if (now < s.next_attempt_ns) {
            return;
        }
        s.next_attempt_ns = now + 5000000000ull;
        ++s.attempts;
        s.target_ns = TargetNs();
        const char* why = nullptr;
        if (!HintsAvailable(s.api)) {
            why = "no APerformanceHint in libandroid.so (Android below 13)";
            s.attempts = 99;
        } else {
            if (!s.manager) {
                s.manager = s.api.get_manager();
            }
            if (!s.manager) {
                why = "APerformanceHint_getManager returned null";
            } else if (!(s.session = s.api.create_session(s.manager, s.tids.data(), s.tids.size(),
                                                           s.target_ns))) {
                why = "APerformanceHint_createSession returned null";
            }
        }
        if (!s.session) {
            if (s.attempts >= 3) {
                s.failed = true;
                std::printf("ADPF: off (%s)\n", why);
            }
            return;
        }
        s.session_threads = s.tids.size();
        if (s.api.set_prefer_power_efficiency) {
            s.api.set_prefer_power_efficiency(s.session, false);
        }
        std::printf("ADPF: session with %zu threads, target %.1f ms\n", s.session_threads,
                    double(s.target_ns) / 1e6);
        return;
    }
    // A thread joined later: replace the session's threads (API 34), else make the session again.
    if (s.tids.size() == s.session_threads) {
        return;
    }
    if (s.api.set_threads) {
        if (s.api.set_threads(s.session, s.tids.data(), s.tids.size()) != 0) {
            std::printf("ADPF: APerformanceHint_setThreads failed with %zu threads\n",
                        s.tids.size());
            return;
        }
    } else {
        HintSession* fresh = s.api.create_session(s.manager, s.tids.data(), s.tids.size(),
                                                  s.target_ns);
        if (!fresh) {
            std::printf("ADPF: the session could not be made again with %zu threads\n",
                        s.tids.size());
            return;
        }
        s.api.close_session(s.session);
        s.session = fresh;
        if (s.api.set_prefer_power_efficiency) {
            s.api.set_prefer_power_efficiency(s.session, false);
        }
    }
    s.session_threads = s.tids.size();
    std::printf("ADPF: session with %zu threads, target %.1f ms\n", s.session_threads,
                double(s.target_ns) / 1e6);
}

void Add(std::int32_t tid) {
    State& s = S();
    if (std::find(s.tids.begin(), s.tids.end(), tid) == s.tids.end() && s.tids.size() < 8) {
        s.tids.push_back(tid);
        s.dirty.store(true, std::memory_order_release);
    }
}

// ---- Thermal ----
const char* ThermalName(int status) {
    static const char* const names[] = {"none", "light", "moderate", "severe",
                                        "critical", "emergency", "shutdown"};
    return status >= 0 && status < 7 ? names[status] : "unknown";
}

void ThermalLoop() {
    State& s = S();
    pthread_setname_np(pthread_self(), "bb:Thermal");
    ThermalManager* manager = s.api.thermal_acquire();
    if (!manager) {
        std::printf("Thermal: off (AThermal_acquireManager returned null)\n");
        return;
    }
    int last = -2;
    while (true) {
        const int status = s.api.thermal_status(manager);
        if (status != last) {
            last = status;
            // The headroom (API 31): 1.0 is where the device starts to throttle; NaN: unknown.
            const float headroom = s.api.thermal_headroom ? s.api.thermal_headroom(manager, 0)
                                                          : NAN;
            if (std::isfinite(headroom)) {
                std::printf("Thermal: status %s (%d), headroom %.2f\n", ThermalName(status), status,
                            double(headroom));
            } else {
                std::printf("Thermal: status %s (%d), headroom unknown\n", ThermalName(status),
                            status);
            }
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }
}

void StartThermal() {
    State& s = S();
    static std::once_flag started;
    std::call_once(started, [&] {
        if (!s.enabled || EnvOff("BB_THERMAL_LOG")) {
            return;
        }
        if (!s.api.thermal_acquire || !s.api.thermal_status) {
            std::printf("Thermal: off (no AThermal in libandroid.so)\n");
            return;
        }
        std::thread(ThermalLoop).detach();
    });
}
} // namespace

void RegisterMainThread() {
    Init();
    State& s = S();
    if (!s.enabled) {
        return;
    }
    {
        std::scoped_lock lk{s.lock};
        if (!s.have_main) {
            s.have_main = true;
            const int tid = int(gettid());
            Add(tid);
            OpenProbe(s.main_probe, tid);
        }
    }
    StartThermal();
}

void NoteThreadName(const char* name) {
    if (!name) {
        return;
    }
    // Cheap rejection before anything is loaded: only these names matter.
    const bool gpu = !std::strncmp(name, "shadPS4:GpuComm", 15);
    const bool draw = !std::strcmp(name, "bb:DrawRec");
    const bool scan = !std::strcmp(name, "bb:DrawScan");
    const bool prep = !std::strncmp(name, "bb:DrawPrep", 11);
    const bool copy = !std::strncmp(name, "bb:Copy", 7);
    const bool recorder = !std::strncmp(name, "bb:VkRecorder", 13);
    const bool readback = !std::strcmp(name, "bb:Readback");
    const bool spider_render = !std::strcmp(name, "Render Thread");
    const bool match = readback || gpu || draw || scan || prep || copy || recorder || spider_render ||
                       !std::strncmp(name, "GXRender", 8);
    if (!match) {
        return;
    }
    const bool spider = BbSettings::Get().spider_man;
    if ((spider && (scan || prep)) || (!spider && spider_render) ||
        (copy && (!spider || !ReserveRenderCores()))) {
        return;
    }
    Init();
    State& s = S();
    if (!s.enabled) {
        return;
    }
    const int tid = int(gettid());
    std::scoped_lock lk{s.lock};
    if (readback) {
        if (spider) s.readback_tid = tid;
        return;
    }
    if (copy) {
        if (std::ranges::find(s.copy_tids, tid) == s.copy_tids.end()) {
            s.copy_tids.push_back(tid);
        }
        return;
    }
    if (gpu) {
        if (!s.have_gpu) {
            s.have_gpu = true;
            Add(tid);
            OpenProbe(s.gpu_probe, tid);
            if (spider) {
                PrepareSpiderManAffinity(s.gpu_probe);
            }
        }
    } else if (draw || scan) {
        if (!s.have_draw) {
            s.have_draw = true;
            Add(tid);
            if (spider) {
                OpenProbe(s.draw_probe, tid);
            }
        }
    } else if (prep) {
        if(s.preparers<2){++s.preparers;Add(tid);}
    } else if (recorder) {
        if (s.recorders < 2) { // the first two workers
            s.recorder_tids[s.recorders] = tid;
            ++s.recorders;
            Add(tid);
        }
    } else if (!s.have_render) {
        s.have_render = true;
        Add(tid);
        if (spider_render) {
            OpenProbe(s.render_probe, tid);
        }
    }
}

void FrameSubmitted() {
    State& s = S();
    const bool spider = BbSettings::Get().spider_man;
    if (!s.dlopen_done.load(std::memory_order_acquire) || !s.enabled || (s.failed && !spider)) {
        return;
    }
    std::scoped_lock lk{s.lock};
    const u64 now = NowNs();
    if (!s.session || s.dirty.exchange(false, std::memory_order_acquire)) {
        EnsureSession();
        if (!s.session && !spider) {
            return;
        }
    }
    const u64 interval = s.last_frame_ns ? now - s.last_frame_ns : 0;
    s.last_frame_ns = now;
    const bool valid_interval = interval >= 500000ull && interval <= 1000000000ull;
    // The thread times at this frame, whether or not it is reported (the next frame's baseline).
    u64 work = 0;
    bool measured = false;
    using namespace BbAndroidCpu;
    RenderLoad frame{};
    unsigned placement_samples = 0;
    const std::array<Probe*, RenderRoleCount> samples{
        &s.main_probe, &s.gpu_probe, &s.render_probe, &s.draw_probe,
    };
    for (unsigned role = 0; role < samples.size(); ++role) {
        auto* p = samples[role];
        u64 run, wait;
        if (!Sample(*p, run, wait)) {
            continue;
        }
        if (p->valid && valid_interval && run >= p->last_run && wait >= p->last_wait) {
            const u64 run_delta = run - p->last_run;
            const u64 wait_delta = wait - p->last_wait;
            work = std::max(work, run_delta + wait_delta);
            if (spider) {
                p->window_run += run_delta;
                p->window_wait += wait_delta;
                if (p->slices >= p->last_slices) p->window_slices += p->slices - p->last_slices;
                p->worst_queue = std::max(p->worst_queue, wait_delta);
                p->queue_over_10 += wait_delta > 10'000'000;
                ++p->window_frames;
                if (role == Command && !FixedSpiderProfile()) {
                    CheckSpiderManAffinity(*p, run_delta, wait_delta);
                }
                if (p->fd >= 0) {
                    frame.cpu[role] = {run_delta, wait_delta};
                    ++placement_samples;
                }
            }
            measured = true;
        }
        p->last_run = run;
        p->last_wait = wait;
        p->last_slices = p->slices;
        p->valid = true;
    }
    if (spider) {
        frame.frame_ns = placement_samples == samples.size() ? interval : 0;
        if (FixedSpiderProfile()) {
            MaintainFixedPlacement(s);
        } else {
            CheckDrawPlacement(s, frame);
        }
        // Compare the same submission interval across roles, instead of
        // attributing four independent queue maxima to the longest frame.
        const auto delta = [](u64& previous, u64 value) {
            const auto old = std::exchange(previous, value);
            return value >= old ? value - old : value;
        };
        const auto draws = delta(s.slow_draws, BbStats::draws.load(std::memory_order_relaxed));
        const auto dispatches = delta(s.slow_dispatches, BbStats::dispatches.load(std::memory_order_relaxed));
        const auto bytes = delta(s.slow_bytes, BbStats::image_upload_bytes.load(std::memory_order_relaxed));
        const auto fences = delta(s.previous_fences, BbStats::spider_guest_fence_wait_ns.load(std::memory_order_relaxed));
        if (valid_interval && frame.frame_ns > s.slowest.frame_ns && s.next_cpu_report) {
            s.slowest = frame;
            s.slowest.draws = draws;
            s.slowest.dispatches = dispatches;
            s.slowest.upload_bytes = bytes;
            s.peak_fences = fences;
        }
        if (s.next_cpu_report == 0) {
            s.next_cpu_report = now + 5000000000ull;
        } else if (now >= s.next_cpu_report) {
            if (s.slowest.frame_ns) {
                const auto& t = s.slowest;
                std::printf("Spider-Man slowest submission %.2f ms draws=%llu dispatches=%llu "
                            "upload=%.2f MiB fence=%.2f ms CPU/runqueue Main %.2f/%.2f "
                            "Render %.2f/%.2f GpuComm %.2f/%.2f DrawRec %.2f/%.2f ms\n",
                    t.frame_ns * 1e-6, static_cast<unsigned long long>(t.draws),
                    static_cast<unsigned long long>(t.dispatches), t.upload_bytes / 1048576.,
                    s.peak_fences * 1e-6, t.cpu[Main].run * 1e-6, t.cpu[Main].wait * 1e-6,
                    t.cpu[GuestRender].run * 1e-6, t.cpu[GuestRender].wait * 1e-6,
                    t.cpu[Command].run * 1e-6, t.cpu[Command].wait * 1e-6,
                    t.cpu[Recorder].run * 1e-6, t.cpu[Recorder].wait * 1e-6);
                s.slowest = {};
            }
            for (auto* p : {&s.render_probe, &s.draw_probe, &s.gpu_probe, &s.main_probe}) {
                if (p->fd < 0 || !p->window_frames) continue;
                const char* role_name = p == &s.render_probe ? "Render" : p == &s.draw_probe ? "DrawRec" :
                                        p == &s.gpu_probe ? "GpuComm" : "Main";
                ReadThreadSwitches(*p, role_name);
                std::printf("Spider-Man runqueue %s: nice=%d slices/frame=%.2f "
                            "wait/slice=%.3f ms max/frame=%.3f ms over10=%llu/%llu\n",
                            role_name, getpriority(PRIO_PROCESS, p->tid),
                            double(p->window_slices) / p->window_frames,
                            p->window_slices ? p->window_wait * 1e-6 / p->window_slices : 0.,
                            p->worst_queue * 1e-6, (unsigned long long)p->queue_over_10,
                            (unsigned long long)p->window_frames);
                p->window_slices = p->worst_queue = p->queue_over_10 = 0;
            }
            const auto report = [](const char* name, Probe& p) {
                if (p.window_frames == 0) {
                    return;
                }
                const double to_ms = 1e-6 / p.window_frames;
                std::printf(" %s %.2f/%.2f;", name, p.window_run * to_ms, p.window_wait * to_ms);
                p.window_run = p.window_wait = p.window_frames = 0;
            };
            std::printf("Spider-Man CPU by thread (running/run-queue ms per frame):");
            report("main", s.main_probe);
            report("guest render", s.render_probe);
            report("GPU command", s.gpu_probe);
            report("draw", s.draw_probe);
            std::printf("\n");
            std::printf("Spider-Man CPU placement sample: last CPUs main %d, guest render %d, "
                        "GPU command %d, draw %d\n", LastCpu(s.main_probe.tid),
                        LastCpu(s.render_probe.tid), LastCpu(s.gpu_probe.tid),
                        LastCpu(s.draw_probe.tid));
            if (runtime_spider_sync_window) runtime_spider_sync_window();
            const auto contended = BbStats::spider_cp_contended_yields.exchange(
                0, std::memory_order_relaxed);
            const auto parks = BbStats::spider_cp_event_parks.exchange(0, std::memory_order_relaxed);
            if (contended || parks) {
                std::printf("Spider-Man GPU command backoff: %llu contended yields, "
                            "%llu event waits\n", static_cast<unsigned long long>(contended),
                            static_cast<unsigned long long>(parks));
            }
            s.next_cpu_report = now + 5000000000ull;
        }
    }
    if (!s.session) {
        return;
    }
    // The target follows the frame limit (a change of it is passed on at once).
    const i64 target = TargetNs();
    if (target != s.target_ns) {
        s.target_ns = target;
        s.api.update_target(s.session, target);
    }
    // Not a frame of play: the first, a pause or a load (over a second), a doubled flip.
    if (!measured || !valid_interval || work == 0) {
        return;
    }
    work = std::min(work, interval);
    s.api.report_actual(s.session, i64(work));
}
} // namespace BbAdpf

extern "C" void bbgpu_adpf_register_main(void) {
    BbAdpf::RegisterMainThread();
}

extern "C" void bbgpu_adpf_thread_named(const char* name) {
    BbAdpf::NoteThreadName(name);
}
