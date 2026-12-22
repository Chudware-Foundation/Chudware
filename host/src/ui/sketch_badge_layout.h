// sketch_badge_layout.h — where the 2D sketcher puts its relation badges, and how far a point
// target reaches. Screen-space geometry only (no GL / ImGui context / AppState).
//
// A badge never covers a sketch curve, a datum axis, the origin marker, a dimension or another
// badge: each one takes the first free spot near the geometry it annotates. Badges that annotate
// the same spot are placed together as one row. When the view is too crowded for a clean spot the
// badge comes back with clear = false and the caller leaves it out until the view is zoomed in.
#pragma once

#include <vector>

#include <imgui.h>

namespace ui::sketchbadge {

// A place a badge may annotate. A curve site has a unit normal and the badge sits directly beside
// the curve; a point site has a zero normal and the badge sits anywhere around it.
struct Site {
    ImVec2 at;
    ImVec2 normal{0, 0};
};

struct Badge {
    std::vector<Site> sites;   // in order of preference, never empty
    bool quiet = false;        // placed after the others, so it never displaces them
    // Results.
    ImVec2 pos{0, 0};          // centre
    ImVec2 anchor{0, 0};       // the site it ended up annotating
    bool clear = false;        // covers nothing
    bool leader = false;       // far enough from its anchor to need a connecting line
};

struct Obstacles {
    std::vector<ImVec2> segments;   // consecutive pairs
    std::vector<ImVec2> boxes;      // consecutive lo, hi pairs
};

struct Metrics {
    float side = 16;        // badge size
    float gap = 2;          // between badges
    float clearance = 5;    // between a badge and the centreline of a curve
    float pointGap = 10;    // between a badge and the point it annotates
};

// Only badges with a site inside [viewLo, viewHi] are placed; the rest keep clear = false.
void place(std::vector<Badge>& badges, const Obstacles& obstacles, const Metrics& metrics,
           ImVec2 viewLo, ImVec2 viewHi);

// Pick radius of a curve's end or centre. `extent` is the curve's size on screen: a short line's
// ends must not claim the whole line, nor a small circle's centre the whole circle, or the curve
// itself could never be picked.
inline float pointReach(float reach, float extent) {
    const float share = extent * 0.3f;
    return share < reach ? share : reach;
}

}  // namespace ui::sketchbadge
