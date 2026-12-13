// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "elden_compute_trace.h"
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
    Id depth_extent{}, depth_ops{};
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
struct Probe {
    Wide tick{}, draw{}, present{}, present_target{}, frame{}, sparse{}, sparse_target{};
    int draw_result{1}, present_result{1}, sparse_result{1};
};
inline Probe before_bind;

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
    // A device loss can leave old marker bytes in coherent memory. Select
    // the oldest accepted, unconfirmed tick independently of marker visibility.
    Span Pending(Wide known, Wide submitted) const {
        if (known >= submitted) return {};
        const Id oldest = count >= History ? count - History + 1 : 1;
        Id first = oldest;
        while (first <= count && items[first % History].tick <= known) ++first;
        if (first > count || items[first % History].tick > submitted) return {};
        const auto tick = items[first % History].tick;
        Id last = first;
        while (last < count && items[(last + 1) % History].tick == tick) ++last;
        return {first, last, tick == known + 1 && (first != oldest || oldest == 1)};
    }
    bool InFlight(Span span, Wide known, Wide submitted) const {
        return span.bounded && span.first && span.first <= span.last && span.last <= count &&
               items[span.first % History].tick > known &&
               items[span.last % History].tick <= submitted;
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
    struct Region { Wide start, size, allocation, offset; };
    std::array<Region, 16> ranges{};
    Wide tick{}, bytes{};
    Id count{}, invalid{};
    void Add(Wide base, Wide limit, Wide offset, Wide length,
             Wide allocation = 0, Wide memory_offset = 0) {
        if (!length || offset >= limit || length > limit - offset) ++invalid;
        if (count < ranges.size()) ranges[count] = {base + offset, length, allocation, memory_offset};
        ++count;
        bytes += length;
    }
    static Wide Shared(Wide a, Wide n, Wide b, Wide m) {
        if (b < a) return Shared(b, m, a, n);
        return b - a >= n ? 0 : std::min(n - (b - a), m);
    }
    void Describe(Id id, Id slot, Wide addr, Wide bytes) const {
        for (Id i = 0; i < count && i < ranges.size(); ++i) {
            const auto& r = ranges[i];
            if (const auto n = Shared(addr, bytes, r.start, r.size))
                std::printf("ER81 #%u slot=%u range=%u offset_in_access=%llu bytes=%llu\n",
                            id, slot, i, std::max(addr, r.start) - addr, n);
        }
    }
    void ReportBacking() const {
        for (Id i = 0; i < count && i < ranges.size(); ++i) {
            const auto& a = ranges[i];
            Id token = i, guest_alias = 0, backing_alias = 0;
            for (Id k = 0; k < i; ++k) {
                const auto& b = ranges[k];
                if (Shared(a.start, a.size, b.start, b.size)) guest_alias |= 1u << k;
                if (!a.allocation || a.allocation != b.allocation) continue;
                token = std::min(token, k);
                if (Shared(a.offset, a.size, b.offset, b.size)) backing_alias |= 1u << k;
            }
            std::printf("ER81 range=%u alloc=%u memory_offset=%llu virtual_overlap=%x backing_overlap=%x\n",
                        i, a.allocation ? token + 1 : 0, a.offset, guest_alias, backing_alias);
        }
    }
    bool Intersects(Wide address, Wide size) const {
        if (!size) return false;
        for (Id i = 0; i < count && i < ranges.size(); ++i) {
            const Wide a = ranges[i].start, n = ranges[i].size;
            if (n && (a <= address ? address - a < n : a - address < size)) return true;
        }
        return false;
    }
};
inline BindSnapshot latest;
inline std::atomic<Wide> depth_orders{}, depth_tick{};
inline std::atomic<Wide> input_hits{}, input_tick{}, input_size{};
inline Wide atlas_total{};
inline Wide first_atlas_tick{};
inline std::mutex gate;
inline Journal journal;
inline ComputeTrace::History compute;
// A successful counter read can coexist with missing marker writes on loss.
// Keep the candidate tick separate from the pending-only ER81 statistics.
inline ComputeTrace::History shadow_inputs;
inline thread_local ComputeTrace::Sample inputs;
inline thread_local bool collecting_inputs{};

