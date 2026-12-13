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
    Wide atlas_base{}, atlas_size{}, index_base{}, index_size{};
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
struct BindSnapshot {
    struct Region { Wide start, size; };
    std::array<Region, 16> ranges{};
    Wide tick{}, bytes{};
    Id count{}, invalid{};
    void Add(Wide base, Wide limit, Wide offset, Wide length) {
        if (!length || offset >= limit || length > limit - offset) ++invalid;
        if (count < ranges.size()) ranges[count] = {base + offset, length};
        ++count;
        bytes += length;
    }
    bool Intersects(Wide address, Wide size) const {
        if (!size) return false;
        for (Id i = 0; i < count && i < ranges.size(); ++i) {
            const auto [a, n] = ranges[i];
            if (n && (a <= address ? address - a < n : a - address < size)) return true;
        }
        return false;
    }
};
inline BindSnapshot latest;
inline std::atomic<Wide> input_hits{}, input_tick{}, input_size{};
inline Wide atlas_total{};
inline Wide first_atlas_tick{};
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
    if (e.atlas_size && ++atlas_total == 1) first_atlas_tick = e.tick;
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
    std::printf("ER77 input conflicts=%llu last_tick=%llu write_bytes=%llu\n",
                input_hits.load(), input_tick.load(), input_size.load());
    std::printf("ER76 binds tick=%llu queued=%llu bytes=%llu ranges=%u truncated=%u invalid=%u\n",
                latest.tick, sparse_tick.load(), latest.bytes, latest.count,
                unsigned(latest.count > latest.ranges.size()), latest.invalid);
    for (Id i = 0; i < latest.count && i < latest.ranges.size(); ++i)
        std::printf("ER76 range %u base=%llx bytes=%llu\n", i, latest.ranges[i].start, latest.ranges[i].size);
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
    Id completed{}, pending{}, recorded{}, marked{}, image_hits{}, index_hits{};
    const Id marked_end = seen ? j.ends[seen % Slots] : 0;
    for (Id i = oldest; i <= j.count; ++i) {
        const auto& e = j.items[i % History];
        if (!e.kind || std::strncmp(e.kind, "atlas-", 6) != 0) continue;
        atlas.Add(i, e.tick, known, submitted);
        if (i <= marked_end) ++marked;
        if (e.tick <= known) completed = i;
        else if (e.tick <= submitted) {
            if (!pending) pending = i;
        } else if (!recorded) recorded = i;
        if (e.tick == latest.tick) {
            image_hits += latest.Intersects(e.atlas_base, e.atlas_size);
            index_hits += latest.Intersects(e.index_base, e.index_size);
        }
    }
    std::printf("ER76 D16-4096 history=%u..%u confirmed=%u submitted_pending=%u unsubmitted=%u last=%u\n",
                oldest, j.count, atlas.confirmed, atlas.pending, atlas.recorded, atlas.last);
    std::printf("ER76 atlas total=%llu first_tick=%llu marked_in_history=%u same_tick_image_hits=%u direct_index_hits=%u\n",
                atlas_total, first_atlas_tick, marked, image_hits, index_hits);
    for (Id id : {completed, pending, recorded}) {
        if (!id) continue;
        const auto& e = j.items[id % History];
        print(id);
        std::printf("ER76 #%u depth=%llx+%llu direct_index=%llx+%llu\n",
                    id, e.atlas_base, e.atlas_size, e.index_base, e.index_size);
    }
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
