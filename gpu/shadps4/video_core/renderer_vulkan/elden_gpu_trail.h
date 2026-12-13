// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace Vulkan {
class Scheduler;
namespace Trail {
using Id = std::uint32_t;
using Wide = unsigned long long;
constexpr Id Slots = 8192;
constexpr Id History = 32768;
constexpr Id Bytes = Slots * sizeof(Id);
struct Entry {
    const char* kind;
    Wide a, b, arg, tick;
    Id x, y, z;
};
struct AtlasCounts {
    Id confirmed{}, pending{}, recorded{}, last{};
    void Add(Id id, Wide tick, Wide completed, Wide submitted) {
        if (tick <= completed) ++confirmed;
        else if (tick <= submitted) ++pending;
        else ++recorded;
        last = id;
    }
};
struct Span {
    Id first, last;
    bool bounded;
};
struct Journal {
    std::array<Entry, History> items{};
    std::array<Id, Slots> ends{};
    Id count{}, marks{}, sealed{};
    void Add(Entry e) { items[++count % History] = e; }
    Id Seal(bool force, Id stride) {
        if (count == sealed || (!force && count - sealed < stride)) return 0;
        sealed = count;
        ends[++marks % Slots] = count;
        return marks;
    }
    // Ignore stale slots after a wrap. The GPU writes distinct locations
    // so one late marker cannot erase evidence of a later boundary.
    Id Observe(const void* mapped) const {
        if (!mapped) return 0;
        for (Id i = marks; i && marks - i < Slots; --i) {
            Id value{};
            std::memcpy(&value, static_cast<const unsigned char*>(mapped) +
                        (i % Slots) * sizeof(Id), sizeof(Id));
            if (value == i) return i;
        }
        return 0;
    }
    Span Window(Id seen) const {
        const Id oldest = count >= History ? count - History + 1 : 1;
        const Id start = seen ? ends[seen % Slots] + 1 : oldest;
        const Id end = seen && seen < marks ? ends[(seen + 1) % Slots] : count;
        return {std::max(start, oldest), end, seen && seen < marks && start >= oldest};
    }
};
inline std::atomic_flag reporting = ATOMIC_FLAG_INIT;
inline bool FirstReporter() { return !reporting.test_and_set(std::memory_order_acq_rel); }
inline std::atomic<Scheduler*> owner{};
inline std::atomic<Wide> accepted{}, attempted{};
inline std::atomic<Wide> sparse_tick{}, sparse_bytes{}, sparse_issued{};
inline std::atomic<Wide> prior_signal{}, prior_completed{}, prior_draw{};
inline std::atomic<Wide> first_address{}, first_length{}, batches{};
inline std::mutex gate;
inline Journal journal;
inline const void* mapped{};
inline Id stride = 8;
inline bool amd = false;
inline bool Active(const Scheduler& s) {
    return owner.load(std::memory_order_acquire) == &s;
}
inline void Note(Entry e) {
    std::lock_guard lock{gate};
    journal.Add(e);
}
void Boundary(Scheduler& s, bool force = false);
inline void Report(Wide known) {
    std::lock_guard lock{gate};
    const auto& j = journal;
    const auto seen = j.Observe(mapped);
    const auto span = j.Window(seen);
    std::printf("ER74 draw ticks confirmed=%llu accepted=%llu attempted=%llu sparse_attempt=%llu sparse_queued=%llu bytes=%llu\n",
                known, accepted.load(), attempted.load(), sparse_issued.load(),
                sparse_tick.load(), sparse_bytes.load());
    std::printf("ER75 sparse batches=%llu prior_draw=%llu prior_tick=%llu observed=%llu first=%llx size=%llu\n",
                batches.load(), prior_draw.load(),
                prior_signal.load(), prior_completed.load(), first_address.load(), first_length.load());
    std::printf("ER74 GPU marker (best effort)=%u recorded=%u commands=%u interval=%u..%u bounded=%u\n",
                seen, j.marks, j.count, span.first, span.last, unsigned(span.bounded));
    const Id oldest = j.count >= History ? j.count - History + 1 : 1;
    const auto print = [&](Id i) {
        const auto& e = j.items[i % History];
        std::printf("ER74 #%u tick=%llu %s a=%llx b=%llx dims=%u,%u,%u arg=%llx\n",
                    i, e.tick, e.kind, e.a, e.b, e.x, e.y, e.z, e.arg);
    };
    // Count only the retained portion of the draw journal. A marker can be stale.
    const auto submitted = accepted.load();
    AtlasCounts atlas{};
    for (Id i = oldest; i <= j.count; ++i) {
        const auto& e = j.items[i % History];
        if (!e.kind || std::strncmp(e.kind, "atlas-", 6) != 0) continue;
        atlas.Add(i, e.tick, known, submitted);
    }
    std::printf("ER75 D16-4096 history=%u..%u confirmed=%u submitted_pending=%u unsubmitted=%u last=%u\n",
                oldest, j.count, atlas.confirmed, atlas.pending, atlas.recorded, atlas.last);
    if (atlas.last) print(atlas.last);
    Id lo = std::max(oldest, span.first > 3 ? span.first - 3 : 1u);
    Id hi = std::min(j.count, span.last + 3);
    if (!span.bounded) {
        // A lost device may not preserve mapped bytes. Fall back to the
        // oldest unconfirmed submission, never to unrelated recent records.
        lo = oldest;
        while (lo <= j.count && j.items[lo % History].tick <= known) ++lo;
        hi = std::min(j.count, lo + 31);
    }
    for (Id i = lo; i <= hi; ++i) {
        if (i - lo < 24 || hi - i < 8) print(i);
        else if (i - lo == 24) std::printf("ER74 omitted=%u\n", hi - lo + 1 - 32);
    }
    std::fflush(stdout);
}
} // namespace Trail
} // namespace Vulkan
