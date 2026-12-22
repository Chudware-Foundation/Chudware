#include "tour.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "imgui.h"
#include "imgui_internal.h"

#include "../core/app_state.h"
#include "../ui_theme.h"
#include "layout.h"
#include "widgets/kit.h"

namespace ui {
namespace {

using WS = AppState::Workspace;

// One tour stop. `anchor` names the spotlight target: keys joined by '+' are united into one
// rect, and alternatives separated by '|' are tried in order (the compact title bar folds Search
// and Settings into its More chip). nullptr shows a centered card with no spotlight.
struct Step {
    const char* title;
    const char* body;
    const char* anchor;
    int workspace = -1;  // AppState::Workspace to switch to when the step opens, or -1
    int ribbonTab = -1;  // AppState::RibbonTab to select when the step opens, or -1
    const char* tips[5] = {};
};

constexpr int ws(WS w) { return static_cast<int>(w); }

const Step kSteps[] = {
    {"Welcome to Chudware",
     "This short tour shows where everything is: the workspaces and their tools, the panels "
     "around the 3D view, search, settings and Copilot. It takes about two minutes.",
     nullptr, ws(WS::Model), AppState::RT_Features,
     {"Next or the Right arrow key moves on; Back or Left goes back.",
      "Skip tour or Esc closes it at any step.",
      "Restart it any time from File > Guided tour."}},

    {"The File menu",
     "Create, open, import, save and export documents here. Recent files, View options "
     "(ribbon, panels, themes, Reset layout) and searchable help live in this menu too.",
     "title.file", -1, -1,
     {"New part: Ctrl+N. Open: Ctrl+O. Save: Ctrl+S.",
      "Export writes STEP, IGES, STL, 3MF, glTF, DXF and more."}},

    {"Workspaces",
     "Each tab is a workspace for one kind of work on the same document. Switching never closes "
     "anything; the ribbon below changes to that workspace's tools. Let's visit each one.",
     "title.workspaces", -1, -1,
     {}},

    {"Model: features",
     "Model is where parts and assemblies are built. The Features tab turns sketches into "
     "solids and refines them.",
     "title.workspaces+ribbon", ws(WS::Model), AppState::RT_Features,
     {"3D Body: Extrude, Revolve, Sweep and Loft, each with a cut.",
      "Dress-up: Fillet, Chamfer, Shell, Draft and Rib.",
      "Hole Wizard, Thread, Linear/Circular Pattern and Mirror.",
      "Reference planes, axes and points, and multi-body Combine and Split."}},

    {"Model: sketching",
     "Every feature starts from a sketch. Pick New Sketch, then a plane or a flat face, and "
     "draw with these tools.",
     "ribbon", ws(WS::Model), AppState::RT_Sketch,
     {"Draw: lines, rectangles, circles, arcs, polygons, slots and splines. A button with an "
      "arrow keeps your last choice.",
      "Dimension and Relations make the sketch exact and fully defined.",
      "Exit Sketch returns to the Features tab."}},

    {"Model: more ribbon tabs",
     "The other Model tabs cover the rest of part and assembly design.",
     "ribbon", ws(WS::Model), AppState::RT_Evaluate,
     {"Evaluate: measure, section, mass properties and geometry checks.",
      "Sheet Metal, Weldments and Surfaces for specialised bodies. Right-click the tab row to "
      "hide any of them.",
      "Appearance: materials and colors.",
      "Assembly appears when an assembly is open: components, mates and interference."}},

    {"Explorer and Feature Manager",
     "This column starts on the Explorer, which shows your project's files. With a part or "
     "assembly open, the Feature Manager tab lists every sketch and feature in build order.",
     "leftpane", ws(WS::Model), AppState::RT_Features,
     {"In the Feature Manager, double-click a feature to edit it, or drag the rollback bar.",
      "Configurations switches between the versions of a part or assembly.",
      "Feature forms, Measure, Equations and sketch relations open here too.",
      "Changes lists files changed since your last checkpoint.",
      "Drag the column's right edge to resize it; the chevron collapses it."}},

    {"The 3D viewport",
     "Your model is drawn here. Click a face, edge or vertex to select it, or right-click it for "
     "the commands that use it, such as Sketch, Fillet, Mate and Measure.",
     "viewport", ws(WS::Model), -1,
     {"Middle mouse drag: orbit. Right drag or Ctrl+middle drag: pan.",
      "Scroll wheel: zoom toward the cursor. Shift+middle drag also zooms.",
      "Double-click the middle button to zoom to fit.",
      "Ctrl+1 to Ctrl+7 turn to a standard view; Ctrl+8 faces the selection.",
      "S opens a small toolbar of common commands at the pointer."}},

    {"Drawing",
     "Make 2D engineering drawings from your parts and assemblies.",
     "title.workspaces+ribbon", ws(WS::Drawing), -1,
     {"View Layout: standard, projected, section and detail views; sheets and scale.",
      "Annotation: dimensions, GD&T, notes and tables such as the BOM."}},

    {"Simulate",
     "Check a design before you build it. Each study type has its own ribbon tab: Static, Modal, "
     "Flow, Thermal, Fatigue, Motion, EM, Topology, Piping and Hydraulics.",
     "title.workspaces+ribbon", ws(WS::Simulate), -1,
     {"Create a study, assign materials, add fixtures and loads, mesh, then Run.",
      "Results appear on the model with a color legend."}},

    {"Electronics",
     "Keep circuit boards next to the mechanical model. Projects are KiCad projects: preview "
     "them here and edit them in KiCad.",
     "title.workspaces+ribbon", ws(WS::Electronics), -1,
     {"PCB Design: open KiCad, autoroute, run DRC, bring the board into 3D and export "
      "fabrication files.",
      "Schematic: run ERC, simulate, and export the netlist, PDF or BOM."}},

    {"Manufacture",
     "Turn the model into machine code: set up a job, choose tools, add 2.5D, hole, 3D and "
     "turning operations, simulate material removal and post NC output.",
     "title.workspaces+ribbon", ws(WS::Manufacture), -1,
     {"The strip under the ribbon shows whether the machine connection is Offline or Live."}},

    {"PLM",
     "Project history and release management for the open project folder: Overview, Files, "
     "History, Releases, Planning and Team.",
     "title.workspaces", ws(WS::PLM), -1,
     {"Save a checkpoint on Overview; compare or restore earlier versions in History.",
      "PLM has its own guided tour in its More... menu."}},

    {"Parts Library",
     "Browse standard and catalog parts (fasteners, bearings, profiles and more) and insert "
     "them into your design.",
     "title.workspaces", ws(WS::PartsLibrary), -1, {}},

    {"AI workspace",
     "A full-size view for longer Copilot work: the run overview, plan, files, sessions and "
     "usage in one place.",
     "title.workspaces", ws(WS::AI), -1, {}},

    {"Reverse Engineering",
     "Rebuild a model from scans, photos or drawings: add sources, set the scale, reconstruct "
     "and deliver an editable part.",
     "title.workspaces+ribbon", ws(WS::ReverseEng), -1, {}},

    {"Copilot",
     "Ask Copilot to explain, model or change the design in plain language. It works on the "
     "same document you do, and every change shows up in the feature tree.",
     "copilot", ws(WS::Model), AppState::RT_Features,
     {"Local CAD needs no account; Copilot uses the AI provider you connect in Settings.",
      "Show or hide it with File > View > AI Panel."}},

    {"Search",
     "Find any command, view, file action or setting by name, including its SolidWorks name.",
     "title.search|title.more", -1, -1,
     {"Shortcut: Ctrl+P. Pick a result with the arrow keys and Enter."}},

    {"Settings",
     "Make Chudware yours.",
     "title.settings|title.more", -1, -1,
     {"Appearance: theme, UI scale, glass and motion.",
      "Document: units and display quality.",
      "Workspace and Integrations: the project folder and cloud mirroring.",
      "AI: providers, models and Copilot behavior.",
      "Diagnostics: engine status, repair and the profiler."}},

    {"Web",
     "Opens a built-in browser over the workspace for docs, vendor catalogs and datasheets. "
     "Click it again, or any workspace tab, to come back; the page stays open.",
     "title.web", -1, -1, {}},

    {"Active project",
     "Shows the project folder Chudware is working in. Click it to pick or open a project; "
     "PLM history and the Explorer follow it.",
     "title.project", -1, -1, {}},

    {"Status bar",
     "Status at a glance: what you are editing, the unit system, the display style, solver "
     "and rebuild activity, and background setup progress.",
     "statusbar", -1, -1, {}},

    {"You're ready",
     "That's the tour. Choose New Part, then New Sketch, or open an existing file "
     "from the File menu.",
     nullptr, ws(WS::Model), AppState::RT_Features,
     {"Restart this tour any time from File > Guided tour."}},
};
constexpr int kStepCount = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));

