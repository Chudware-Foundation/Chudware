#include "history_graph.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "graph_thumbs.h"
#include "plm_hub.h"
#include "plm_ui.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui/widgets/kit_form.h"
#include "ui_theme.h"
#include "version_lanes.h"

namespace ui {
namespace {

// The row above the newest version: what has changed on disk since.
constexpr const char* kUnsaved = "unsaved";

// ---- view state -----------------------------------------------------------------

// One file that differs between two versions, and its contents once they were asked for.
struct FileChange {
    std::string itemId, path, kind, docType, summary, change;   // change: A | M | D
    bool        open = false, asked = false, loading = false;
    std::string err, text;            // text: a unified diff, for files made of lines
    unsigned    image = 0;            // picture of a design with its changes marked
    int         imageW = 0, imageH = 0;
};

struct Diff {
    std::string from, to, err;
    int         gen = -1;
    bool        loading = false;
    std::vector<FileChange> files;
};

struct MergeChoice { std::string itemId, path, reason; std::vector<std::string> parts; int side = 0; };
struct MergeDialog {
    bool        open = false, loading = false, ready = false, upToDate = false;
    std::string src, dst, err;
    unsigned    request = 0;
    std::vector<FileChange>  changes;
    std::vector<MergeChoice> conflicts;
};

struct View {
    plmlanes::Graph graph;
    unsigned long long graphRevision = ~0ULL;
    bool        graphUnsaved = false, graphAllSaves = false;
    bool        allSaves = false;      // show automatic saves instead of folding them
    bool        picking = false;       // the next click chooses what to compare with
    std::string second;                // compared with the selected version ("" = its parent)
    std::string scrollTo;
    Diff        diff;
    MergeDialog merge;
    // New branch / name this version
    bool        branchOpen = false, nameOpen = false, deleteOpen = false;
    std::string targetCommit, targetLabel, deleteName, dialogErr;
    char        name[96] = {}, note[256] = {};
    bool        switchNow = true;
};

View& view() { static View v; return v; }

void clearDiff() {
    for (auto& f : view().diff.files) plmFreePngTexture(f.image);
    view().diff = Diff{};
}

// ---- lookups --------------------------------------------------------------------

const PlmVersionNodeRow* findNode(const std::string& commit) {
    for (const auto& n : g_plmHub.versionsGraph.nodes)
        if (n.entry.commit == commit) return &n;
    return nullptr;
}

std::string shortId(const std::string& commit) { return commit.substr(0, 7); }

bool onMain() {
    const auto& active = g_plmHub.versionsGraph.activeBranch;
    return active.empty() || active == "main";
}

std::string mainTip() {
    const auto& G = g_plmHub.versionsGraph;
    for (const auto& n : G.nodes)
        for (const auto& ref : n.refs)
            if (ref.type == "branch" && ref.name == "main") return n.entry.commit;
    return {};
}

// Where the project stands now: the node the active branch points at.
const PlmVersionNodeRow* headNode() {
    for (const auto& n : g_plmHub.versionsGraph.nodes)
        for (const auto& ref : n.refs)
            if (ref.type == "head") return &n;
    return nullptr;
}

std::string headline(const PlmVersionNodeRow& n) {
    if (n.entry.scope == "planning" && n.entry.message.empty()) return "Planning updated";
    return plmEntryHeadline(n.entry);
}

bool isQuiet(const PlmVersionNodeRow& n) {
    return n.entry.kind == "auto" && n.entry.message.empty() && n.refs.empty();
}

// What is typed in the search box, without the spaces around it.
std::string searched() {
    const std::string s = g_plmHub.histSearch;
    const size_t a = s.find_first_not_of(' ');
    return a == std::string::npos ? std::string() : s.substr(a, s.find_last_not_of(' ') - a + 1);
}

bool matches(const PlmVersionNodeRow& n, const std::string& want) {
    const auto has = [&want](const std::string& hay) {
        return std::search(hay.begin(), hay.end(), want.begin(), want.end(), [](char a, char b) {
            return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
        }) != hay.end();
    };
    if (has(headline(n)) || has(n.entry.author) || has(n.entry.summary) ||
        n.entry.commit.rfind(want, 0) == 0)
        return true;
    return std::any_of(n.refs.begin(), n.refs.end(),
                       [&](const PlmVersionRefRow& r) { return has(r.name); });
}

const float* laneColor(int color) {
    static const float* kRoles[] = {palette.accent2, palette.statusWarn, palette.statusOk,
                                    palette.axisX, palette.sketchExternal, palette.simMesh};
    constexpr int kCount = (int)(sizeof(kRoles) / sizeof(kRoles[0]));
    return color == 0 ? palette.accent : kRoles[(color - 1) % kCount];
}

// ---- actions --------------------------------------------------------------------

using Done = std::function<void(const nlohmann::json&)>;

// A change to the project itself. `err` receives a refusal; without one it becomes a toast.
void change(AppState& st, const char* method, nlohmann::json params, std::string* err, Done done) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true;
    params["path"] = st.plmProjectPath();
    st.rpc.call(method, params, [&st, err, done](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string why;
        if (!plmOk(r, why)) {
            if (err) *err = why;
            else st.toast(ui::ToastLevel::Error, why);
            return;
        }
        g_plmHub.versionsGraph.selected.clear();   // follow the project to where it is now
        view().second.clear();
        done(r.result);
        plmInvalidate();
    }, 600000);
}

std::string savedFirst(const nlohmann::json& r, const std::string& branch) {
    return r.value("saved", false) ? ". Your unsaved changes were saved on " + branch + " first"
                                   : std::string();
}

void switchTo(AppState& st, const std::string& name) {
    if (!plmDesignsAreSaved(st)) return;
    const std::string from = g_plmHub.versionsGraph.activeBranch;
    change(st, "plm_branch_switch", {{"name", name}}, nullptr,
           [&st, name, from](const nlohmann::json& r) {
        st.toast(ui::ToastLevel::Success, "Now working on " + name + savedFirst(r, from));
    });
}

void openBranchDialog(const PlmVersionNodeRow* from) {
    auto& V = view();
    V.branchOpen = true;
    V.switchNow = true;
    V.name[0] = '\0';
    V.dialogErr.clear();
    V.targetCommit = from ? from->entry.commit : std::string();
    V.targetLabel = from ? headline(*from) : std::string();
}

void openNameDialog(const PlmVersionNodeRow& n) {
    auto& V = view();
    V.nameOpen = true;
    V.name[0] = V.note[0] = '\0';
    V.dialogErr.clear();
    V.targetCommit = n.entry.commit;
    V.targetLabel = headline(n);
}

void readChanges(const nlohmann::json& result, std::vector<FileChange>& out) {
    out.clear();
    const auto rows = result.find("changes");
    if (rows == result.end() || !rows->is_array()) return;
    for (const auto& c : *rows) {
        FileChange f;
        f.itemId = c.value("item_id", "");
        f.path = c.value("path", "");
        f.kind = c.value("kind", "");
        f.docType = c.value("doc_type", "");
        f.summary = c.value("summary", "");
        f.change = c.value("change", "M");
        out.push_back(std::move(f));
    }
}

void previewMerge(AppState& st, const std::string& src) {
    auto& M = view().merge;
    M.src = src;
    M.dst = g_plmHub.versionsGraph.activeBranch;
    M.ready = false;
    M.loading = true;
    M.err.clear();
    const unsigned request = ++M.request;
    nlohmann::json p{{"path", st.plmProjectPath()}, {"src", src}, {"dst", M.dst}, {"preview", true}};
    st.rpc.call("plm_branch_merge", p, [request](const core::RpcResult& r) {
        auto& M = view().merge;
        if (request != M.request) return;
        M.loading = false;
        if (!plmOk(r, M.err)) return;
        M.ready = true;
        M.upToDate = r.result.value("already_up_to_date", false);
        readChanges(r.result, M.changes);
        M.conflicts.clear();
        if (const auto c = r.result.find("conflict_items"); c != r.result.end() && c->is_array())
            for (const auto& row : *c) {
                MergeChoice m;
                m.itemId = row.value("item_id", "");
                m.path = row.value("path", "");
                m.reason = row.value("reason", "");
                if (const auto parts = row.find("parts"); parts != row.end() && parts->is_array())
                    for (const auto& part : *parts)
                        if (part.is_string()) m.parts.push_back(part.get<std::string>());
                M.conflicts.push_back(std::move(m));
            }
    }, 120000);
}

void openMergeDialog(AppState& st, std::string src) {
    auto& G = g_plmHub.versionsGraph;
    if (src.empty())
        for (const auto& b : G.branches)
            if (!b.current && (src.empty() || b.ahead > 0)) { src = b.name; if (b.ahead > 0) break; }
    if (src.empty()) return;
    view().merge.open = true;
    previewMerge(st, src);
}

void runMerge(AppState& st) {
    auto& M = view().merge;
    if (!plmDesignsAreSaved(st)) return;
    nlohmann::json choices = nlohmann::json::object();
    for (const auto& c : M.conflicts) choices[c.itemId] = c.side == 1 ? "src" : "dst";
    const std::string src = M.src, dst = M.dst;
    change(st, "plm_branch_merge", {{"src", src}, {"dst", dst}, {"choices", choices}}, &M.err,
           [&st, src, dst](const nlohmann::json& r) {
        view().merge = MergeDialog{};
        st.toast(ui::ToastLevel::Success,
                 "Merged " + src + " into " + dst + savedFirst(r, dst));
    });
}

// ---- what changed ---------------------------------------------------------------

void ensureDiff(AppState& st, const std::string& from, const std::string& to) {
    auto& D = view().diff;
    const int gen = g_plmHub.generation;
    if (D.to == to && D.from == from && D.gen == gen) return;
    clearDiff();
    D.from = from;
    D.to = to;
    D.gen = gen;
    D.loading = true;
    nlohmann::json p{{"path", st.plmProjectPath()}, {"to", to}};
    if (!from.empty()) p["from"] = from;
    st.rpc.call("plm_version_diff", p, [from, to, gen](const core::RpcResult& r) {
        auto& D = view().diff;
        if (D.to != to || D.from != from || D.gen != gen) return;
        D.loading = false;
        if (plmOk(r, D.err)) readChanges(r.result, D.files);
    });
}

void askContents(AppState& st, FileChange& f, const std::string& from) {
    auto& D = view().diff;
    f.asked = f.loading = true;
    const std::string item = f.itemId, to = D.to;
    nlohmann::json p{{"path", st.plmProjectPath()}, {"item_id", item}, {"commit_a", from},
                     {"commit_b", to}, {"visual", true}, {"annotate", false}};
    st.rpc.call("plm_compare", p, [item, to, want = D.from](const core::RpcResult& r) {
        auto& D = view().diff;
        if (D.to != to || D.from != want) return;
        for (auto& f : D.files) {
            if (f.itemId != item) continue;
            f.loading = false;
            if (!plmOk(r, f.err)) return;
            f.text = r.result.value("text_diff", "");
            if (const auto e = r.result.find("eval_compare"); e != r.result.end() && e->is_object())
                for (const char* key : {"diff_3d", "diff_2d", "diff_pixel", "side_by_side"}) {
                    const auto png = e->find(key);
                    if (png == e->end() || !png->is_string() || png->get<std::string>().empty())
                        continue;
                    if (plmLoadPngTexture(png->get<std::string>(), f.image, f.imageW, f.imageH))
                        break;
                }
        }
    }, 600000);
}

// A unified diff without its file header: added lines green, removed lines red.
void drawTextDiff(AppState& st, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kit::toneVec(kit::Tone::Neutral, 0.06f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, metrics::px(340)));
    ImGui::BeginChild("##text", ImVec2(0, 0),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, metrics::px(4)));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(st.fonts.mono);
    const float lineH = ImGui::GetTextLineHeightWithSpacing(), lead = metrics::px(2);
    size_t at = 0;
    bool first = true;
    while (at <= text.size()) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.rfind("---", 0) == 0 || line.rfind("+++", 0) == 0) continue;
        if (line.rfind("@@", 0) == 0) {
            if (!first) ImGui::Separator();
            first = false;
            continue;
        }
        const char sign = line.empty() ? ' ' : line[0];
        const float* ink = sign == '+' ? palette.diffAdd : sign == '-' ? palette.diffDel
                                                                       : palette.textDim;
        if (sign == '+' || sign == '-') {
            float wash[4];
            Palette::withAlpha(ink, wash, 0.12f);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(ImVec2(ImGui::GetWindowPos().x, p.y - lead),
                              ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth(),
                                     p.y - lead + lineH),
                              Palette::toU32(wash));
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(ink[0], ink[1], ink[2], 1.0f));
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawContents(AppState& st, const FileChange& f) {
    if (f.loading) { kit::spinner("Comparing the two versions"); return; }
    if (!f.err.empty()) { plmError(f.err); return; }
    if (!f.text.empty()) { drawTextDiff(st, f.text); return; }
    if (!f.image) { kit::dimText("There is no picture of this change."); return; }
    const float w = ImGui::GetContentRegionAvail().x;
    const float scale = std::min(w / (float)f.imageW, metrics::px(320) / (float)f.imageH);
    ImGui::Image((ImTextureID)(intptr_t)f.image,
                 ImVec2((float)f.imageW * scale, (float)f.imageH * scale));
    kit::dimText("Green was added, red was removed.");
}

