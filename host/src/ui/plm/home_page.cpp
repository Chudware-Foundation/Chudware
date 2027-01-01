// PLM Project Hub — Home.
//
// Answers three questions in this order: is my work safe, what is in this project, and
// what should I do next. Everything on it is a way into another page.
#include "plm_hub.h"
#include "plm_ui.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

void doCheckpoint(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true; H.actionErr.clear(); H.actionOk.clear();
    nlohmann::json p{{"path", st.plmProjectPath()}};
    p["message"] = H.checkpointMsg;   // empty is allowed: the note can be drafted for them
    st.rpc.call("plm_checkpoint", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        if (!plmOk(r, H.actionErr)) return;
        H.checkpointMsg[0] = '\0';
        st.toast(ui::ToastLevel::Success, "Checkpoint saved");
        plmInvalidate();
    });
}

void openPlanning(int section) {
    g_plmHub.planningSection = section;
    g_plmHub.page = PlmPage::Planning;
}

void openHistory() {
    auto& H = g_plmHub;
    H.histItemFilter.clear();
    H.histAuthorFilter.clear();
    H.histScope = H.histActor = 0;
    H.histGen = -1;
    H.page = PlmPage::History;
}

// Is my work safe? One status line, one box to type in, one button.
void drawSafetyCard(AppState& st) {
    auto& H = g_plmHub;
    const PlmOverview& ov = H.overview;
    const bool changed = ov.dirtyCount > 0;
    plmBoxBegin("##safety", nullptr);
    const float disc = metrics::px(40);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float* role = changed ? palette.statusWarn : palette.statusOk;
    float fill[4];
    Palette::withAlpha(role, fill, 0.18f);
    const ImVec2 c(p.x + disc * 0.5f, p.y + disc * 0.5f);
    dl->AddCircleFilled(c, disc * 0.5f, Palette::toU32(fill));
    plmDrawIcon(dl, changed ? "save" : "ok_check", c, metrics::px(20), Palette::toU32(role));
    ImGui::Dummy(ImVec2(disc, disc));
    ImGui::SameLine(0.0f, metrics::px(12));
    ImGui::BeginGroup();
    ImGui::PushFont(st.fonts.h2);
    ImGui::TextUnformatted(changed
        ? (plmCount(ov.dirtyCount, "file has", "files have") +
           " changed since your last checkpoint").c_str()
        : "Everything is saved");
    ImGui::PopFont();
    std::string sub;
    if (changed) {
        for (size_t i = 0; i < std::min<size_t>(3, ov.dirtyItems.size()); ++i)
            sub += (i ? ", " : "") + plmItemName(ov.dirtyItems[i].path);
        if (ov.dirtyItems.size() > 3)
            sub += " and " + std::to_string(ov.dirtyItems.size() - 3) + " more";
    } else if (!ov.recent.empty()) {
        sub = "Last recorded " + plmWhen(ov.recent.front().authoredAt) + " by " +
              ov.recent.front().author + ".";
    }
    if (!sub.empty()) kit::dimText(sub.c_str());
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, metrics::px(6)));
    const char* label = "Save checkpoint";
    const float btnW = ImGui::CalcTextSize(label).x + kit::padX() * 2.0f + metrics::px(12);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - btnW -
                            ImGui::GetStyle().ItemSpacing.x);
    const bool enter = ImGui::InputTextWithHint("##plm_ckpt", "What did you change? (optional)",
        H.checkpointMsg, sizeof(H.checkpointMsg), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((kit::primaryButton(label, !H.busy, "Saving", ImVec2(btnW, 0)) || enter) && !H.busy)
        doCheckpoint(st);
    kit::itemTooltip("Keeps a version of the whole project you can always come back to. "
                     "Save your open designs first.");
    if (H.busy) kit::spinner("Saving");
    kit::inlineStatus(H.actionErr.c_str(), kit::Tone::Err);
    plmBoxEnd();
}