struct Coverage {
    Id expected{}, sampled{}, ranges{}, omitted{}, invalid{}, shortened{}, hits{}, details{};
    void Scan(const ComputeTrace::History& h, const Journal& j, const BindSnapshot& binds,
              Wide tick, Id oldest, const char* category) {
        const auto n = std::min<Id>(h.cursor, h.items.size());
        for (Id i = 0; i < n; ++i) {
            const auto& s = h.items[(h.cursor - 1 - i) % h.items.size()];
            if (!s.id || s.id < oldest) break;
            const auto& e = j.items[s.id % History];
            if (e.tick != tick) continue;
            ++sampled;
            ranges += s.Size();
            omitted += s.count - s.Size();
            for (Id k = 0; k < s.Size(); ++k) {
                const auto& b = s.ranges[k];
                const bool hit = tick == binds.tick && b.guest && binds.Intersects(b.guest, b.bytes);
                const bool cut = b.bytes < b.requested;
                invalid += b.Invalid();
                shortened += cut;
                hits += hit;
                if (!hit && !cut && !b.Invalid()) continue;
                ++details;
                if (details > 12 || (details > 6 && !cut && !b.Invalid())) continue;
                std::printf("ER82 #%u %s %s hash=%llx slot=%u %c guest=%llx requested=%llu "
                            "bytes=%llu offset=%llu capacity=%llu sparse=%u invalid=%u\n",
                            s.id, category, e.kind, e.a, b.slot, b.write ? 'W' : 'R',
                            b.guest, b.requested, b.bytes, b.offset, b.capacity,
                            unsigned(hit), unsigned(b.Invalid()));
                if (hit) binds.Describe(s.id, b.slot, b.guest, b.bytes);
            }
        }
        std::printf("ER82 tick=%llu %s sampled=%u/%u ranges=%u omitted=%u invalid=%u "
                    "shortened=%u sparse_checked=%u sparse_hits=%u\n", tick, category, sampled,
                    expected, ranges, omitted, invalid, shortened, unsigned(tick == binds.tick), hits);
    }
};

inline void AuditTick(const Journal& j, const BindSnapshot& binds, Wide tick, Wide observed,
                      Wide submitted, const void* memory) {
    if (!tick || tick > submitted) return;
    const Id oldest = j.count >= History ? j.count - History + 1 : 1;
    Coverage transfers{}, shadows{};
    Id first{}, last{}, end{}, missing{}, written{}, first_missing{}, after_gap{};
    for (Id i = oldest; i <= j.count; ++i) {
        const auto& e = j.items[i % History];
        if (e.tick != tick || !e.kind) continue;
        if (!first) first = i;
        last = i;
        if (!std::strcmp(e.kind, "copy") || !std::strcmp(e.kind, "dispatch")) ++transfers.expected;
        if (e.atlas_size) ++shadows.expected;
        if (!std::strcmp(e.kind, "submit-end")) end = i;
    }
    if (!first) {
        std::printf("ER82 tick=%llu history_unavailable\n", tick);
        return;
    }
    const Id start = j.marks >= Slots ? j.marks - Slots + 1 : 1;
    // Bit 0 refers to the previous tick. Only compare end markers still retained
    // in both rings, never treat an overwritten slot as a missing write.
    Id prior_checked{}, prior_visible{};
    bool end_visible = false;
    for (Id m = start; memory && m <= j.marks; ++m) {
        const Id slot = m % Slots;
        const Id id = j.ends[slot];
        if (id < oldest || id > j.count) continue;
        const auto& item = j.items[id % History];
        if (item.tick > tick || tick - item.tick > 8) continue;
        Id value{};
        std::memcpy(&value, static_cast<const unsigned char*>(memory) + slot * sizeof(Id), sizeof(Id));
        if (item.tick < tick) {
            if (item.kind && !std::strcmp(item.kind, "submit-end")) {
                const Id bit = 1u << (tick - item.tick - 1);
                prior_checked |= bit;
                if (value == m) prior_visible |= bit;
            }
            continue;
        }
        if (value == m) {
            ++written;
            if (id == end) end_visible = true;
            if (first_missing) ++after_gap;
        } else {
            if (!first_missing) first_missing = id;
            ++missing;
        }
    }
    std::printf("ER82 tick=%llu timeline_reached=%u commands=%u..%u partial_start=%u "
                "mapped=%u visible=%u missing=%u first_missing_end=%u later_visible=%u "
                "submit_end=%u submit_visible=%u prior_checked=%x prior_visible=%x\n", tick, unsigned(tick <= observed), first, last,
                unsigned(first == oldest && oldest != 1), unsigned(memory != nullptr), written,
                missing, first_missing, after_gap, end, unsigned(end_visible), prior_checked, prior_visible);
    transfers.Scan(compute, j, binds, tick, oldest, "copy_compute");
    shadows.Scan(shadow_inputs, j, binds, tick, oldest, "shadow_inputs");
}

