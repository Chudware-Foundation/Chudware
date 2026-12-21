#include "ui/label_layout.h"
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (0)

int main() {
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        const ui::LabelBox body{{80*scale, 80*scale}, {120*scale, 120*scale}};
        ui::LabelLayout layout{{{0, 0}, {200*scale, 200*scale}}, {body}};
        const ImVec2 size{40*scale, 18*scale};
        const float gap = 4*scale;
        ui::LabelBox box;
        for (int i = 0; i < 4; ++i) {
            CHECK(layout.adjacent(body, size, gap, box));
            CHECK(layout.fits(box));
            CHECK(!box.intersects(body));
            CHECK(box.min.y == body.max.y + gap || box.max.y == body.min.y - gap ||
                  box.min.x == body.max.x + gap || box.max.x == body.min.x - gap);
            layout.occupied.push_back(box);
            CHECK(!layout.fits(box));
        }
        // With all four sides occupied, references must never form a fifth row.
        CHECK(!layout.adjacent(body, size, gap, box));
        layout.occupied.clear();
        layout.clip.min.y = body.min.y;
        CHECK(layout.adjacent(body, size, gap, box));
        CHECK(box.min.y == body.max.y + gap);
        CHECK(!layout.adjacent(body, {300*scale, 10*scale}, gap, box));
    }
    ui::LabelLayout layout{{{10, 20}, {310, 220}}, {}};
    layout.beginStrokes(4);
    layout.reserveStroke({210, 220}, {10, 20}, 2);
    CHECK(!layout.fits({{109, 117}, {120, 128}}));
    CHECK(layout.fits({{20, 160}, {60, 180}}));
    layout.reserveStroke({0, 170}, {100, 170}, 3);
    CHECK(!layout.fits({{20, 160}, {60, 168}}));
    layout.reserveStroke({270, 40}, {270, 40}, 6);
    CHECK(!layout.fits({{267, 40}, {300, 60}}));
    layout.beginStrokes(4);
    CHECK(layout.fits({{109, 117}, {120, 128}}));
    const ui::LabelBox manual{{100, 105}, {152, 125}};
    CHECK(layout.dimension(manual, 4).min.x == manual.min.x);
    layout.reserveStroke({120, 20}, {120, 220}, 2);
    layout.occupied.push_back({{154, 100}, {214, 130}});
    const auto moved = layout.dimension(manual, 4);
    CHECK(moved.max.x < 118);
    CHECK(layout.fits(moved));
    // Mandatory labels still avoid each other when all geometry slots fill.
    layout.reserveStroke({0, 120}, {320, 120}, 110);
    CHECK(layout.dimension(manual, 4).min.x == manual.min.x);
    layout.occupied.push_back(manual);
    CHECK(!layout.dimension(manual, 4).intersects(manual));
}
