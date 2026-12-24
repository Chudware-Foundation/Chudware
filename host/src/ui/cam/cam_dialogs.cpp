// Manufacture job commands and their dialogs: open / save, undo, one-click program, sheet cutting,
// bend plan, nesting and the setup sheet.
#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "../../core/app_state.h"
#include "../../ui_theme.h"
#include "../file_dialog.h"
#include "../metrics.h"
#include "cam_internal.h"
#include "cam_panel.h"
#include "ui/widgets/kit.h"

namespace ui {
namespace camui {

using nlohmann::json;

namespace {

constexpr const char* kJobFilter = "Chudware CAM job (*.cam+)\0*.cam+\0All files (*.*)\0*.*\0";
const char* const kProcesses[] = {"laser", "plasma", "waterjet"};
const char* const kProcessNames[] = {"Laser", "Plasma", "Waterjet"};
const char* const kProcessPost[] = {"grbl_laser", "mach3_plasma", "waterjet"};
const char* const kProcessTool[] = {"laser_head", "plasma_torch", "waterjet_head"};
const double kProcessKerf[] = {0.2, 1.5, 0.9};

bool dialogsOff() { return std::getenv("CHUDWARE_NO_FILE_DIALOGS") != nullptr; }

struct {
    // "Save this job first?" before a command that replaces the job.
    std::string replaceCmd;
    bool askReplace = false;
    bool replaceOk = false;

    bool openAuto = false;
    int autoKind = 0;
    std::string autoMaterial = "aluminum";
    std::string autoPost;

    bool openSheet = false;
    int process = 0;
    float sheetMargin = 10, kerf = 0;
    bool etchBends = false;
    bool intoJob = true;

    bool openBend = false;
    float vOpening = 0, pressLength = 0, pressForce = 0;
    json bendPlan;
    std::string bendPart;