void drawFileChange(AppState& st, FileChange& f, const std::string& from) {
    ImGui::PushID(f.itemId.c_str());
    const bool opens = f.change == "M" && !from.empty();
    const float pic = metrics::px(48), h = pic + metrics::px(12);
    if (kit::rowBegin("##file", h, f.open) && opens) {
        f.open = !f.open;
        if (f.open && !f.asked) askContents(st, f, from);
    }
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pad = metrics::px(6), lineH = ImGui::GetTextLineHeight();
    plmDrawThumb(st, dl, f.path, f.docType, f.kind, ImVec2(mn.x + pad, mn.y + pad),
                 ImVec2(mn.x + pad + pic * 1.25f, mn.y + pad + pic));
    const bool added = f.change == "A", gone = f.change == "D";
    float right = mx.x - metrics::px(10);
    if (added || gone) {
        const char* label = added ? "New" : "Deleted";
        const float w = ImGui::CalcTextSize(label).x + metrics::U(3.0f);
        ImGui::SetCursorScreenPos(ImVec2(right - w, mn.y + (h - lineH - metrics::U(1.0f)) * 0.5f));
        kit::chip(label, added ? kit::Tone::Ok : kit::Tone::Err);
        right -= w + metrics::px(8);
    } else if (opens) {
        const char* label = f.open ? "Hide" : "Show";
        const float w = ImGui::CalcTextSize(label).x;
        plmTextAt(dl, nullptr, ImVec2(right - w, mn.y + (h - lineH) * 0.5f),
                  Palette::toU32(palette.accent), label, w + 1.0f);
        right -= w + metrics::px(10);
    }
    const float x = mn.x + pad + pic * 1.25f + metrics::px(12);
    plmTextAt(dl, st.fonts.medium, ImVec2(x, mn.y + h * 0.5f - lineH - metrics::px(1)),
              Palette::toU32(palette.text), plmItemName(f.path), right - x);
    const bool cut = plmTextAt(dl, nullptr, ImVec2(x, mn.y + h * 0.5f + metrics::px(2)),
                               Palette::toU32(palette.textDim), f.summary, right - x);
    if (ImGui::IsMouseHoveringRect(mn, mx) && ImGui::IsWindowHovered())
        ImGui::SetTooltip("%s%s%s", f.path.c_str(), cut ? "\n" : "", cut ? f.summary.c_str() : "");
    kit::rowEnd();
    if (f.open) drawContents(st, f);
    ImGui::PopID();
}

