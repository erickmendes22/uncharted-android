// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdlib>
#include <string_view>
#include <cstddef>

namespace Vulkan::EldenShadow {
// VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT and VIEWPORT_WITH_COUNT must agree
// even when every rectangle is empty (VUID-vkCmdDrawIndexed-scissorCount-03418).
template<class Rect, std::size_t Capacity, class Command>
inline void MaskViewports(Command cmd, unsigned count) {
    constexpr std::array<Rect, Capacity> empty{};
    cmd.setScissorWithCount(count, empty.data());
}

enum class Action { Normal, Omit, Discard };
constexpr unsigned ParseMode(std::string_view value) {
    return value == "14" ? 14u : 9u;
}
inline unsigned Mode() {
    static const unsigned mode = [] {
        const char* value = std::getenv("BB_ELDEN_SHADOW_MODE");
        return ParseMode(value ? value : "");
    }();
    return mode;
}
constexpr Action Select(unsigned mode, bool d16, unsigned width, unsigned height,
                        unsigned vs, unsigned ps, bool indexed, bool indirect,
                        unsigned count, unsigned instances) {
    if (!d16 || width != 4096 || height != 4096) return Action::Normal;
    if (mode == 14)
        return vs == 0x6698e929 && ps == 0xb28edf25 ? Action::Discard : Action::Normal;
    if (mode != 9) return Action::Normal;
    if (!indexed && !indirect && count == 3 && instances == 1 &&
        vs == 0xdc8cd6bd && ps == 0x9b4c8ae2) return Action::Normal;
    if (!ps) return vs == 0x05e95f5f ? Action::Omit : Action::Normal;
    if (ps == 0x4e76b84d || (vs == 0x004e11d3 && ps == 0xb927fe9c)) return Action::Normal;
    return Action::Omit;
}
template<class Cmd, class Emit>
inline void Execute(Cmd cmd, Action action, bool discard, Emit emit) {
    if (action == Action::Omit) return;
    const bool toggle = action == Action::Discard && !discard;
    if (toggle) cmd.setRasterizerDiscardEnable(true);
    emit();
    if (toggle) cmd.setRasterizerDiscardEnable(false);
}
} // namespace Vulkan::EldenShadow