    bool openNest = false;
    std::map<std::string, int> quantity;   // part doc id -> copies
    bool nestFlat = false;
    float sheetW = 1000, sheetH = 500;
    int sheetCount = 1;
    float spacing = 3, edge = 10;
    int turnStep = 1;                      // 0 none, 1 90 deg, 2 15 deg
    bool inHoles = true;
    double thickness = 0;
    json nest;                             // cam_nest response
} d;

bool beginDialog(const char* title, bool& open, float widthDp) {
    if (open) {
        ImGui::OpenPopup(title);
        open = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));   // results make it grow
    const float w = std::min(ui::metrics::px(widthDp), vp->Size.x * 0.9f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, vp->Size.y * 0.9f));
    return ImGui::BeginPopupModal(title, nullptr,
                                  ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
}

// label | widget row of a dialog form.
void row(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}
void number(const char* label, const char* id, float* v, const char* format) {
    row(label);
    if (ImGui::InputFloat(id, v, 0.0f, 0.0f, format)) *v = std::max(0.0f, *v);
}

// The primary button and Cancel/Close. True when the primary one was pressed.
bool footer(const char* primary, bool enabled, const char* close = "Cancel") {
    ImGui::Dummy(ImVec2(0, ui::metrics::camBtnGap()));
    if (!enabled) ImGui::BeginDisabled();
    const bool go = ImGui::Button(primary, ImVec2(0, ui::metrics::camBtnH()));
    if (!enabled) ImGui::EndDisabled();
    ImGui::SameLine(0, ui::metrics::camBtnGap());
    if (ImGui::Button(close, ImVec2(0, ui::metrics::camBtnH())) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    return go;
}
void warnText(const std::string& text) {
    const float* c = ui::palette.statusWarn;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(c[0], c[1], c[2], c[3]));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}
void processRow() {
    row("Machine");
    ImGui::Combo("##process", &d.process, kProcessNames, 3);
}

// ---- open / save ----
bool save(AppState& st, bool as) {
    if (docId().empty()) return false;
    std::string path = as ? std::string() : jobPath();
    if (path.empty()) {
        path = pickSave(kJobFilter, "cam+", mirror().name().empty() ? "CAM Job" : mirror().name());
        if (path.empty()) return false;
    }
    json r;
    if (!call(st, "cam_save", {{"doc_id", docId()}, {"path", path}}, r)) return false;
    markSaved(r.value("path", path));
    ui::afterFileWritten(jobPath());
    setStatus("saved " + std::filesystem::u8path(jobPath()).filename().u8string());
    return true;
}

// ---- setup sheet ----
void setupSheet(AppState& st) {
    callAsync(st, "cam_setup_sheet", {{"doc_id", docId()}, {"dialect", currentDialect()}},
              "writing the setup sheet...", [](const json& r) {
        std::string path;
        const std::string name = (mirror().name().empty() ? "CAM Job" : mirror().name()) + " setup sheet";
        if (!saveTextAs("Web page (*.html)\0*.html\0", "html", name, r.value("html", std::string()), &path)) {
            setStatus("setup sheet not saved");
            return;
        }
        if (!path.empty() && !dialogsOff()) ui::openExternalFile(path);
        setStatus(r.value("incomplete", false) ? "setup sheet saved — some operations have no toolpath"
                                               : "setup sheet saved");
    });
}

// ---- one-click program ----
void drawAuto(AppState& st) {
    if (!beginDialog("Program this part##cam_auto", d.openAuto, 460)) return;
    ImGui::TextWrapped("Builds a whole job from the open part: stock, setup, cutters, operations, "
                       "toolpaths and G-code.");
    if (beginFieldTable("##auto")) {
        row("Machining");
        const char* kinds[] = {"Milling: face, outline and holes", "Milling: pockets too", "Milling: 3D surfaces",
                               "Turning (lathe)"};
        ImGui::Combo("##kind", &d.autoKind, kinds, 4);
        row("Material");
        std::string shown = d.autoMaterial;
        for (const auto& [id, name] : materials(st)) if (id == d.autoMaterial) shown = name;
        if (ui::beginCombo("##material", shown.c_str())) {
            for (const auto& [id, name] : materials(st))
                if (ImGui::Selectable(name.c_str(), id == d.autoMaterial)) d.autoMaterial = id;
            ui::endCombo();
        }
        row("G-code flavor");
        if (ui::beginCombo("##post", d.autoPost.empty() ? "grbl" : d.autoPost.c_str())) {
            for (const std::string& p : postDialects())
                if (ImGui::Selectable(p.c_str(), p == d.autoPost)) d.autoPost = p;
            ui::endCombo();
        }
        ImGui::EndTable();
    }
    if (footer("Create job", !busy())) {
        std::string part, title;
        if (openPart(st, part, title)) {
            const char* asks[] = {"", "face contour pocket drill", "face 3d", "turning"};
            callAsync(st, "cam_program",
                      {{"doc_id", part}, {"request", asks[d.autoKind]}, {"material", d.autoMaterial},
                       {"post", d.autoPost.empty() ? std::string("grbl") : d.autoPost}},
                      "programming " + title + "...", [&st, title](const json& r) {
                const std::string made = r.value("cam_doc_id", std::string());
                if (made.empty()) {
                    setStatus(r.value("error", std::string("the part could not be programmed")));
                    return;
                }
                camLoadJob(st, made);
                setStatus("programmed " + title + ": " + r.value("ops_summary", std::string()));
            });
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---- sheet metal: cut the developed blank ----
void drawSheet(AppState& st) {
    if (!beginDialog("Cut the flat blank##cam_sheet", d.openSheet, 380)) return;
    ImGui::TextWrapped("Unfolds the sheet-metal part and cuts its flat blank. The part is not changed.");
    if (beginFieldTable("##sheet")) {
        processRow();
        number("Sheet edge around it", "##margin", &d.sheetMargin, "%.1f mm");
        number("Kerf (0 = usual)", "##kerf", &d.kerf, "%.2f mm");
        row("Mark the bend lines");
        if (d.process == 2) { d.etchBends = false; ImGui::BeginDisabled(); }
        ImGui::Checkbox("##etch", &d.etchBends);
        if (d.process == 2) ImGui::EndDisabled();
        if (!docId().empty()) {
            row("Add to this job");
            ImGui::Checkbox("##into", &d.intoJob);
        }
        ImGui::EndTable();
    }
    if (footer("Add cut", !busy())) {
        std::string part, title;
        if (openPart(st, part, title)) {
            const bool into = d.intoJob && !docId().empty();
            json p{{"doc_id", part}, {"process", kProcesses[d.process]}, {"margin", d.sheetMargin},
                   {"etch_bends", d.etchBends}, {"name", title}};
            if (d.kerf > 0) p["kerf"] = d.kerf;
            if (into) p["cam_doc_id"] = docId();
            callAsync(st, "cam_sheet_setup", std::move(p), "unfolding " + title + "...",
                      [&st, into, part, title](const json& r) {
                if (into) {
                    reload(st);
                } else {
                    adoptJob(st, r.value("doc_id", std::string()), r, "");
                    applyOps(st, json::array({{{"op", "set_job"}, {"part", {{"doc_id", part}, {"name", title}}}}}));
                }
                selectSetup(r.value("setup_id", std::string()));
                setStatus("added the flat blank of " + title);
            });
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---- bend plan ----
std::string bendText() {
    std::string out = "Bend plan: " + d.bendPart + "\n";
    char line[256];
    for (const json& s : d.bendPlan.value("sequence", json::array())) {
        std::snprintf(line, sizeof(line), "%d. %s%s  %.1f deg %s  back gauge %.2f mm  %.1f kN\n",
                      s.value("step", 0), s.value("flip", false) ? "turn over, " : "",
                      s.value("bend_id", std::string()).c_str(), s.value("angle_deg", 0.0),
                      s.value("orientation", std::string()).c_str(),
                      s.value("backgauge", json::object()).value("distance", 0.0), s.value("force_kn", 0.0));
        out += line;
    }
    return out;
}
void drawBend(AppState& st) {
    if (!beginDialog("Bend plan##cam_bend", d.openBend, 620)) return;
    ImGui::TextWrapped("Works out the press-brake order for the open sheet-metal part, with the back "
                       "gauge and force of every bend.");
    if (beginFieldTable("##bend")) {
        number("Die opening V (0 = automatic)", "##v", &d.vOpening, "%.1f mm");
        number("Longest bend (0 = any)", "##len", &d.pressLength, "%.0f mm");
        number("Press force limit (0 = any)", "##force", &d.pressForce, "%.0f kN");
        ImGui::EndTable();
    }
    const json& plan = d.bendPlan;
    if (plan.is_object() && !plan.empty()) {
        ImGui::Separator();
        const json tooling = plan.value("tooling", json::object()).value("die", json::object());
        ImGui::Text("%s  |  %.2f mm %s  |  V %.0f mm  |  up to %.1f kN", d.bendPart.c_str(),
                    plan.value("thickness", 0.0), plan.value("material", std::string()).c_str(),
                    tooling.value("v_opening", 0.0), plan.value("max_force_kn", 0.0));
        const json sequence = plan.value("sequence", json::array());
        if (!sequence.empty() &&
            ImGui::BeginTable("##bends", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                              ImGuiTableFlags_SizingStretchSame)) {
            for (const char* h : {"Step", "Bend", "Angle", "Side up", "Back gauge", "Force"})
                ImGui::TableSetupColumn(h);
            ui::kit::tableHeaders();
            for (const json& s : sequence) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%d", s.value("step", 0));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(s.value("bend_id", std::string()).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%.1f deg", s.value("angle_deg", 0.0));
                ImGui::TableNextColumn();
                ImGui::Text("%s%s", s.value("orientation", std::string()) == "up" ? "Top" : "Bottom",
                            s.value("flip", false) ? " (turn over)" : "");
                ImGui::TableNextColumn();
                ImGui::Text("%.2f mm", s.value("backgauge", json::object()).value("distance", 0.0));
                ImGui::TableNextColumn(); ImGui::Text("%.1f kN", s.value("force_kn", 0.0));
            }
            ImGui::EndTable();
        }
        for (const json& s : sequence)
            for (const json& w : s.value("warnings", json::array()))
                if (w.is_string()) warnText("Step " + std::to_string(s.value("step", 0)) + ": " + w.get<std::string>());
        for (const json& w : plan.value("warnings", json::array()))
            if (w.is_string()) warnText(w.get<std::string>());
        for (const json& no : plan.value("refused", json::array()))
            warnText(no.value("bend_id", std::string()) + " cannot be bent: " + no.value("reason", std::string()));
        if (ImGui::Button("Copy as text")) ImGui::SetClipboardText(bendText().c_str());
    }
    if (busy()) ImGui::TextDisabled("working...");
    if (footer("Work out the order", !busy(), "Close")) {
        std::string part, title;
        if (openPart(st, part, title)) {
            json p{{"doc_id", part}};
            if (d.vOpening > 0) p["die"] = {{"v_opening", d.vOpening}};
            json press = json::object();
            if (d.pressLength > 0) press["max_length"] = d.pressLength;
            if (d.pressForce > 0) press["max_force_kn"] = d.pressForce;
            if (!press.empty()) p["press"] = press;
            d.bendPlan = json();
            callAsync(st, "cam_bend_plan", std::move(p), "planning the bends...", [title](const json& r) {
                d.bendPlan = r;
                d.bendPart = title;
                setStatus(r.value("ok", false) ? "bend plan ready" : "some bends cannot be made; see the bend plan");
            });
        }
    }
    // A refusal (not a sheet-metal part) shows here too: the status line is behind the dialog.
    if (!busy() && d.bendPlan.is_null()) ImGui::TextWrapped("%s", status().c_str());
    ImGui::EndPopup();
}

// ---- nesting ----
json sheetRequest() {
    json p{{"sheets", json::array({{{"id", "S1"}, {"width", d.sheetW}, {"height", d.sheetH},
                                    {"quantity", std::max(1, d.sheetCount)}}})},
           {"spacing", d.spacing}, {"margin", d.edge},
           {"rotation_step_deg", d.turnStep == 0 ? 0 : d.turnStep == 1 ? 90 : 15}, {"part_in_part", d.inHoles}};
    return p;
}

// Read the outline of every chosen part in turn, then nest them.
void collectAndNest(AppState& st, std::vector<std::pair<std::string, int>> left, json parts) {
    if (left.empty()) {
        json p = sheetRequest();
        p["parts"] = std::move(parts);
        callAsync(st, "cam_nest", std::move(p), "nesting...", [](const json& r) {
            d.nest = r;
            setStatus(r.value("ok", false) ? "nested" : "nothing could be nested");
        });
        return;
    }
    const auto [part, copies] = left.back();
    left.pop_back();
    const bool flat = d.nestFlat;
    json p{{"doc_id", part}};
    if (!flat) p.update({{"kind", "section"}, {"z_rel", 0.5}, {"deflection", 0.05}});
    callAsync(st, flat ? "cam_sheet_metal_flat" : "cam_extract_from_doc", std::move(p), "reading outlines...",
              [&st, left, parts, part = part, copies = copies, flat](const json& r) {
        json contours = json::array();
        double thickness = 0;
        if (flat) {
            contours = r.value("contours", json::array());
            thickness = r.value("thickness", 0.0);
        } else {
            for (const json& region : r.value("regions", json::array())) {
                contours.push_back(region["outer"]);
                for (const json& h : region.value("holes", json::array())) contours.push_back(h);
            }
            if (r.contains("bbox"))
                thickness = r["bbox"]["max"][2].get<double>() - r["bbox"]["min"][2].get<double>();
        }
        d.thickness = std::max(d.thickness, thickness);
        json next = parts;
        next.push_back({{"id", part}, {"contours", contours}, {"quantity", copies}});
        collectAndNest(st, left, next);
    });
}

void drawNestPreview() {
    const json sheets = d.nest.value("sheets", json::array());
    const float full = ImGui::GetContentRegionAvail().x;
    const float gap = ui::metrics::camBtnGap();
    const int shown = std::min<int>(4, (int)sheets.size());
    if (shown == 0 || d.sheetW <= 0 || d.sheetH <= 0) return;
    const float w = shown == 1 ? full : (full - gap) * 0.5f;
    // No taller than what the dialog has left above its buttons.
    const int rows = shown > 2 ? 2 : 1;
    const float left = ImGui::GetMainViewport()->Size.y * 0.9f - ImGui::GetCursorPosY() -
                       ui::metrics::camBtnH() - ui::metrics::px(40.0f);
    const float h = std::clamp(left / rows - gap, ui::metrics::px(80.0f), ui::metrics::px(240.0f / rows));
    const float scale = std::min(w / d.sheetW, h / d.sheetH);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 edge = ImGui::GetColorU32(ImGuiCol_TextDisabled), ink = ImGui::GetColorU32(ImGuiCol_Text);
    for (int i = 0; i < shown; ++i) {
        if (i % 2) ImGui::SameLine(0, gap);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 size(d.sheetW * scale, d.sheetH * scale);
        ImGui::Dummy(ImVec2(w, size.y));
        dl->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), edge);
        std::vector<ImVec2> pts;
        for (const json& loop : sheets[i].value("contours", json::array())) {
            pts.clear();
            for (const json& p : loop)
                pts.push_back(ImVec2(at.x + p[0].get<float>() * scale, at.y + size.y - p[1].get<float>() * scale));
            dl->AddPolyline(pts.data(), (int)pts.size(), ink, ImDrawFlags_Closed, ui::metrics::stroke(1.0f));
        }
    }
    if ((int)sheets.size() > shown) ImGui::TextDisabled("and %d more sheet(s)", (int)sheets.size() - shown);
}

// One cutting setup per nested sheet.
bool addNestToJob(AppState& st) {
    if (!ensureJob(st, kProcessPost[d.process])) return false;
    json ops = json::array();
    int tool = 0, next = 1;
    for (const auto& t : mirror().tools()) {
        next = std::max(next, t.number + 1);
        if (t.type == kProcessTool[d.process]) tool = t.number;
    }
    if (!tool) {
        tool = next;
        ops.push_back({{"op", "add_tool"}, {"tool", {{"number", tool}, {"type", kProcessTool[d.process]},
                                                     {"name", std::string(kProcessNames[d.process]) + " head"},
                                                     {"diameter", kProcessKerf[d.process]}, {"flutes", 0}}}});
    }
    const double t = d.thickness;
    const std::string stamp = std::to_string(mirror().revision() + 1);
    int n = 0;
    for (const json& sheet : d.nest.value("sheets", json::array())) {
        const std::string id = "setup_nest_" + stamp + "_" + std::to_string(++n);
        json geometry{{"contours", sheet.value("contours", json::array())}};
        ops.push_back({{"op", "add_setup"},
                       {"setup", {{"id", id}, {"name", "Sheet " + std::to_string(n)},
                                  {"machine", {{"kind", kProcesses[d.process]}}},
                                  {"stock", {{"type", "box"}, {"min", {0, 0, 0}}, {"max", {d.sheetW, d.sheetH, t}},
                                             {"material", d.autoMaterial}}}}}});
        ops.push_back({{"op", "add_operation"}, {"setup_id", id},
                       {"operation", {{"type", "cut2d"}, {"name", "Cut nested parts"}, {"tool_number", tool},
                                      {"comp_side", "outside"}, {"power", d.process == 0 ? 1.0 : 0.0},
                                      {"heights", {{"top", t}, {"bottom", 0}, {"clearance", t + 15}, {"retract", t + 5}}},
                                      {"geometry", geometry}}}});
    }
    if (n == 0 || !applyOps(st, ops)) return false;
    selectSetup("setup_nest_" + stamp + "_1");
    setStatus("added " + std::to_string(n) + " nested sheet(s)");
    return true;
}

void drawNest(AppState& st) {
    if (!beginDialog("Nest parts on sheets##cam_nest", d.openNest, 640)) return;
    ImGui::TextWrapped("Packs flat parts onto sheets for cutting. Pick the open parts and how many of each.");
    int chosen = 0;
    ImGui::BeginDisabled(busy());
    if (beginFieldTable("##nest_parts")) {
        for (const auto& tab : st.docTabs) {
            if (tab.kind != AppState::DocTab::TabKind::Part || tab.docId.empty()) continue;
            ImGui::PushID(tab.docId.c_str());
            row(tab.title.empty() ? tab.docId.c_str() : tab.title.c_str());
            int& q = d.quantity[tab.docId];
            if (ImGui::InputInt("##q", &q)) q = std::clamp(q, 0, 10000);
            chosen += q;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::Separator();
    if (beginFieldTable("##nest_sheet")) {
        row("Sheet size X, Y (mm)");
        float size[2] = {d.sheetW, d.sheetH};
        if (ImGui::InputFloat2("##size", size, "%.0f")) {
            d.sheetW = std::max(1.0f, size[0]);
            d.sheetH = std::max(1.0f, size[1]);
            d.nest = json();
        }
        row("Sheets on hand");
        if (ImGui::InputInt("##count", &d.sheetCount)) d.sheetCount = std::clamp(d.sheetCount, 1, 1000);
        number("Gap between parts", "##gap", &d.spacing, "%.1f mm");
        number("Gap to the sheet edge", "##edge", &d.edge, "%.1f mm");
        row("Turn parts");
        const char* turns[] = {"Never", "By 90 deg", "By 15 deg"};
        ImGui::Combo("##turns", &d.turnStep, turns, 3);
        row("Use holes of larger parts");
        ImGui::Checkbox("##holes", &d.inHoles);
        row("Unfold sheet-metal parts");
        ImGui::Checkbox("##flat", &d.nestFlat);
        processRow();
        row("Material");
        std::string shown = d.autoMaterial;
        for (const auto& [id, name] : materials(st)) if (id == d.autoMaterial) shown = name;
        if (ui::beginCombo("##material", shown.c_str())) {
            for (const auto& [id, name] : materials(st))
                if (ImGui::Selectable(name.c_str(), id == d.autoMaterial)) d.autoMaterial = id;
            ui::endCombo();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Nest", ImVec2(0, ui::metrics::camBtnH())) && chosen > 0) {
        std::vector<std::pair<std::string, int>> parts;
        for (const auto& tab : st.docTabs)
            if (tab.kind == AppState::DocTab::TabKind::Part && d.quantity[tab.docId] > 0)
                parts.emplace_back(tab.docId, d.quantity[tab.docId]);
        d.nest = json();
        d.thickness = 0;
        collectAndNest(st, parts, json::array());
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", chosen == 0 ? "Set how many of each part first." : status().c_str());

    const bool nested = d.nest.is_object() && d.nest.value("ok", false);
    if (nested) {
        const json stats = d.nest.value("stats", json::object());
        ImGui::Text("%d of %d parts on %d sheet(s), %.1f%% used", stats.value("parts_placed", 0),
                    stats.value("parts_requested", 0), stats.value("sheets_used", 0),
                    100.0 * stats.value("utilization", 0.0));
        drawNestPreview();
        for (const json& u : d.nest.value("unplaced", json::array()))
            warnText(std::to_string(u.value("count", 0)) +
                     (u.value("reason", std::string()) == "nest_part_larger_than_sheet"
                          ? " part(s) are larger than the sheet." : " part(s) did not fit; add sheets."));
    }
    if (d.nest.is_object())
        for (const json& w : d.nest.value("warnings", json::array()))
            if (w.is_string()) warnText(w.get<std::string>());
    if (footer("Add cuts to the job", nested && !busy(), "Close") && addNestToJob(st)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void drawReplace(AppState& st) {
    if (!beginDialog("Save this CAM job?##cam_replace", d.askReplace, 360)) return;
    ImGui::TextWrapped("%s has changes that are not saved to a file.",
                       mirror().name().empty() ? "The CAM job" : mirror().name().c_str());
    ImGui::Dummy(ImVec2(0, ui::metrics::camBtnGap()));
    const ImVec2 h(0, ui::metrics::camBtnH());
    bool go = false;
    if (ImGui::Button("Save", h)) go = save(st, false);
    ImGui::SameLine(0, ui::metrics::camBtnGap());
    if (ImGui::Button("Don't save", h)) go = true;
    ImGui::SameLine(0, ui::metrics::camBtnGap());
    if (ImGui::Button("Cancel", h) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    if (go) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    if (go) {
        d.replaceOk = true;
        camHandleCommand(st, d.replaceCmd);
        d.replaceOk = false;
    }
}

}  // namespace

std::string pickSave(const char* filter, const char* ext, const std::string& name) {
    const std::string file = name + "." + ext;
    if (dialogsOff()) return (std::filesystem::current_path() / std::filesystem::u8path(file)).u8string();
    return ui::saveFileDialog(filter, ext, file.c_str());
}
std::string pickOpen(const char* filter) { return dialogsOff() ? std::string() : ui::openFileDialog(filter); }

bool saveTextAs(const char* filter, const char* ext, const std::string& name, const std::string& text,
                std::string* path) {
#ifdef __EMSCRIPTEN__
    (void)filter;
    const std::string file = name + "." + ext;
    EM_ASM({
        var blob = new Blob([UTF8ToString($0)], {type: UTF8ToString($2) === 'html' ? 'text/html' : 'text/plain'});
        var url = URL.createObjectURL(blob);
        var a = document.createElement('a');
        a.href = url;
        a.download = UTF8ToString($1);
        document.body.appendChild(a);
        a.click();
        setTimeout(function() {
            document.body.removeChild(a);
            URL.revokeObjectURL(url);
        }, 0);
    }, text.c_str(), file.c_str(), ext);
    if (path) path->clear();
    return true;
#else
    const std::string chosen = pickSave(filter, ext, name);
    if (chosen.empty()) return false;
    std::ofstream out(std::filesystem::u8path(chosen), std::ios::binary);
    out << text;
    out.close();
    if (!out) {
        setStatus("could not write " + chosen);
        return false;
    }
    if (path) *path = chosen;
    return true;
#endif
}

void undo(AppState& st, bool redo) {
    if (docId().empty() || busy()) return;
    json r;
    if (!call(st, redo ? "cam_redo" : "cam_undo", {{"doc_id", docId()}}, r)) return;
    if (r.value("noop", false)) {
        setStatus(redo ? "nothing to redo in this job" : "nothing to undo in this job");
        return;
    }
    reload(st);
    setStatus(redo ? "redone" : "undone");
}

bool handleDialogCommand(AppState& st, const std::string& cmd) {
    const bool replaces = cmd == "cam_new_job" || cmd == "cam_open_job" || cmd == "cam_auto_program";
    if (replaces && !d.replaceOk && unsaved()) {
        d.replaceCmd = cmd;
        d.askReplace = true;
        return true;
    }
    if (cmd == "cam_open_job") {
        const std::string path = pickOpen(kJobFilter);
        if (!path.empty()) camOpenJob(st, path);
    } else if (cmd == "cam_save_job") {
        save(st, false);
    } else if (cmd == "cam_save_job_as") {
        save(st, true);
    } else if (cmd == "cam_undo" || cmd == "cam_redo") {
        undo(st, cmd == "cam_redo");
    } else if (cmd == "cam_setup_sheet") {
        setupSheet(st);
    } else if (cmd == "cam_auto_program") {
        if (d.autoPost.empty()) d.autoPost = currentDialect();
        d.openAuto = true;
    } else if (cmd == "cam_sheet_cut") {
        d.openSheet = true;
    } else if (cmd == "cam_bend_plan") {
        d.bendPlan = json();
        setStatus("");
        d.openBend = true;
    } else if (cmd == "cam_nest") {
        std::string part, title;
        if (d.quantity.empty() && openPart(st, part, title)) d.quantity[part] = 1;
        setStatus("");
        d.openNest = true;
    } else {
        return false;
    }
    return true;
}

void drawDialogs(AppState& st) {
    drawAuto(st);
    drawSheet(st);
    drawBend(st);
    drawNest(st);
    drawReplace(st);
}

}  // namespace camui
}  // namespace ui
