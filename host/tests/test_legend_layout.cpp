// The label with the highest value never ends up under the colour legend while there is room for it.
#include "ui/legend_layout.h"

#include <cstdio>

using ui::LayoutBox;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (ok) return;
        std::printf("FAIL %s\n", what);
        ++failures;
    };
    // A 270 px wide view, as at 1000x640 with both side columns open, and a 130x90 label.
    const LayoutBox view{0, 0, 270, 400}, label{0, 0, 130, 30};
    for (const LayoutBox& legend : {LayoutBox{120, 150, 260, 390}, LayoutBox{10, 10, 130, 390},
                                    LayoutBox{60, 100, 200, 300}, LayoutBox{10, 200, 260, 390}})
        for (float x = -40; x < 280; x += 7)
            for (float y = -20; y < 410; y += 7) {
                const LayoutBox want{x, y, x + label.x1, y + label.y1};
                const LayoutBox got = ui::placeClear(want, view, legend, {x, y, x, y});
                check(!got.overlaps(legend), "label under the legend");
                check(got.x0 >= view.x0 && got.y0 >= view.y0 && got.x1 <= view.x1 && got.y1 <= view.y1,
                      "label outside the view");
            }
    const LayoutBox legend{120, 150, 260, 390};
    const LayoutBox free{10, 20, 140, 50};
    const LayoutBox same = ui::placeClear(free, view, legend, {});
    check(same.x0 == free.x0 && same.y0 == free.y0, "a free label moved");
    // The nearest side would cover the marked spot, so another side is taken.
    const LayoutBox narrower{150, 150, 260, 390}, spot{160, 125, 180, 145};
    check(!ui::placeClear({130, 155, 260, 185}, view, narrower, spot).overlaps(spot), "label on the spot");
    // Nowhere to go: stay inside the view.
    const LayoutBox full = ui::placeClear({50, 50, 180, 80}, view, view, {});
    check(full.x0 == 50 && full.y0 == 50, "no room");
    if (!failures) std::printf("legend layout: ok\n");
    return failures ? 1 : 0;
}
