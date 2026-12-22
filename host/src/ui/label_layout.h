#pragma once

#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace ui {

// Screen-space, measured in rendered pixels. Only try positions adjacent to the
// owning geometry. A caller can defer optional text or retain mandatory ink.
struct LabelBox {
    ImVec2 min, max;

    bool intersects(const LabelBox& b) const {
        return min.x < b.max.x && max.x > b.min.x && min.y < b.max.y && max.y > b.min.y;
    }
    ImVec2 center() const { return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}; }
    LabelBox outset(float d) const {
        return {{min.x - d, min.y - d}, {max.x + d, max.y + d}};
    }
};

struct LabelLayout {
    LabelBox clip;
    std::vector<LabelBox> occupied;

    // Keep the horizontal extent of each visible stroke in short scan bands.
    // A diagonal only blocks its own path. Label checks visit local bands, not
    // every segment on a routed board. Reuse row storage between frames.
    struct Span { float left, right; };
    std::vector<std::vector<Span>> rows;
    float step = 1.0f;

    void beginStrokes(float bandHeight) {
        step = std::max(1.0f, bandHeight);
        rows.resize(static_cast<size_t>(std::ceil(std::max(0.0f, clip.max.y - clip.min.y) / step)));
        for (auto& row : rows) row.clear();
    }

    int band(float y) const {
        return int(std::clamp((y - clip.min.y) / step, 0.0f, float(rows.size())));
    }

    void reserveStroke(ImVec2 a, ImVec2 b, float radius) {
        if (a.y > b.y) std::swap(a, b);
        if (b.y + radius < clip.min.y || a.y - radius > clip.max.y ||
            std::max(a.x, b.x) + radius < clip.min.x || std::min(a.x, b.x) - radius > clip.max.x)
            return;
        const int last = std::min(band(b.y + radius), int(rows.size()) - 1);
        for (int i = band(a.y - radius); i <= last; ++i) {
            const float y = clip.min.y + i * step;
            auto at = [&](float sy) {
                return a.x + (b.x - a.x) * std::clamp((sy - a.y) / (b.y - a.y), 0.0f, 1.0f);
            };
            const float x0 = a.y == b.y ? a.x : at(y - radius);
            const float x1 = a.y == b.y ? b.x : at(y + step + radius);
            rows[i].push_back({std::min(x0, x1) - radius, std::max(x0, x1) + radius});
        }
    }

    bool freeOfText(const LabelBox& b) const {
        if (b.min.x < clip.min.x || b.min.y < clip.min.y ||
            b.max.x > clip.max.x || b.max.y > clip.max.y) return false;
        return std::none_of(occupied.begin(), occupied.end(),
                            [&](const LabelBox& other) { return b.intersects(other); });
    }

    bool fits(const LabelBox& b) const {
        if (!freeOfText(b)) return false;
        const int last = std::min(band(b.max.y), int(rows.size()) - 1);
        for (int i = band(b.min.y); i <= last; ++i)
            for (const Span& span : rows[i])
                if (b.min.x < span.right && b.max.x > span.left) return false;
        return true;
    }

    bool adjacent(const LabelBox& owner, ImVec2 size, float gap, LabelBox& out) const {
        const ImVec2 c = owner.center();
        const float x = c.x - size.x * 0.5f, y = c.y - size.y * 0.5f;
        const ImVec2 origins[] = {{x, owner.min.y - gap - size.y}, {x, owner.max.y + gap},
                                  {owner.max.x + gap, y}, {owner.min.x - gap - size.x, y}};
        for (ImVec2 pos : origins) {
            LabelBox b{pos, {pos.x + size.x, pos.y + size.y}};
            if (fits(b)) { out = b; return true; }
        }
        return false;
    }

    // Dimension values must remain visible. Search near the authored point first,
    // then favor a free text slot even when a backing is needed over geometry.
    LabelBox dimension(const LabelBox& natural, float gap) const {
        if (fits(natural)) return natural;
        LabelBox fallback = natural;
        bool found = freeOfText(natural);
        const float dx = natural.max.x - natural.min.x + gap;
        const float dy = natural.max.y - natural.min.y + gap;
        for (int ring : {1, 2}) {
            const float x = dx * ring, y = dy * ring;
            for (ImVec2 delta : {ImVec2{0,-y}, {0,y}, {x,0}, {-x,0},
                                 {x,-y}, {-x,-y}, {x,y}, {-x,y}}) {
                const LabelBox b{{natural.min.x + delta.x, natural.min.y + delta.y},
                                 {natural.max.x + delta.x, natural.max.y + delta.y}};
                if (fits(b)) return b;
                if (!found && freeOfText(b)) {
                    fallback = b;
                    found = true;
                }
            }
        }
        return fallback;
    }
};

}  // namespace ui
