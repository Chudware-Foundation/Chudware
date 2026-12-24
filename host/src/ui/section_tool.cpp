// Chudware Section View: cuts through the model, their arrows in the view, and their panel.
#include "section_tool.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

#include "../core/app_state.h"
#include "../renderer.h"
#include "../ui_theme.h"
#include "icons.h"
#include "metrics.h"
#include "widgets/kit.h"

namespace ui {

namespace {

// The reference planes, in the order of the panel's buttons. `axis` is the one they are square to.
const char* const kPlanes[3] = {"Front", "Top", "Right"};
constexpr int kPlaneAxis[3] = {1, 2, 0};
constexpr int kFront = 0, kTop = 1, kRight = 2;

float component(const Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

void setComponent(Vec3& v, int axis, float value) {
    (axis == 0 ? v.x : axis == 1 ? v.y : v.z) = value;
}

bool projectPt(const float* m, const Vec3& w, ImVec2 vr0, ImVec2 vr1, ImVec2& out) {
    float x  = m[0]*w.x + m[4]*w.y + m[8]*w.z  + m[12];
    float y  = m[1]*w.x + m[5]*w.y + m[9]*w.z  + m[13];
    float wc = m[3]*w.x + m[7]*w.y + m[11]*w.z + m[15];
    if (wc <= 1e-4f) return false;
    out.x = vr0.x + (x / wc * 0.5f + 0.5f) * (vr1.x - vr0.x);
    out.y = vr0.y + (1.0f - (y / wc * 0.5f + 0.5f)) * (vr1.y - vr0.y);
    return true;
}

float distanceToSegment(ImVec2 p, ImVec2 a, ImVec2 b) {
    const ImVec2 q = ImLineClosestPoint(a, b, p);
    return std::sqrt(ImLengthSqr(ImVec2(p.x - q.x, p.y - q.y)));
}

}  // namespace

// Points at the side that is cut away.
Vec3 SectionTool::normal(const Cut& cut) {
    Vec3 n(0, 0, 0);
    setComponent(n, kPlaneAxis[cut.plane], cut.flip ? -1.0f : 1.0f);
    return n;
}

// Through the middle, with the side facing the viewer cut away so the cut face shows.
void SectionTool::place(const Renderer& renderer, Cut& cut) {
    Vec3 lo, hi;
    cut.placed = renderer.modelBounds(lo, hi);
    if (!cut.placed) return;
    const int axis = kPlaneAxis[cut.plane];
    cut.pos = (component(lo, axis) + component(hi, axis)) * 0.5f;
    cut.flip = component(renderer.camera().dir, axis) < -1e-3f;
}

void SectionTool::toggle(AppState& st) {
    if (m_active && m_folded) {
        m_folded = false;
        return;
    }
    m_active = !m_active;
    m_count = 0;
    if (!m_active) {
        if (st.renderer) st.renderer->clearSectionPlanes();
        return;
    }
    // Start with the plane the view looks at most squarely.
    addCut();
    if (!st.renderer) return;
    const Vec3 dir = st.renderer->camera().dir;
    for (int plane : {kFront, kTop, kRight})
        if (std::fabs(component(dir, kPlaneAxis[plane])) >
            std::fabs(component(dir, kPlaneAxis[m_cuts[0].plane])) + 1e-3f)
            m_cuts[0].plane = plane;
}

// Along the first plane no other cut uses.
void SectionTool::addCut() {
    Cut cut;
    for (int plane : {kTop, kFront, kRight})
        if (std::none_of(m_cuts, m_cuts + m_count, [&](const Cut& c) { return c.plane == plane; }))
            cut.plane = plane;
    m_cuts[m_count++] = cut;
}

void SectionTool::pushPlanes(Renderer& renderer) const {
    float normals[kMaxCuts][3], offsets[kMaxCuts];
    int count = 0;
    for (int i = 0; i < m_count; ++i) {
        const Cut& cut = m_cuts[i];
        if (!cut.shown || !cut.placed) continue;
        const Vec3 n = normal(cut);
        normals[count][0] = n.x;
        normals[count][1] = n.y;
        normals[count][2] = n.z;
        offsets[count++] = cut.flip ? -cut.pos : cut.pos;
    }
    if (count == 0) {
        renderer.clearSectionPlanes();
        return;
    }
    float cap[3];
    for (int i = 0; i < 3; ++i) cap[i] = ui::palette.partDefault[i] * 0.92f + 0.05f;
    renderer.setSectionPlanes(normals, offsets, count, cap, m_fill);
}

int SectionTool::arrowAt(ImVec2 mouse) const {
    if (!m_active) return -1;
    int best = -1;
    float reach = metrics::px(10.0f);
    for (int i = 0; i < m_count; ++i) {
        if (m_cuts[i].dragging) return i;
        if (!m_cuts[i].arrowOn) continue;
        const float d = distanceToSegment(mouse, m_cuts[i].tail, m_cuts[i].head);
        if (d <= reach) { reach = d; best = i; }
    }
    return best;
}

void SectionTool::updateAndDraw(AppState& st, Renderer& renderer, bool imgHovered, bool inSketch,
                                ImVec2 vr0, ImVec2 vr1, const ImRect& room) {
    m_panelBottom = 0.0f;
    // One-shot CHUDWARE_SECTION=1..3: that many cuts from the start, for captures. The panel stays
    // folded unless CHUDWARE_SECTION_PANEL=1.
    if (!m_envChecked) {
        m_envChecked = true;
        const char* env = std::getenv("CHUDWARE_SECTION");
        const int count = env ? env[0] - '0' : 0;
        if (count >= 1 && count <= kMaxCuts) {
            m_active = true;
            while (m_count < count) addCut();
            const char* panel = std::getenv("CHUDWARE_SECTION_PANEL");
            m_folded = !(panel && panel[0] == '1');
        }
    }
    if (!m_active) return;

    if (inSketch) {  // the sketch needs the whole model
        for (Cut& cut : m_cuts) cut.arrowOn = cut.dragging = false;
        renderer.clearSectionPlanes();
        return;
    }

    // Place new cuts, and those another model or an edit left outside.
    Vec3 lo, hi;
    if (renderer.modelBounds(lo, hi))
        for (int i = 0; i < m_count; ++i) {
            const int axis = kPlaneAxis[m_cuts[i].plane];
            if (!m_cuts[i].placed || m_cuts[i].pos < component(lo, axis) ||
                m_cuts[i].pos > component(hi, axis))
                place(renderer, m_cuts[i]);
        }

    for (int i = 0; i < m_count; ++i) drawCut(renderer, i, vr0, vr1);
    drawPanel(st, renderer, room);

    if (m_active && imgHovered && !ImGui::GetIO().WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        m_folded = false;
        toggle(st);
    }
    if (m_active) pushPlanes(renderer);
}

// The cut's outline around the model and the arrow that moves it.
void SectionTool::drawCut(const Renderer& renderer, int index, ImVec2 vr0, ImVec2 vr1) {
    Cut& cut = m_cuts[index];
    cut.arrowOn = false;
    Vec3 lo, hi;
    if (!cut.shown || !renderer.modelBounds(lo, hi)) {
        cut.dragging = false;
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const auto& pal = ui::palette;
    const float* mvp = renderer.camera().mvp.m;
    const float radius = renderer.modelRadius();
    const int axis = kPlaneAxis[cut.plane], uAxis = (axis + 1) % 3, vAxis = (axis + 2) % 3;
    const Vec3 n = normal(cut);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    if (cut.dragging) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            const float along = (io.MousePos.x - cut.dragStartMouse.x) * cut.dragPerPx.x +
                                (io.MousePos.y - cut.dragStartMouse.y) * cut.dragPerPx.y;
            cut.pos = std::clamp(cut.dragStartPos + along, component(lo, axis), component(hi, axis));
        } else {
            cut.dragging = false;
        }
    }

