// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

namespace EldenCpu {
// Only for a complete, still unpublished LOAD pass. All of its scissors
// contribute. No clear, resolve, feedback, proxy, or layer remapping.
struct PassBounds {
    using U = std::uint32_t;
    U x0=~0u, y0=~0u, x1{}, y1{};
    bool stencil{}, sealed{}, partial{};
    bool Include(int x, int y, U w, U h, U width, U height, bool test) {
        if (x < 0 || y < 0 || !w || !h || U(x) >= width || U(y) >= height ||
            w > width-U(x) || h > height-U(y)) return false;
        x0 = std::min(x0,U(x)); y0 = std::min(y0,U(y));
        x1 = std::max(x1,U(x)+w); y1 = std::max(y1,U(y)+h);
        stencil |= test;
        return true;
    }
    void Seal(U width, U height) {
        if (x1<=x0 || y1<=y0 || x1>width || y1>height ||
            width>65535 || height>65535) return;
        x0 &= ~31u; y0 &= ~31u;
        x1 = std::min(width,(x1+31u)&~31u);
        y1 = std::min(height,(y1+31u)&~31u);
        partial = std::uint64_t(x1-x0)*(y1-y0)*4 <= std::uint64_t(width)*height*3;
        sealed = true;
    }
};
}
