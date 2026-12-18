// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
namespace Common { void SetCurrentThreadName(const char*) {} }
extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
int main() {
    for (unsigned pass = 0; pass < 4; ++pass) {
        u64 sent = 0, done = 0;
        Vulkan::DrawPipe pipe([](void* state, const u8* data, u32 bytes) {
            auto& expected = *static_cast<u64*>(state);
            u64 index;
            std::memcpy(&index, data, sizeof(index));
            assert(index == expected && bytes == 8 + (expected % 31) * 8);
            ++expected;
        }, &done);
        for (unsigned burst = 0; burst < 2048; ++burst) {
            if (!(burst % 13)) std::this_thread::sleep_for(std::chrono::microseconds(90));
            for (unsigned j = 0; j <= burst % 157; ++j) {
                const u32 size = 8 + (sent % 31) * 8;
                std::memcpy(pipe.Begin(size), &sent, sizeof(sent));
                pipe.Commit(size);
                ++sent;
            }
            if (burst % 3 == 0) {
                pipe.Drain(burst % 2 ? Vulkan::DrawPipe::ReasonSubmissionEnd : Vulkan::DrawPipe::ReasonRasterizer);
                assert(done == sent);
            }
        }
        pipe.Drain();
        assert(done == sent && pipe.Idle());
    }
    std::puts("PASS draw pipe sleep, burst, wrap, drain and shutdown");
}
