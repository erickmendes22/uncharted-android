// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <vulkan/vulkan.h>

namespace Vulkan::Loss {
using Word = unsigned long long;
struct Event {
    const char* op;
    VkFence fence;
    int result;
    Word ready, signal, us;
    int image;
};
struct Message {
    Word at;
    unsigned severity, type;
    int id;
    char text[384];
};
inline thread_local bool utils_enabled{};
inline std::atomic<bool> active{};
inline std::atomic<unsigned> dropped{};
inline std::mutex gate;
inline std::array<Event, 64> events{};
inline std::array<Message, 8> errors{}, warnings{};
inline Word count{}, error_count{}, warning_count{};
inline int messenger = -1;

// Never hold gate across a Vulkan call. Submit success is acceptance only.
inline void Note(const char* op, VkFence fence, int rc, Word ready = 0, Word signal = 0,
                 int image = -1) {
    if (!active.load(std::memory_order_relaxed)) return;
    std::lock_guard lock{gate};
    using namespace std::chrono;
    const auto now = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    events[count++ % events.size()] = {op, fence, rc, ready, signal, Word(now), image};
}

inline VkBool32 Capture(unsigned severity, unsigned type, int id, const char* text) {
    std::unique_lock lock{gate, std::try_to_lock};
    if (!lock) {
        ++dropped;
        return VK_FALSE;
    }
    const bool error = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    auto& buffer = error ? errors : warnings;
    auto& n = error ? error_count : warning_count;
    // Preserve the first message and the seven most recent of each severity.
    const auto slot = n ? 1 + (n - 1) % (buffer.size() - 1) : 0;
    ++n;
    auto& m = buffer[slot];
    m = {count, severity, type, id, {}};
    if (text) {
        for (unsigned i = 0; i + 1 < sizeof(m.text) && text[i]; ++i)
            m.text[i] = static_cast<unsigned char>(text[i]) < 32 ? ' ' : text[i];
    }
    return VK_FALSE;
}

inline void Report() {
    if (!active.load()) return;
    // Snapshot only. No log I/O or Vulkan calls under the recording lock.
    std::unique_lock lock{gate};
    const auto history = events;
    const auto saved_errors = errors;
    const auto saved_warnings = warnings;
    const Word total = count, ne = error_count, nw = warning_count;
    const unsigned skipped = dropped.load();
    lock.unlock();
    const auto log = [](const auto& buffer, Word n) {
        for (Word i = 0; i < buffer.size() && i < n; ++i) {
            const Word k = i && n > buffer.size() ? n - buffer.size() + i : i;
            const auto& m = buffer[k ? 1 + (k - 1) % (buffer.size() - 1) : 0];
            std::printf("ER80 Vulkan after=%llu severity=%x type=%x id=%d %s\n",
                        m.at, m.severity, m.type, m.id, m.text);
        }
    };
    std::printf("ER80 messenger=%d errors=%llu warnings=%llu dropped=%u events=%llu\n",
                messenger, ne, nw, skipped, total);
    log(saved_errors, ne);
    log(saved_warnings, nw);
    // Use report-local IDs. Do not export raw handles or poll a lost device.
    std::array<VkFence, history.size()> ids{};
    const Word last = total ? history[(total - 1) % history.size()].us : 0;
    for (Word i = total > history.size() ? total - history.size() : 0; i < total; ++i) {
        const auto& e = history[i % history.size()];
        unsigned token = 0;
        if (e.fence) {
            while (ids[token] && ids[token] != e.fence) ++token;
            ids[token++] = e.fence;
        }
        std::printf("ER80 #%llu age_us=%llu %s f=%u rc=%d ready=%llu signal=%llu image=%d\n",
                    i + 1, last - e.us, e.op, token, e.result, e.ready, e.signal, e.image);
    }
    std::fflush(stdout);
}
} // namespace Vulkan::Loss
