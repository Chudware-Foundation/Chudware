// Relation badge placement (see sketch_badge_layout.h).
#include "sketch_badge_layout.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace ui::sketchbadge {
namespace {

struct Box { ImVec2 lo, hi; };

Box around(ImVec2 c, float halfW, float halfH) {
    return {ImVec2(c.x - halfW, c.y - halfH), ImVec2(c.x + halfW, c.y + halfH)};
}

// Liang-Barsky. Narrows a-b to the part inside the box; false when nothing is inside.
bool clip(ImVec2& a, ImVec2& b, const Box& box) {
    float t0 = 0, t1 = 1;
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {a.x - box.lo.x, box.hi.x - a.x, a.y - box.lo.y, box.hi.y - a.y};
    for (int i = 0; i < 4; ++i) {
        if (p[i] == 0) {
            if (q[i] < 0) return false;
            continue;
        }
        const float t = q[i] / p[i];
        if (p[i] < 0) t0 = std::max(t0, t);
        else t1 = std::min(t1, t);
        if (t0 > t1) return false;
    }
    const ImVec2 start = a;
    a = ImVec2(start.x + dx * t0, start.y + dy * t0);
    b = ImVec2(start.x + dx * t1, start.y + dy * t1);
    return true;
}

// Obstacles bucketed by screen cell, so a candidate only looks at what is near it.
class Occupancy {
public:
    Occupancy(const Box& view, float cell)
        : view_(view), cell_(cell),
          columns_(1 + std::max(0, int((view.hi.x - view.lo.x) / cell))),
          rows_(1 + std::max(0, int((view.hi.y - view.lo.y) / cell))),
          cells_(size_t(columns_) * rows_) {}

    void addSegment(ImVec2 a, ImVec2 b) {
        if (!clip(a, b, view_)) return;
        const uint32_t id = uint32_t(segments_.size());
        segments_.push_back({a, b});
        // Half-cell steps can only skip a cell the segment cuts at a corner; lookups pad for it.
        const int steps = 1 + int(std::hypot(b.x - a.x, b.y - a.y) / (cell_ * 0.5f));
        size_t last = cells_.size();
        for (int i = 0; i <= steps; ++i) {
            const float t = float(i) / steps;
            const size_t k = at(column(a.x + (b.x - a.x) * t), row(a.y + (b.y - a.y) * t));
            if (k != last) cells_[k].segments.push_back(id);
            last = k;
        }
    }

    void addBox(Box box) {
        box.lo = ImVec2(std::max(box.lo.x, view_.lo.x), std::max(box.lo.y, view_.lo.y));
        box.hi = ImVec2(std::min(box.hi.x, view_.hi.x), std::min(box.hi.y, view_.hi.y));
        if (box.lo.x >= box.hi.x || box.lo.y >= box.hi.y) return;
        const uint32_t id = uint32_t(boxes_.size());
        boxes_.push_back(box);
        for (int y = row(box.lo.y); y <= row(box.hi.y); ++y)
            for (int x = column(box.lo.x); x <= column(box.hi.x); ++x)
                cells_[at(x, y)].boxes.push_back(id);
    }

    bool free(const Box& box, float clearance) const {
        const Box wide{ImVec2(box.lo.x - clearance, box.lo.y - clearance),
                       ImVec2(box.hi.x + clearance, box.hi.y + clearance)};
        const float pad = cell_ * 0.5f;
        const int x0 = column(wide.lo.x - pad), x1 = column(wide.hi.x + pad);
        const int y0 = row(wide.lo.y - pad), y1 = row(wide.hi.y + pad);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const Cell& cell = cells_[at(x, y)];
                for (uint32_t id : cell.boxes) {
                    const Box& b = boxes_[id];
                    if (box.lo.x < b.hi.x && b.lo.x < box.hi.x && box.lo.y < b.hi.y && b.lo.y < box.hi.y)
                        return false;
                }
                for (uint32_t id : cell.segments) {
                    auto [a, b] = segments_[id];
                    if (clip(a, b, wide)) return false;
                }
            }
        return true;
    }

private:
    struct Cell { std::vector<uint32_t> segments, boxes; };
    int column(float x) const { return std::clamp(int((x - view_.lo.x) / cell_), 0, columns_ - 1); }
    int row(float y) const { return std::clamp(int((y - view_.lo.y) / cell_), 0, rows_ - 1); }
    size_t at(int x, int y) const { return size_t(y) * columns_ + x; }

    Box view_;
    float cell_;
    int columns_, rows_;
    std::vector<Cell> cells_;
    std::vector<std::pair<ImVec2, ImVec2>> segments_;
    std::vector<Box> boxes_;
};

bool inside(ImVec2 p, const Box& box) {
    return p.x >= box.lo.x && p.x <= box.hi.x && p.y >= box.lo.y && p.y <= box.hi.y;
}

// A row of badges sharing one spot, as the box that has to find room.
struct Row { ImVec2 centre, anchor; bool clear; };

