// SPDX-License-Identifier: GPL-2.0-or-later
// Differential gate for production's fragmented-mask page watcher update.
// The reference is the previous PageManager loop. Compare actual counter state
// and the complete ordered Protect sequence, not a permissive final-state model.
#include "video_core/page_watcher_update.h"
#include "video_core/buffer_cache/region_definitions.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {
    std::abort();
}
} // namespace Common::Log

namespace {
constexpr std::size_t Count = VideoCore::NUM_PAGES_PER_REGION;
constexpr u64 PageBytes = VideoCore::TRACKER_BYTES_PER_PAGE;
using State = VideoCore::PageWatchers::State;
using Mask = VideoCore::RegionBits;
using Perm = Core::MemoryPermission;
struct VisitStates {
    std::array<State, Count> data{};
    std::size_t visits{};
    State& operator[](std::size_t i) { ++visits; return data.at(i); }
};
struct Call {
    u64 address, bytes;
    Perm perms;
    bool operator==(const Call&) const = default;
};

template<bool track, bool read>
void Legacy(const Mask& mask, VisitStates& states, std::vector<Call>& calls) {
    const auto first = mask.FirstRange(), last = mask.LastRange();
    if (first.first == first.second) return;
    auto perms = states[first.first].Perms();
    u64 range_begin = 0, range_bytes = 0, potential_range_bytes = 0;
    const auto release_pending = [&] {
        if (range_bytes) {
            calls.push_back({range_begin * PageBytes, range_bytes, perms});
            range_bytes = potential_range_bytes = 0;
        }
    };
    for (std::size_t page = first.first; page < last.second; ++page) {
        State& state = states[page];
        const bool update = mask.Get(page);
        const u8 new_count = update ? state.AddDelta<track ? 1 : -1, read>()
                                   : state.AddDelta<0, read>();
        if (const auto next = state.Perms(); next != perms) {
            release_pending();
            perms = next;
        } else if (range_bytes) {
            potential_range_bytes += PageBytes;
        }
        if (!update) continue;
        if ((new_count == 0 && !track) || (new_count == 1 && track)) {
            if (!range_bytes) {
                range_begin = page;
                potential_range_bytes = PageBytes;
            }
            range_bytes = potential_range_bytes;
        }
    }
    release_pending();
}

std::size_t cases;
template<bool track, bool read>
void Compare(const Mask& mask, const std::array<State, Count>& initial,
             std::size_t* old_visits = nullptr, std::size_t* new_visits = nullptr) {
    VisitStates before{initial}, after{initial};
    std::vector<Call> old_calls, new_calls;
    Legacy<track, read>(mask, before, old_calls);
    VideoCore::PageWatchers::UpdateFragmented<track, read>(
        0, mask, after, [&](u64 address, u64 bytes, Perm perms) {
            new_calls.push_back({address, bytes, perms});
        });
    assert(old_calls == new_calls);
    for (std::size_t i = 0; i < Count; ++i) {
        assert(before.data[i].num_write_watchers == after.data[i].num_write_watchers);
        assert(before.data[i].num_read_watchers == after.data[i].num_read_watchers);
        assert(before.data[i].Perms() == after.data[i].Perms());
    }
    assert(after.visits <= before.visits);
    if (old_visits) *old_visits = before.visits;
    if (new_visits) *new_visits = after.visits;
    ++cases;
}

template<bool track, bool read>
void RandomCases(std::mt19937& random) {
    for (unsigned trial = 0; trial < 3000; ++trial) {
        Mask mask;
        const unsigned density = 1u + trial % 99;
        std::array<State, Count> initial{};
        for (std::size_t page = 0; page < Count; ++page) {
            auto& state = initial[page];
            const bool selected = random() % 100 < density;
            state.num_write_watchers = random() % 5;
            state.num_read_watchers = state.num_write_watchers && random() % 3 == 0;
            if (!selected) continue;
            mask.Set(page);
            if constexpr (read) {
                state.num_write_watchers = 1 + random() % 4;
                state.num_read_watchers = !track;
            } else if constexpr (!track) {
                state.num_write_watchers = 1 + random() % 4;
                if (state.num_write_watchers == 1) state.num_read_watchers = 0;
            }
        }
        Compare<track, read>(mask, initial);
    }
}
} // namespace

int main() {
    std::mt19937 random(0x735827u);
    RandomCases<true, false>(random);
    RandomCases<false, false>(random);
    RandomCases<true, true>(random);
    RandomCases<false, true>(random);

    // Widely separated aliases already have watchers: no protection pending,
    // so inspecting every page in the holes cannot affect a single syscall.
    Mask sparse;
    sparse.Set(0); sparse.Set(Count / 2); sparse.Set(Count - 1);
    std::array<State, Count> initial{};
    for (auto& state : initial) state.num_write_watchers = 4;
    std::size_t old_visits{}, new_visits{};
    Compare<true, false>(sparse, initial, &old_visits, &new_visits);
    assert(old_visits == Count + 1 && new_visits == 3);
    std::printf("alias-mask state visits: %zu -> %zu; identical zero Protect calls\n",
                old_visits, new_visits);

    // A first conflict in each gap also bounds the pending range: skip the rest
    // without merging across the still-protected alias/GPU watcher.
    for (auto& state : initial) state.num_write_watchers = 2;
    initial[0].num_write_watchers = initial[Count / 2].num_write_watchers =
        initial[Count - 1].num_write_watchers = 1;
    Compare<false, false>(sparse, initial, &old_visits, &new_visits);
    assert(old_visits == Count + 1 && new_visits == 5);
    std::printf("conflicting-gap state visits: %zu -> %zu; identical three Protect calls\n",
                old_visits, new_visits);

    // Homogeneous gaps still must be checked to keep the original coalescing.
    initial.fill({});
    initial[0].num_write_watchers = initial[Count / 2].num_write_watchers =
        initial[Count - 1].num_write_watchers = 1;
    Compare<false, false>(sparse, initial, &old_visits, &new_visits);
    assert(new_visits == Count);
    Mask empty;
    Compare<true, false>(empty, initial);
    std::printf("PASS: %zu real-state differential cases; ordered ranges, permissions, "
                "read/write watchers and all counters identical (no timing claim)\n",cases);
}
