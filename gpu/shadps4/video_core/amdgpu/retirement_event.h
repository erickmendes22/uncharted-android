// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstdint>

namespace BbRetire {
// The command processor is the sole consumer. The sequence is a wakeup,
// never evidence of GPU completion. Revalidate the queue and signal counter
// after every wake, including wakes from unrelated schedulers.
class Event {
    std::atomic<std::uint64_t> sequence{};
public:
    void Publish() {
        sequence.fetch_add(1, std::memory_order_release);
        sequence.notify_all();
    }

    template<class Pending, class Closing, class Ready>
    bool Resume(Pending pending, Closing closing, Ready ready) {
        for (;;) {
            const auto observed = sequence.load(std::memory_order_acquire);
            if (closing() || !pending()) return false;
            if (ready()) return !closing();
            sequence.wait(observed, std::memory_order_acquire);
        }
    }
};
inline Event progress;
} // namespace BbRetire
