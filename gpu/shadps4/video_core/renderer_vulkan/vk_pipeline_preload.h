// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan {

// A failed cache entry may already have resolved some stages. They must not
// become inputs to the next entry, whose key can omit those stages entirely.
// Keep the context (registers, worker and keys) intact; these are the fields
// mutated by LoadPipelineStage, owned only for one preload attempt.
template <typename Selection>
class ScopedPreloadSelection {
public:
    explicit ScopedPreloadSelection(Selection& selection_) : selection{selection_} {
        Clear();
    }
    ~ScopedPreloadSelection() { Clear(); }

    ScopedPreloadSelection(const ScopedPreloadSelection&) = delete;
    ScopedPreloadSelection& operator=(const ScopedPreloadSelection&) = delete;

private:
    void Clear() {
        selection.infos.fill(nullptr);
        selection.modules.fill(nullptr);
        selection.runtime_infos = {};
        selection.fetch_shader.reset();
    }

    Selection& selection;
};

} // namespace Vulkan