Row findRoom(const Badge& badge, float halfW, float halfH, const Occupancy& taken,
             const Metrics& m, const Box& view, int rings) {
    // Right up against the curve, on whichever side and at whichever spot along it is free. The
    // extra half pixel keeps the badge's own curve outside the clearance despite rounding.
    for (const Site& site : badge.sites) {
        const ImVec2 n = site.normal;
        if ((n.x == 0 && n.y == 0) || !inside(site.at, view)) continue;
        const float off = m.clearance * (std::fabs(n.x) + std::fabs(n.y)) + 0.5f +
                          std::fabs(n.x) * halfW + std::fabs(n.y) * halfH;
        for (const float side : {1.0f, -1.0f}) {
            const ImVec2 c(site.at.x + n.x * off * side, site.at.y + n.y * off * side);
            if (taken.free(around(c, halfW, halfH), m.clearance)) return {c, site.at, true};
        }
    }
    // Around the point (or, for a crowded curve, around its preferred spot), nearest ring first
    // and upper right first within a ring.
    static const float turns[] = {-45, -135, 45, 135, -90, 0, 90, 180,
                                  -22.5f, -67.5f, -112.5f, -157.5f, 22.5f, 67.5f, 112.5f, 157.5f};
    const Site* first = nullptr;
    for (const Site& site : badge.sites)
        if (inside(site.at, view)) { first = &site; break; }
    if (!first) return {badge.sites.front().at, badge.sites.front().at, false};
    for (int ring = 0; ring < rings; ++ring) {
        const float gap = m.pointGap + ring * m.side * 0.5f;
        for (const float degrees : turns) {
            const float a = degrees * 3.14159265f / 180.0f;
            const float dx = std::cos(a), dy = std::sin(a);
            // Distance from the box to its centre along this direction.
            const float reach = std::min(halfW / std::max(std::fabs(dx), 1e-4f),
                                         halfH / std::max(std::fabs(dy), 1e-4f));
            const ImVec2 c(first->at.x + dx * (gap + reach), first->at.y + dy * (gap + reach));
            if (taken.free(around(c, halfW, halfH), m.clearance)) return {c, first->at, true};
        }
    }
    return {ImVec2(first->at.x + m.pointGap + halfW, first->at.y - m.pointGap - halfH), first->at, false};
}

}  // namespace

void place(std::vector<Badge>& badges, const Obstacles& obstacles, const Metrics& m,
           ImVec2 viewLo, ImVec2 viewHi) {
    const Box view{viewLo, viewHi};
    // Badges and their clearance may hang over the edge of the view.
    const float margin = m.side * 8;
    Occupancy taken({ImVec2(viewLo.x - margin, viewLo.y - margin),
                     ImVec2(viewHi.x + margin, viewHi.y + margin)}, m.side * 2);
    for (size_t i = 0; i + 1 < obstacles.segments.size(); i += 2)
        taken.addSegment(obstacles.segments[i], obstacles.segments[i + 1]);
    for (size_t i = 0; i + 1 < obstacles.boxes.size(); i += 2)
        taken.addBox({obstacles.boxes[i], obstacles.boxes[i + 1]});

    // Rows of up to four badges with the same first choice of spot.
    constexpr size_t kRow = 4;
    std::vector<std::vector<size_t>> rows;
    std::unordered_map<uint64_t, size_t> open;   // spot -> its row that still has room
    for (const bool quiet : {false, true}) {
        open.clear();
        for (size_t i = 0; i < badges.size(); ++i) {
            Badge& b = badges[i];
            b.clear = b.leader = false;
            b.pos = b.anchor = b.sites.front().at;
            if (b.quiet != quiet) continue;
            if (std::none_of(b.sites.begin(), b.sites.end(),
                             [&](const Site& s) { return inside(s.at, view); })) continue;
            const ImVec2 at = b.sites.front().at;
            const uint64_t spot = (uint64_t(uint32_t(std::lround(at.x))) << 32) |
                                  uint32_t(std::lround(at.y));
            auto it = open.find(spot);
            if (it == open.end() || rows[it->second].size() == kRow) {
                rows.emplace_back();
                it = open.insert_or_assign(spot, rows.size() - 1).first;
            }
            rows[it->second].push_back(i);
        }
    }

    // With hundreds of badges in view a far-off spot tells nobody anything, so don't look for one.
    const int rings = rows.size() > 200 ? 1 : 7;
    const float half = m.side * 0.5f, pitch = m.side + m.gap;
    auto settle = [&](const std::vector<size_t>& row, const Row& at) {
        size_t nearest = row.front();
        float best = 1e30f;
        for (size_t k = 0; k < row.size(); ++k) {
            Badge& b = badges[row[k]];
            b.pos = ImVec2(at.centre.x + (k - (row.size() - 1) * 0.5f) * pitch, at.centre.y);
            b.anchor = at.anchor;
            b.clear = at.clear;
            if (at.clear) taken.addBox(around(b.pos, half + m.gap, half + m.gap));
            const float d = std::hypot(b.pos.x - b.anchor.x, b.pos.y - b.anchor.y);
            if (d < best) { best = d; nearest = row[k]; }
        }
        badges[nearest].leader = at.clear && best > m.pointGap + m.side * 1.5f;
    };
    for (const auto& row : rows) {
        const Row whole = findRoom(badges[row.front()], half + (row.size() - 1) * 0.5f * pitch, half,
                                   taken, m, view, rings);
        if (whole.clear || row.size() == 1) { settle(row, whole); continue; }
        for (size_t i : row) settle({i}, findRoom(badges[i], half, half, taken, m, view, rings));
    }
}

}  // namespace ui::sketchbadge