void drawFirstSteps(AppState& st) {
    plmBoxBegin("##first", "Start with your first design");
    kit::dimText("Save a part or assembly into this project and it appears here with its "
                 "history. Already have files? Add them and Chudware keeps track from now on.");
    kit::gapRow();
    if (kit::primaryButton("New design")) {
        st.activeWorkspace = AppState::Workspace::Model;
        st.wantNewDocChooser = true;
    }
    ImGui::SameLine();
    if (kit::secondaryButton("Add existing files")) g_plmHub.page = PlmPage::Files;
    plmBoxEnd();
}

// One number, what it counts, and a way there.
bool statTile(const char* id, const char* icon, const std::string& value, const char* label,
              const std::string& sub, float w) {
    const float h = metrics::px(76);
    ImGui::PushID(id);
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    const ImVec2 mx(mn.x + w, mn.y + h);
    const bool clicked = ImGui::InvisibleButton("##tile", ImVec2(w, h));
    const bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float round = metrics::rounding(10);
    dl->AddRectFilled(mn, mx, Palette::toU32(palette.panelBg), round);
    if (hov) {
        float wash[4];
        Palette::withAlpha(palette.accent, wash, 0.07f);
        dl->AddRectFilled(mn, mx, Palette::toU32(wash), round);
    }
    dl->AddRect(mn, mx, hov ? Palette::toU32(palette.accentMid) : controlBorderU32(), round, 0,
                metrics::stroke(1.0f));
    const float pad = metrics::px(14), icn = metrics::px(20);
    plmDrawIcon(dl, icon, ImVec2(mx.x - pad - icn * 0.5f, mn.y + pad + icn * 0.5f), icn,
                  Palette::toU32(palette.textDim));
    const float textW = w - pad * 2.0f;
    const bool words = !sub.empty();
    // A milestone's name is words, so it takes the label size instead of the number size.
    if (words) {
        plmTextAt(dl, g_plmHub.titleFont, ImVec2(mn.x + pad, mn.y + metrics::px(14)),
                  Palette::toU32(palette.text), value, textW - icn - metrics::px(8));
        plmTextAt(dl, nullptr, ImVec2(mn.x + pad, mn.y + metrics::px(45)),
                  Palette::toU32(palette.textDim), sub, textW);
    } else {
        ImFont* big = g_plmHub.numberFont;
        plmTextAt(dl, big, ImVec2(mn.x + pad, mn.y + metrics::px(9)),
                  Palette::toU32(palette.text), value, textW);
        plmTextAt(dl, nullptr, ImVec2(mn.x + pad, mn.y + metrics::px(45)),
                  Palette::toU32(palette.textDim), label, textW);
    }
    ImGui::PopID();
    return clicked;
}

void drawStats(int designs) {
    const PlmOverview& ov = g_plmHub.overview;
    const float gap = metrics::px(12);
    const float avail = ImGui::GetContentRegionAvail().x;
    const int perRow = avail >= metrics::px(640) ? 4 : 2;
    const float w = (avail - gap * (perRow - 1)) / perRow;
    int n = 0;
    const auto place = [&] { if (n++ % perRow) ImGui::SameLine(0.0f, gap); };
    place();
    if (statTile("designs", "part", std::to_string(designs), designs == 1 ? "design" : "designs",
                 "", w))
        g_plmHub.page = PlmPage::Files;
    place();
    if (statTile("tasks", "plan_board", std::to_string(ov.openTasks),
                 ov.openTasks == 1 ? "open task" : "open tasks", "", w))
        openPlanning(0);
    place();
    if (statTile("issues", "issue_bug", std::to_string(ov.openIssues),
                 ov.openIssues == 1 ? "open issue" : "open issues", "", w))
        openPlanning(1);
    place();
    const bool have = !ov.nextMilestone.empty();
    const std::string due = !have ? "Set a goal and a due date"
        : ov.nextMilestoneDue.empty() ? "Next milestone"
                                      : "Next milestone, due " + plmDay(ov.nextMilestoneDue);
    if (statTile("milestone", "milestone_flag", have ? ov.nextMilestone : "No milestone", "",
                 due, w))
        openPlanning(2);
}

