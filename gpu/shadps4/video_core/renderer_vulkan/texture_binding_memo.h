// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace TextureBindingMemo {

// Resolve every binding, even when identity memoization is disabled. In that
// case none of the memo's consumers can run, so avoid copying the resolved
// descriptor and reading registry generations solely to maintain that memo.
// This helper owns no image state: aliases, subresources and registrations are
// still handled by the same FindImage call, and the caller still refreshes the
// image, resolves any rebind and creates/transitions the view afterwards.
template <class Cache, class Entry, class Desc>
auto FindImage(Cache& cache, Entry& entry, Desc& desc, std::uint64_t bind_epoch,
               bool identity_memo_enabled, bool plain_binding) {
    if (!identity_memo_enabled) {
        return cache.FindImage(desc);
    }

    const auto generation = cache.RegistryGeneration();
    const auto image_id = cache.FindImage(desc);
    if (plain_binding && generation == cache.RegistryGeneration() &&
        entry.pinned != bind_epoch) {
        entry.found_generation = generation;
        entry.found_id = image_id;
        entry.found_desc = desc;
        entry.view_memo = {};
    }
    return image_id;
}

} // namespace TextureBindingMemo
