// Append-only host-call registry. The writer owns registration and veneer allocation;
// dispatch and signal diagnostics only read fully published, immutable entries.
#pragma once

#include "guest_cpu.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>

namespace GuestHost {

struct Function {
    const void* fn{};
    const char* name{};
    GuestAbi abi{};
    bool register_args{};
    uintptr_t veneer{};
};

template<size_t Capacity, size_t ChunkSize = 256>
class Registry {
    static_assert(Capacity > 0 && Capacity <= std::numeric_limits<uint32_t>::max());
    static_assert(ChunkSize > 0 && (ChunkSize & (ChunkSize - 1)) == 0);
    struct Chunk {
        std::array<Function, ChunkSize> entries{};
    };
    static_assert(std::atomic<Chunk*>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static constexpr size_t NumChunks = (Capacity + ChunkSize - 1) / ChunkSize;

public:
    Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    // Like the registry itself, entries remain alive until all users have stopped.
    ~Registry() {
        for (auto& chunk : chunks_) delete chunk.load(std::memory_order_relaxed);
    }

    uint32_t Size() const noexcept {
        return count_.load(std::memory_order_acquire);
    }

    const Function* Find(uint64_t id) const noexcept {
        if (id >= count_.load(std::memory_order_acquire)) return nullptr;
        // The release publication of count includes the chunk pointer and the complete
        // entry. Neither can change afterward; later registrations touch other entries.
        const auto* chunk = chunks_[id / ChunkSize].load(std::memory_order_relaxed);
        return &chunk->entries[id % ChunkSize];
    }

    // allocate(id) executes under the single writer mutex, at most once per new entry.
    // Returning zero fails without publishing/consuming the ID. It must not recursively
    // register. Names and functions retain their original caller-owned lifetimes.
    template<class Allocate>
    const Function* Register(const void* fn, const char* name, GuestAbi abi, Allocate&& allocate, bool register_args = false) {
        if (!fn) return nullptr;
        std::scoped_lock lock{registration_mutex_};
        const uint32_t count = count_.load(std::memory_order_relaxed);
        for (uint32_t id = 0; id < count; ++id) {
            const auto* entry = &chunks_[id / ChunkSize].load(std::memory_order_relaxed)
                                     ->entries[id % ChunkSize];
            if (entry->fn == fn && entry->abi == abi) return entry;
        }
        if (count == Capacity) return nullptr;
        auto& slot = chunks_[count / ChunkSize];
        auto* chunk = slot.load(std::memory_order_relaxed);
        if (!chunk) {
            chunk = new (std::nothrow) Chunk;
            if (!chunk) return nullptr;
            slot.store(chunk, std::memory_order_relaxed);
        }
        const uintptr_t veneer = allocate(count);
        if (!veneer) return nullptr;
        auto* entry = &chunk->entries[count % ChunkSize];
        *entry = {fn, name, abi, abi == GUEST_ABI_SYSV && register_args, veneer};
        count_.store(count + 1, std::memory_order_release);
        return entry;
    }

private:
    std::mutex registration_mutex_;
    std::array<std::atomic<Chunk*>, NumChunks> chunks_{};
    std::atomic<uint32_t> count_{};
};

} // namespace GuestHost
