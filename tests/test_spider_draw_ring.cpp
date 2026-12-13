// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include "video_core/renderer_vulkan/vk_draw_pipe.h"

struct Check {
    u32 next = 0;

    static void Handle(void* context, const u8* data, u32 size) {
        auto& state = *static_cast<Check*>(context);
        assert(Vulkan::DrawPipe::OnStageB());
        u32 index;
        std::memcpy(&index, data, sizeof(index));
        assert(index == state.next && data[size - 1] == u8(index ^ 0x67));
        ++state.next;
        if (index % 257 == 0) std::this_thread::sleep_for(std::chrono::microseconds(40));
    }
};

int main() {
    Check state{};
    Vulkan::DrawPipe pipe(Check::Handle, &state, true);
    for (u32 i = 0; i < 16000; ++i) {
        const u32 bytes = (i % 131 == 0) ? 4000000 : 9 + (i * 721) % 65536;
        auto* data = pipe.Begin(bytes);
        std::memcpy(data, &i, sizeof(i));
        data[bytes - 1] = u8(i ^ 0x67);
        pipe.Commit(bytes);
        if (i % 2048 == 0) {
            pipe.Drain();
            assert(state.next == i + 1);
        }
    }
    pipe.Drain();
    assert(state.next == 16000);
}