void drawFiles(AppState& st, const std::string& from, bool planningOnly) {
    auto& D = view().diff;
    if (D.loading) { kit::spinner("Reading this version"); return; }
    if (!D.err.empty()) { plmError(D.err); return; }
    if (D.files.empty()) {
        kit::dimText(planningOnly ? "Only planning changed: tasks, issues or milestones."
                                  : "No file is different.");
        return;
    }
    for (auto& f : D.files) drawFileChange(st, f, from);
}

void heading(AppState& st, const char* text) {
    kit::gapSection();
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
    kit::gapRow();
}

void title(AppState& st, const std::string& text) {
    ImGui::PushFont(st.fonts.h2);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
}

// ---- details --------------------------------------------------------------------

// Buttons flow onto the next line when the pane is narrow.
void flowButton(const char* next) {
    const float w = ImGui::CalcTextSize(next, nullptr, true).x + kit::padX() * 2.0f;
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < w) ImGui::NewLine();
}

void drawUnsavedDetail(AppState& st) {
    auto& H = g_plmHub;
    plmBoxBegin("##unsaved", nullptr);
    title(st, "Changes since the last version");
    kit::dimText(onMain() ? "These are in your files but not in the history yet."
                          : ("These are in your files but not on " +
                             H.versionsGraph.activeBranch + " yet.").c_str());
    kit::gapRow();
    ImGui::SetNextItemWidth(-1);
    const bool enter = ImGui::InputTextWithHint("##note", "What did you change? (optional)",
        H.checkpointMsg, sizeof(H.checkpointMsg), ImGuiInputTextFlags_EnterReturnsTrue);
    if ((kit::primaryButton("Save checkpoint", !H.busy, "Saving") || enter) && !H.busy) {
        H.versionsGraph.selected.clear();
        plmSaveCheckpoint(st);
    }
    kit::inlineStatus(H.actionErr.c_str(), kit::Tone::Err);
    heading(st, "Changed files");
    for (const auto& it : H.overview.dirtyItems) {
        kit::RowStyle row;
        row.icon = plmKindIcon(it.docType, it.kind);
        row.secondary = plmKindName(it.docType, it.kind);
        row.tooltip = it.path.c_str();
        if (kit::row(it.itemId.c_str(), plmItemName(it.path).c_str(), row))
            plmOpenItem(st, it.path, it.kind);
    }
    plmBoxEnd();
}

