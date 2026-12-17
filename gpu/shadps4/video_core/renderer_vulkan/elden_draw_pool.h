// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <cstdint>

namespace EldenCpu {
// Only the scanner claims blocks. A submission returns one only at final
// destruction, after all scanner, worker, front and recorder leases expire.
template<class Draw>
class DrawPool {
    using Block=std::unique_ptr<Draw[]>;
    struct Row { std::array<Block,256> slots; unsigned count{}; };
    std::array<Row,11> rows{};
    std::size_t retained{};
    static constexpr std::size_t Budget = 12u<<20;
    std::mutex lock;
public:
    Block Acquire(std::span<const std::uint64_t> stamps) {
        auto n=stamps.size();
        if (!n) return {};
        Block out;
        if (n<=1024) {
            n=std::bit_ceil(n);
            auto& row=rows[std::countr_zero(n)];
            std::scoped_lock guard{lock};
            if (row.count) {
                out=std::move(row.slots[--row.count]);
                retained-=sizeof(Draw)*n;
            }
        }
        if (!out) out=std::make_unique<Draw[]>(n);
        for (std::size_t i=0;i<stamps.size();++i) {
            // Ready is published only after replacing the full key, all
            // active stages and the vertex-valid bit. No stale pointer is read.
            out[i].state.store(Draw::Pending,std::memory_order_relaxed);
            out[i].num_stages=0;
            out[i].vertex.valid=false;
            out[i].reg_checksum=stamps[i];
        }
        return out;
    }
    void Release(Block block, std::size_t n) {
        if (!block || !n || n>1024) return;
        n=std::bit_ceil(n);
        auto& row=rows[std::countr_zero(n)];
        std::scoped_lock guard{lock};
        if (row.count==row.slots.size() || retained+n*sizeof(Draw)>Budget) return;
        retained+=n*sizeof(Draw);
        row.slots[row.count++]=std::move(block);
    }
};
}