struct Anchor {
    ImRect rect;
    int frame = -100;
};

struct TourState {
    bool gateRead = false;
    bool wantAuto = false;   // first run: open once nothing else is in the way
    int clearFrames = 0;     // consecutive frames with no modal open
    bool active = false;
    int step = 0;
    int appliedStep = -1;    // the step whose workspace/ribbon switch has run
    ImRect spot;             // eased spotlight rect (screen px)
    bool spotValid = false;
    float cardH = 0.0f;      // last frame's card height, for placement
    std::unordered_map<std::string, Anchor> anchors;
};

TourState s_tour;

// Owns the keyboard while the tour is up, so its keys never also reach the app under it.
ImGuiID keyOwner() { return ImHashStr("##startup_tour_keys"); }

bool keyPressed(ImGuiKey key) { return ImGui::IsKeyPressed(key, ImGuiInputFlags_None, keyOwner()); }

int readCompletedVersion() {
    try {
        const nlohmann::json config = readConfigJson();
        const auto tour = config.find("startup_tour");
        if (tour == config.end() || !tour->is_object()) return 0;
        const auto v = tour->find("completed_version");
        if (v != tour->end() && v->is_number_integer()) return v->get<int>();
    } catch (...) {
        // An unreadable gate counts as not completed.
    }
    return 0;
}