    const float margin = radius * 0.12f;
    Vec3 corner[4];
    ImVec2 quad[4];
    bool quadOk = true;
    for (int i = 0; i < 4; ++i) {
        setComponent(corner[i], axis, cut.pos);
        setComponent(corner[i], uAxis, i == 1 || i == 2 ? component(hi, uAxis) + margin
                                                        : component(lo, uAxis) - margin);
        setComponent(corner[i], vAxis, i >= 2 ? component(hi, vAxis) + margin
                                              : component(lo, vAxis) - margin);
        quadOk = projectPt(mvp, corner[i], vr0, vr1, quad[i]) && quadOk;
    }
    const Vec3 center = (corner[0] + corner[2]) * 0.5f;
    ImVec2 unit;
    const bool arrowOk = projectPt(mvp, center, vr0, vr1, cut.tail) &&
                         projectPt(mvp, center + n * (radius * 0.6f), vr0, vr1, cut.head) &&
                         projectPt(mvp, center + n, vr0, vr1, unit);
    const ImVec2 shaft(cut.head.x - cut.tail.x, cut.head.y - cut.tail.y);
    const float length = std::sqrt(ImLengthSqr(shaft));
    // Seen end on there is no direction to drag in; the panel's slider still moves the cut.
    cut.arrowOn = arrowOk && length > metrics::px(6.0f);

