// Places the text boxes of viewport callouts: each near its own marked spot, none over another box
// or over a panel. Plain numbers, no ImGui, so host/tests/test_legend_layout.cpp can check it.
#pragma once

#include <cmath>
#include <vector>

#include "legend_layout.h"

namespace ui {

struct Callout {
    float x = 0.0f, y = 0.0f;    // the marked spot
    float dirX = 1.0f, dirY = 0.0f;  // the preferred way out from it
    float width = 0.0f, height = 0.0f;
    LayoutBox box;               // the answer
    bool placed = false;         // false: no free place inside the bounds
};

// Greedy, in order: earlier callouts keep the better places. `distance` is the closest a box may
// stand to its spot. The same input always gives the same answer, and a small move of the camera
// gives a small move of the boxes unless a place is taken.
inline void placeCallouts(std::vector<Callout>& items, const LayoutBox& bounds,
                          const std::vector<LayoutBox>& avoid, float distance, float gap) {
    std::vector<LayoutBox> taken = avoid;
    for (Callout& c : items) {
        const float length = std::sqrt(c.dirX * c.dirX + c.dirY * c.dirY);
        const float ux = length > 1e-4f ? c.dirX / length : 1.0f;
        const float uy = length > 1e-4f ? c.dirY / length : 0.0f;
        float best = 1e30f;
        c.placed = false;
        for (int ring = 0; ring < 6; ++ring)
            for (int step = 0; step < 16; ++step) {
                const float turn = 0.3926991f * float((step + 1) / 2) * (step % 2 ? 1.0f : -1.0f);
                const float dx = ux * std::cos(turn) - uy * std::sin(turn);
                const float dy = ux * std::sin(turn) + uy * std::cos(turn);
                // Out along the ray until the box itself, and not only its middle, is clear.
                const float reach = distance * (1.0f + 0.8f * float(ring)) +
                                    0.5f * (std::fabs(dx) * c.width + std::fabs(dy) * c.height);
                const float mx = c.x + dx * reach, my = c.y + dy * reach;
                const LayoutBox box{mx - c.width * 0.5f, my - c.height * 0.5f,
                                    mx + c.width * 0.5f, my + c.height * 0.5f};
                if (box.x0 < bounds.x0 || box.y0 < bounds.y0 || box.x1 > bounds.x1 ||
                    box.y1 > bounds.y1)
                    continue;
                const LayoutBox wide{box.x0 - gap, box.y0 - gap, box.x1 + gap, box.y1 + gap};
                bool free = true;
                for (const LayoutBox& other : taken) free = free && !wide.overlaps(other);
                if (!free) continue;
                float cost = float(ring) + 0.35f * std::fabs(turn);
                // Keep the other marked spots in sight.
                for (const Callout& other : items)
                    if (&other != &c && other.x > wide.x0 && other.x < wide.x1 &&
                        other.y > wide.y0 && other.y < wide.y1)
                        cost += 2.0f;
                if (cost < best) {
                    best = cost;
                    c.box = box;
                    c.placed = true;
                }
            }
        if (c.placed) taken.push_back(c.box);
    }
}

}  // namespace ui