void saveCompleted(AppState& st) {
    const bool ok = updateConfigJson([](nlohmann::json& config) {
        nlohmann::json tour = nlohmann::json::object();
        const auto existing = config.find("startup_tour");
        if (existing != config.end() && existing->is_object()) tour = *existing;
        tour["completed_version"] = kStartupTourVersion;
        config["startup_tour"] = std::move(tour);
    });
    if (!ok) st.addLog("[warn] The guided tour could not be marked as seen; it may open again.");
}

void finish(AppState& st) {
    s_tour.active = false;
    s_tour.appliedStep = -1;
    s_tour.spotValid = false;
    st.activeWorkspace = WS::Model;
    st.ribbonTab = AppState::RT_Features;
    saveCompleted(st);
}

void goTo(int step) {
    s_tour.step = std::clamp(step, 0, kStepCount - 1);
}

bool lookupAnchor(const std::string& key, ImRect& out) {
    if (key == "viewport") {
        const OverlayBand& b = overlayBand();
        if (!b.valid) return false;
        out = ImRect(b.minX, b.minY, b.maxX, b.maxY);
        return true;
    }
    // Pinned columns and the status bar are whole windows: read last frame's geometry.
    const char* window = nullptr;
    if (key == "leftpane") window = "FeatureManager##LeftPane";
    else if (key == "copilot") window = "Copilot###AI";
    else if (key == "statusbar") window = "##StatusBar";
    if (window) {
        ImGuiWindow* w = ImGui::FindWindowByName(window);
        if (!w || !w->WasActive || w->Hidden || w->Size.x < 4.0f || w->Size.y < 4.0f) return false;
        out = w->Rect();
        return true;
    }
    const auto it = s_tour.anchors.find(key);
    if (it == s_tour.anchors.end() || it->second.frame < ImGui::GetFrameCount() - 1) return false;
    out = it->second.rect;
    return out.GetWidth() > 0.0f && out.GetHeight() > 0.0f;
}

