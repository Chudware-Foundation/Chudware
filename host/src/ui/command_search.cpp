// Chudware unified command + settings search widget (W2-Search).
// Floating glass window, centered, opened when AppState::showCommandSearch is true.
// One ranked list (command_match.h) of ribbon commands, File / View actions and settings pages, each
// command once. Up/Down move the choice, Enter or a click runs it, ESC closes.
#include "command_search.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "imgui.h"

#include "../app_commands.h"
#include "../core/app_state.h"
#include "../ui_theme.h"
#include "camera_anim.h"
#include "command_match.h"
#include "doc_tabs.h"
#include "icons.h"
#include "ribbon_def.h"
#include "settings_modal.h"
#include "sketch3d_mode.h"
#include "sketch_mode.h"
#include "property_manager.h"
#include "title_bar.h"
#include "viewport_panel.h"
#include "widgets/kit.h"
#include "widgets/ribbon.h"

namespace ui {

namespace {

static char s_buf[256]      = {};
static bool s_wantFocus     = false;
static int  s_selected      = 0;      // chosen row; Enter runs it
static const char* s_unavailableId = nullptr;  // refused command or action (static table string)

// File and View actions that no ribbon button offers. The menus own them; this only runs them.
bool hasTab(const AppState& st) { return st.activeTab >= 0; }
bool always(const AppState&) { return true; }
bool canCreateDrawing(const AppState& st) {
    if (st.activeTab < 0 || st.activeTab >= (int)st.docTabs.size()) return false;
    const auto kind = st.docTabs[st.activeTab].kind;
    return kind == AppState::DocTab::TabKind::Part || kind == AppState::DocTab::TabKind::Assembly;
}
bool sketching(const AppState& st) {
    return (st.sketchMode && st.sketchMode->active()) || (st.sketch3dMode && st.sketch3dMode->active());
}
bool presetView(const AppState& st) { return modelViewShown(st) && !sketching(st); }
bool hasModel(const AppState& st) { return canExportModel(st) && st.docMirror.hasDoc(); }
bool canStepHistory(const AppState& st) {
    return st.workerStarted && hasModel(st) && !sketching(st) &&
           !(st.propertyManager && st.propertyManager->active()) &&
           st.activeTab < (int)st.docTabs.size() &&
           st.docTabs[st.activeTab].docId == st.docMirror.docId() &&
           !st.docTabs[st.activeTab].historyCleared;
}

struct Action {
    const char* id;
    const char* label;
    const char* icon;
    const char* place;     // where it lives in the menus
    const char* shortcut;  // "" when it has none
    const char* aliases;
    bool (*enabled)(const AppState&);
    const char* reason;    // shown while not enabled
    void (*run)(AppState&);
};
constexpr const char* kNeedDoc   = "Open a document first.";
constexpr const char* kNeedModel = "Open a part or assembly first.";
constexpr const char* kNeedView  = "Show a part or assembly, with no sketch open.";
constexpr const char* kNoHistory = "Finish the open sketch or form, or open a part first.";
const Action kActions[] = {
    {"new_part", "New Part", "part", "File > New", "Ctrl+N", "", always, "",
     [](AppState& st) { createNewDoc(st, 0); }},
    {"new_assembly", "New Assembly", "assembly", "File > New", "", "", always, "",
     [](AppState& st) { createNewDoc(st, 1); }},
    {"new_drawing", "New Drawing", "file_doc", "File > New", "", "", canCreateDrawing, kNeedModel,
     [](AppState& st) { createNewDoc(st, 2); }},
    {"open", "Open...", "open", "File", "Ctrl+O", "Import", always, "",
     [](AppState& st) { st.requestOpenDialog = true; }},
    {"save", "Save", "save", "File", "Ctrl+S", "", hasTab, kNeedDoc,
     [](AppState& st) { st.requestSave = true; }},
    {"save_as", "Save As...", "save", "File", "Ctrl+Shift+S", "", hasTab, kNeedDoc,
     [](AppState& st) { st.requestSaveAs = true; }},
    {"save_all", "Save All", "save", "File", "", "", hasTab, kNeedDoc,
     [](AppState& st) { st.requestSaveAll = true; }},
    {"export_step", "Export STEP...", "save", "File > Export", "", "STEP|Save as STEP",
     canExportModel, kNeedModel, [](AppState& st) { exportModel(st, "step"); }},
    {"export_stl", "Export STL...", "save", "File > Export", "", "STL|3D Print|Save as STL",
     canExportModel, kNeedModel, [](AppState& st) { exportModel(st, "stl"); }},
    {"export_3mf", "Export 3MF...", "save", "File > Export", "", "3MF|3D Print|Save as 3MF",
     canExportModel, kNeedModel, [](AppState& st) { exportModel(st, "3mf"); }},
    {"export_dxf", "Export DXF...", "save", "File > Export", "", "DXF|Save as DXF",
     canExportModel, kNeedModel, [](AppState& st) { exportModel(st, "dxf"); }},
    {"undo", "Undo", "undo", "Feature Manager", "Ctrl+Z", "", canStepHistory, kNoHistory,
     [](AppState& st) { st.docUndoAsync(); }},
    {"redo", "Redo", "redo", "Feature Manager", "Ctrl+Y", "", canStepHistory, kNoHistory,
     [](AppState& st) { st.docRedoAsync(); }},
    {"view_fit", "Zoom to Fit", "zoom_fit", "View", "F", "Fit View", modelViewShown, kNeedModel,
     [](AppState& st) { applyViewPreset(st, ViewPreset::ZoomFit); }},
    {"view_normal", "Normal To", "normal_to", "View Orientation", "Ctrl+8", "Look At|Face View",
     modelViewShown, kNeedModel, normalToView},
    {"view_iso", "Isometric", "view_cube", "View Orientation", "Ctrl+7", "Isometric View|3D View",
     presetView, kNeedView, [](AppState& st) { applyViewPreset(st, ViewPreset::Isometric); }},
    {"view_front", "Front View", "orientation", "View Orientation", "Ctrl+1", "", presetView, kNeedView,
     [](AppState& st) { applyViewPreset(st, ViewPreset::Front); }},
    {"view_back", "Back View", "orientation", "View Orientation", "Ctrl+2", "", presetView, kNeedView,
     [](AppState& st) { applyViewPreset(st, ViewPreset::Back); }},
    {"view_left", "Left View", "orientation", "View Orientation", "Ctrl+3", "", presetView, kNeedView,
     [](AppState& st) { applyViewPreset(st, ViewPreset::Left); }},
    {"view_right", "Right View", "orientation", "View Orientation", "Ctrl+4", "", presetView, kNeedView,
     [](AppState& st) { applyViewPreset(st, ViewPreset::Right); }},
    {"view_top", "Top View", "orientation", "View Orientation", "Ctrl+5", "Plan View", presetView,
     kNeedView, [](AppState& st) { applyViewPreset(st, ViewPreset::Top); }},
    {"view_bottom", "Bottom View", "orientation", "View Orientation", "Ctrl+6", "", presetView, kNeedView,
     [](AppState& st) { applyViewPreset(st, ViewPreset::Bottom); }},
    {"section", "Section View", "section_view", "View", "", "Cutaway", presetView, kNeedView,
     toggleSectionView},
    {"display_shaded", "Shaded", "display_shaded", "Display Style", "", "", modelViewShown, kNeedModel,
     [](AppState& st) { st.ribbonDispatch("display_shaded"); }},
    {"display_shaded_edges", "Shaded with Edges", "display_shaded_edges", "Display Style", "", "",
     modelViewShown, kNeedModel, [](AppState& st) { st.ribbonDispatch("display_shaded_edges"); }},
    {"display_hlr", "Hidden Lines Removed", "display_hlr", "Display Style", "", "", modelViewShown,
     kNeedModel, [](AppState& st) { st.ribbonDispatch("display_hlr"); }},
    {"display_hlv", "Hidden Lines Visible", "display_hlv", "Display Style", "", "", modelViewShown,
     kNeedModel, [](AppState& st) { st.ribbonDispatch("display_hlv"); }},
    {"display_wireframe", "Wireframe", "display_wireframe", "Display Style", "", "", modelViewShown,
     kNeedModel, [](AppState& st) { st.ribbonDispatch("display_wireframe"); }},
    {"equations", "Equations", "equations", "File > View", "", "Global Variables|Parameters",
     hasModel, kNeedModel, [](AppState& st) { st.showEquations = true; }},
    {"design_table", "Design Table", "equations", "File > View", "", "", hasModel, kNeedModel,
     [](AppState& st) { st.showDesignTablePanel = true; }},
    {"cut_list", "Cut List", "bom", "File > View", "", "", hasModel, kNeedModel,
     [](AppState& st) { st.showCutListPanel = true; }},
    {"configurations", "Configurations", "parts_all", "File > View", "", "Configuration Manager",
     hasModel, kNeedModel, [](AppState& st) {
         st.showFeatureTree = true;
         st.leftPaneTab = AppState::LP_Configurations;
     }},
    {"reset_layout", "Reset Layout", "refresh", "File > View", "", "Restore Panels", always, "",
     [](AppState& st) { st.resetLayout = true; }},
};

// One result: a ribbon command, an action above or a settings page.
struct Row {
    int rank;
    const RibbonCmd* cmd = nullptr;
    const Action* action = nullptr;
    const SettingsEntry* setting = nullptr;
    bool onCurrentTab = false;
    CommandAvailability availability{true, true, nullptr};

