// Result legend (C19): a vertical colour bar with a "Field (unit)" title, the min/max and 1-2-5
// interior ticks, drawn as a viewport overlay in the bottom-right corner of the viewport's clear
// rect (ui::viewportClearRect) whenever a result colormap is active. The ramp is result_ramp.h —
// the same stops the renderer's LUT is built from — and the bar height is clamped to the rect. In a
// narrow view it is narrower and shorter. The user can drag it, and shrink it to one line.
#pragma once

#include <imgui.h>

#include <string>
#include <vector>

struct AppState;

namespace ui {

// Draw the legend into the given draw list, anchored within the viewport rect [r0,r1].
// No-op when st.legendOn is false or the rect is too short for a readable bar.
// Reads st.legendMin/Max/Title/Units/Note. A deformed result also states its shape factor, and keeps
// a small label for it when the colours are off. Call it inside the viewport's own window; a caller
// drawing over the viewport from another window passes interactive=false and gets the docked legend.
void drawLegend(AppState& st, ImDrawList* dl, const ImVec2& r0, const ImVec2& r1,
                bool interactive = true);

// Where a legend that takes the mouse stood this or the previous frame; false when there was none.
bool legendRect(ImVec2& min, ImVec2& max);

// Width (screen px) the legend takes at the clear rect's right edge, including its margins, when
// it was drawn this or the previous frame; 0 otherwise. The viewport subtracts it from the model
// framing rect so a fitted model sits beside the legend, never under it. A legend the user dragged
// off that edge reserves nothing.
float legendReserveWidth();

// The legend is on screen with none of its text cut off (screenshot checks).
bool legendWhole();

// What the legend showed this or the previous frame, or null without a colour bar (screenshot checks).
struct LegendShown {
    std::string title, unit;           // as drawn: a very small or large scale carries a multiplier
    double min = 0.0, max = 0.0;       // the ends of the bar, in `unit`
    std::vector<std::string> notes;
    ImVec2 barMin, barMax;             // the colour bar itself, max on top
};
const LegendShown* legendShown();

}  // namespace ui