// Resolve "a+b|c": the first alternative with any part present, its present parts united (a
// workspace with no ribbon still spotlights its tab strip).
bool resolveAnchor(const char* spec, ImRect& out) {
    if (!spec) return false;
    const std::string all(spec);
    size_t altStart = 0;
    while (altStart <= all.size()) {
        const size_t altEnd = std::min(all.find('|', altStart), all.size());
        const std::string alt = all.substr(altStart, altEnd - altStart);
        bool any = false;
        ImRect united;
        size_t partStart = 0;
        while (partStart <= alt.size()) {
            const size_t partEnd = std::min(alt.find('+', partStart), alt.size());
            ImRect r;
            if (lookupAnchor(alt.substr(partStart, partEnd - partStart), r)) {
                if (any) united.Add(r); else united = r;
                any = true;
            }
            partStart = partEnd + 1;
        }
        if (any) { out = united; return true; }
        altStart = altEnd + 1;
    }
    return false;
}

void applyStep(AppState& st) {
    if (s_tour.appliedStep == s_tour.step) return;
    s_tour.appliedStep = s_tour.step;
    const Step& step = kSteps[s_tour.step];
    if (step.workspace >= 0) {
        st.activeWorkspace = static_cast<WS>(step.workspace);
        st.showWeb = false;
    }
    if (step.ribbonTab >= 0) st.ribbonTab = step.ribbonTab;
    if (step.anchor && std::strcmp(step.anchor, "copilot") == 0) st.showAIPanel = true;
}

// Dim everything outside `hole`, then ring the hole in the accent color with a slow pulse.
void drawSpotlight(ImDrawList* dl, const ImRect& screen, const ImRect* hole, float alpha) {
    const ImU32 dim = IM_COL32(0, 0, 0, static_cast<int>(170 * alpha));
    if (!hole) {
        dl->AddRectFilled(screen.Min, screen.Max, dim);
        return;
    }
    const ImRect h(ImMax(hole->Min, screen.Min), ImMin(hole->Max, screen.Max));
    dl->AddRectFilled(screen.Min, ImVec2(screen.Max.x, h.Min.y), dim);
    dl->AddRectFilled(ImVec2(screen.Min.x, h.Max.y), screen.Max, dim);
    dl->AddRectFilled(ImVec2(screen.Min.x, h.Min.y), ImVec2(h.Min.x, h.Max.y), dim);
    dl->AddRectFilled(ImVec2(h.Max.x, h.Min.y), ImVec2(screen.Max.x, h.Max.y), dim);

    const float S = uiScale;
    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.0f);
    const float* a = palette.accent;
    auto accent = [&](float al) {
        return ImGui::ColorConvertFloat4ToU32(ImVec4(a[0], a[1], a[2], al * alpha));
    };
    const float round = 6.0f * S;
    dl->AddRect(h.Min, h.Max, accent(1.0f), round, 0, 2.0f * S);
    const float grow = (3.0f + 3.0f * pulse) * S;
    dl->AddRect(ImVec2(h.Min.x - grow, h.Min.y - grow), ImVec2(h.Max.x + grow, h.Max.y + grow),
                accent(0.25f + 0.35f * (1.0f - pulse)), round + grow, 0, 2.0f * S);
}