inline const void* mapped{};
inline Id stride = 8;
inline bool amd = false;
inline bool Active(const Scheduler& s) {
    return owner.load(std::memory_order_acquire) == &s;
}
// Compare small direct D16 draws against earlier occurrences whose draw
// boundary AND submit-end were visible. No new GPU commands or waits.
struct DepthCase {
    Wide tick{}, vs{}, image{}, bytes{};
    Id id{}, extent{}, ops{}, flags{}, layers{}, first{}, instances{}, epoch{};
    int x{}, y{};
    Id w{}, h{}, before{}, after{};
    ComputeTrace::Sample mesh{}, descriptors{};
    bool Matches(const DepthCase& b) const {
        return vs == b.vs && extent == b.extent && instances == b.instances &&
               (flags & 1u) == (b.flags & 1u);
    }
    void Print(const char* label) const {
        std::printf("ER83 %s #%u tick=%llu vs=%llx extent=%ux%u image=%llx+%llu layers=%u "
                    "scissor=%d,%d,%u,%u ops=%u flags=%x first=%u instances=%u epoch=%u "
                    "copy_before=%u copy_after=%u mesh=%u descriptors=%u null=%u\n",
                    label, id, tick, vs, extent >> 16, extent & 65535, image, bytes, layers,
                    x, y, w, h, ops, flags, first, instances, epoch, before, after,
                    mesh.count, descriptors.count, descriptors.nulls);
        for (const auto* sample : {&mesh, &descriptors}) {
            for (Id k = 0; k < sample->Size(); ++k) {
                const auto& r = sample->ranges[k];
                std::printf("ER83 #%u %s slot=%u %c guest=%llx requested=%llu bound=%llu "
                            "offset=%llu capacity=%llu invalid=%u stride=%u\n",
                            id, sample == &mesh ? "input" : "resource", r.slot,
                            r.write ? 'W' : 'R', r.guest, r.requested, r.bytes, r.offset,
                            r.capacity, unsigned(r.Invalid()), r.stride);
            }
        }
    }
};