void drawPairDetail(AppState& st, const PlmVersionNodeRow& a, const PlmVersionNodeRow& b) {
    ensureDiff(st, a.entry.commit, b.entry.commit);
    plmBoxBegin("##pair", nullptr);
    title(st, "Comparing two versions");
    kit::gapRow();
    for (const auto* n : {&a, &b}) {
        kit::dimText(n == &a ? "From" : "To");
        ImGui::SameLine(metrics::px(56));
        const std::string text = shortId(n->entry.commit) + "  " + headline(*n);
        ImGui::TextUnformatted(
            kit::elide(text.c_str(), ImGui::GetContentRegionAvail().x).c_str());
    }
    kit::gapRow();
    if (kit::secondaryButton("Swap")) {
        std::swap(g_plmHub.versionsGraph.selected, view().second);
    }
    ImGui::SameLine();
    if (kit::secondaryButton("Stop comparing")) view().second.clear();
    heading(st, "What is different");
    drawFiles(st, a.entry.commit, false);
    plmBoxEnd();
}

void drawVersionDetail(AppState& st, const PlmVersionNodeRow& n) {
    auto& V = view();
    const std::string parent = n.parents.empty() ? std::string() : n.parents.front();
    ensureDiff(st, parent, n.entry.commit);
    plmBoxBegin("##version", nullptr);
    title(st, headline(n));
    kit::dimText((n.entry.author + ", " + plmWhen(n.entry.authoredAt)).c_str());
    ImGui::PushFont(st.fonts.mono);
    kit::dimText(shortId(n.entry.commit).c_str());
    ImGui::PopFont();
    ImGui::SameLine();
    if (kit::iconButton("##copy_id", "copy", "Copy this version's full id", true,
                        kit::Tone::Neutral, metrics::px(22))) {
        ImGui::SetClipboardText(n.entry.commit.c_str());
        st.toast(ui::ToastLevel::Info, "Id copied");
    }
    if (!n.entry.releaseRev.empty() && !n.entry.message.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(n.entry.message.c_str());
        ImGui::PopTextWrapPos();
    }
    for (const auto& ref : n.refs)
        if (ref.type == "version")
            for (const auto& v : g_plmHub.versionsGraph.versions)
                if (v.name == ref.name && !v.message.empty())
                    kit::dimText((v.name + ": " + v.message).c_str());
    kit::gapRow();

    const auto* head = headNode();
    const bool here = head && head->entry.commit == n.entry.commit;
    if (!here) {
        if (plmConfirmAction("restore", "Restore this version...",
                ("Put every file back to how it was at this point? This is saved as a new version "
                 "on " + (onMain() ? "main" : g_plmHub.versionsGraph.activeBranch) +
                 ", so nothing in between is lost.").c_str(), "Restore project"))
            plmRestoreProject(st, n.entry.commit);
        flowButton("New branch here...");
    }
    if (kit::secondaryButton("New branch here...", !g_plmHub.busy)) openBranchDialog(&n);
    kit::itemTooltip("Try something from this point on, without touching the rest.");
    flowButton("Name it...");
    if (kit::secondaryButton("Name it...", !g_plmHub.busy)) openNameDialog(n);
    kit::itemTooltip("Give this version a name you can find it by, like \"Sent to the client\".");
    flowButton("Compare with...");
    if (kit::secondaryButton("Compare with...")) V.picking = true;
    kit::itemTooltip("Then click the version to compare it with.");

    heading(st, n.parents.size() > 1 ? "What the merge brought in" : "What changed");
    drawFiles(st, parent, n.entry.scope == "planning");
    plmBoxEnd();
}

void drawDetail(AppState& st) {
    auto& G = g_plmHub.versionsGraph;
    if (G.selected == kUnsaved) { drawUnsavedDetail(st); return; }
    const auto* n = findNode(G.selected);
    if (!n) return;
    const auto* other = view().second.empty() ? nullptr : findNode(view().second);
    if (other && other != n) drawPairDetail(st, *other, *n);
    else drawVersionDetail(st, *n);
}

// ---- dialogs --------------------------------------------------------------------

bool beginDialog(const char* id, bool& open) {
    if (open && !ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    // Its height follows its content, so it is centred on every frame, not once.
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(metrics::px(460), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoResize)) return false;
    if (!open || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        open = false;
        ImGui::CloseCurrentPopup();
    }
    return true;
}

// Primary button, Cancel, and why it cannot go ahead. Returns true on the primary one.
bool dialogButtons(const char* label, bool enabled, const char* reason, bool& open,
                   const std::string& err) {
    kit::inlineStatus(err.c_str(), kit::Tone::Err);
    kit::gapSection();
    const bool busy = g_plmHub.busy;
    const bool go = kit::primaryButton(label, enabled && !busy, busy ? "Working" : reason);
    ImGui::SameLine();
    if (kit::secondaryButton("Cancel", !busy)) open = false;
    return go;
}

void drawBranchDialog(AppState& st) {
    auto& V = view();
    if (!beginDialog("New branch##plm_branch", V.branchOpen)) return;
    ImGui::PushTextWrapPos(0.0f);
    kit::dimText(V.targetCommit.empty()
        ? "A branch is a copy of the project to try things in. Merge it back if it works out."
        : ("Starts from \"" + V.targetLabel + "\". Merge it back later if it works out.").c_str());
    ImGui::PopTextWrapPos();
    kit::gapRow();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    const bool enter = ImGui::InputTextWithHint("##branch_name", "Name, like lighter-arm", V.name,
                                                sizeof(V.name), ImGuiInputTextFlags_EnterReturnsTrue);
    kit::gapRow();
    (void)kit::fieldCheckbox("##branch_switch", "Start working on it now", &V.switchNow);
    const bool go = dialogButtons("Create branch", V.name[0] != '\0', "Give it a name first",
                                  V.branchOpen, V.dialogErr);
    if ((go || enter) && V.name[0] && !g_plmHub.busy && (!V.switchNow || plmDesignsAreSaved(st))) {
        nlohmann::json p{{"name", V.name}, {"switch", V.switchNow}};
        if (!V.targetCommit.empty()) p["from"] = V.targetCommit;
        const bool moved = V.switchNow;
        const std::string from = g_plmHub.versionsGraph.activeBranch;
        change(st, "plm_branch_create", p, &V.dialogErr, [&st, moved, from](const nlohmann::json& r) {
            view().branchOpen = false;
            const std::string name = r.value("name", std::string(view().name));
            st.toast(ui::ToastLevel::Success,
                     (moved ? "Now working on " : "Created ") + name + savedFirst(r, from));
        });
    }
    ImGui::EndPopup();
}

