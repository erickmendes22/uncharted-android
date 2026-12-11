// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <span>

#include "common/types.h"

namespace Shader {
struct Info;
}

namespace Vulkan::RingBindings {

// These records are stored in the draw packet. Their storage remains owned by
// that packet, and cursors must not outlive its consumption.
struct Binding {
    u32 index;
    u32 size;
    u64 offset;
    VAddr address;
};

struct Stage {
    const Shader::Info* info;
    const Binding* bindings;
    u32 count;
};

inline std::span<const Binding> ForStage(std::span<const Stage> stages,
                                         const Shader::Info* info) noexcept {
    for (const auto& stage : stages) {
        if (stage.info == info) {
            // Preserve the original first-matching-stage rule, even when that
            // stage has no binding for the requested index.
            return {stage.bindings, stage.count};
        }
    }
    return {};
}

inline const Binding* Find(std::span<const Stage> stages, const Shader::Info* info,
                           u32 index) noexcept {
    for (const auto& binding : ForStage(stages, info)) {
        if (binding.index == index) {
            return &binding;
        }
    }
    return nullptr;
}

// CollectRingBindings appends at most one entry per resource, in index order.
// BindBuffers consumes resources in that same order. A cursor visits each
// binding once instead of restarting the stage and binding searches per resource.
// Repeated indices return the first match; a backwards query restarts the cursor.
class Cursor {
public:
    explicit Cursor(std::span<const Binding> bindings_) noexcept : bindings{bindings_} {}

    const Binding* Find(u32 index) noexcept {
        if (index < previous) {
            position = 0;
        }
        previous = index;
        while (position < bindings.size() && bindings[position].index < index) {
            ++position;
        }
        return position < bindings.size() && bindings[position].index == index
                   ? &bindings[position]
                   : nullptr;
    }

private:
    std::span<const Binding> bindings;
    std::size_t position = 0;
    u32 previous = 0;
};

} // namespace Vulkan::RingBindings
