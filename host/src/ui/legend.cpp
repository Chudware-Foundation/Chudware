// Result legend overlay (C19) — see legend.h.
#include "legend.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // ImRect

#include "metrics.h"
#include "panel_collapse.h"
#include "viewport_panel.h"   // ui::viewportClearRect — the legend anchors in the un-occluded corner
#include "widgets/kit.h"   // kit::fmtValue / kit::unitText / kit::elide
#include "../core/app_state.h"
#include "../result_ramp.h"   // the renderer's LUT stops (single source)
#include "../renderer.h"
#include "../ui_theme.h"

namespace ui {
namespace kit::detail {
// kit.cpp: word-wrap into at most maxLines lines of maxW px, the last one elided (*cut).
std::vector<std::string> wrapLines(const char* text, float maxW, int maxLines, bool* cut);
}  // namespace kit::detail

namespace {

// Width the legend occupied at the clear rect's right edge (box + both margins) and the frame it
// was drawn on; legendReserveWidth() hands it to the viewport framing so the model is fitted
// beside the legend rather than under it.
float s_reserveW = 0.0f;
bool s_textCut = false;
int   s_reserveFrame = -1;

// Where the user put the legend, for this session: its place in the free space of the clear rect
// (0 = left/top, 1 = right/bottom), so it stays in its corner when the view changes size.
ImVec2 s_place(1.0f, 1.0f);
bool   s_small = false;        // shrunk to one line
bool   s_dragging = false;
ImVec2 s_dragFrom;             // top-left corner of the legend when the drag began
bool   s_onToggle = false;     // the press began on the shrink button
ImRect s_rect;
int    s_rectFrame = -1;
LegendShown s_shown;
int    s_shownFrame = -1;

// The colour at height t of the bar, 0 = bottom.
ImU32 rampColor(float t, double min, double max, const result_ramp::Display& display) {
    float rgb[3];
    result_ramp::color(display, (float)(min + (max - min) * t), (float)min, (float)max, rgb);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(rgb[0], rgb[1], rgb[2], 1.0f));
}

// Field label in sentence case with proper nouns kept ("von_mises" / "Von mises stress" ->
// "von Mises stress", "tresca shear" -> "Tresca shear"). The unit goes on its own line.
std::string legendLabel(const std::string& label) {
    std::string t = label.empty() ? std::string("Result") : label;
    std::replace(t.begin(), t.end(), '_', ' ');
    std::string low = t;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    struct Proper { const char* lower; const char* shown; };
    static const Proper kProper[] = {
        {"von mises", "von Mises"}, {"tresca", "Tresca"}, {"reynolds", "Reynolds"}};
    for (const Proper& p : kProper) {
        const size_t n = std::strlen(p.lower);
        for (size_t at = low.find(p.lower); at != std::string::npos; at = low.find(p.lower, at + n))
            t.replace(at, n, p.shown);
    }
    if (t.compare(0, 9, "von Mises") != 0 && std::islower((unsigned char)t[0]))
        t[0] = (char)std::toupper((unsigned char)t[0]);
    return t;
}

// "10^-3" in superscript digits ("10⁻³"); every glyph is in glyph_ranges.h kBody.
std::string powerOfTen(int e) {
    static const char* const kSup[10] = {
        "\xe2\x81\xb0", "\xc2\xb9", "\xc2\xb2", "\xc2\xb3", "\xe2\x81\xb4",
        "\xe2\x81\xb5", "\xe2\x81\xb6", "\xe2\x81\xb7", "\xe2\x81\xb8", "\xe2\x81\xb9"};
    std::string out = "10";
    if (e < 0) out += "\xe2\x81\xbb";   // superscript minus
    const std::string digits = std::to_string(e < 0 ? -e : e);
    for (char c : digits) out += kSup[c - '0'];
    return out;
}

// Display scale for the tick labels: values outside [1e-2, 1e6) move to a prefixed unit on the
// unit's own ladder (Pa -> MPa, N -> kN, mm -> µm, ...), else to a "×10ⁿ unit" multiplier, so a
// tick never reads "250,000,000" or "0.000012". `unit` is the canonical kit::unitText spelling.
struct LegendScale {
    double      div = 1.0;   // displayed = value / div
    std::string unit;        // unit line under the title ("" = dimensionless, no multiplier)
};

LegendScale legendScale(double vmin, double vmax, const std::string& unit) {
    LegendScale sc;
    sc.unit = unit;
    const double m = std::max(std::fabs(vmin), std::fabs(vmax));
    if (!(m > 0.0) || !std::isfinite(m) || (m >= 1e-2 && m < 1e6)) return sc;

    struct Rung { const char* unit; double factor; };   // factor relative to the ladder base
    using kit::Unit;
    const Rung pressure[] = {{kit::unitText(Unit::Pa), 1.0}, {kit::unitText(Unit::kPa), 1e3},
                             {kit::unitText(Unit::MPa), 1e6}, {kit::unitText(Unit::GPa), 1e9}};
    const Rung imperialStress[] = {{kit::unitText(Unit::psi), 1.0}, {"ksi", 1e3}};
    const Rung length[] = {{kit::unitText(Unit::um), 1e-3}, {kit::unitText(Unit::mm), 1.0},
                           {kit::unitText(Unit::m), 1e3}};
    const Rung force[] = {{kit::unitText(Unit::N), 1.0}, {kit::unitText(Unit::kN), 1e3}};
    const Rung power[] = {{kit::unitText(Unit::W), 1.0}, {kit::unitText(Unit::kW), 1e3}};
    const Rung freq[] = {{kit::unitText(Unit::Hz), 1.0}, {kit::unitText(Unit::kHz), 1e3},
                         {kit::unitText(Unit::MHz), 1e6}, {kit::unitText(Unit::GHz), 1e9}};
    struct Ladder { const Rung* rungs; int n; };
    const Ladder ladders[] = {{pressure, 4}, {imperialStress, 2}, {length, 3},
                              {force, 2},    {power, 2},          {freq, 4}};

    if (!unit.empty()) {
        for (const Ladder& l : ladders) {
            int at = -1;
            for (int i = 0; i < l.n; ++i)
                if (unit == l.rungs[i].unit) at = i;
            if (at < 0) continue;
            // Largest rung that still shows the extreme as >= 1 (else the smallest rung).
            const double base = m * l.rungs[at].factor;
            int pick = 0;
            for (int i = 0; i < l.n; ++i)
                if (base / l.rungs[i].factor >= 1.0) pick = i;
            const double shown = base / l.rungs[pick].factor;
            if (shown >= 1e-2 && shown < 1e6) {
                sc.div = l.rungs[pick].factor / l.rungs[at].factor;
                sc.unit = l.rungs[pick].unit;
                return sc;
            }
            break;
        }
    }
    // No ladder (or it ran out): an engineering power-of-ten multiplier on the unit line.
    const int e = 3 * (int)std::floor(std::log10(m) / 3.0);
    if (e == 0) return sc;
    sc.div = std::pow(10.0, (double)e);
    sc.unit = "\xc3\x97" + powerOfTen(e) + (unit.empty() ? std::string() : " " + unit);
    return sc;
}

// 1-2-5 x 10^n step closest above `raw`.
double niceStep(double raw) {
    if (!(raw > 0.0) || !std::isfinite(raw)) return 0.0;
    const double mag = std::pow(10.0, std::floor(std::log10(raw)));
    const double f   = raw / mag;
    const double n   = f <= 1.0 ? 1.0 : f <= 2.0 ? 2.0 : f <= 5.0 ? 5.0 : 10.0;
    return n * mag;
}

struct Tick {
    float       frac;    // 0 = min (bottom), 1 = max (top)
    double      value;   // the value the text shows (after rounding)
    std::string text;
};

// Fixed-decimal tick text with trailing zeros stripped; never "-0".
std::string tickText(double v, int dec) {
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", dec, v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

// "17100" -> "17,100" (integer part only).
void groupThousands(std::string& s) {
    const size_t start = (!s.empty() && s[0] == '-') ? 1 : 0;
    size_t end = s.find('.');
    if (end == std::string::npos) end = s.size();
    for (size_t i = end; i > start + 3; i -= 3) s.insert(i - 3, ",");
}

// Exact-resolution min/max at the ends plus interior 1-2-5 ticks, as many as fit `barH` at one
// label per `minGapPx`. Interior ticks crowding an end label are dropped so the extremes always
// read. ONE formatting rule per tick set: interior ticks print at the step's resolution, the ends
// one decade finer (but at least 3 significant digits of the largest magnitude), so "29.3 / 20 /
// 10 / 0.1" never mixes "0.102" precision with rounded steps; thousands separators go on every
// label or on none ("17,100 / 10,000 / 5,000", never "10,000 / 5000"). Values are display-scaled.
std::vector<Tick> buildTicks(double vmin, double vmax, float barH, float minGapPx) {
    std::vector<Tick> ticks;
    const double range = vmax - vmin;
    if (!(range > 0.0) || !std::isfinite(range)) {   // flat field: one label
        ticks.push_back({1.0f, vmax, kit::fmtValue(vmax, 3)});
        return ticks;
    }
    const double mag = std::max(std::fabs(vmin), std::fabs(vmax));
    const int slots = std::max(1, (int)std::floor(barH / std::max(minGapPx, 1.0f)));
    const double step = niceStep(range / (double)slots);
    const int stepExp = step > 0.0 ? (int)std::floor(std::log10(step)) : 0;
    const int magExp = mag > 0.0 ? (int)std::floor(std::log10(mag)) : 0;
    const int endExp = std::min(stepExp - 1, magExp - 2);
    const int decInterior = std::clamp(-stepExp, 0, 6);
    const int decEnd = std::clamp(-endExp, 0, 6);
    auto endValue = [&](double v) {
        if (endExp > 0) {
            const double q = std::pow(10.0, (double)endExp);
            v = std::round(v / q) * q;
        }
        return v;
    };
    const double hi = endValue(vmax), lo = endValue(vmin);
    ticks.push_back({1.0f, hi, tickText(hi, decEnd)});
    ticks.push_back({0.0f, lo, tickText(lo, decEnd)});
    if (step > 0.0) {
        const float edgeFrac = minGapPx / std::max(barH, 1.0f);
        for (double v = std::ceil(vmin / step) * step; v <= vmax; v += step) {
            const float frac = (float)((v - vmin) / range);
            if (frac < edgeFrac || frac > 1.0f - edgeFrac) continue;
            const double shown = std::fabs(v) < step * 1e-6 ? 0.0 : v;   // no "-1e-17"
            ticks.push_back({frac, shown, tickText(shown, decInterior)});
        }
    }
    double shownMag = 0.0;
    for (const Tick& t : ticks) shownMag = std::max(shownMag, std::fabs(t.value));
    if (shownMag >= 1e4)
        for (Tick& t : ticks) groupThousands(t.text);
    return ticks;
}

struct LegendCache {
    double min = 0.0, max = 0.0;
    float height = -1.0f, gap = 0.0f, fontSize = 0.0f, labelW = 0.0f;
    ImFont* font = nullptr;
    result_ramp::Display display;
    bool colorBlind = false;
    std::vector<Tick> ticks;
    struct Segment { float y0, y1; ImU32 top, bottom; };
    std::array<Segment, 64> gradient;
};

const LegendCache& cachedLegend(int slot, double min, double max, float height, float gap,
                                const result_ramp::Display& display) {
    static std::array<LegendCache, 2> cache;
    auto& entry = cache[slot];
    if (entry.height != height || entry.min != min || entry.max != max || entry.gap != gap ||
        !(entry.display == display) || entry.colorBlind != result_ramp::colorBlind || entry.font != ImGui::GetFont() ||
        entry.fontSize != ImGui::GetFontSize()) {
        entry.min = min;
        entry.max = max;
        entry.height = height;
        entry.gap = gap;
        entry.display = display;
        entry.colorBlind = result_ramp::colorBlind;
        entry.font = ImGui::GetFont();
        entry.fontSize = ImGui::GetFontSize();
        entry.ticks = buildTicks(min, max, height, gap);
        // The failure limit is always labelled; an interior tick too close to it goes.
        const float limit = display.failBelow > 0.0f && max > min
            ? (float)((display.failBelow - min) / (max - min)) : 0.0f;
        if (limit > 0.0f && limit < 1.0f) {
            entry.ticks.erase(std::remove_if(entry.ticks.begin(), entry.ticks.end(), [&](const Tick& t) {
                return t.frac > 0.0f && t.frac < 1.0f && std::fabs(t.frac - limit) * height < gap * 0.6f;
            }), entry.ticks.end());
            entry.ticks.push_back({limit, display.failBelow, tickText(display.failBelow, 2)});
        }
        entry.labelW = 0.0f;
        for (const auto& tick : entry.ticks)
            entry.labelW = std::max(entry.labelW, ImGui::CalcTextSize(tick.text.c_str()).x);
        // From the top down to the limit, then one flat piece below it: a hard edge.
        const size_t ramp = entry.gradient.size() - 1;
        for (size_t i = 0; i < ramp; ++i) {
            const float a = 1.0f - (1.0f - limit) * i / ramp;
            const float b = 1.0f - (1.0f - limit) * (i + 1) / ramp;
            const float inside = limit > 0.0f ? 1e-4f : 0.0f;
            entry.gradient[i] = {height * (1.0f - a), height * (1.0f - b), rampColor(a, min, max, display),
                                rampColor(std::max(b, limit + inside), min, max, display)};
        }
        const ImU32 fail = rampColor(0.0f, min, max, display);
        entry.gradient[ramp] = {height * (1.0f - limit), height, fail, fail};
    }
    return entry;
}

}  // namespace

bool legendWhole() { return legendReserveWidth() > 0.0f && !s_textCut; }

float legendReserveWidth() {
    return s_reserveFrame >= ImGui::GetFrameCount() - 1 ? s_reserveW : 0.0f;
}

const LegendShown* legendShown() {
    return s_shownFrame >= ImGui::GetFrameCount() - 1 ? &s_shown : nullptr;
}

bool legendRect(ImVec2& min, ImVec2& max) {
    if (s_rectFrame < ImGui::GetFrameCount() - 1) return false;
    min = s_rect.Min;
    max = s_rect.Max;
    return true;
}

void drawLegend(AppState& st, ImDrawList* dl, const ImVec2& r0, const ImVec2& r1, bool interactive) {
    // Lines under the title: what the field is relative to, and how far the shape is stretched. The
    // second one stays while a deformed shape is on screen, colours or not.
    std::vector<std::string> notes;
    if (st.legendOn && st.colormapOn) {
        std::istringstream lines(st.legendNote);
        for (std::string line; std::getline(lines, line);)
            if (!line.empty()) notes.push_back(line);
        // Flow lines use the same colours for another quantity.
        if (st.legendLineTop > 0.0f) {
            notes.push_back("Lines: speed, 0 (bottom)");
            notes.push_back("to " + kit::fmtQuantity(st.legendLineTop, "m/s", 3) + " (top)");
        }
    }
    const float deform = st.renderer && st.docMeshHasDisp ? st.renderer->deformScale() : 0.0f;
    if (deform != 0.0f) notes.push_back("Shape \xc3\x97" + kit::fmtValue(deform, 3));
    const bool linesOnly = !st.legendOn && st.legendLineTop > 0.0f;   // beside a body without colours
    const bool bar = st.legendOn || linesOnly;
    if (!bar && notes.empty()) return;

    const float lineH  = ImGui::GetTextLineHeight() + ui::metrics::px(2);
    const float barW   = ui::metrics::px(18);
    const float pad    = ui::metrics::px(8);
    const float margin = ui::metrics::px(12);        // inset from the clear rect edges
    const float tickL  = ui::metrics::px(4);         // tick mark length
    const float tickGap = ui::metrics::px(7);        // bar edge -> label
    const float titleGap = ui::metrics::px(4);       // title -> bar

    // Anchor by default in the bottom-right corner of the viewport's CLEAR rect (between the pinned
    // FeatureManager / Simulation and Copilot columns, below the doc-tab band) — never under a
    // glass pane. The viewport frames the model beside it (legendReserveWidth).
    ImVec2 c0 = r0, c1 = r1;
    {
        ImVec2 a, b;
        if (ui::viewportClearRect(a, b)) {
            c0 = ImVec2(std::max(c0.x, a.x), std::max(c0.y, a.y));
            c1 = ImVec2(std::min(c1.x, b.x), std::min(c1.y, b.y));
        }
    }
    const float rightLimit = c1.x - margin;
    const float availW = rightLimit - (c0.x + margin);
    const float availH = (c1.y - margin) - (c0.y + margin);
    if (availW <= 0.0f || availH <= 0.0f) return;
    // A narrow view (small window, both side columns open) gets a narrower and shorter legend.
    const bool narrow = availW < ui::metrics::px(420);
    const float barPref = narrow ? std::clamp(availH * 0.3f, lineH * 5.0f, ui::metrics::px(200))
                                 : ui::metrics::px(200);
    const bool small = interactive && bar && s_small;
    const float toggle = interactive && bar ? lineH : 0.0f;   // the shrink button, a square

    // Title: the field label, wrapped between words when the pill cannot grow enough to hold it on
    // one line, and the display unit on its own line below.
    const std::string label = linesOnly ? "Velocity" : bar ? legendLabel(st.legendTitle) : std::string("Deformed");
    const std::string unitCanon = linesOnly ? "m/s" : kit::unitText(st.legendUnits.c_str());
    const result_ramp::Display display = st.colormapOn && st.renderer
        ? st.renderer->scalarDisplay() : result_ramp::Display{};
    const double rawMin = linesOnly ? 0.0 : display.fixedRange ? display.min * st.legendValueScale : st.legendMin;
    const double rawMax = linesOnly ? st.legendLineTop
                          : display.fixedRange ? display.max * st.legendValueScale : st.legendMax;
    const LegendScale scale = bar ? legendScale(rawMin, rawMax, unitCanon) : LegendScale{};
    const double vmin = rawMin / scale.div, vmax = rawMax / scale.div;

    // Bar height: preferred, clamped to the viewport rect once the title is known. Size the ticks
    // at the preferred height first (labels only widen with more ticks).
    const float minGap = lineH * 1.6f;
    const LegendCache* cached = &cachedLegend(0, vmin, vmax, barPref, minGap, display);
    const float labelW = cached->labelW;

    // Shrink-wrap the pill to the bar+labels; the title may widen it (up to 4x the body) so
    // ordinary field names ("Peak pressure", "Factor of safety") stay whole, and the unit line always
    // fits. Never wider than the rect.
    const float openW = st.legendMaxOpen ? ImGui::CalcTextSize("+").x : 0.0f;
    const float bodyW = bar ? pad + barW + tickGap + labelW + openW + pad : 0.0f;
    const float labelTextW = ImGui::CalcTextSize(label.c_str()).x;
    const float unitTextW = scale.unit.empty() ? 0.0f : ImGui::CalcTextSize(scale.unit.c_str()).x;
    float notesW = 0.0f;
    for (const auto& note : notes) notesW = std::max(notesW, ImGui::CalcTextSize(note.c_str()).x);
    float boxW = std::max({bodyW, bar ? std::min(labelTextW + toggle + pad * 2.0f, bodyW * 4.0f)
                                      : labelTextW + pad * 2.0f,
                           std::max(unitTextW, notesW) + pad * 2.0f});
    if (narrow && bar) boxW = std::min(boxW, std::max({bodyW, unitTextW + pad * 2.0f, availW * 0.42f}));
    boxW = std::min(boxW, availW);
    const float innerW = boxW - pad * 2.0f;
    constexpr int kTitleLines = 4, kNoteLines = 3;
    const std::vector<std::string> labelShown =
        kit::detail::wrapLines(label.c_str(), innerW - toggle, kTitleLines, &s_textCut);
    std::vector<std::string> notesShown;
    bool cut = unitTextW > innerW;
    s_textCut = s_textCut || cut;
    for (const auto& note : notes)
        for (auto& line : kit::detail::wrapLines(note.c_str(), innerW, kNoteLines, &cut)) {
            notesShown.push_back(std::move(line));
            s_textCut = s_textCut || cut;
        }
    const std::string unitShown =
        unitTextW > innerW ? kit::elide(scale.unit.c_str(), innerW) : scale.unit;
    const int titleRows = (int)labelShown.size() + (unitShown.empty() ? 0 : 1) + (int)notesShown.size();
    const float titleH = lineH * (float)titleRows;

    // Clamp the bar to what the viewport rect leaves after the title and padding. Too short to
    // carry even the two end labels: draw nothing rather than spill over the rect.
    const float chromeH = pad * 2.0f + titleH + (bar ? titleGap + lineH : 0.0f);  // + half a label above/below
    const float barH = bar ? std::min(barPref, availH - chromeH) : 0.0f;
    if (!small && (bar ? barH < lineH * 2.0f : availH < chromeH)) return;
    if (barH < barPref && !small) cached = &cachedLegend(1, vmin, vmax, barH, minGap, display);
    float boxH = chromeH + barH;

    // Shrunk to one line: a strip of the colours and the range they cover.
    std::string range;
    float strip = 0.0f;
    if (small) {
        const auto& ends = cached->ticks;   // the top value first, then the bottom one
        const std::string top = ends[0].text + (st.legendMaxOpen ? "+" : "");
        range = ends.size() > 1 ? ends[1].text + " \xe2\x80\x93 " + top : top;
        if (!scale.unit.empty()) range += " " + scale.unit;
        const float textW = ImGui::CalcTextSize(range.c_str()).x;
        strip = lineH * 2.5f;
        boxW = pad + strip + tickGap + textW + tickGap + toggle + pad;
        if (boxW > availW) { boxW -= strip + tickGap; strip = 0.0f; }
        boxH = lineH + pad;
        if (boxW > availW || boxH > availH) return;
    }

    const ImVec2 origin(c0.x + margin, c0.y + margin);
    const ImVec2 room(availW - boxW, availH - boxH);
    const ImVec2 place = interactive ? s_place : ImVec2(1.0f, 1.0f);
    ImVec2 b0(origin.x + room.x * place.x, origin.y + room.y * place.y);
    bool toggleHovered = false;
    if (interactive) {
        // Drag it anywhere in the view, double-click it back to its corner, shrink it with the button.
        const ImVec2 cursor = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(b0);
        ImGui::InvisibleButton("##vp_legend", ImVec2(boxW, boxH));
        const bool hovered = ImGui::IsItemHovered();
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        toggleHovered = hovered && bar && mouse.x >= b0.x + boxW - pad - toggle && mouse.y < b0.y + pad + toggle;
        if (ImGui::IsItemActivated()) {
            s_dragFrom = b0;
            s_onToggle = toggleHovered;
        }
        const bool wasDragging = s_dragging;
        s_dragging = ImGui::IsItemActive() && !s_onToggle &&
                     (wasDragging || ImGui::IsMouseDragging(ImGuiMouseButton_Left));
        if (s_dragging) {
            const ImVec2 by = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
            const auto fraction = [](float at, float span) {
                return span > 0.0f ? std::clamp(at / span, 0.0f, 1.0f) : 1.0f;
            };
            s_place = ImVec2(fraction(s_dragFrom.x + by.x - origin.x, room.x),
                             fraction(s_dragFrom.y + by.y - origin.y, room.y));
            b0 = ImVec2(origin.x + room.x * s_place.x, origin.y + room.y * s_place.y);
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        } else if (ImGui::IsItemDeactivated() && s_onToggle && toggleHovered) {
            s_small = !s_small;
        } else if (hovered && !toggleHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            s_place = ImVec2(1.0f, 1.0f);
        }
        if (toggleHovered) ImGui::SetTooltip(small ? "Show the full legend" : "Shrink the legend");
        else if (hovered && !s_dragging)
            ImGui::SetTooltip("%sDrag to move. Double-click to put it back.",
                              small ? (label + "\n").c_str() : "");
        ImGui::SetCursorScreenPos(cursor);
        s_rect = ImRect(b0, ImVec2(b0.x + boxW, b0.y + boxH));
        s_rectFrame = ImGui::GetFrameCount();
    }
    const ImVec2 b1(b0.x + boxW, b0.y + boxH);
    // The model is framed beside a legend at the right edge. During a drag the frame holds still.
    if (!s_dragging) {
        const bool docked = b1.x > rightLimit - 1.0f && !small;
        s_reserveW = docked ? (c1.x - b0.x) + margin : 0.0f;
    }
    s_reserveFrame = ImGui::GetFrameCount();

    // Liquid-glass v2 (contrast audit P2): the legend floats over the live RESULT colormap, so the
    // legacy fixed overlayBg pill let a saturated stress field bleed through at 0.88 alpha and
    // soften the text. adaptivePanel samples the field under the pill; glassText carries the halo.
    // Regular (not UltraThin) glass: the legend needs a solid enough backing chip to stay readable
    // over saturated result colors at native scale.
    const ui::AdaptiveSurface& surf =
        ui::adaptivePanel(ui::panelId("vp_legend"), ImRect(b0, b1), ui::GlassGroup::Hud);
    ui::glassPanel(dl, ImRect(b0, b1), ui::GlassLevel::Regular, 6.0f, surf);
    // Flow lines and strong colours run behind it: a nearly solid backing, as light or dark as the
    // surface the text was chosen for but grey, so the scene behind does not tint the colour bar.
    const float tone = 0.299f * surf.tint.x + 0.587f * surf.tint.y + 0.114f * surf.tint.z;
    const ImVec4 backing(tone, tone, tone, 0.92f);
    dl->AddRectFilled(b0, b1, ImGui::ColorConvertFloat4ToU32(backing), ui::metrics::px(6.0f));
    dl->PushClipRect(b0, b1, true);
    if (toggle > 0.0f) {
        const float y = small ? b0.y + (boxH - toggle) * 0.5f : b0.y + pad * 0.5f;
        const ImVec2 at(b1.x - pad * 0.5f - toggle, y);
        ui::paintPanelCollapse(at, ImVec2(at.x + toggle, at.y + toggle), small, toggleHovered, surf);
    }
    if (small) {
        s_textCut = false;
        const float mid = (b0.y + b1.y) * 0.5f, half = lineH * 0.3f;
        float x = b0.x + pad;
        if (strip > 0.0f) {
            // The bar on its side: its height runs along the strip.
            const float along = strip / cached->height;
            for (const auto& segment : cached->gradient)
                dl->AddRectFilledMultiColor(ImVec2(x + strip - segment.y1 * along, mid - half),
                                            ImVec2(x + strip - segment.y0 * along, mid + half),
                                            segment.bottom, segment.top, segment.top, segment.bottom);
            dl->AddRect(ImVec2(x, mid - half), ImVec2(x + strip, mid + half),
                        ImGui::ColorConvertFloat4ToU32(surf.textTertiary));
            x += strip + tickGap;
        }
        ui::glassText(dl, nullptr, ImGui::GetFontSize(), ImVec2(x, mid - ImGui::GetTextLineHeight() * 0.5f),
                      surf, range.c_str());
        dl->PopClipRect();
        return;
    }

    // Title rows: label, then the display unit.
    const ImVec2 titleTL(b0.x + pad, b0.y + pad);
    float textY = titleTL.y;
    auto row = [&](const std::string& text) {
        ui::glassText(dl, nullptr, ImGui::GetFontSize(), ImVec2(titleTL.x, textY), surf, text.c_str());
        textY += lineH;
    };
    for (const auto& line : labelShown) row(line);
    if (!unitShown.empty()) row(unitShown);
    for (const auto& line : notesShown) row(line);
    if (!bar) {
        dl->PopClipRect();
        return;
    }

    // Colour bar (top = max, bottom = min), sampled from the renderer's LUT stops.
    const ImVec2 barTL(b0.x + pad, b0.y + pad + titleH + titleGap + lineH * 0.5f);
    const ImVec2 barBR(barTL.x + barW, barTL.y + barH);
    for (const auto& segment : cached->gradient)
        dl->AddRectFilledMultiColor(ImVec2(barTL.x, barTL.y + segment.y0),
                                    ImVec2(barBR.x, barTL.y + segment.y1),
                                    segment.top, segment.top, segment.bottom, segment.bottom);
    dl->AddRect(barTL, barBR, ImGui::ColorConvertFloat4ToU32(surf.textTertiary));
    s_shown = {label, scale.unit, vmin, vmax, notes, barTL, barBR};
    s_shownFrame = ImGui::GetFrameCount();

    // Ticks: exact extremes + 1-2-5 interior values. Marks from the surface's secondary tone;
    // labels via glassText so they hold up when the pill sits over the extremes of the ramp.
    const ImU32 tick = ImGui::ColorConvertFloat4ToU32(surf.textSecondary);
    const float textH = ImGui::GetTextLineHeight();
    for (const Tick& t : cached->ticks) {
        const float y = barTL.y + barH * (1.0f - t.frac);
        dl->AddLine(ImVec2(barBR.x, y), ImVec2(barBR.x + tickL, y), tick,
                    ui::metrics::stroke(1.0f));
        ui::glassText(dl, nullptr, ImGui::GetFontSize(),
                      ImVec2(barBR.x + tickGap, y - textH * 0.5f), surf,
                      (st.legendMaxOpen && t.frac == 1.0f ? t.text + "+" : t.text).c_str());
    }
    dl->PopClipRect();
}

}  // namespace ui
