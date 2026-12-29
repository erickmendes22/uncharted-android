// SPDX-License-Identifier: GPL-2.0-or-later
#include "spider_cpu_wait.h"
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include <cassert>
#include <chrono>
#include <thread>
#include <cstring>
#include <cstdio>

struct Stream {
    SpiderCpuWait::Event event;
    std::atomic<unsigned> serial{0};
    static void handle(void* self, const u8* payload, u32 size) {
        auto& stream = *static_cast<Stream*>(self);
        unsigned index;
        assert(size == sizeof(index));
        std::memcpy(&index, payload, sizeof(index));
        assert(index == stream.serial.load() + 1);
        stream.serial.store(index, std::memory_order_release);
        stream.event.PublishAll();
    }
};

int main() {
    using namespace SpiderCpuWait;
    Stream stream;
    // Publish before registering. A stale waiter must never sleep on a fresh sequence.
    auto stale = stream.event.Observe();
    stream.event.PublishAll();
    assert(stream.event.ParkAfter(1, stale, ResultRetryNs) == EAGAIN);
    for (unsigned pass = 0; pass < 24; ++pass) {
        Vulkan::DrawPipe pipe(Stream::handle, &stream, true);
        for (unsigned j = 1; j <= 128; ++j) {
            const unsigned index = 128 * pass + j;
            if (!(j % 4)) std::this_thread::sleep_for(std::chrono::microseconds(50));
            std::memcpy(pipe.Begin(sizeof(index)), &index, sizeof(index));
            pipe.Commit(sizeof(index));
            if (j % 5 == 0) pipe.Drain();
            if (j % 3 == 0) {
                for (unsigned retry = 0;; ++retry) {
                    const auto seen = stream.event.Observe();
                    if (stream.serial.load(std::memory_order_acquire) >= index) break;
                    const auto err = stream.event.ParkAfter(index, seen, retry ? ResultRetryNs : PollNs);
                    assert(err == 0 || err == EAGAIN || err == EINTR || err == ETIMEDOUT);
                    assert(retry < 10000);
                }
            }
        }
    }
    assert(stream.serial.load() == 3072);
    std::puts("PASS 3072 packets, 24 stops, early publication and repeated wake");
}
