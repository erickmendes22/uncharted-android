// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdio>

namespace Vulkan::ComputeTrace {
using U = unsigned long long;
struct Range {
    U guest, requested, offset, bytes, capacity, resource;
    unsigned slot, stride;
    bool write;
    bool Invalid() const { return !bytes || offset > capacity || bytes > capacity - offset; }
    bool Conflict(const Range& b) const {
        if (!resource || resource != b.resource || !(write || b.write) || !bytes || !b.bytes)
            return false;
        return offset <= b.offset ? b.offset - offset < bytes : offset - b.offset < b.bytes;
    }
};
struct Sample {
    std::array<Range, 16> ranges{};
    unsigned id{}, epoch{}, count{}, nulls{}, host_x{}, expected{};
    bool requested_barrier{};
    void Add(Range r) {
        if (count < ranges.size()) ranges[count] = r;
        ++count;
    }
    unsigned Size() const { return std::min<unsigned>(count, ranges.size()); }
    bool Conflicts(const Sample& other) const {
        for (unsigned a = 0; a < Size(); ++a)
            for (unsigned b = 0; b < other.Size(); ++b)
                if (ranges[a].Conflict(other.ranges[b])) return true;
        return false;
    }
};
// The recording thread collects ordinary guest buffer descriptors only.
// Ring, special and image descriptors are not covered. Never dereference a
// retained resource key or export host pointers.
inline thread_local Sample current;
struct History {
    std::array<Sample, 2048> items{};
    unsigned cursor{};
    void Add(unsigned id, const Sample& s) {
        auto& dest = items[cursor++ % items.size()];
        dest = s;
        dest.id = id;
    }
    template<class Journal, class Snapshot>
    void Report(const Journal& j, const Snapshot& binds, unsigned oldest,
                unsigned anchor, U submitted, U observed) const {
        const unsigned n = std::min<unsigned>(cursor, items.size());
        const auto at = [&](unsigned i) -> const Sample& {
            return items[(cursor - 1 - i) % items.size()];
        };
        unsigned retained{}, invalid{}, clamped{}, hits{}, pairs{}, printed{};
        for (unsigned i = 0; i < n; ++i) {
            const auto& s = at(i);
            if (s.id < oldest || !s.id) break;
            const auto& e = j.items[s.id % j.items.size()];
            if (e.tick > submitted) continue;
            const unsigned distance = s.id > anchor ? s.id - anchor : anchor - s.id;
            const bool near = anchor && distance <= 4;
            if (!near && e.tick <= observed) continue;
            if (e.tick > observed) ++retained;
            unsigned bad{}, cut{}, sparse{}, previous{};
            for (unsigned k = 0; k < s.Size(); ++k) {
                const auto& b = s.ranges[k];
                bad += b.Invalid();
                cut += b.bytes < b.requested;
                if (e.tick == binds.tick && b.guest && binds.Intersects(b.guest, b.bytes))
                    sparse |= 1u << k;
            }
            // A candidate pair, not proof of an unsynchronized access.
            // Other dependency mechanisms can exist outside this tracker.
            for (unsigned p = i + 1; p < n && p <= i + 16; ++p) {
                const auto& prior = at(p);
                if (prior.id < oldest || prior.epoch != s.epoch ||
                    j.items[prior.id % j.items.size()].tick != e.tick) break;
                if (s.Conflicts(prior)) { previous = prior.id; break; }
            }
            if (e.tick > observed) {
                invalid += bad;
                clamped += cut;
                hits += sparse != 0;
                pairs += previous != 0;
            }
            if (!near && ((!bad && !cut && !sparse && !previous) || printed >= 4)) continue;
            if (!near) ++printed;
            std::printf("ER81 #%u tick=%llu %s shader=%llx pending=%u epoch=%u needs=%u hostX=%u "
                        "normal=%u null=%u bound=%u truncated=%u invalid=%u clamp=%u sparse_mask=%x pair=%u\n",
                        s.id, e.tick, e.kind, e.a, unsigned(e.tick > observed), s.epoch,
                        unsigned(s.requested_barrier), s.host_x, s.count, s.nulls, s.expected,
                        s.count - s.Size(), bad, cut, sparse, previous);
            for (unsigned k = 0; k < s.Size(); ++k) {
                const auto& b = s.ranges[k];
                if (sparse & (1u << k)) binds.Describe(s.id, b.slot, b.guest, b.bytes);
                if (distance > 1 && !b.Invalid() && b.bytes == b.requested &&
                    !(sparse & (1u << k))) continue;
                std::printf("ER81 #%u slot=%u %c guest=%llx requested=%llu actual=%llu "
                            "offset=%llu capacity=%llu stride=%u\n", s.id, b.slot,
                            b.write ? 'W' : 'R', b.guest, b.requested, b.bytes, b.offset,
                            b.capacity, b.stride);
            }
        }
        std::printf("ER81 anchor=%u pending_examined=%u invalid=%u clamped=%u sparse_hits=%u "
                    "same_epoch_pairs=%u retained=%u\n", anchor, retained, invalid, clamped, hits,
                    pairs, n);
    }
};
} // namespace Vulkan::ComputeTrace
