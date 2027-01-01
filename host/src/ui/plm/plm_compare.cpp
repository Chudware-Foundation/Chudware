// PLM Compare page (see plm_compare.h).
#include "plm_compare.h"

#include <algorithm>
#include <unordered_map>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "graph_thumbs.h"
#include "plm_hub.h"
#include "plm_ui.h"
#include "ui/metrics.h"
#include "ui/property_manager.h"
#include "ui/widgets/kit.h"
#include "ui/widgets/kit_form.h"
#include "ui_theme.h"

namespace ui {
namespace {

struct Picture { unsigned tex = 0; int w = 0, h = 0; };

struct Version { std::string commit, label; };

struct Result {
    std::string key, err, note, text;      // text: a unified diff, for files made of lines
    bool        loading = false, textual = false, identical = false, haveVolumes = false;
    double      added = 0.0, removed = 0.0;              // mm3
    std::vector<std::string> changes;
    std::string before, after, flat, onlyChanges, views[3];   // picture files
};

struct Page {
    std::string projectDir, itemId, from, to;
    std::vector<Version> versions;         // of the selected file, newest first
    std::string versionsItem, versionsErr;
    int         versionsGen = -1;
    bool        versionsLoading = false;
    Version     given[2];                  // opened with these, whatever the timeline holds
    std::unordered_map<std::string, int> counts;   // versions per file
    std::string counting;
    int         countsGen = -1;
    Result      result;
    std::unordered_map<std::string, Picture> pictures;
    int         view = 0, side = 0;
    bool        onlyChanges = false;
    char        search[96] = {};
};

Page& page() { static Page p; return p; }

void clearResult() {
    for (auto& [path, pic] : page().pictures) plmFreePngTexture(pic.tex);
    page().pictures.clear();
    page().result = Result{};
}

void selectItem(const std::string& itemId) {
    auto& P = page();
    P.itemId = itemId;
    P.from.clear();
    P.to.clear();
    P.given[0] = P.given[1] = Version{};
    clearResult();
}

const Picture* picture(const std::string& path) {
    if (path.empty()) return nullptr;
    auto [it, fresh] = page().pictures.try_emplace(path);
    if (fresh) plmLoadPngTexture(path, it->second.tex, it->second.w, it->second.h);
    return it->second.tex ? &it->second : nullptr;
}

// ---- requests -------------------------------------------------------------------

void ensureVersions(AppState& st) {
    auto& P = page();
    const int gen = g_plmHub.generation;
    if (P.versionsLoading || (P.versionsItem == P.itemId && P.versionsGen == gen)) return;
    P.versionsLoading = true;
    P.versionsItem = P.itemId;
    P.versionsGen = gen;
    P.versionsErr.clear();
    P.versions.clear();
    st.rpc.call("plm_history", {{"path", st.plmProjectPath()}, {"item_id", P.itemId}},
                [item = P.itemId, gen](const core::RpcResult& r) {
        auto& P = page();
        P.versionsLoading = false;
        if (item != P.versionsItem || gen != g_plmHub.generation) return;
        if (!plmOk(r, P.versionsErr)) return;
        if (const auto rows = r.result.find("entries"); rows != r.result.end() && rows->is_array())
            for (const auto& row : *rows) {
                const PlmEntryRow e = plmParseEntry(row);
                P.versions.push_back({e.commit, plmEntryHeadline(e) + ", " + plmWhen(e.authoredAt)});
            }
        P.counts[item] = (int)P.versions.size();
    });
}

// How many versions each file has, one request at a time.
void countNext(AppState& st) {
    auto& P = page();
    const int gen = g_plmHub.generation;
    if (P.countsGen != gen) { P.countsGen = gen; P.counts.clear(); }
    if (!P.counting.empty() || P.versionsLoading) return;
    const auto& items = g_plmHub.items;
    const auto next = std::find_if(items.begin(), items.end(), [&](const PlmItemRow& it) {
        return !P.counts.count(it.itemId);
    });
    if (next == items.end()) return;
    P.counting = next->itemId;
    st.rpc.call("plm_history", {{"path", st.plmProjectPath()}, {"item_id", next->itemId}},
                [item = next->itemId, gen](const core::RpcResult& r) {
        auto& P = page();
        P.counting.clear();
        if (gen != g_plmHub.generation) return;
        const auto rows = r.result.find("entries");
        P.counts[item] = r.ok && rows != r.result.end() && rows->is_array() ? (int)rows->size() : 0;
    });
}

std::string str(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

void readPictures(const nlohmann::json& e, Result& R) {
    R.identical = e.value("identical", false);
    if (e.value("degraded", false)) R.note = str(e, "hint");
    const auto added = e.find("added_volume_mm3"), removed = e.find("removed_volume_mm3");
    if (added != e.end() && added->is_number() && removed != e.end() && removed->is_number()) {
        R.haveVolumes = true;
        R.added = added->get<double>();
        R.removed = removed->get<double>();
    }
    R.before = str(e, "image_a");
    R.after = str(e, "image_b");
    R.onlyChanges = str(e, "diff_3d_changes_only");
    if (const auto v = e.find("diff_3d_views"); v != e.end() && v->is_object()) {
        R.views[0] = str(*v, "ISO");
        R.views[1] = str(*v, "FRONT");
        R.views[2] = str(*v, "TOP");
    }
    for (const char* key : {"diff_3d", "diff_2d", "diff_pixel"})
        if (R.flat.empty()) R.flat = str(e, key);
}

void ensureResult(AppState& st) {
    auto& P = page();
    const std::string key = P.itemId + "|" + P.from + "|" + P.to;
    if (P.result.key == key) return;
    clearResult();
    P.result.key = key;
    P.result.loading = true;
    // The page names the views and colors itself, so the pictures come without writing on them.
    st.rpc.call("plm_compare", {{"path", st.plmProjectPath()}, {"item_id", P.itemId},
                                {"commit_a", P.from}, {"commit_b", P.to}, {"visual", true},
                                {"annotate", false}},
                [key](const core::RpcResult& r) {
        auto& R = page().result;
        if (R.key != key) return;
        R.loading = false;
        if (!plmOk(r, R.err)) return;
        R.textual = str(r.result, "mode") == "generic";
        R.text = str(r.result, "text_diff");
        if (const auto c = r.result.find("changes"); c != r.result.end() && c->is_array())
            for (const auto& line : *c)
                if (line.is_string()) R.changes.push_back(line.get<std::string>());
        if (R.textual) R.note = str(r.result, "summary");
        if (const auto e = r.result.find("eval_compare"); e != r.result.end() && e->is_object())
            readPictures(*e, R);
    }, 600000);   // two rebuilds and several pictures
}

// ---- the files ------------------------------------------------------------------

void drawFiles(AppState& st, ImVec2 size) {
    auto& P = page();
    ImGui::BeginChild("##files", size);
    ImGui::SetNextItemWidth(-metrics::px(8));
    ImGui::InputTextWithHint("##file_search", "Search files", P.search, sizeof(P.search));
    kit::gapRow();
    ImGui::BeginChild("##file_list", ImVec2(0, 0));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pic = metrics::px(36), h = pic + metrics::px(10), pad = metrics::px(5);
    const float lineH = ImGui::GetTextLineHeight();
    for (const auto& it : g_plmHub.items) {
        const std::string name = plmItemName(it.path);
        if (!plmContains(name, P.search)) continue;
        ImGui::PushID(it.itemId.c_str());
        if (kit::rowBegin("##file", h, it.itemId == P.itemId) && it.itemId != P.itemId)
            selectItem(it.itemId);
        const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        plmDrawThumb(st, dl, it.path, it.docType, it.kind, ImVec2(mn.x + pad, mn.y + pad),
                     ImVec2(mn.x + pad + pic * 1.25f, mn.y + pad + pic));
        const auto count = P.counts.find(it.itemId);
        const float x = mn.x + pad + pic * 1.25f + metrics::px(10), right = mx.x - metrics::px(8);
        plmTextAt(dl, st.fonts.medium, ImVec2(x, mn.y + h * 0.5f - lineH - metrics::px(1)),
                  Palette::toU32(palette.text), name, right - x);
        plmTextAt(dl, nullptr, ImVec2(x, mn.y + h * 0.5f + metrics::px(1)),
                  Palette::toU32(palette.textDim),
                  count == P.counts.end() ? std::string()
                                          : plmCount(count->second, "version", "versions"),
                  right - x);
        if (ImGui::IsMouseHoveringRect(mn, mx) && ImGui::IsWindowHovered())
            ImGui::SetTooltip("%s", it.path.c_str());
        kit::rowEnd();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

// ---- the two versions -----------------------------------------------------------

// The file's versions, then the ones the page was opened with when they are not among them.
std::vector<Version> choices() {
    auto out = page().versions;
    for (const auto& g : page().given)
        if (!g.commit.empty() && std::none_of(out.begin(), out.end(), [&](const Version& v) {
                return v.commit == g.commit; }))
            out.push_back(g);
    return out;
}

int indexOf(const std::vector<Version>& list, const std::string& commit) {
    for (int i = 0; i < (int)list.size(); ++i)
        if (list[(size_t)i].commit == commit) return i;
    return 0;
}

void drawVersionPickers(const std::vector<Version>& list) {
    auto& P = page();
    std::vector<std::string> labels;
    for (const auto& v : list) labels.push_back(v.label);
    int from = indexOf(list, P.from), to = indexOf(list, P.to);
    if (kit::fieldCombo("##from", "From", &from, labels)) P.from = list[(size_t)from].commit;
    if (kit::fieldCombo("##to", "To", &to, labels)) P.to = list[(size_t)to].commit;
    kit::gapRow();
    // One step at a time through the file's own versions, each against the one before it.
    const int last = (int)P.versions.size() - 1;
    const auto step = [&](int i) {
        P.to = P.versions[(size_t)i].commit;
        P.from = P.versions[(size_t)i + 1].commit;
    };
    const char* elsewhere = to > last ? "This version is not in the file's own history." : nullptr;
    if (kit::secondaryButton("Older change", to + 1 < last && !elsewhere,
                             elsewhere ? elsewhere : "This is the file's first change."))
        step(to + 1);
    ImGui::SameLine();
    if (kit::secondaryButton("Newer change", to > 0 && !elsewhere,
                             elsewhere ? elsewhere : "This is the newest version."))
        step(to - 1);
}

// ---- the answer -----------------------------------------------------------------

void drawPicture(const std::string& path, ImVec2 room) {
    const Picture* pic = picture(path);
    if (!pic) { kit::dimText("There is no picture of this version."); return; }
    const float scale = std::min(room.x / (float)pic->w, room.y / (float)pic->h);
    const ImVec2 size((float)pic->w * scale, (float)pic->h * scale);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (room.x - size.x) * 0.5f);
    ImGui::Image((ImTextureID)(intptr_t)pic->tex, size);
}

void drawLegend(AppState& st) {
    const Result& R = page().result;
    const bool ips = st.ips();
    const auto label = [&](const char* word, double mm3) {
        return R.haveVolumes ? std::string(word) + " " + pmFormatVolume(mm3, ips) : std::string(word);
    };
    kit::chip(label("Added", R.added).c_str(), kit::Tone::Ok, true);
    ImGui::SameLine();
    kit::chip(label("Removed", R.removed).c_str(), kit::Tone::Err, true);
    ImGui::SameLine();
    kit::chip("Unchanged", kit::Tone::Neutral, true);
}

void drawChanges() {
    const Result& R = page().result;
    if (R.changes.empty()) kit::dimText("Nothing in the design changed.");
    for (const auto& line : R.changes) {
        ImGui::Bullet();
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
    }
}

void drawDesign(AppState& st) {
    auto& P = page();
    const Result& R = P.result;
    const bool flat = R.views[0].empty(), pictures = !flat || !R.flat.empty();
    if (!R.note.empty()) kit::inlineStatus(R.note.c_str(), kit::Tone::Warn);
    if (!pictures) { drawChanges(); return; }
    static const char* kViews[] = {"Difference", "Side by side", "List"};
    static const char* kSides[] = {"3D", "Front", "Top"};
    (void)kit::segmented("##view", kViews, 3, &P.view);
    if (P.view == 0 && !flat) {
        ImGui::SameLine();
        (void)kit::segmented("##side", kSides, 3, &P.side);
        if (P.side == 0 && !R.onlyChanges.empty()) {
            ImGui::SameLine();
            const float chipH = ImGui::GetTextLineHeight() + metrics::U(1.0f);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - chipH) * 0.5f);
            (void)kit::toggleChip("Only changes", &P.onlyChanges, kit::Tone::Accent,
                                  "Hide everything that stayed the same.");
        }
    }
    kit::gapRow();
    if (P.view == 2) { drawChanges(); return; }
    if (P.view == 0) drawLegend(st);
    const ImVec2 room(ImGui::GetContentRegionAvail().x,
                      std::max(metrics::px(260), ImGui::GetContentRegionAvail().y - metrics::px(8)));
    if (P.view == 0) {
        const bool only = P.side == 0 && P.onlyChanges && !R.onlyChanges.empty();
        drawPicture(only ? R.onlyChanges : flat ? R.flat : R.views[P.side], room);
        return;
    }
    const float gap = metrics::px(12), w = (room.x - gap) * 0.5f;
    const float caption = ImGui::GetTextLineHeightWithSpacing();
    for (const bool after : {false, true}) {
        if (after) ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        kit::dimText(after ? "To" : "From");
        drawPicture(after ? R.after : R.before, ImVec2(w, room.y - caption));
        ImGui::EndGroup();
    }
}

void drawResult(AppState& st) {
    const Result& R = page().result;
    if (R.loading) { kit::spinner("Comparing the two versions"); return; }
    if (!R.err.empty()) { plmError(R.err); return; }
    if (!R.textual) { drawDesign(st); return; }
    if (!R.text.empty()) {
        plmDrawTextDiff(st, R.text, std::max(metrics::px(160), ImGui::GetContentRegionAvail().y));
        return;
    }
    kit::dimText(R.note.empty() ? "The two versions are the same." : R.note.c_str());
}

void drawFile(AppState& st, const PlmItemRow& item) {
    auto& P = page();
    ImGui::PushFont(st.fonts.h2);
    ImGui::TextUnformatted(plmItemName(item.path).c_str());
    ImGui::PopFont();
    kit::gapRow();
    if (P.versionsLoading) { kit::spinner("Reading its versions"); return; }
    if (!P.versionsErr.empty()) { plmError(P.versionsErr); return; }
    const auto list = choices();
    if (list.size() < 2) {
        plmEmptyState("history", list.empty() ? "No saved version yet" : "Only one version so far",
                      "Change this file and save it, and the difference appears here.");
        return;
    }
    if (P.to.empty() || P.from.empty()) {
        P.to = list[0].commit;
        P.from = list[1].commit;
    }
    drawVersionPickers(list);
    kit::gapSection();
    if (P.from == P.to) { kit::dimText("Pick two different versions."); return; }
    ensureResult(st);
    drawResult(st);
}

}  // namespace

bool plmCompareBusy() { return page().versionsLoading || page().result.loading; }

void plmOpenCompare(const std::string& itemId, const std::string& from, const std::string& to,
                    const std::string& fromLabel, const std::string& toLabel) {
    auto& P = page();
    P.projectDir = g_plmHub.projectDir;
    selectItem(itemId);
    P.from = from;
    P.to = to;
    P.given[0] = {from, fromLabel};
    P.given[1] = {to, toLabel};
    g_plmHub.page = PlmPage::Compare;
}

void plmDrawComparePage(AppState& st) {
    auto& P = page();
    auto& H = g_plmHub;
    if (P.projectDir != H.projectDir) {
        clearResult();
        P = Page{};
        P.projectDir = H.projectDir;
    }
    plmEnsureItems(st);
    if (!H.itemsErr.empty()) { plmError(H.itemsErr); return; }
    if (H.items.empty()) {
        if (H.itemsLoading) plmSpinner("Reading files");
        else plmEmptyState("copy", "Nothing to compare yet",
                           "Add a design to the project and save it twice.");
        return;
    }
    countNext(st);
    const auto find = [&](const auto& match) -> const PlmItemRow* {
        const auto it = std::find_if(H.items.begin(), H.items.end(), match);
        return it == H.items.end() ? nullptr : &*it;
    };
    if (P.itemId.empty()) {
        // Begin on the file picked elsewhere, else on the first one that has two versions.
        const auto* first = !H.selectedItem.empty()
            ? find([&](const PlmItemRow& it) { return it.itemId == H.selectedItem; }) : nullptr;
        if (!first) first = find([&](const PlmItemRow& it) {
            const auto n = P.counts.find(it.itemId);
            return n != P.counts.end() && n->second > 1;
        });
        if (!first && P.counts.size() >= H.items.size()) first = &H.items.front();
        if (first) selectItem(first->itemId);
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    const ImVec2 room = ImGui::GetContentRegionAvail();
    const bool stacked = room.x < metrics::px(720);
    drawFiles(st, stacked ? ImVec2(0, metrics::px(190)) : ImVec2(metrics::px(250), 0));
    if (stacked) kit::gapSection();
    else ImGui::SameLine(0, metrics::px(14));
    ImGui::BeginChild("##compared", ImVec2(0, 0));
    const auto* item = find([&](const PlmItemRow& it) { return it.itemId == P.itemId; });
    if (item) {
        ensureVersions(st);
        drawFile(st, *item);
    } else if (!P.itemId.empty()) {
        plmEmptyState("copy", "That file is not in the project now", "Pick another on the left.");
    } else {
        kit::spinner("Looking for changes");
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

}  // namespace ui
