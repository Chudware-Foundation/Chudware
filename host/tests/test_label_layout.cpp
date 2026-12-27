#include "ui/label_layout.h"
#include <cstdio>
#include <limits>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (0)

int main() {
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        const ui::LabelBox body{{80*scale, 80*scale}, {120*scale, 120*scale}};
        ui::LabelLayout layout{{{0, 0}, {200*scale, 200*scale}}};
        layout.reserveText(body);
        const ImVec2 size{40*scale, 18*scale};
        const float gap = 4*scale;
        ui::LabelBox box;
        for (int i = 0; i < 4; ++i) {
            CHECK(layout.adjacent(body, size, gap, box));
            CHECK(layout.fits(box));
            CHECK(!box.intersects(body));
            CHECK(box.min.y == body.max.y + gap || box.max.y == body.min.y - gap ||
                  box.min.x == body.max.x + gap || box.max.x == body.min.x - gap);
            layout.reserveText(box);
            CHECK(!layout.fits(box));
        }
        // With all four sides occupied, references must never form a fifth row.
        CHECK(!layout.adjacent(body, size, gap, box));
        layout.clearText();
        layout.clip.min.y = body.min.y;
        CHECK(layout.adjacent(body, size, gap, box));
        CHECK(box.min.y == body.max.y + gap);
        CHECK(!layout.adjacent(body, {300*scale, 10*scale}, gap, box));
    }
    ui::LabelLayout layout{{{10, 20}, {310, 220}}};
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
    layout.reserveText({{154, 100}, {214, 130}});
    const auto moved = layout.dimension(manual, 4);
    CHECK(moved.max.x < 118);
    CHECK(layout.fits(moved));
    // Mandatory labels still avoid each other when all geometry slots fill.
    layout.reserveStroke({0, 120}, {320, 120}, 110);
    CHECK(layout.dimension(manual, 4).min.x == manual.min.x);
    layout.reserveText(manual);
    CHECK(!layout.dimension(manual, 4).intersects(manual));

    // Compare every insertion with a flat scan, including boxes reserved before
    // the index is built, partially clipped bodies and changing frame bounds.
    for (float top : {-100.5f, 48.0f}) {
        layout.clearText();
        layout.clip = {{0, top}, {800, top + 640}};
        layout.beginStrokes(4);
        std::vector<ui::LabelBox> boxes;
        for (int i = 0; i < 100; ++i) {
            const float x = float((i * 117) % 780);
            const float y = top + float((i * 77) % 650) - 10;
            boxes.push_back({{x, y}, {x + 20, y + (i % 9 ? 17 : 140)}});
            layout.reserveText(boxes.back());
            for (int j = 0; j < 60; ++j) {
                const float u = float((j * 41) % 770);
                const float v = top + float((j * 89) % 610);
                const ui::LabelBox candidate{{u, v}, {u + 30, v + 30}};
                const bool free = std::none_of(boxes.begin(), boxes.end(),
                    [&](const auto& box) { return candidate.intersects(box); });
                CHECK(layout.fits(candidate) == free);
            }
        }
        const ui::LabelBox edge{{785, top + 20}, {800, top + 40}};
        layout.reserveText(edge);
        CHECK(!layout.fits(edge));
        CHECK(layout.fits({{785, top}, {800, top + 20}}));
        CHECK(!layout.fits({{785, top - 1}, {800, top + 20}}));
        const float nan = std::numeric_limits<float>::quiet_NaN();
        layout.reserveText({{785, nan}, {800, top + 400}});
        const ui::LabelBox tall{{785, top + 50}, {800, top + 400}};
        CHECK(layout.fits(tall));
        layout.reserveText({{785, top + 300}, {800, top + 100}});
        CHECK(!layout.fits(tall));
        layout.clip.min.y -= 100;
        CHECK(!layout.fits(edge));
        layout.clearText();
        CHECK(layout.fits(edge));
    }
}