// Place the card next to the spotlight: below, above, right, left, else inside it.
ImVec2 placeCard(const ImRect& screen, const ImRect* hole, ImVec2 size) {
    const float gap = 16.0f * uiScale;
    const float margin = 12.0f * uiScale;
    auto clampX = [&](float x) {
        return std::clamp(x, screen.Min.x + margin, std::max(screen.Min.x + margin,
                                                              screen.Max.x - size.x - margin));
    };
    auto clampY = [&](float y) {
        return std::clamp(y, screen.Min.y + margin, std::max(screen.Min.y + margin,
                                                              screen.Max.y - size.y - margin));
    };
    if (!hole) return ImVec2(screen.GetCenter().x - size.x * 0.5f,
                             screen.GetCenter().y - size.y * 0.5f);
    const ImRect& h = *hole;
    const float cx = h.GetCenter().x - size.x * 0.5f;
    const float cy = h.GetCenter().y - size.y * 0.5f;
    if (h.Max.y + gap + size.y + margin <= screen.Max.y) return ImVec2(clampX(cx), h.Max.y + gap);
    if (h.Min.y - gap - size.y - margin >= screen.Min.y)
        return ImVec2(clampX(cx), h.Min.y - gap - size.y);
    if (h.Max.x + gap + size.x + margin <= screen.Max.x) return ImVec2(h.Max.x + gap, clampY(cy));
    if (h.Min.x - gap - size.x - margin >= screen.Min.x)
        return ImVec2(h.Min.x - gap - size.x, clampY(cy));
    return ImVec2(clampX(cx), clampY(h.Max.y - size.y - gap));
}

ImRect easeRect(const ImRect& from, const ImRect& to, float t) {
    return ImRect(ImLerp(from.Min, to.Min, t), ImLerp(from.Max, to.Max, t));
}

void drawCard(AppState& st, ImVec2 pos, float width) {
    const Step& step = kSteps[s_tour.step];
    const float S = uiScale;
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
    // Opaque, not glass: the card sits over busy chrome and must stay readable.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(palette.toU32(palette.popupBg)));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(palette.toU32(palette.border)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * S, 16.0f * S));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * S);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoDocking;
    if (ImGui::Begin("##startup_tour_card", nullptr, flags)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        char counter[32];
        std::snprintf(counter, sizeof(counter), "Step %d of %d", s_tour.step + 1, kStepCount);
        kit::progressBar((s_tour.step + 1) / static_cast<float>(kStepCount), counter);
        kit::gapRow();

        if (st.fonts.h1) ImGui::PushFont(st.fonts.h1);
        ImGui::TextWrapped("%s", step.title);
        if (st.fonts.h1) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 2.0f * S));
        ImGui::TextWrapped("%s", step.body);
        bool anyTip = false;
        for (const char* tip : step.tips) {
            if (!tip) break;
            if (!anyTip) ImGui::Dummy(ImVec2(0, 4.0f * S));
            anyTip = true;
            ImGui::PushStyleColor(ImGuiCol_Text, palette.toU32(palette.textDim));
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextWrapped("%s", tip);
            ImGui::PopStyleColor();
        }
        kit::gapSection();

        const bool first = s_tour.step == 0;
        const bool last = s_tour.step + 1 == kStepCount;
        if (!last) {
            if (kit::secondaryButton("Skip tour")) finish(st);
            ImGui::SameLine();
        }
        // Back / Next sit at the right edge of the card.
        const ImGuiStyle& style = ImGui::GetStyle();
        const char* nextLabel = first ? "Start tour" : last ? "Finish" : "Next";
        const float backW = first ? 0.0f
                                  : ImGui::CalcTextSize("Back").x + style.FramePadding.x * 2.0f +
                                        style.ItemSpacing.x;
        const float nextW = ImGui::CalcTextSize(nextLabel).x + style.FramePadding.x * 2.0f;
        const float right = ImGui::GetWindowContentRegionMax().x;
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - backW - nextW));
        if (!first) {
            if (kit::secondaryButton("Back")) goTo(s_tour.step - 1);
            ImGui::SameLine();
        }
        if (kit::primaryButton(nextLabel)) {
            if (last) finish(st);
            else goTo(s_tour.step + 1);
        }
        s_tour.cardH = ImGui::GetWindowHeight();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

}  // namespace

void tourAnchor(const char* key, ImVec2 min, ImVec2 max) {
    Anchor& a = s_tour.anchors[key];
    a.rect = ImRect(min, max);
    a.frame = ImGui::GetFrameCount();
}