    bool hovered = false;
    if (cut.arrowOn && arrowAt(io.MousePos) == index) {
        ImRect hit(ImMin(cut.tail, cut.head), ImMax(cut.tail, cut.head));
        hit.Expand(metrics::px(10.0f));
        ImGui::SetCursorScreenPos(hit.Min);
        ImGui::PushID(index);
        ImGui::InvisibleButton("##section_arrow", hit.GetSize());
        ImGui::PopID();
        hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemActivated()) {
            // Model units per pixel along the arrow on screen; `pos` runs against a flipped arrow.
            const ImVec2 perUnit(unit.x - cut.tail.x, unit.y - cut.tail.y);
            const float k = (cut.flip ? -1.0f : 1.0f) / std::max(ImLengthSqr(perUnit), 1e-12f);
            cut.dragging = true;
            cut.dragStartPos = cut.pos;
            cut.dragStartMouse = io.MousePos;
            cut.dragPerPx = ImVec2(perUnit.x * k, perUnit.y * k);
        }
    }

    const bool hot = hovered || cut.dragging;
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    const ImU32 accent = Palette::toU32(pal.accent);
    if (quadOk) {
        const bool lit = hot || m_pointedAt == index;
        float fill[4];
        Palette::withAlpha(pal.accent, fill, lit ? 0.12f : 0.05f);
        dl->AddConvexPolyFilled(quad, 4, Palette::toU32(fill));
        dl->AddPolyline(quad, 4, accent, ImDrawFlags_Closed, metrics::stroke(lit ? 2.4f : 1.4f));
    }
    if (!cut.arrowOn) return;
    float rimF[4];
    Palette::withAlpha(pal.modelEdge, rimF, 0.8f);
    const ImU32 rim = Palette::toU32(rimF);
    if (hot)
        dl->AddLine(cut.tail, cut.head, Palette::toU32(pal.accentSoft), metrics::px(9.0f));
    dl->AddLine(cut.tail, cut.head, rim, metrics::px(5.0f));
    dl->AddLine(cut.tail, cut.head, accent, metrics::px(3.0f));
    const ImVec2 dir(shaft.x / length, shaft.y / length), side(-dir.y, dir.x);
    const float size = metrics::px(11.0f);
    auto tip = [&](float grow, ImU32 color) {
        const ImVec2 base(cut.head.x - dir.x * size, cut.head.y - dir.y * size);
        const float half = size * 0.55f + grow;
        dl->AddTriangleFilled(ImVec2(cut.head.x + dir.x * grow * 2.0f, cut.head.y + dir.y * grow * 2.0f),
                              ImVec2(base.x + side.x * half, base.y + side.y * half),
                              ImVec2(base.x - side.x * half, base.y - side.y * half), color);
    };
    tip(metrics::px(1.2f), rim);
    tip(0.0f, accent);
    dl->AddCircleFilled(cut.tail, metrics::px(5.0f), rim);
    dl->AddCircleFilled(cut.tail, metrics::px(4.0f), accent);
}

void SectionTool::drawPanel(AppState& st, const Renderer& renderer, const ImRect& room) {
    m_pointedAt = -1;
    if (room.GetWidth() < metrics::px(150.0f) || room.GetHeight() < metrics::px(60.0f)) return;
    const float width = std::min(metrics::px(m_folded ? 210.0f : 316.0f), room.GetWidth());
    ImGui::SetNextWindowPos(ImVec2(room.Max.x - width, room.Min.y), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, room.GetHeight()));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metrics::px(12.0f), metrics::px(9.0f)));
    const bool open = kit::toolWindowBegin(
        "Section View###section_view", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar();
    bool end = false;
    if (open) {
        // Title row: what this is, fold it away, end it.
        const float h = ImGui::GetFrameHeight();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float right = at.x + ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
        ui::drawIconGlass(dl, "section_view", ImVec2(at.x + h * 0.3f, at.y + h * 0.5f),
                          metrics::iconHeader(), ink, 0);
        if (st.fonts.medium) ImGui::PushFont(st.fonts.medium);
        dl->AddText(ImVec2(at.x + h * 0.9f, at.y + (h - ImGui::GetTextLineHeight()) * 0.5f), ink,
                    "Section View");
        if (st.fonts.medium) ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(right - h * 2.0f, at.y));
        const bool wasFolded = m_folded;
        if (kit::iconButton("fold", "", wasFolded ? "Show the settings"
                                                  : "Hide the settings and keep the section"))
            m_folded = !m_folded;
        ui::chevron(dl, ImVec2(right - h * 1.5f, at.y + h * 0.5f), h * 0.17f,
                    wasFolded ? IM_PI * 0.5f : -IM_PI * 0.5f, ink);
        ImGui::SetCursorScreenPos(ImVec2(right - h, at.y));
        end = kit::iconButton("end", "", "End the section view (Esc)");
        const ImVec2 x(right - h * 0.5f, at.y + h * 0.5f);
        const float arm = h * 0.16f;
        dl->AddLine(ImVec2(x.x - arm, x.y - arm), ImVec2(x.x + arm, x.y + arm), ink, metrics::stroke(1.6f));
        dl->AddLine(ImVec2(x.x - arm, x.y + arm), ImVec2(x.x + arm, x.y - arm), ink, metrics::stroke(1.6f));

        if (!wasFolded) {
            kit::rule();
            int remove = -1;
            for (int i = 0; i < m_count; ++i) {
                ImGui::PushID(i);
                const ImVec2 top = ImGui::GetCursorScreenPos();
                if (drawCutControls(st, renderer, i)) remove = i;
                const ImRect block(top, ImVec2(right, ImGui::GetCursorScreenPos().y));
                if (m_count > 1 && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                    block.Contains(ImGui::GetIO().MousePos))
                    m_pointedAt = i;
                kit::rule();
                ImGui::PopID();
            }
            if (remove >= 0) {
                std::move(m_cuts + remove + 1, m_cuts + m_count, m_cuts + remove);
                --m_count;
                m_pointedAt = -1;
            }
            const float addW = ImGui::CalcTextSize("Add a cut").x + kit::padX() * 2.0f;
            const float rowY = ImGui::GetCursorScreenPos().y;
            kit::checkbox("fill", "Fill cut faces", &m_fill,
                          "Show the cut as solid material instead of a hollow shell.");
            if (right - at.x > addW + ImGui::GetItemRectSize().x + h)
                ImGui::SetCursorScreenPos(ImVec2(right - addW, rowY));
            if (kit::secondaryButton("Add a cut", m_count < kMaxCuts, "Three cuts is the most.",
                                     ImVec2(addW, 0)))
                addCut();
        }
        m_panelBottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
    }
    ImGui::End();
    if (end) {
        m_folded = false;
        toggle(st);
    }
}

