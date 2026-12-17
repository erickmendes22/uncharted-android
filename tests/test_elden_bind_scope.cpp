// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the renderer memo with opaque pipeline handles. No device or shaders needed.
#include "video_core/renderer_vulkan/elden_draw_work.h"
#include <cassert>
#include <cstdio>
#include <iostream>
#include <vector>

int main(int argc, char**) {
    using Vulkan::EldenWork::GraphicsBindMemo;
    std::vector<std::uint64_t> handles;
    if (argc == 2) {
        std::uint64_t id;
        while (std::cin >> id) handles.push_back(id);
    } else {
        handles = {3, 11, 27};
    }
    assert(handles.size() > 1);
    for (const auto handle : handles) {
        GraphicsBindMemo<std::uint64_t> memo;
        assert(memo.ShouldBind(handle, true));
        assert(!memo.ShouldBind(handle, true));
        // A neutral callback in the same rendering scope has no graphics side effect.
        assert(!memo.ShouldBind(handle, true));
        // EndRendering or direct access must invalidate, even for an identical handle.
        memo.Invalidate();
        assert(memo.ShouldBind(handle, true));
        assert(memo.ShouldBind(handle ^ 1, true));
        assert(memo.ShouldBind(handle, true));
        assert(memo.ShouldBind(handle, false));
        assert(memo.ShouldBind(handle, true));
    }
    std::printf("PASS graphics scope checks for %zu handles\n", handles.size());
}