void startStartupTour(int step) {
    s_tour.active = true;
    s_tour.wantAuto = false;
    goTo(step);
    s_tour.appliedStep = -1;
    s_tour.spotValid = false;
}

bool startupTourActive() { return s_tour.active; }

int startupTourStepCount() { return kStepCount; }

void holdStartupTourKeyboard() {
    // A modal over the tour owns input (see drawStartupTour).
    if (!s_tour.active || ImGui::GetTopMostPopupModal()) return;
    // Until release, not only this frame: ImGui's own Esc handling runs inside NewFrame, and a key
    // still held when the tour closes must not reach the app either.
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; ++key)
        if (!ImGui::IsMouseKey(static_cast<ImGuiKey>(key)))
            ImGui::SetKeyOwner(static_cast<ImGuiKey>(key), keyOwner(),
                               ImGuiInputFlags_LockUntilRelease);
    ImGui::GetIO().InputQueueCharacters.resize(0);
}

void drawStartupTour(AppState& st) {
    if (!s_tour.gateRead) {
        s_tour.gateRead = true;
        // Headless captures photograph the surface under test, never the tour.
        const char* shot = std::getenv("CHUDWARE_SHOT");
        const bool headlessShot = shot && *shot;
        s_tour.wantAuto = !headlessShot && readCompletedVersion() < kStartupTourVersion;
    }

    // A modal (the first-run setup wizard, Settings, a file prompt) owns input; the tour waits
    // for it and then for a short quiet spell so it never opens over a dialog about to appear.
    const bool modalOpen = ImGui::GetTopMostPopupModal() != nullptr;
    s_tour.clearFrames = modalOpen ? 0 : s_tour.clearFrames + 1;
    if (s_tour.wantAuto && !s_tour.active && s_tour.clearFrames > 30) startStartupTour();
    if (!s_tour.active || modalOpen) return;

    applyStep(st);

    // Keyboard: Right/Enter next, Left back, Esc skip.
    if (keyPressed(ImGuiKey_Escape)) { finish(st); return; }
    if (keyPressed(ImGuiKey_RightArrow) || keyPressed(ImGuiKey_Enter) ||
        keyPressed(ImGuiKey_KeypadEnter)) {
        if (s_tour.step + 1 < kStepCount) goTo(s_tour.step + 1);
        else { finish(st); return; }
        applyStep(st);
    }
    if (keyPressed(ImGuiKey_LeftArrow) && s_tour.step > 0) {
        goTo(s_tour.step - 1);
        applyStep(st);
    }

    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImRect screen(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y));
    const float S = uiScale;

    ImRect target;
    const bool hasTarget = resolveAnchor(kSteps[s_tour.step].anchor, target);
    if (hasTarget) {
        target.Expand(4.0f * S);
        target.ClipWith(screen);
        // Glide between targets instead of jumping.
        const float t = 1.0f - std::exp(-ImGui::GetIO().DeltaTime * 14.0f);
        s_tour.spot = s_tour.spotValid ? easeRect(s_tour.spot, target, t) : target;
        s_tour.spotValid = true;
    } else {
        s_tour.spotValid = false;
    }

    // Full-window input shield: swallows clicks and hover so the app under the tour stays still.
    ImGui::SetNextWindowPos(vp->Pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->Size, ImGuiCond_Always);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const ImGuiWindowFlags shieldFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##startup_tour_shield", nullptr, shieldFlags)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImGui::InvisibleButton("##startup_tour_block", vp->Size);
        drawSpotlight(ImGui::GetWindowDrawList(), screen, s_tour.spotValid ? &s_tour.spot : nullptr,
                      1.0f);
    }
    ImGui::End();
    ImGui::PopStyleVar(2);

    const float width = std::min(400.0f * S, vp->Size.x - 24.0f * S);
    const float height = s_tour.cardH > 0.0f ? s_tour.cardH : 220.0f * S;
    const ImVec2 pos = placeCard(screen, s_tour.spotValid ? &target : nullptr, ImVec2(width, height));
    drawCard(st, pos, width);
}

}  // namespace ui