// Which plane, which side, and where. Returns true when this cut is to be removed.
bool SectionTool::drawCutControls(AppState& st, const Renderer& renderer, int index) {
    Cut& cut = m_cuts[index];
    const float gap = ImGui::GetStyle().ItemSpacing.x, h = ImGui::GetFrameHeight();
    const float avail = ImGui::GetContentRegionAvail().x;
    bool remove = false;
    if (m_count > 1) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::AlignTextToFramePadding();
        kit::dimText(("Cut " + std::to_string(index + 1)).c_str());
        ImGui::SetCursorScreenPos(ImVec2(at.x + avail - h * 2.0f, at.y));
        if (kit::iconButton("show", "hide_show_eye", cut.shown ? "Turn this cut off" : "Turn this cut on",
                            true, cut.shown ? kit::Tone::Accent : kit::Tone::Neutral))
            cut.shown = !cut.shown;
        ImGui::SetCursorScreenPos(ImVec2(at.x + avail - h, at.y));
        remove = kit::iconButton("remove", "delete", "Remove this cut");
    }

    ImGui::BeginDisabled(!cut.shown);
    static const char* const kTips[3] = {"Cut parallel to the Front plane",
                                         "Cut parallel to the Top plane",
                                         "Cut parallel to the Right plane"};
    const float flipW = ImGui::CalcTextSize("Flip").x + kit::padX() * 2.0f;
    const float centerW = ImGui::CalcTextSize("Center").x + kit::padX() * 2.0f;
    const float beside = avail - flipW - centerW - gap * 2.0f;
    const bool oneRow = beside >= (ImGui::CalcTextSize("Front").x + metrics::px(10.0f)) * 3.0f;
    if (kit::segmented("plane", kPlanes, 3, &cut.plane, oneRow ? beside : avail, kTips))
        place(renderer, cut);
    if (oneRow) ImGui::SameLine(0.0f, gap);
    if (kit::secondaryButton("Flip", true, nullptr, ImVec2(flipW, 0))) cut.flip = !cut.flip;
    kit::itemTooltip("Cut away the other side.");
    ImGui::SameLine(0.0f, gap);

    Vec3 lo, hi;
    const bool ready = renderer.modelBounds(lo, hi);
    const int axis = kPlaneAxis[cut.plane];
    const float from = component(lo, axis), to = component(hi, axis);
    if (kit::secondaryButton("Center", ready, "Open a model to cut.", ImVec2(centerW, 0)))
        cut.pos = (from + to) * 0.5f;
    kit::itemTooltip("Move the cut to the middle of the model.");
    kit::fieldSlider("pos", "", &cut.pos, from, to,
                     kit::FieldOpts().withScale(st.ips() ? 1.0 / 25.4 : 1.0).withSigFigs(5)
                         .withUnit(st.ips() ? kit::Unit::in : kit::Unit::mm)
                         .withDisabled(!ready)
                         .withTip("Where the cut goes through the model. You can also drag its arrow in the view."));
    ImGui::EndDisabled();
    return remove;
}

}  // namespace ui
