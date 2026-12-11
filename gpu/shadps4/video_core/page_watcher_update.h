// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/assert.h"
#include "common/types.h"
#include "core/address_space.h"

namespace VideoCore::PageWatchers {

// Shared by PageManager and its differential gate. Keep one byte per 4 KiB
// page; counters and permissions are unchanged from the original tracker.
struct State {
    u8 num_write_watchers : 7;
    u8 num_read_watchers : 1;

    Core::MemoryPermission WritePerm() const noexcept {
        return num_write_watchers == 0 ? Core::MemoryPermission::Write
                                       : Core::MemoryPermission::None;
    }
    Core::MemoryPermission ReadPerm() const noexcept {
        return num_read_watchers == 0 ? Core::MemoryPermission::Read
                                      : Core::MemoryPermission::None;
    }
    Core::MemoryPermission Perms() const noexcept { return ReadPerm() | WritePerm(); }

    template <s32 delta, bool is_read>
    u8 AddDelta() {
        if constexpr (is_read) {
            if constexpr (delta == 1) {
                return ++num_read_watchers;
            } else if (delta == -1) {
                ASSERT_MSG(num_read_watchers > 0, "Not enough watchers");
                return --num_read_watchers;
            } else {
                return num_read_watchers;
            }
        } else {
            if constexpr (delta == 1) {
                return ++num_write_watchers;
            } else if (delta == -1) {
                ASSERT_MSG(num_write_watchers > 0, "Not enough watchers");
                return --num_write_watchers;
            } else {
                return num_write_watchers;
            }
        }
    }
};
static_assert(sizeof(State) == 1);

// Caller holds the original PageManager lock for the entire region. Visit only
// selected runs to change counters. A gap matters only while an OS protection
// change is pending: homogeneous permissions let us coalesce across it, and the
// first different permission ends that pending range. The rest of that gap can
// then be skipped. No watcher, protection range, ordering or lock is relaxed.
// States is indexable so the gate can count actual state visits without adding
// counters or branches to production.
template <bool track, bool is_read, class Mask, class States, class Protect>
void UpdateFragmented(size_t base_page, const Mask& mask, States& states, Protect&& protect) {
    constexpr u64 PageBytes = 4096;
    auto perms = Core::MemoryPermission::None;
    u64 range_begin = 0, range_bytes = 0, potential_bytes = 0;
    size_t previous_end = 0;
    const auto release_pending = [&] {
        if (range_bytes) {
            protect(range_begin * PageBytes, range_bytes, perms);
            range_bytes = potential_bytes = 0;
        }
    };
    for (const auto& [begin, end] : mask) {
        if (range_bytes && begin > previous_end) {
            bool same = true;
            for (size_t page = previous_end; page < begin; ++page) {
                if (states[base_page + page].Perms() != perms) {
                    same = false;
                    break;
                }
            }
            if (same) {
                potential_bytes += (begin - previous_end) * PageBytes;
            } else {
                release_pending();
            }
        }
        for (size_t page = begin; page < end; ++page) {
            auto& state = states[base_page + page];
            const u8 count = state.template AddDelta<track ? 1 : -1, is_read>();
            const auto next = state.Perms();
            if (next != perms) {
                release_pending();
                perms = next;
            } else if (range_bytes) {
                potential_bytes += PageBytes;
            }
            if ((count == 0 && !track) || (count == 1 && track)) {
                if (!range_bytes) {
                    range_begin = base_page + page;
                    potential_bytes = PageBytes;
                }
                range_bytes = potential_bytes;
            }
        }
        previous_end = end;
    }
    release_pending();
}

} // namespace VideoCore::PageWatchers