inline thread_local ComputeTrace::Sample direct_resources;
inline thread_local bool collect_resources{};
struct DepthControls {
    std::array<DepthCase, 256> records{};
    Id cursor{}, last_period{};
    void Add(const DepthCase& source, const Journal& j) {
        auto& item = records[cursor++ % records.size()];
        item = source;
        item.id = j.count;
        const auto& e = j.items[j.count % History];
        item.tick = e.tick;
        item.vs = e.a;
        item.extent = e.depth_extent;
        item.ops = e.depth_ops;
        item.instances = e.y;
    }
    // Only inspect the marker slots for still retained commands, and in
    // normal operation only for ticks the host has already seen complete.
    void Report(const Journal& j, const void* data, Wide known, Wide submitted,
                Span window, bool loss) {
        if (!cursor || (!loss && cursor == last_period)) return;
        if (!loss) last_period = cursor;
        const Id oldest = j.count >= History ? j.count - History + 1 : 1;
        const auto retained = std::min<Id>(cursor, records.size());
        const auto get = [&](Id i) -> const DepthCase& {
            return records[(cursor - 1 - i) % records.size()];
        };
        const auto bracket = [&](Id id, Wide tick) {
            if (id <= oldest || id >= j.count) return false;
            const auto& a = j.items[(id - 1) % History];
            const auto& b = j.items[(id + 1) % History];
            return a.kind && b.kind && a.tick == b.tick && a.tick == tick &&
                   !std::strcmp(a.kind, "copy") && !std::strcmp(b.kind, "copy") &&
                   b.x == 1 && b.y == 4096;
        };
        const DepthCase* focus{};
        for (Id i = 0; i < retained; ++i) {
            const auto& r = get(i);
            if (r.id < oldest) break;
            if (r.tick > submitted || (!loss && r.tick > known)) continue;
            if (!focus) focus = &r;
            if (!loss && bracket(r.id, r.tick)) {
                focus = &r;
                break;
            }
            if (loss && window.bounded && r.id >= window.first && r.id <= window.last) {
                focus = &r;
                break;
            }
        }
        if (!focus) {
            std::printf("ER83 no eligible retained draw total=%u\n", cursor);
            return;
        }
        const auto describe = [&](const DepthCase& r, const char* label) {
            auto detail = r;
            const auto copy_size = [&](Id id) -> Id {
                if (id < oldest || id > j.count) return 0;
                const auto& e = j.items[id % History];
                return e.kind && !std::strcmp(e.kind, "copy") && e.tick == r.tick ? e.y : 0;
            };
            detail.before = copy_size(r.id - 1);
            detail.after = copy_size(r.id + 1);
            detail.Print(label);
        };
        const bool inside = loss && window.bounded && focus->id >= window.first && focus->id <= window.last;
        describe(*focus, inside ? "marker-window" : loss ? "nearby-only" : "periodic");
        Id matches{}, checked{}, visible{}, missing{}, same_state{}, same_sequence{};
        Id best{};
        const DepthCase* reference{};
        Id m = j.marks;
        const auto visible_at = [&](Id seq) {
            Id value{};
            std::memcpy(&value, static_cast<const unsigned char*>(data) +
                        (seq % Slots) * sizeof(Id), sizeof(Id));
            return value == seq;
        };
        Wide end_tick{};
        bool end_visible{};
        for (Id i = 0; i < retained; ++i) {
            const auto& r = get(i);
            if (r.id < oldest) break;
            if (r.tick > known || r.tick > submitted || (loss && r.tick >= focus->tick) ||
                !focus->Matches(r)) continue;
            ++matches;
            if (!data) continue;
            while (m && j.marks - m < Slots && j.ends[m % Slots] > r.id) {
                const auto& e = j.items[j.ends[m % Slots] % History];
                if (e.tick <= known && e.tick <= submitted && e.kind &&
                    !std::strcmp(e.kind, "submit-end")) {
                    end_tick = e.tick;
                    end_visible = visible_at(m);
                }
                --m;
            }
            if (!m || j.marks - m >= Slots || j.ends[m % Slots] != r.id ||
                end_tick != r.tick) continue;
            ++checked;
            if (!end_visible || !visible_at(m)) { ++missing; continue; }
            ++visible;
            const bool same = r.flags == focus->flags && r.ops == focus->ops &&
                              r.x == focus->x && r.y == focus->y && r.w == focus->w &&
                              r.h == focus->h && r.layers == focus->layers;
            same_state += same;
            const bool sequence = bracket(r.id, r.tick);
            same_sequence += sequence;
            const Id score = (same ? 2u : 0u) + unsigned(sequence);
            if (!reference || score > best) {
                reference = &r;
                best = score;
            }
        }
        std::printf("ER83 comparison vs=%llx inside=%u matched=%u checked=%u both_visible=%u "
                    "missing=%u same_state=%u copy_draw_copy4k=%u total_recorded=%u\n",
                    focus->vs, unsigned(inside), matches, checked, visible, missing,
                    same_state, same_sequence, cursor);
        if (reference && reference != focus) describe(*reference, "visible-control");
    }
};
inline DepthControls controls;
inline void PeriodicDepth(Wide known) {
    std::lock_guard lock{gate};
    controls.Report(journal, mapped, known, accepted.load(), {}, false);
}