void drawNameDialog(AppState& st) {
    auto& V = view();
    if (!beginDialog("Name this version##plm_name", V.nameOpen)) return;
    ImGui::PushTextWrapPos(0.0f);
    kit::dimText(("\"" + V.targetLabel + "\" gets a name you can find it by.").c_str());
    ImGui::PopTextWrapPos();
    kit::gapRow();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##version_name", "Name, like Sent to the client", V.name, sizeof(V.name));
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##version_note", "Note (optional)", V.note, sizeof(V.note));
    if (dialogButtons("Save name", V.name[0] != '\0', "Type a name first", V.nameOpen, V.dialogErr)) {
        const std::string commit = V.targetCommit;
        change(st, "plm_version_tag", {{"commit", commit}, {"name", V.name}, {"message", V.note}},
               &V.dialogErr, [&st, commit](const nlohmann::json&) {
            view().nameOpen = false;
            g_plmHub.versionsGraph.selected = commit;
            st.toast(ui::ToastLevel::Success, "Version named");
        });
    }
    ImGui::EndPopup();
}

void drawDeleteDialog(AppState& st) {
    auto& V = view();
    if (!beginDialog("Delete branch##plm_delete", V.deleteOpen)) return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(("Delete the branch " + V.deleteName + "?").c_str());
    kit::dimText("Only the name goes. Its versions are part of another branch and stay in the "
                 "history.");
    ImGui::PopTextWrapPos();
    if (dialogButtons("Delete branch", true, nullptr, V.deleteOpen, V.dialogErr)) {
        const std::string name = V.deleteName;
        change(st, "plm_branch_delete", {{"name", name}}, &V.dialogErr,
               [&st, name](const nlohmann::json&) {
            view().deleteOpen = false;
            st.toast(ui::ToastLevel::Success, "Deleted the branch " + name);
        });
    }
    ImGui::EndPopup();
}

std::string conflictText(const MergeChoice& c, const std::string& src, const std::string& dst) {
    if (c.reason == "released")
        return "It is released on " + dst + " and was changed on " + src +
               ". Taking " + src + "'s puts it back in work.";
    if (c.reason.rfind("deleted_src", 0) == 0) return "Deleted on " + src + ", changed on " + dst + ".";
    if (c.reason.rfind("deleted_dst", 0) == 0) return "Changed on " + src + ", deleted on " + dst + ".";
    std::string what;
    for (size_t i = 0; i < std::min<size_t>(c.parts.size(), 3); ++i)
        what += (i ? ", " : "") + c.parts[i];
    if (c.parts.size() > 3) what += " and " + std::to_string(c.parts.size() - 3) + " more";
    return what.empty() ? "Changed on both branches." : "Changed on both: " + what + ".";
}

void drawMergeDialog(AppState& st) {
    auto& M = view().merge;
    auto& G = g_plmHub.versionsGraph;
    if (!beginDialog("Merge a branch##plm_merge", M.open)) return;
    std::vector<std::string> names;
    int current = 0;
    for (const auto& b : G.branches) {
        if (b.name == M.dst) continue;
        if (b.name == M.src) current = (int)names.size();
        names.push_back(b.name);
    }
    if (kit::fieldCombo("##merge_src", ("Bring into " + M.dst).c_str(), &current, names))
        previewMerge(st, names[(size_t)current]);
    kit::gapRow();
    if (M.loading) kit::spinner("Checking what would change");
    if (M.ready && M.upToDate)
        kit::inlineStatus(("Everything on " + M.src + " is already in " + M.dst + ".").c_str(),
                          kit::Tone::Ok);
    if (M.ready && !M.upToDate) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, metrics::px(380)));
        ImGui::BeginChild("##merge_body", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY);
        ImGui::PopStyleColor();
        if (!M.conflicts.empty()) {
            ImGui::PushFont(st.fonts.medium);
            ImGui::TextUnformatted("Changed on both. Which one do you want?");
            ImGui::PopFont();
            kit::gapRow();
            const std::string keep = "Keep " + M.dst + "'s", take = "Take " + M.src + "'s";
            for (auto& c : M.conflicts) {
                ImGui::PushID(c.itemId.c_str());
                ImGui::TextUnformatted(plmItemName(c.path).c_str());
                kit::itemTooltip(c.path.c_str());
                ImGui::PushTextWrapPos(0.0f);
                kit::dimText(conflictText(c, M.src, M.dst).c_str());
                ImGui::PopTextWrapPos();
                const char* sides[] = {keep.c_str(), take.c_str()};
                (void)kit::segmented("##side", sides, 2, &c.side);
                kit::gapSection();
                ImGui::PopID();
            }
        }
        ImGui::PushFont(st.fonts.medium);
        ImGui::TextUnformatted(M.changes.empty()
            ? "No file changes"
            : ("Changes " + plmCount((int)M.changes.size(), "file", "files") + " on " + M.dst).c_str());
        ImGui::PopFont();
        kit::gapRow();
        for (const auto& f : M.changes) {
            kit::RowStyle row;
            row.icon = plmKindIcon(f.docType, f.kind);
            row.secondary = f.summary.c_str();
            row.tooltip = f.path.c_str();
            row.meta = f.change == "A" ? "New" : f.change == "D" ? "Deleted" : nullptr;
            (void)kit::row(f.itemId.c_str(), plmItemName(f.path).c_str(), row);
        }
        ImGui::EndChild();
    }
    if (dialogButtons("Merge", M.ready && !M.upToDate,
                      M.loading ? "Still checking" : "There is nothing to merge", M.open, M.err))
        runMerge(st);
    ImGui::EndPopup();
}