void drawDesigns(AppState& st, const std::vector<const PlmItemRow*>& designs) {
    if (plmBoxBegin("##designs", "Designs", "See all files")) g_plmHub.page = PlmPage::Files;
    if (designs.empty()) {
        kit::dimText("Parts and assemblies saved in this project show up here.");
        plmBoxEnd();
        return;
    }
    const float gap = metrics::px(12);
    const float avail = ImGui::GetContentRegionAvail().x;
    const int cols = std::max(1, (int)((avail + gap) / (metrics::px(150) + gap)));
    const float w = (avail - gap * (cols - 1)) / cols;
    const float picH = w * 0.72f, lineH = ImGui::GetTextLineHeight();
    const float h = picH + metrics::px(8) + lineH * 2.0f + metrics::px(4);
    const size_t shown = std::min(designs.size(), (size_t)cols * 2);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    for (size_t i = 0; i < shown; ++i) {
        const PlmItemRow& it = *designs[i];
        if (i % cols) ImGui::SameLine();
        ImGui::PushID(it.itemId.c_str());
        const ImVec2 mn = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##open", ImVec2(w, h))) plmOpenItem(st, it.path, it.kind);
        const bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetTooltip("Open %s", it.path.c_str());
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 pic(mn.x + w, mn.y + picH);
        plmDrawThumb(st, dl, it.path, it.docType, it.kind, mn, pic);
        if (hov)
            dl->AddRect(mn, pic, Palette::toU32(palette.accent), kit::chipRound(), 0,
                        metrics::stroke(2.0f));
        float y = pic.y + metrics::px(8);
        float nameW = w;
        if (it.dirty) {
            const float r = metrics::px(4);
            nameW -= r * 2.0f + metrics::px(6);
            dl->AddCircleFilled(ImVec2(mn.x + w - r, y + lineH * 0.5f), r,
                                Palette::toU32(palette.statusWarn));
        }
        plmTextAt(dl, st.fonts.medium, ImVec2(mn.x, y), Palette::toU32(palette.text),
                  plmItemName(it.path), nameW);
        y += lineH + metrics::px(2);
        plmTextAt(dl, nullptr, ImVec2(mn.x, y), Palette::toU32(palette.textDim),
                  it.dirty ? std::string("Changed") : plmStatusText(it), w);
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    plmBoxEnd();
}

void drawActivity() {
    const PlmOverview& ov = g_plmHub.overview;
    if (plmBoxBegin("##activity", "Recent activity", "See history")) openHistory();
    if (ov.recent.empty())
        kit::dimText("Saves, checkpoints and releases are listed here as they happen.");
    const float r = metrics::px(15), lineH = ImGui::GetTextLineHeight();
    for (const auto& e : ov.recent) {
        ImGui::PushID(e.commit.c_str());
        const ImVec2 mn = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float h = lineH * 2.0f + metrics::px(12);
        if (ImGui::InvisibleButton("##entry", ImVec2(w, h))) {
            openHistory();
            g_plmHub.selectedEntry = e.commit;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (ImGui::IsItemHovered())
            glassRowBackground(dl, ImVec2(mn.x - metrics::px(6), mn.y),
                               ImVec2(mn.x + w + metrics::px(6), mn.y + h), 6.0f);
        plmDrawAvatar(dl, e.author, ImVec2(mn.x + r, mn.y + h * 0.5f), r);
        const float tx = mn.x + r * 2.0f + metrics::px(10);
        const std::string what = !e.message.empty() ? e.message
                               : !e.summary.empty() ? e.summary : std::string("Saved");
        plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(5)), Palette::toU32(palette.text),
                  what, mn.x + w - tx);
        const char* kind = e.kind == "release" ? "released" : e.kind == "restore" ? "restored"
                         : e.kind == "auto" ? "saved" : "checkpoint";
        plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(7) + lineH),
                  Palette::toU32(palette.textDim),
                  e.author + ", " + kind + " " + plmWhen(e.authoredAt), mn.x + w - tx);
        ImGui::PopID();
    }
    plmBoxEnd();
}

