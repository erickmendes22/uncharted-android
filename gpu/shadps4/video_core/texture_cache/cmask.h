// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include "common/types.h"

namespace VideoCore {

// As in shadPS4, a fully fast-cleared surface reads as zero. Otherwise
// broadcast the GCN color-expanded state for the surface's sample count.
constexpr std::optional<u32> CmaskReadValue(u32 samples, bool fully_cleared) {
    if (fully_cleared) {
        return 0;
    }
    switch (samples) {
    case 1:
    case 8:
        return 0xffffffff;
    case 2:
        return 0xdddddddd;
    case 4:
        return 0xeeeeeeee;
    default:
        return std::nullopt;
    }
}

static_assert(CmaskReadValue(1, true) == 0);
static_assert(CmaskReadValue(1, false) == 0xffffffff);
static_assert(CmaskReadValue(2, false) == 0xdddddddd);
static_assert(CmaskReadValue(4, false) == 0xeeeeeeee);
static_assert(CmaskReadValue(8, false) == 0xffffffff);
static_assert(!CmaskReadValue(16, false));

} // namespace VideoCore