// ---- toolbar --------------------------------------------------------------------

void drawBranchMenu(AppState& st) {
    auto& G = g_plmHub.versionsGraph;
    auto& V = view();
    const std::string active = G.activeBranch.empty() ? "main" : G.activeBranch;
    if (!kit::popoverBegin("##branches", ("Branch: " + active).c_str(), "git")) return;
    ImGui::Dummy(ImVec2(metrics::px(320), 0));
    for (const auto& b : G.branches) {
        ImGui::PushID(b.name.c_str());
        std::string where = "You are working here";
        if (!b.current) {
            where.clear();
            if (b.ahead) where = plmCount(b.ahead, "version", "versions") + " not in " + active;
            else where = "Everything is in " + active;
        }
        const bool removable = !b.current && b.name != "main";
        kit::RowStyle row;
        row.secondary = where.c_str();
        row.selected = b.current;
        row.disabled = g_plmHub.busy;
        row.tooltip = b.current ? nullptr : "Switch to this branch";
        const float icon = metrics::px(26);
        row.actionsW = removable ? icon + metrics::px(6) : 0.0f;
        ImGui::SetNextItemAllowOverlap();   // the delete button sits on the row
        if (kit::row("##row", b.name.c_str(), row) && !b.current) {
            switchTo(st, b.name);
            ImGui::CloseCurrentPopup();
        }
        if (removable) {
            const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
            const ImVec2 after = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(mx.x - icon - metrics::px(4),
                                             (mn.y + mx.y - icon) * 0.5f));
            if (kit::iconButton("##delete", "delete", b.ahead
                                    ? "Merge it first: it has versions no other branch has"
                                    : "Delete this branch",
                                b.ahead == 0, kit::Tone::Neutral, icon)) {
                V.deleteOpen = true;
                V.deleteName = b.name;
                V.dialogErr.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetCursorScreenPos(after);
            ImGui::Dummy(ImVec2(0, 0));
        }
        ImGui::PopID();
    }
    kit::gapRow();
    if (kit::secondaryButton("New branch...", !g_plmHub.busy)) {
        openBranchDialog(nullptr);
        ImGui::CloseCurrentPopup();
    }
    kit::popoverEnd();
}

void drawToolbar(AppState& st) {
    auto& H = g_plmHub;
    auto& V = view();
    drawBranchMenu(st);
    ImGui::SameLine();
    if (kit::secondaryButton("Merge...", H.versionsGraph.branches.size() > 1 && !H.busy,
                             "There is only one branch. Create another to try something out."))
        openMergeDialog(st, "");
    ImGui::SameLine();
    const char* saves = "Automatic saves";
    const float savesW = ImGui::CalcTextSize(saves).x + metrics::U(5.0f);
    const float chipH = ImGui::GetTextLineHeight() + metrics::U(1.0f);
    const float w = ImGui::GetContentRegionAvail().x - savesW - ImGui::GetStyle().ItemSpacing.x;
    if (w < metrics::px(160)) ImGui::NewLine();
    ImGui::SetNextItemWidth(std::max(metrics::px(160), w));
    if (ImGui::InputTextWithHint("##graph_search", "Search every branch", H.histSearch,
                                 sizeof(H.histSearch)) && !searched().empty())
        for (const auto& n : H.versionsGraph.nodes)
            if (matches(n, searched())) { V.scrollTo = n.entry.commit; break; }
    ImGui::SameLine();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - chipH) * 0.5f);
    (void)kit::toggleChip(saves, &V.allSaves, kit::Tone::Accent,
                          "Show the saves Chudware made by itself between checkpoints.");
}

// ---- the graph ------------------------------------------------------------------

struct Metrics { float row, lane, x0, dot; };

Metrics graphMetrics() {
    return {metrics::px(36), metrics::px(18), metrics::px(16), metrics::px(4.5f)};
}

void rebuildGraph(bool unsaved) {
    auto& V = view();
    const auto& G = g_plmHub.versionsGraph;
    if (V.graphRevision == G.revision && V.graphUnsaved == unsaved && V.graphAllSaves == V.allSaves)
        return;
    V.graphRevision = G.revision;
    V.graphUnsaved = unsaved;
    V.graphAllSaves = V.allSaves;
    std::vector<plmlanes::Commit> commits;
    std::string tip = mainTip();
    if (const auto* head = headNode(); head && unsaved) {
        commits.push_back({kUnsaved, {head->entry.commit}});
        if (onMain()) tip = kUnsaved;
    }
    for (const auto& n : G.nodes) commits.push_back({n.entry.commit, n.parents, isQuiet(n)});
    V.graph = plmlanes::layout(commits, tip, !V.allSaves);
}

void drawLines(ImDrawList* dl, const plmlanes::Row& r, ImVec2 mn, const Metrics& m) {
    const auto laneX = [&](int lane) { return mn.x + m.x0 + (float)lane * m.lane; };
    const float mid = mn.y + m.row * 0.5f, bottom = mn.y + m.row, w = metrics::stroke(2.0f);
    // Straight along its own lane, then a quarter turn into the dot. One pixel of overlap
    // closes the seam between two rows.
    const auto line = [&](const plmlanes::Line& l, float edge, float own, float dot) {
        const ImU32 ink = Palette::toU32(laneColor(l.color));
        const float over = edge < mid ? -1.0f : 1.0f;
        if (l.from == l.to) dl->AddLine(ImVec2(own, edge + over), ImVec2(own, mid), ink, w);
        else dl->AddBezierCubic(ImVec2(own, edge + over), ImVec2(own, mid), ImVec2(own, mid),
                                ImVec2(dot, mid), ink, w);
    };
    for (const auto& l : r.top) line(l, mn.y, laneX(l.from), laneX(l.to));
    for (const auto& l : r.bottom) line(l, bottom, laneX(l.to), laneX(l.from));
}