void drawTodo() {
    const PlmOverview& ov = g_plmHub.overview;
    if (plmBoxBegin("##todo", "To do", "Open planning")) openPlanning(0);
    if (ov.tasks.empty())
        kit::dimText("No open tasks. Add one in Planning to keep track of what is left.");
    const size_t shown = std::min<size_t>(5, ov.tasks.size());
    const float lineH = ImGui::GetTextLineHeight(), r = metrics::px(7);
    for (size_t i = 0; i < shown; ++i) {
        const auto& t = ov.tasks[i];
        const bool started = t.status == "in_progress" || t.status == "doing";
        ImGui::PushID(t.id.c_str());
        const ImVec2 mn = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float h = lineH * 2.0f + metrics::px(12);
        if (ImGui::InvisibleButton("##task", ImVec2(w, h))) openPlanning(0);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (ImGui::IsItemHovered())
            glassRowBackground(dl, ImVec2(mn.x - metrics::px(6), mn.y),
                               ImVec2(mn.x + w + metrics::px(6), mn.y + h), 6.0f);
        const ImVec2 c(mn.x + r + metrics::px(8), mn.y + h * 0.5f);
        dl->AddCircle(c, r, Palette::toU32(started ? palette.accent : palette.textDim), 0,
                      metrics::stroke(1.5f));
        if (started) dl->AddCircleFilled(c, r * 0.5f, Palette::toU32(palette.accent));
        const float tx = mn.x + metrics::px(40);
        plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(5)), Palette::toU32(palette.text),
                  t.title, mn.x + w - tx);
        std::string who = t.assignee.empty() ? std::string("Nobody assigned") : t.assignee;
        if (started) who += ", in progress";
        plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(7) + lineH),
                  Palette::toU32(palette.textDim), who, mn.x + w - tx);
        ImGui::PopID();
    }
    if (ov.tasks.size() > shown)
        kit::dimText((std::to_string(ov.tasks.size() - shown) + " more").c_str());
    plmBoxEnd();
}

}  // namespace

void plmDrawOverviewPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureOverview(st);
    plmEnsureItems(st);
    if (!H.ovErr.empty()) { plmError(H.ovErr); return; }
    if (H.ovProject != st.plmProjectPath()) { plmSpinner("Reading project"); return; }

    // Assemblies first: the product before its pieces. Changed designs lead each group.
    std::vector<const PlmItemRow*> designs;
    for (const auto& it : H.items)
        if (plmKindHasPicture(it.kind)) designs.push_back(&it);
    std::stable_sort(designs.begin(), designs.end(), [](const PlmItemRow* a, const PlmItemRow* b) {
        const bool asmA = a->kind == "assembly", asmB = b->kind == "assembly";
        if (asmA != asmB) return asmA;
        return a->dirty && !b->dirty;
    });

    const float gap = metrics::px(12);
    if (H.overview.itemsCount == 0) drawFirstSteps(st);
    else drawSafetyCard(st);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    drawStats((int)designs.size());
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    const bool wide = ImGui::GetContentRegionAvail().x >= metrics::px(720);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(gap * 0.5f, 0));
    if (wide && ImGui::BeginTable("##home", 2, ImGuiTableFlags_SizingStretchProp |
                                               ImGuiTableFlags_NoPadOuterX)) {
        ImGui::TableSetupColumn("designs", ImGuiTableColumnFlags_WidthStretch, 1.65f);
        ImGui::TableSetupColumn("activity", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableNextColumn();
        drawDesigns(st, designs);
        ImGui::TableNextColumn();
        drawActivity();
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        drawTodo();
        ImGui::EndTable();
    } else if (!wide) {
        drawDesigns(st, designs);
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        drawActivity();
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        drawTodo();
    }
    ImGui::PopStyleVar();
}

}  // namespace ui