    const char* id() const { return cmd ? cmd->cmd_id : action ? action->id : nullptr; }
    const char* label() const {
        return cmd ? cmd->label : action ? action->label : setting->label;
    }
    std::string place() const {
        if (cmd) return std::string(cmd->tab) + " / " + cmd->group;
        if (setting) return std::string("Settings / ") + setting->tab;
        return action->shortcut[0] ? std::string(action->place) + "   " + action->shortcut
                                   : std::string(action->place);
    }
};

// Best first: name match, then what can run now, then the tab in use. Equal rows keep table order.
std::vector<Row> findRows(const AppState& st, const CommandContext& context) {
    std::vector<Row> rows;
    std::unordered_map<std::string_view, size_t> seen;
    const std::string_view currentTab =
        context.sketch3dActive ? "Sketch3D" : ribbonTabName(st.ribbonTab);
    int nCmds = 0;
    const RibbonCmd* cmds = getRibbonCmds(nCmds);
    for (int i = 0; i < nCmds; ++i) {
        const RibbonCmd& c = cmds[i];
        if (!ribbonRowActive(i)) continue;  // superseded or retired
        const int rank = commandMatchRank(s_buf, c.label, commandAliases(c.cmd_id),
                                          std::string(c.tab) + " " + c.group);
        if (rank < 0) continue;
        Row row{rank, &c};
        row.availability = commandAvailability(c.cmd_id, context);
        if (!row.availability.visible) continue;
        row.onCurrentTab = currentTab == c.tab;
        // The same command sits on several tabs (reference geometry on 13): list it once.
        const auto [it, added] = seen.emplace(c.cmd_id, rows.size());
        if (added) {
            rows.push_back(row);
        } else {
            Row& kept = rows[it->second];
            if (row.rank < kept.rank ||
                (row.rank == kept.rank && row.onCurrentTab && !kept.onCurrentTab))
                kept = row;
        }
    }
    for (const Action& a : kActions) {
        const int rank = commandMatchRank(s_buf, a.label, a.aliases, a.place);
        if (rank < 0) continue;
        Row row{rank, nullptr, &a};
        const bool enabled = a.enabled(st);
        row.availability = {true, enabled, enabled ? nullptr : a.reason};
        rows.push_back(row);
    }
    for (int i = 0; i < kSettingsEntryCount; ++i) {
        const SettingsEntry& e = kSettingsEntries[i];
        const int rank = commandMatchRank(s_buf, e.label, "", e.tab);
        if (rank >= 0) rows.push_back(Row{rank, nullptr, nullptr, &e});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.availability.enabled != b.availability.enabled) return a.availability.enabled;
        return a.onCurrentTab && !b.onCurrentTab;
    });
    return rows;
}