inline void Note(Entry e, const ComputeTrace::Sample* sample = nullptr,
                 const DepthCase* depth_case = nullptr) {
    std::lock_guard lock{gate};
    if (e.atlas_size && ++atlas_total == 1) first_atlas_tick = e.tick;
    journal.Add(e);
    if (depth_case) controls.Add(*depth_case, journal);
    if (sample) (e.atlas_size ? shadow_inputs : compute).Add(journal.count, *sample);
}
void Boundary(Scheduler& s, bool force = false);
inline void Report(Wide known) {
    std::lock_guard lock{gate};
    const auto& j = journal;
    const auto seen = j.Observe(mapped);
    const auto span = j.Window(seen);
    const auto& probe = before_bind;
    const auto submitted = accepted.load();
    const Wide observed = probe.draw_result == 0 ? std::max(known, probe.draw) : known;
    const auto pending_span = j.Pending(observed, submitted);
    const bool in_flight = j.InFlight(span, observed, submitted);
    std::printf("ER79 D16 store dependencies=%llu latest_tick=%llu\n",
                depth_orders.load(), depth_tick.load());
    std::printf("ER78 prebind tick=%llu draw=%llu rc=%d present=%llu/%llu rc=%d frame=%llu sparse=%llu/%llu rc=%d\n",
                probe.tick, probe.draw, probe.draw_result, probe.present, probe.present_target,
                probe.present_result, probe.frame, probe.sparse, probe.sparse_target, probe.sparse_result);
    std::printf("ER78 timeline=%llu accepted=%llu marker_in_flight=%u pending=%u..%u complete_start=%u\n",
                observed, submitted, unsigned(in_flight), pending_span.first, pending_span.last,
                unsigned(pending_span.bounded));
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
    const Wide marker_tick = span.bounded && span.first && span.first <= span.last
                                 ? j.items[span.first % History].tick : 0;
    const std::array<Wide, 4> candidates{marker_tick, latest.tick, submitted,
                                       pending_span.first ? j.items[pending_span.first % History].tick : 0};
    for (Id i = 0; i < candidates.size(); ++i) {
        if (std::find(candidates.begin(), candidates.begin() + i, candidates[i]) ==
            candidates.begin() + i)
            AuditTick(j, latest, candidates[i], observed, submitted, mapped);
    }
    controls.Report(j, mapped, observed, submitted, span, true);
    latest.ReportBacking();
    compute.Report(j, latest, oldest, span.bounded ? span.first : pending_span.first,
                   submitted, observed);
    const auto print = [&](Id i) {
        const auto& e = j.items[i % History];
        std::printf("ER74 #%u tick=%llu %s a=%llx b=%llx dims=%u,%u,%u arg=%llx\n",
                    i, e.tick, e.kind, e.a, e.b, e.x, e.y, e.z, e.arg);
        if (e.depth_extent)
            std::printf("ER79 #%u D16 %ux%u clear=%u store=%u\n", i, e.depth_extent >> 16,
                        e.depth_extent & 65535u, e.depth_ops & 1u, e.depth_ops >> 1);
    };
    // Count only the retained portion of the draw journal. A marker can be stale.
    AtlasCounts atlas{};
    Id completed{}, pending{}, recorded{}, marked{}, image_hits{}, index_hits{};
    const Id marked_end = seen ? j.ends[seen % Slots] : 0;
    for (Id i = oldest; i <= j.count; ++i) {
        const auto& e = j.items[i % History];
        if (!e.kind || std::strncmp(e.kind, "atlas-", 6) != 0) continue;
        atlas.Add(i, e.tick, observed, submitted);
        if (i <= marked_end) ++marked;
        if (e.tick <= observed) completed = i;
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
    // Keep the raw marker as evidence even when the timeline has advanced.
    if (span.bounded && !in_flight && span.first <= span.last && span.first) {
        std::printf("ER78 marker_outside_pending ticks=%llu..%llu\n",
                    j.items[span.first % History].tick, j.items[span.last % History].tick);
    }
    if (pending_span.first) {
        const auto& first = j.items[pending_span.first % History];
        Id draws{}, copies{}, dispatches{}, shadows{};
        for (Id i = pending_span.first; i <= pending_span.last; ++i) {
            const auto& e = j.items[i % History];
            if (!e.kind) continue;
            if (e.atlas_size) ++shadows;
            if (e.atlas_size || std::strstr(e.kind, "draw")) ++draws;
            if (std::strstr(e.kind, "dispatch")) ++dispatches;
            if (std::strcmp(e.kind, "copy") == 0) ++copies;
        }
        std::printf("ER78 pending_tick=%llu draws=%u atlas=%u dispatches=%u copies=%u\n",
                    first.tick, draws, shadows, dispatches, copies);
    }
    const auto dump = [&](Id lo, Id hi) {
        if (!lo || lo > hi) return;
        for (Id i = lo; i <= hi; ++i) {
            if (i - lo < 24 || hi - i < 8) print(i);
            else if (i - lo == 24) std::printf("ER74 omitted=%u\n", hi - lo + 1 - 32);
        }
    };
    if (!in_flight && marker_tick && marker_tick <= submitted) {
        std::printf("ER82 raw marker context only, outside pending window\n");
        dump(span.first, span.last);
    }
    if (in_flight) {
        dump(std::max(oldest, span.first > 3 ? span.first - 3 : 1u),
             std::min(j.count, span.last + 3));
        if (pending_span.first && j.items[pending_span.first % History].tick !=
                                      j.items[span.first % History].tick)
            dump(pending_span.first, pending_span.last);
    } else {
        dump(pending_span.first, pending_span.last);
        if (!pending_span.first) {
            std::printf("ER78 no retained pending draw commands; recording context only\n");
            Id lo = oldest;
            while (lo <= j.count && j.items[lo % History].tick <= observed) ++lo;
            dump(lo, std::min(j.count, lo + 7));
        }
    }
    std::fflush(stdout);
}
} // namespace Trail
} // namespace Vulkan
