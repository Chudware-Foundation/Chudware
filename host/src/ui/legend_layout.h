// Where the value label of a result goes when the colour legend is in its way. Plain numbers, no
// ImGui, so host/tests/test_legend_layout.cpp can check it.
#pragma once

#include <algorithm>
#include <cmath>

namespace ui {

struct LayoutBox {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    bool overlaps(const LayoutBox& o) const { return x0 < o.x1 && o.x0 < x1 && y0 < o.y1 && o.y0 < y1; }
};

// `want` moved as little as possible so that it lies inside `bounds` and clear of `avoid`, and, when
// there is a choice, clear of `point` (the marked spot) too. With no room beside `avoid` it is only
// kept inside `bounds`.
inline LayoutBox placeClear(const LayoutBox& want, const LayoutBox& bounds, const LayoutBox& avoid,
                            const LayoutBox& point) {
    const float w = want.x1 - want.x0, h = want.y1 - want.y0;
    const auto at = [&](float x, float y) {
        x = std::max(bounds.x0, std::min(x, bounds.x1 - w));
        y = std::max(bounds.y0, std::min(y, bounds.y1 - h));
        return LayoutBox{x, y, x + w, y + h};
    };
    const LayoutBox inside = at(want.x0, want.y0);
    if (!inside.overlaps(avoid)) return inside;
    const LayoutBox beside[] = {at(avoid.x0 - w, want.y0), at(avoid.x1, want.y0),
                                at(want.x0, avoid.y0 - h), at(want.x0, avoid.y1)};
    const LayoutBox* best = nullptr;
    float bestCost = 0.0f;
    for (const LayoutBox& box : beside) {
        if (box.overlaps(avoid)) continue;
        const float cost = std::fabs(box.x0 - want.x0) + std::fabs(box.y0 - want.y0) +
                           (box.overlaps(point) ? 1e6f : 0.0f);
        if (!best || cost < bestCost) { best = &box; bestCost = cost; }
    }
    return best ? *best : inside;
}

}  // namespace ui