void drawDot(ImDrawList* dl, const plmlanes::Row& r, const PlmVersionNodeRow* n, ImVec2 c,
             const Metrics& m, bool here) {
    const ImU32 ink = Palette::toU32(n ? laneColor(r.color) : palette.statusWarn);
    const ImU32 paper = ImGui::GetColorU32(ImGuiCol_WindowBg);
    const float w = metrics::stroke(2.0f);
    dl->AddCircleFilled(c, m.dot + metrics::px(1.5f), paper);   // lifts the dot off its line
    if (!n) { dl->AddCircle(c, m.dot, ink, 0, w); return; }     // not a version yet
    if (n->parents.size() > 1) {                                // a merge is a ring
        dl->AddCircle(c, m.dot, ink, 0, w);
    } else {
        dl->AddCircleFilled(c, isQuiet(*n) ? m.dot * 0.7f : m.dot, ink);
    }
    if (here) dl->AddCircle(c, m.dot + metrics::px(3.5f), ink, 0, w);
}

// A branch, version or revision label inside a row; returns the x after it.
float drawLabel(ImDrawList* dl, ImVec2 at, const std::string& text, const float* ink, bool strong) {
    const ImVec2 size = ImGui::CalcTextSize(text.c_str());
    const float padX = metrics::px(7), h = size.y + metrics::px(4);
    const ImVec2 mn(at.x, at.y - h * 0.5f), mx(at.x + size.x + padX * 2.0f, at.y + h * 0.5f);
    float fill[4];
    Palette::withAlpha(ink, fill, strong ? 0.30f : 0.14f);
    dl->AddRectFilled(mn, mx, Palette::toU32(fill), h * 0.5f);
    if (strong) dl->AddRect(mn, mx, Palette::toU32(ink), h * 0.5f, 0, metrics::stroke(1.0f));
    dl->AddText(ImVec2(mn.x + padX, at.y - size.y * 0.5f),
                Palette::toU32(strong ? palette.text : ink), text.c_str());
    return mx.x + metrics::px(6);
}

float drawLabels(ImDrawList* dl, const PlmVersionNodeRow& n, int color, float x, float y, float right) {
    const std::string& active = g_plmHub.versionsGraph.activeBranch;
    int hidden = 0;
    for (const auto& ref : n.refs) {
        if (ref.type == "head") continue;                       // shown by its branch label
        const bool branch = ref.type == "branch";
        const std::string text = ref.type == "release" ? "Rev " + ref.name : ref.name;
        if (x + ImGui::CalcTextSize(text.c_str()).x > right) { ++hidden; continue; }
        x = drawLabel(dl, ImVec2(x, y), text,
                      branch ? laneColor(color) : ref.type == "release" ? palette.statusOk
                                                                        : palette.textDim,
                      branch && ref.name == active);
    }
    if (hidden) x = drawLabel(dl, ImVec2(x, y), "+" + std::to_string(hidden), palette.textDim, false);
    return x;
}

void select(const std::string& commit, bool compare) {
    auto& G = g_plmHub.versionsGraph;
    auto& V = view();
    if ((compare || V.picking) && commit != kUnsaved && G.selected != kUnsaved && commit != G.selected) {
        // The older one is always the "from" side.
        const auto place = [&](const std::string& id) {
            for (size_t i = 0; i < G.nodes.size(); ++i) if (G.nodes[i].entry.commit == id) return i;
            return G.nodes.size();
        };
        V.second = commit;
        if (place(V.second) < place(G.selected)) std::swap(V.second, G.selected);
    } else {
        G.selected = commit;
        V.second.clear();
    }
    V.picking = false;
}

void drawRowMenu(AppState& st, const PlmVersionNodeRow& n) {
    if (!ImGui::BeginPopupContextItem("##version_menu")) return;
    const bool idle = !g_plmHub.busy;
    for (const auto& ref : n.refs) {
        if (ref.type != "branch" || ref.name == g_plmHub.versionsGraph.activeBranch) continue;
        if (ImGui::MenuItem(("Switch to " + ref.name).c_str(), nullptr, false, idle))
            switchTo(st, ref.name);
        if (ImGui::MenuItem(("Merge " + ref.name + "...").c_str(), nullptr, false, idle))
            openMergeDialog(st, ref.name);
    }
    if (ImGui::MenuItem("New branch here...", nullptr, false, idle)) openBranchDialog(&n);
    if (ImGui::MenuItem("Name it...", nullptr, false, idle)) openNameDialog(n);
    if (ImGui::MenuItem("Compare with the selected version", nullptr, false,
                        n.entry.commit != g_plmHub.versionsGraph.selected))
        select(n.entry.commit, true);
    if (ImGui::MenuItem("Copy id")) ImGui::SetClipboardText(n.entry.commit.c_str());
    ImGui::EndPopup();
}

