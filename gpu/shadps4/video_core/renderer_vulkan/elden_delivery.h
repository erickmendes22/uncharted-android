// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace EldenDelivery {
// Single owner issues labels. The acquire reads of both completion
// counters must include every prior recorder label and private host read.
constexpr bool CanPublish(bool enabled, bool submit_pending, std::uint64_t host_done,
                          std::uint64_t host_issued, std::uint64_t signals_done,
                          std::uint64_t previous) {
    return enabled && !submit_pending && host_done == host_issued && signals_done == previous;
}
constexpr bool KeepGraphics(bool candidate, bool deferred, bool replay, unsigned colors,
                            unsigned width, unsigned height) {
    return candidate && deferred && !replay && colors >= 3 && width == 1280 && height == 720;
}
}
