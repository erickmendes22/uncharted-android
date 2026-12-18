// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <type_traits>

// One recording front (ownership is transferred only after a drain), one
// Vulkan consumer. No bounded-ring backpressure while the consumer needs the
// owner for a page fault. Detached lists belong exclusively to their reader.
namespace EldenCpu {
template<class Block>
class RecordQueue {
    template<bool Signals>
    struct alignas(64) Lane {
        std::atomic<Block*> head{};
        // Single writer, single reader. Reader detaches the entire list.
        void Push(Block* first, Block* last) noexcept {
            auto* old = head.load(std::memory_order_relaxed);
            do { last->queue_next = old; }
            while (!head.compare_exchange_weak(old, first,
                                               Signals ? std::memory_order_seq_cst : std::memory_order_release,
                                               std::memory_order_relaxed));
        }
        Block* Take() noexcept {
            return head.exchange(nullptr, Signals ? std::memory_order_seq_cst : std::memory_order_acquire);
        }
    };
    Lane<true> ready;
    Lane<false> recycled;
    alignas(64) std::atomic<std::uint32_t> event{0};
    std::atomic<bool> closing{};
    // Bits 0..30 count submissions still executing, bit 31 arms the idle wake.
    static constexpr std::uint32_t waiter = 1u << 31;
    alignas(64) std::atomic<std::uint32_t> pending{};
    std::atomic<std::uint64_t> finished_bytes{};
    alignas(64) std::uint64_t sent_bytes{};
    Block* spare = nullptr;

    static void Release(Block* p) noexcept {
        while (p) { auto* next = p->queue_next; delete p; p = next; }
    }
public:
    ~RecordQueue() { Release(spare); Release(recycled.Take()); Release(ready.Take()); }
    bool Busy() const noexcept { return pending.load(std::memory_order_acquire) & ~waiter; }
    bool Queued() const noexcept { return ready.head.load(std::memory_order_acquire) != nullptr; }
    bool Sleeping() const noexcept { return event.load(std::memory_order_relaxed) == 2; }
    std::uint32_t Count() const noexcept { return pending.load(std::memory_order_acquire) & ~waiter; }
    std::uint64_t Bytes() const noexcept { return sent_bytes - finished_bytes.load(std::memory_order_acquire); }

    std::unique_ptr<Block> Acquire() {
        if (!spare) spare = recycled.Take();
        if (!spare) return std::make_unique_for_overwrite<Block>();
        auto* p = spare;
        spare = p->queue_next;
        p->queue_next = nullptr;
        return std::unique_ptr<Block>(p);
    }

    bool Wake() noexcept {
        if (!event.load(std::memory_order_seq_cst)) return false;
        const auto state = event.exchange(0, std::memory_order_seq_cst);
        if (state == 2) event.notify_one();
        return state == 2;
    }
    template<class List>
    bool Publish(List& full, std::unique_ptr<Block>& current) {
        std::unique_ptr<Block> next;
        if (!current->Empty()) next = Acquire();
        Block *first = nullptr, *last = nullptr;
        std::uint32_t count = 0;
        const auto append = [&](std::unique_ptr<Block> item) {
            auto* p = item.release();
            sent_bytes += p->Size();
            if (!last) last = p;
            p->queue_next = first;
            first = p;
            ++count;
        };
        for (auto& p : full) append(std::move(p));
        full.clear();
        if (next) append(std::exchange(current, std::move(next)));
        if (!count) return false;
        pending.fetch_add(count, std::memory_order_relaxed);
        ready.Push(first, last);
        // Both ready-list RMWs and the event handshake share the same
        // sequentially consistent order. If Wake sees the unarmed state,
        // the reader's recheck after arming observes this publication.
        return Wake();
    }
    void Drain() noexcept {
        if (!Busy()) return;
        auto v = pending.fetch_or(waiter, std::memory_order_acq_rel) | waiter;
        while (v & ~waiter) {
            pending.wait(v, std::memory_order_acquire);
            v = pending.load(std::memory_order_acquire);
        }
        pending.store(0, std::memory_order_release);
    }
    void Close() noexcept {
        closing.store(true, std::memory_order_seq_cst);
        Wake();
    }
    template<class Execute, class Handoff = std::nullptr_t>
    void Run(Execute execute, Handoff handoff = nullptr) {
        for (;;) {
            Block* head = ready.Take();
            if (!head) {
                event.store(1, std::memory_order_seq_cst);
                head = ready.Take();
                if (!head) {
                    // Close may follow a final Publish between Take and this load.
                    // Once closed, the front cannot append more work.
                    if (closing.load(std::memory_order_seq_cst)) {
                        if (!Queued()) return;
                        event.store(0, std::memory_order_release);
                        continue;
                    }
                    if constexpr (!std::is_same_v<Handoff, std::nullptr_t>) handoff(event);
                    std::uint32_t armed = 1;
                    if (event.compare_exchange_strong(armed, 2, std::memory_order_acq_rel))
                        event.wait(2, std::memory_order_acquire);
                    continue;
                }
                event.store(0, std::memory_order_release);
            }
            Block* fifo = nullptr;
            auto* tail = head;
            while (head) {
                auto* next = head->queue_next;
                head->queue_next = fifo;
                fifo = head;
                head = next;
            }
            std::uint32_t count = 0;
            std::uint64_t bytes = 0;
            for (auto* p = fifo; p; p = p->queue_next) {
                bytes += p->Size();
                execute(*p);
                ++count;
            }
            recycled.Push(fifo, tail);
            finished_bytes.fetch_add(bytes, std::memory_order_relaxed);
            if (pending.fetch_sub(count, std::memory_order_acq_rel) == (waiter | count))
                pending.notify_one();
        }
    }
};
} // namespace EldenCpu