void drawGraphRow(AppState& st, const plmlanes::Row& r, const Metrics& m, float graphW,
                  const std::string& search) {
    auto& G = g_plmHub.versionsGraph;
    auto& V = view();
    const auto* n = r.id == kUnsaved ? nullptr : findNode(r.id);
    if (!n && r.id != kUnsaved) return;
    const bool selected = G.selected == r.id || V.second == r.id;
    const bool dim = n && !search.empty() && !matches(*n, search);
    if (kit::rowBegin(r.id.c_str(), m.row, selected)) select(r.id, ImGui::GetIO().KeyCtrl);
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    if (n) drawRowMenu(st, *n);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float y = (mn.y + mx.y) * 0.5f, lineH = ImGui::GetTextLineHeight();
    dl->PushClipRect(ImVec2(mn.x, mn.y - 1.0f), ImVec2(mn.x + graphW, mx.y + 1.0f), true);
    drawLines(dl, r, mn, m);
    drawDot(dl, r, n, ImVec2(mn.x + m.x0 + (float)r.lane * m.lane, y), m,
            n && headNode() == n);
    dl->PopClipRect();

    // Fixed columns on the right go one by one as the list gets narrower.
    const ImU32 faint = Palette::toU32(palette.textDim);
    const ImU32 ink = dim ? faint : Palette::toU32(palette.text);
    float right = mx.x - metrics::px(10);
    const float w = mx.x - mn.x - graphW;
    const auto column = [&](float width, const std::string& text, ImFont* font) {
        right -= width;
        plmTextAt(dl, font, ImVec2(right, y - lineH * 0.5f), faint, text, width - metrics::px(8));
    };
    if (n) {
        if (w > metrics::px(480)) column(metrics::px(62), shortId(n->entry.commit), st.fonts.mono);
        if (w > metrics::px(400)) column(metrics::px(126), plmWhen(n->entry.authoredAt), nullptr);
        if (w > metrics::px(640)) column(metrics::px(96), n->entry.author, nullptr);
        right -= metrics::px(30);
        plmDrawAvatar(dl, n->entry.author.empty() ? "?" : n->entry.author,
                      ImVec2(right + metrics::px(12), y), metrics::px(11));
        right -= metrics::px(8);
    }
    float x = mn.x + graphW;
    std::string text;
    if (n) {
        x = drawLabels(dl, *n, r.color, x, y, x + (right - x) * 0.55f);
        text = headline(*n);
    } else {
        text = "Unsaved changes in " +
               plmCount(g_plmHub.overview.dirtyCount, "file", "files");
    }
    if (r.folded) {
        const std::string more = "+" + plmCount(r.folded, "save", "saves");
        const float moreW = ImGui::CalcTextSize(more.c_str()).x;
        if (right - x > moreW + ImGui::CalcTextSize(text.c_str()).x + metrics::px(24)) {
            right -= moreW;
            plmTextAt(dl, nullptr, ImVec2(right, y - lineH * 0.5f), faint, more, moreW + 1.0f);
            right -= metrics::px(10);
        }
    }
    const bool quiet = n && isQuiet(*n);
    if (plmTextAt(dl, n && !quiet ? st.fonts.medium : nullptr, ImVec2(x, y - lineH * 0.5f),
                  quiet ? faint : ink, text, right - x) &&
        ImGui::IsMouseHoveringRect(ImVec2(x, mn.y), ImVec2(right, mx.y)) && ImGui::IsWindowHovered())
        ImGui::SetTooltip("%s", text.c_str());
    kit::rowEnd();
}

void drawGraph(AppState& st) {
    auto& G = g_plmHub.versionsGraph;
    auto& V = view();
    const auto& rows = V.graph.rows;
    const Metrics m = graphMetrics();
    const float graphW = m.x0 * 2.0f + (float)(std::clamp(V.graph.lanes, 1, 10) - 1) * m.lane;
    const auto indexOf = [&](const std::string& id) {
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].id == id) return (int)i;
        return -1;
    };
    // Up and down walk the history once the list was clicked.
    if (ImGui::IsWindowFocused() && !ImGui::GetIO().WantTextInput) {
        const int step = (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : 0) -
                         (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? 1 : 0);
        const int next = indexOf(G.selected) + step;
        if (step && next >= 0 && next < (int)rows.size()) {
            select(rows[(size_t)next].id, false);
            V.scrollTo = rows[(size_t)next].id;
        }
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0));
    if (!V.scrollTo.empty()) {
        if (const int i = indexOf(V.scrollTo); i >= 0) {
            const float top = (float)i * m.row, seen = ImGui::GetWindowHeight();
            if (top < ImGui::GetScrollY()) ImGui::SetScrollY(top);
            else if (top + m.row > ImGui::GetScrollY() + seen) ImGui::SetScrollY(top + m.row - seen);
        }
        V.scrollTo.clear();
    }
    const std::string search = searched();
    ImGuiListClipper clip;
    clip.Begin((int)rows.size(), m.row);
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
            drawGraphRow(st, rows[(size_t)i], m, graphW, search);
    ImGui::PopStyleVar();
    if (G.truncated) {
        kit::gapRow();
        if (kit::secondaryButton("Show older versions", !G.loading)) { G.limit += 400; G.gen = -1; }
    }
}

}  // namespace

void plmHistoryGraphOnProjectChanged() {
    clearDiff();
    view() = View{};
    g_plmHub.versionsGraph = PlmVersionsState{};
}

void plmDrawHistoryGraph(AppState& st) {
    auto& H = g_plmHub;
    auto& G = H.versionsGraph;
    auto& V = view();
    plmEnsureVersionGraph(st);
    drawToolbar(st);
    drawBranchDialog(st);
    drawNameDialog(st);
    drawDeleteDialog(st);
    drawMergeDialog(st);
    ImGui::Dummy(ImVec2(0, metrics::px(6)));
    if (!G.err.empty()) { plmError(G.err); return; }
    if (G.nodes.empty()) {
        if (G.loading || G.gen == -1) plmSpinner("Reading history");
        else plmEmptyState("history", "No history yet",
                           "Save a design or a checkpoint and it appears here.");
        return;
    }
    const bool unsaved = H.overview.dirtyCount > 0;
    rebuildGraph(unsaved);
    if (G.selected.empty() || (G.selected == kUnsaved && !unsaved) ||
        (G.selected != kUnsaved && !findNode(G.selected))) {
        // Until the reply to a change is in, the old rows are still on screen: wait for it.
        const auto* head = headNode();
        G.selected = G.gen == H.generation ? (head ? head : &G.nodes.front())->entry.commit : "";
    }
    if (V.picking) {
        ImGui::AlignTextToFramePadding();
        kit::inlineStatus("Click the version to compare with.", kit::Tone::Info);
        ImGui::SameLine();
        if (kit::secondaryButton("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) V.picking = false;
    }
    // Side by side when there is room; otherwise the details follow the graph.
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool wide = avail.x >= metrics::px(820);
    const float gap = metrics::px(16);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##graph_list", ImVec2(wide ? (avail.x - gap) * 0.62f : avail.x,
                                             wide ? avail.y : avail.y * 0.55f));
    drawGraph(st);
    ImGui::EndChild();
    if (wide) ImGui::SameLine(0.0f, gap);
    else ImGui::Dummy(ImVec2(0, metrics::px(6)));
    ImGui::BeginChild("##graph_detail", ImVec2(0, 0));
    drawDetail(st);
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

}  // namespace ui
