// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Shader {

constexpr u64 SpiderManBc6Hash = 0x871a'c0b7;
// Use a distinct cache key when specializing relative VGPR reads.
constexpr u64 SpiderManBc6AdaptiveHash = 0xbc68'0c2e'871a'c0b7;

} // namespace Shader