void runRow(AppState& st, const Row& row) {
    if (row.cmd) {
        if (st.ribbonDispatch) st.ribbonDispatch(row.cmd->cmd_id);
    } else if (row.action) {
        row.action->run(st);
    } else {
        st.openSettings    = true;
        st.openSettingsTab = row.setting->tabIndex;
    }
}

// A single-line input hands Up/Down to this callback instead of moving keyboard focus.
int moveSelection(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory)
        *static_cast<int*>(data->UserData) = data->EventKey == ImGuiKey_UpArrow ? -1 : 1;
    return 0;
}

}  // anonymous namespace

void drawCommandSearch(AppState& st) {
    // Detect the open edge: clear the buffer and schedule focus.
    static bool s_wasShown = false;
    if (st.showCommandSearch && !s_wasShown) {
        s_buf[0]    = '\0';
        s_wantFocus = true;
        s_selected  = 0;
        s_unavailableId = nullptr;
    }
    s_wasShown = st.showCommandSearch;
    if (!st.showCommandSearch) return;
    const CommandContext context = commandContext(st);

    // ---- window geometry ----
    ImGuiViewport* vp   = ImGui::GetMainViewport();
    const float    sc   = ui::uiScale;
    const float    popW = std::max(1.0f, std::min(560.0f * sc, vp->WorkSize.x));
    const float    popH = std::max(1.0f, std::min(460.0f * sc, vp->WorkSize.y));
    // Position only on appear so the window is movable after that (ImGuiCond_Always would snap
    // it back to center every frame, defeating the movable requirement).
    ImGui::SetNextWindowSize(ImVec2(popW, popH), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    bool shouldClose = false;

    // Settings-style bordered popout: opaque body (windowBg) + opaque title strip.
    // pushGlassWindowStyle() made the body semi-transparent (glassBg); the spec says
    // Search should be a settings-style sibling — same opaque chrome as the Settings dialog.
    // applyTheme sets TitleBg* to transparent and WindowBorderSize=1 (opaque Border already);
    // we push windowBg opaque and the 4 title colors together, pop all after Begin().
    ImGui::PushStyleColor(ImGuiCol_WindowBg,
        ImVec4(ui::palette.windowBg[0], ui::palette.windowBg[1],
               ui::palette.windowBg[2], 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBg,
        ImVec4(ui::palette.headerBg[0], ui::palette.headerBg[1],
               ui::palette.headerBg[2], 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive,
        ImVec4(ui::palette.headerBg[0], ui::palette.headerBg[1],
               ui::palette.headerBg[2], 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed,
        ImVec4(ui::palette.headerBg[0], ui::palette.headerBg[1],
               ui::palette.headerBg[2], 1.0f));
    bool searchBegun = ImGui::Begin("Search##CommandSearch", &st.showCommandSearch,
                     ImGuiWindowFlags_NoResize    | ImGuiWindowFlags_NoDocking |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoCollapse);
    ImGui::PopStyleColor(4);  // WindowBg / TitleBg / TitleBgActive / TitleBgCollapsed
    if (searchBegun) {

        // ---- filter input ----
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 6.0f * sc));
        if (s_wantFocus) {
            ImGui::SetKeyboardFocusHere();
            s_wantFocus = false;
        }
        ImGui::SetNextItemWidth(-1.0f);
        int step = 0;
        const bool entered = ImGui::InputText("##csq", s_buf, sizeof(s_buf),
                                              ImGuiInputTextFlags_EnterReturnsTrue |
                                                  ImGuiInputTextFlags_CallbackHistory,
                                              moveSelection, &step);
        if (ImGui::IsItemEdited()) {
            s_unavailableId = nullptr;
            s_selected = 0;
        }
        ImGui::PopStyleVar();

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) shouldClose = true;

        ImGui::Separator();

        const std::vector<Row> rows = findRows(st, context);
        s_selected = std::clamp(s_selected + step, 0, std::max(0, (int)rows.size() - 1));

        auto activate = [&](const Row& row) {
            if (row.availability.enabled) {
                runRow(st, row);
                shouldClose = true;
            } else {
                s_unavailableId = row.id();
                s_wantFocus = true;  // Enter dropped the input's focus; keep the keyboard here
            }
        };
        if (entered && !shouldClose && !rows.empty()) activate(rows[s_selected]);

        // ---- why the chosen command cannot run ----
        if (s_unavailableId) {
            const auto refused = std::find_if(rows.begin(), rows.end(), [](const Row& row) {
                return row.id() && std::strcmp(row.id(), s_unavailableId) == 0;
            });
            if (refused == rows.end() || refused->availability.enabled) {
                s_unavailableId = nullptr;
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text,
                    ImVec4(ui::palette.textDisabled[0], ui::palette.textDisabled[1],
                           ui::palette.textDisabled[2], 1.0f));
                const char* reason = refused->availability.reason
                                         ? refused->availability.reason
                                         : "Command unavailable in this context";
                ImGui::TextWrapped("%s", reason);
#ifdef IMGUI_ENABLE_TEST_ENGINE
                {
                    ImGuiContext& g = *GImGui;
                    IMGUI_TEST_ENGINE_ITEM_INFO(0, reason, g.LastItemData.StatusFlags);
                }
#endif
                ImGui::PopStyleColor();
            }
        }

        // ---- results scroll area ----
        ImGui::BeginChild("##csqlist", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

        const float iconSz  = 20.0f * sc;
        const float rowH    = iconSz + 6.0f * sc;   // icon + vertical padding
        const float iconOff = 4.0f * sc;             // left margin to icon
        const float lblOff  = iconOff + iconSz + 6.0f * sc;  // left edge of label text
        const ImU32 colText = ui::palette.toU32(ui::palette.text);
        const ImU32 colDim  = ui::palette.toU32(ui::palette.textDim);

        for (int i = 0; i < (int)rows.size(); ++i) {
            const Row& row = rows[i];
            const bool enabled = row.availability.enabled;
            ImGui::PushID(i);

            const ImVec2 pos   = ImGui::GetCursorScreenPos();
            const float  avail = ImGui::GetContentRegionAvail().x;
            const bool   hit   = ImGui::Selectable("##row", i == s_selected, 0, ImVec2(avail, rowH));
            if (step && i == s_selected) ImGui::SetScrollHereY(0.5f);
            if (!enabled && (ImGui::IsItemHovered() ||
                             (ImGui::GetIO().NavVisible && ImGui::IsItemFocused())))
                ImGui::SetTooltip("%s", row.availability.reason ? row.availability.reason
                                                                : "Command unavailable in this context");

            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float ty = pos.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
            const IconUV ico = ui::getIcon(
                row.cmd ? row.cmd->icon : row.action ? row.action->icon : "settings", 20);
            if (ico.valid) {
                const float iy = pos.y + (rowH - iconSz) * 0.5f;
                dl->AddImage(ico.texId, ImVec2(pos.x + iconOff, iy),
                             ImVec2(pos.x + iconOff + iconSz, iy + iconSz), ico.uv0, ico.uv1,
                             enabled ? IM_COL32_WHITE : colDim);
            }
            // Keep the label and where it lives in separate lanes on narrow windows.
            const std::string place = row.place();
            const float dimW = std::min(ImGui::CalcTextSize(place.c_str()).x, avail * 0.4f);
            const float dimX = pos.x + avail - dimW - 8.0f * sc;
            const std::string dim = ui::kit::elide(place.c_str(), dimW);
            const std::string label = ui::kit::elide(row.label(),
                std::max(0.0f, dimX - pos.x - lblOff - 8.0f * sc));
            dl->AddText(ImVec2(pos.x + lblOff, ty), enabled ? colText : colDim, label.c_str());
            dl->AddText(ImVec2(dimX, ty), colDim, dim.c_str());

            if (hit) {
                s_selected = i;
                activate(row);
            }
            ImGui::PopID();
        }

        // Empty-state message
        if (rows.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 8.0f * sc));
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(ui::palette.textDim[0], ui::palette.textDim[1],
                       ui::palette.textDim[2], 1.0f));
            ImGui::Text("No results for \"%s\"", s_buf);
            ImGui::PopStyleColor();
        }

        ImGui::EndChild();
    }
    ImGui::End();

    if (shouldClose) {
        st.showCommandSearch = false;
        s_buf[0]             = '\0';
    }
}

}  // namespace ui
