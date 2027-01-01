// PLM Project Hub — Product map page (see graph_tab.h).
//
// The page owns three things: the cached answer of cad_graph_get, where the person is
// looking, and what they selected. What is connected to what, and where each card goes, is
// graph_model.cpp's job.
#include "graph_tab.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "graph_changes.h"
#include "graph_model.h"
#include "graph_thumbs.h"
#include "plm_hub.h"
#include "plm_ui.h"
#include "ui/anim.h"
#include "ui/file_dialog.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

using plmmap::Item;
using plmmap::Link;

struct PageState {
    bool        available = true;
    bool        loading = false, inFlight = false;
    unsigned    serial = 0;
    double      lastFetch = -1e9;
    double      mtimesMax = 0.0;         // change-probe fingerprint
    int         sourcesCount = 0;
    std::string projectDir, err;
    bool        truncated = false;
    bool        loaded = false;

    plmmap::Map    map;
    plmmap::View   view;
    plmmap::Layout layout;
    plmmap::Size   size;
    bool           layoutDirty = true;
    bool           foldedOnce = false;   // default folding applied for this project
    std::unordered_map<std::string, plmmap::Point> shown;   // animated card positions

    std::string selected, hovered, focusId, pendingFocus, anchor;
    std::unordered_set<int> lit;         // cards related to the hovered or selected one
    std::string litFor;

    char  search[128] = {};
    char  tag[64] = {};
    bool  focusSearch = false;
    bool  includeArchive = false, linkedProjects = false;
    float zoom = 1.0f, panX = 0.0f, panY = 0.0f;
    bool  fit = true;                    // frame the whole map on the next draw
    bool  center = false;                // bring the selection into view on the next draw
    bool  wasAway = false;               // the app window lost focus
};

PageState& S() {
    static PageState s;
    return s;
}

// The method does not exist in this service (as opposed to having failed).
bool isAbsent(const core::RpcResult& r) {
    const auto hit = [](const std::string& s) {
        return s.find("unknown_method") != std::string::npos ||
               s.find("not_implemented") != std::string::npos ||
               s.find("unknown method") != std::string::npos;
    };
    if (!r.ok) return hit(r.err);
    return r.result.is_object() && !r.result.value("ok", true) &&
           hit(r.result.value("reason", std::string()));
}

std::string str(const nlohmann::json& j, const char* k) {
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> strs(const nlohmann::json& j, const char* k) {
    std::vector<std::string> out;
    if (const auto it = j.find(k); it != j.end() && it->is_array())
        for (const auto& v : *it) if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

void store(PageState& g, const nlohmann::json& result) {
    std::vector<plmmap::RawNode> nodes;
    std::vector<plmmap::RawEdge> edges;
    if (const auto it = result.find("nodes"); it != result.end() && it->is_array())
        for (const auto& j : *it) {
            if (!j.is_object()) continue;
            plmmap::RawNode n;
            n.id = str(j, "id"); n.kind = str(j, "kind"); n.label = str(j, "label");
            n.path = str(j, "path"); n.docId = str(j, "doc_id");
            if (const auto m = j.find("meta"); m != j.end() && m->is_object()) {
                n.contentHash = str(*m, "dh"); n.itemId = str(*m, "item_id");
                n.partNumber = str(*m, "part_number"); n.lifecycle = str(*m, "lifecycle");
                n.project = str(*m, "project");
                n.materials = strs(*m, "mat"); n.keywords = strs(*m, "keywords");
                if (const auto v = m->find("mt"); v != m->end() && v->is_number())
                    n.mtime = v->get<double>();
                if (const auto v = m->find("quantity"); v != m->end() && v->is_number())
                    n.quantity = v->get<int>();
            }
            if (!n.id.empty()) nodes.push_back(std::move(n));
        }
    if (const auto it = result.find("edges"); it != result.end() && it->is_array())
        for (const auto& j : *it) {
            if (!j.is_object()) continue;
            plmmap::RawEdge e;
            e.src = str(j, "src"); e.dst = str(j, "dst"); e.kind = str(j, "kind");
            if (const auto m = j.find("meta"); m != j.end() && m->is_object()) {
                e.via = str(*m, "via"); e.note = str(*m, "note"); e.linkId = str(*m, "link_id");
            }
            if (!e.src.empty() && !e.dst.empty()) edges.push_back(std::move(e));
        }
    g.map = plmmap::build(nodes, edges);
    g.truncated = result.value("truncated", false);
    g.mtimesMax = result.value("sources_mtime_max", 0.0);
    g.sourcesCount = result.value("sources_count", 0);
    if (!g.foldedOnce) {
        g.view.collapsed = plmmap::defaultCollapsed(g.map);
        g.foldedOnce = true;
    }
    if (!g.map.byId.count(g.selected)) g.selected.clear();
    if (!g.map.byId.count(g.focusId)) g.focusId.clear();
    g.layoutDirty = true;
    g.litFor.clear();
    g.loaded = true;
}

void request(AppState& st, bool force) {
    PageState& g = S();
    const std::string proj = st.plmProjectPath();
    if (!g.available || g.inFlight || proj.empty() || !st.workerStarted) return;
    // The worker answers one call at a time, so even a failed or empty answer waits its turn.
    constexpr double kPollSeconds = 10.0;
    const double now = ImGui::GetTime();
    if (!force && proj == g.projectDir && now - g.lastFetch < kPollSeconds) return;

    g.err.clear();
    g.projectDir = proj;
    g.lastFetch = now;
    g.loading = force || !g.loaded;      // a background check stays invisible
    g.inFlight = true;
    const unsigned serial = ++g.serial;
    nlohmann::json p{{"project_dir", proj}, {"path", proj},
                     {"include_archive", g.includeArchive}, {"linked", g.linkedProjects}};
    if (force) p["force"] = true;
    else if (g.mtimesMax > 0.0) {
        p["if_mtimes_max"] = g.mtimesMax;
        p["if_sources_count"] = g.sourcesCount;
    }
    st.rpc.call("cad_graph_get", p, [proj, serial, &st](const core::RpcResult& r) {
        PageState& g = S();
        if (serial != g.serial || proj != g.projectDir) return;
        g.inFlight = g.loading = false;
        g.lastFetch = ImGui::GetTime();
        if (proj != st.plmProjectPath()) return;
        if (isAbsent(r)) { g.available = false; return; }
        if (!plmOk(r, g.err)) return;
        if (r.result.is_object() && !r.result.value("unchanged", false)) store(g, r.result);
    });
}

// Tags and hand-made links change the graph, so the next frame asks for it again.
void mutate(AppState& st, const char* method, nlohmann::json p) {
    const std::string proj = st.plmProjectPath();
    p["project_dir"] = p["path"] = proj;
    st.rpc.call(method, p, [&st](const core::RpcResult& r) {
        std::string hint;
        if (!plmOk(r, hint)) st.toast(ui::ToastLevel::Error, hint);
        S().lastFetch = -1e9;
        S().mtimesMax = 0.0;
    });
}

int indexOf(const std::string& id) {
    const auto it = S().map.byId.find(id);
    return it == S().map.byId.end() ? -1 : it->second;
}

const char* itemType(const Item& it) {
    if (it.isFile && it.uses.empty()) return "Document";
    if (it.kind == "assembly" || !it.uses.empty()) return "Assembly";
    if (it.kind == "board") return "Circuit board";
    if (it.kind == "firmware") return "Code";
    return plmKindName("", it.kind);
}

// Kinds from the graph service, in the hub's own spelling.
std::string hubKind(const Item& it) {
    if (!it.uses.empty()) return "assembly";
    if (it.kind == "board") return "ecad";
    if (it.kind == "firmware") return "software";
    if (!it.isFile) return it.kind;
    const size_t dot = it.path.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : it.path.substr(dot + 1);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    for (const char* e : {"png", "jpg", "jpeg", "svg", "bmp", "webp"}) if (ext == e) return "image";
    for (const char* e : {"csv", "xls", "xlsx", "xlsm"}) if (ext == e) return "spreadsheet";
    return "report";
}

void openItem(AppState& st, const Item& it) {
    if (it.path.empty()) return;
    if (it.project.empty() || it.project == S().projectDir) {
        plmOpenItem(st, it.path, it.isFile ? "deliverable" : it.kind);
        return;
    }
    // A linked project's files live in their own folder.
    const std::string abs = it.project + "/" + it.path;
    if (it.isFile) {
        openExternalFile(abs);
        return;
    }
    st.requestOpenPath = abs;
    st.activeWorkspace = AppState::Workspace::Model;
}

void select(const std::string& id, bool bringIntoView) {
    PageState& g = S();
    g.selected = id;
    g.center = bringIntoView;
    // A folded assembly may hide it: open everything on the way.
    const int i = indexOf(id);
    if (i < 0 || !bringIntoView) return;
    std::vector<int> todo{i};
    std::unordered_set<int> seen{i};
    while (!todo.empty()) {
        const int cur = todo.back(); todo.pop_back();
        for (const auto* list : {&g.map.items[cur].usedBy, &g.map.items[cur].sources})
            for (int e : *list) {
                const int up = g.map.edges[e].from;
                if (g.view.collapsed.erase(g.map.items[up].id)) g.layoutDirty = true;
                if (seen.insert(up).second) todo.push_back(up);
            }
    }
    if (g.map.items[i].loose && g.map.items[i].isFile && !g.view.looseFiles) {
        g.view.looseFiles = true;
        g.layoutDirty = true;
    }
    if (g.view.focus >= 0 && !plmmap::related(g.map, g.view.focus).count(i)) {
        g.focusId.clear();
        g.layoutDirty = true;
    }
}

plmmap::Point cardPos(const plmmap::Placed& p) {
    const auto it = S().shown.find(S().map.items[p.item].id);
    return it == S().shown.end() ? plmmap::Point{p.x, p.y} : it->second;
}

void relayout() {
    PageState& g = S();
    if (!g.layoutDirty) return;
    g.layoutDirty = false;
    g.view.focus = indexOf(g.focusId);
    // The card whose contents were just folded or shown stays under the pointer.
    const int anchor = indexOf(g.anchor);
    const auto was = g.layout.slot.find(anchor);
    const plmmap::Point before = was == g.layout.slot.end()
        ? plmmap::Point{} : cardPos(g.layout.cards[was->second]);
    const bool hold = was != g.layout.slot.end();
    g.anchor.clear();
    g.layout = plmmap::layout(g.map, g.view, g.size);
    const auto now = g.layout.slot.find(anchor);
    if (!hold || now == g.layout.slot.end()) return;
    const auto& card = g.layout.cards[now->second];
    const float dx = card.x - before.x, dy = card.y - before.y;
    g.panX -= dx * g.zoom * metrics::scale();
    g.panY -= dy * g.zoom * metrics::scale();
    for (auto& [id, at] : g.shown) { at.x += dx; at.y += dy; }
}

bool matches(const Item& it, const char* q) {
    const auto has = [&](const std::string& s) {
        const auto same = [](char a, char b) {
            return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
        };
        const std::string needle = q;
        return std::search(s.begin(), s.end(), needle.begin(), needle.end(), same) != s.end();
    };
    if (has(it.name) || has(it.path) || has(it.partNumber)) return true;
    for (const auto& k : it.keywords) if (has(k)) return true;
    for (const auto& k : it.materials) if (has(k)) return true;
    return false;
}

// ---- canvas -------------------------------------------------------------------------------------

constexpr float kZoomMin = 0.18f, kZoomMax = 1.6f;

ImU32 withAlpha(const float role[4], float a) {
    float c[4];
    Palette::withAlpha(role, c, a);
    return Palette::toU32(c);
}

void textAt(ImDrawList* dl, ImFont* font, float px, ImVec2 pos, ImU32 col,
            const std::string& text, float maxW) {
    // Cut at the drawn size, so a zoomed-out card shortens its name the way a full one does.
    std::string shown = text;
    if (font->CalcTextSizeA(px, FLT_MAX, 0.0f, shown.c_str()).x > maxW) {
        const float room = maxW - font->CalcTextSizeA(px, FLT_MAX, 0.0f, "...").x;
        const char* rest = nullptr;
        font->CalcTextSizeA(px, std::max(room, 1.0f), 0.0f, text.c_str(), nullptr, &rest);
        shown = text.substr(0, rest ? (size_t)(rest - text.c_str()) : 0) + "...";
    }
    dl->AddText(font, px, pos, col, shown.c_str());
}

struct Canvas {
    ImVec2 origin, size;
    float  scale = 1.0f;                 // screen px per logical unit
    ImVec2 at(float x, float y) const {
        const PageState& g = S();
        return ImVec2(origin.x + g.panX + x * scale, origin.y + g.panY + y * scale);
    }
};

constexpr float kHeaderH = 34.0f;        // logical px kept free above the cards

void fitMap(const Canvas& c) {
    PageState& g = S();
    const float pad = metrics::px(24), head = metrics::px(kHeaderH);
    const float w = std::max(g.layout.width, 1.0f) * metrics::scale();
    const float h = std::max(g.layout.height, 1.0f) * metrics::scale();
    const float all = std::min((c.size.x - pad * 2) / w, (c.size.y - pad * 2 - head) / h);
    // Below this the names stop being readable: show the top left at a readable size instead.
    g.zoom = std::clamp(all, 0.5f, 1.0f);
    const float sw = w * g.zoom, sh = h * g.zoom;
    g.panX = sw < c.size.x - pad * 2 ? (c.size.x - sw) * 0.5f : pad;
    g.panY = head + (sh < c.size.y - pad * 2 - head ? (c.size.y - head - sh) * 0.5f : pad);
}

// Cards glide to their new place when something is folded, so nobody loses track of one.
void animateCards() {
    PageState& g = S();
    std::unordered_map<std::string, plmmap::Point> next;
    const float k = 1.0f - std::exp(-anim::dt() * 14.0f);
    bool moving = false;
    for (const auto& p : g.layout.cards) {
        const std::string& id = g.map.items[p.item].id;
        plmmap::Point at{p.x, p.y};
        if (const auto it = g.shown.find(id); it != g.shown.end()) {
            const float dx = p.x - it->second.x, dy = p.y - it->second.y;
            if (std::fabs(dx) + std::fabs(dy) > 0.5f) {
                at = {it->second.x + dx * k, it->second.y + dy * k};
                moving = true;
            }
        }
        next.emplace(id, at);
    }
    g.shown = std::move(next);
    if (moving) anim::requestFrames();
}

void refreshLit() {
    PageState& g = S();
    const std::string& on = !g.hovered.empty() ? g.hovered : g.selected;
    if (on == g.litFor) return;
    g.litFor = on;
    const int i = indexOf(on);
    g.lit = i < 0 ? std::unordered_set<int>() : plmmap::related(g.map, i);
}

void drawRoute(ImDrawList* dl, const Canvas& c, const plmmap::Route& r, bool lit, bool dim) {
    const PageState& g = S();
    const plmmap::Edge& e = g.map.edges[r.edge];
    const auto a = g.layout.slot.find(e.from), b = g.layout.slot.find(e.to);
    if (a == g.layout.slot.end() || b == g.layout.slot.end() || r.via.size() < 2) return;
    // The ends follow the animated cards; the bends in between are fixed.
    std::vector<plmmap::Point> pts = r.via;
    const auto follow = [&](plmmap::Point& p, const plmmap::Placed& card) {
        const plmmap::Point at = cardPos(card);
        p.x += at.x - card.x; p.y += at.y - card.y;
    };
    follow(pts.front(), g.layout.cards[a->second]);
    follow(pts.back(), g.layout.cards[b->second]);

    const bool uses = e.link == Link::Uses;
    const ImU32 col = lit ? Palette::toU32(palette.accent)
                          : withAlpha(uses ? palette.textDim : palette.accent2, dim ? 0.16f : 0.55f);
    const float thick = metrics::stroke((lit ? 2.2f : 1.5f) * std::max(g.zoom, 0.6f));
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        const ImVec2 p = c.at(pts[i].x, pts[i].y), q = c.at(pts[i + 1].x, pts[i + 1].y);
        if (i % 2 == 1) { dl->AddLine(p, q, col, thick); continue; }
        const bool back = q.x <= p.x + 1.0f;
        const float reach = back ? 46.0f * c.scale : (q.x - p.x) * 0.5f;
        dl->AddBezierCubic(p, ImVec2(p.x + reach, p.y), ImVec2(q.x + (back ? reach : -reach), q.y),
                           q, col, thick);
    }
    const ImVec2 end = c.at(pts.back().x, pts.back().y);
    dl->AddCircleFilled(end, std::max(3.0f * c.scale, 1.5f), col);
    if (e.count > 1 && g.zoom > 0.42f && !dim) {
        const std::string n = std::to_string(e.count) + "x";
        ImFont* font = g_plmHub.titleFont;
        const float px = 13.0f * c.scale;
        const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0, n.c_str());
        // Halfway along the last stretch, where lines into the same card are still apart.
        const ImVec2 from = c.at(pts[pts.size() - 2].x, pts[pts.size() - 2].y);
        const ImVec2 mid((from.x + end.x) * 0.5f, (from.y + end.y) * 0.5f);
        const float hw = ts.x * 0.5f + 5.0f * c.scale, hh = 9.0f * c.scale;
        dl->AddRectFilled(ImVec2(mid.x - hw, mid.y - hh), ImVec2(mid.x + hw, mid.y + hh),
                          Palette::toU32(palette.panelBg), hh);
        dl->AddRect(ImVec2(mid.x - hw, mid.y - hh), ImVec2(mid.x + hw, mid.y + hh), col, hh, 0,
                    metrics::stroke(1.0f));
        kit::inkCenteredText(dl, font, px, mid,
                             Palette::toU32(lit ? palette.accent : palette.text), n.c_str());
    }
}

struct CardHit { std::string card, toggle; };

void drawCard(AppState& st, ImDrawList* dl, const Canvas& c, const plmmap::Placed& p, bool dim,
              const ImVec2& mouse, bool overCanvas, CardHit& hit) {
    PageState& g = S();
    const Item& it = g.map.items[p.item];
    const plmmap::Point at = cardPos(p);
    const float z = c.scale;
    const ImVec2 mn = c.at(at.x, at.y);
    const ImVec2 mx(mn.x + g.size.cardW * z, mn.y + g.size.cardH * z);
    if (mx.x < c.origin.x || mx.y < c.origin.y || mn.x > c.origin.x + c.size.x ||
        mn.y > c.origin.y + c.size.y)
        return;
    const bool selected = it.id == g.selected;
    const bool inside = overCanvas && mouse.x >= mn.x && mouse.x < mx.x && mouse.y >= mn.y &&
                        mouse.y < mx.y;
    const float round = 9.0f * z, ink = dim ? 0.30f : 1.0f;
    dl->AddRectFilled(mn, mx, Palette::toU32(palette.panelBg), round);
    if (inside) dl->AddRectFilled(mn, mx, withAlpha(palette.accent, 0.08f), round);

    const plmgraph::Delta delta = plmgraph::nodeDelta(it.id);
    const float* edge = selected || inside ? palette.accent
                      : delta == plmgraph::Delta::Added ? palette.statusOk
                      : delta == plmgraph::Delta::Watched ? palette.statusWarn : nullptr;
    dl->AddRect(mn, mx, edge ? Palette::toU32(edge) : controlBorderU32(dim ? 0.4f : 1.0f), round, 0,
                metrics::stroke(selected ? 2.5f : edge ? 1.5f : 1.0f));

    const float pad = 7.0f * z, pic = (g.size.cardH - 14.0f) * z;
    const ImVec2 pmn(mn.x + pad, mn.y + pad), pmx(pmn.x + pic, pmn.y + pic);
    plmDrawThumb(st, dl, it.path, "", hubKind(it), pmn, pmx);
    if (dim) dl->AddRectFilled(pmn, pmx, withAlpha(palette.panelBg, 0.65f), kit::chipRound());

    const bool folds = !it.uses.empty();
    const float foldW = folds ? 26.0f * z : 0.0f;
    const float tx = pmx.x + 9.0f * z, tw = mx.x - tx - pad - foldW;
    const float body = ImGui::GetFontSize();
    if (g.zoom > 0.34f) {
        // Text shrinks more slowly than the cards, so a map that just fits stays readable.
        const float name = std::max(body * g.zoom, std::min(body * 0.88f, 26.0f * z));
        const float note = std::max(body * 0.86f * g.zoom, std::min(body * 0.76f, 21.0f * z));
        const float block = name + note + 5.0f * z;
        const float top = (mn.y + mx.y - block) * 0.5f;
        textAt(dl, st.fonts.medium, name, ImVec2(tx, top),
               withAlpha(palette.text, ink), it.name, tw);
        std::string sub = itemType(it);
        const bool released = it.lifecycle == "Released";
        if (released) sub += ", released";
        else if (!it.project.empty() && it.project != g.projectDir)
            sub += " in " + plmItemName(it.project);
        textAt(dl, st.fonts.body, note, ImVec2(tx, top + name + 5.0f * z),
               withAlpha(released ? palette.statusOk : palette.textDim, ink), sub, tw);
    } else {
        textAt(dl, st.fonts.medium, body * 0.40f, ImVec2(tx, (mn.y + mx.y) * 0.5f - body * 0.2f),
               withAlpha(palette.text, ink), it.name, tw + foldW);
    }

    if (folds) {
        const bool closed = g.view.collapsed.count(it.id) > 0;
        const ImVec2 bc(mx.x - pad - 9.0f * z, (mn.y + mx.y) * 0.5f);
        const float br = 11.0f * z;
        const float dx = mouse.x - bc.x, dy = mouse.y - bc.y;
        const bool over = inside && dx * dx + dy * dy <= br * br * 1.4f;
        dl->AddCircleFilled(bc, br, over || closed ? withAlpha(palette.accent, 0.20f)
                                                   : withAlpha(palette.textDim, 0.10f));
        if (closed) {
            kit::inkCenteredText(dl, st.fonts.medium, 12.0f * z, bc,
                                 Palette::toU32(palette.accent), std::to_string(p.hidden).c_str());
        } else {
            const ImU32 col = withAlpha(palette.textDim, ink);
            dl->AddLine(ImVec2(bc.x - 4.0f * z, bc.y), ImVec2(bc.x + 4.0f * z, bc.y), col,
                        metrics::stroke(1.5f));
        }
        if (over) {
            hit.toggle = it.id;
            ImGui::SetTooltip("%s", closed ? "Show what is inside" : "Fold away what is inside");
        }
    }
    if (inside) hit.card = it.id;
}

void drawColumnTitles(ImDrawList* dl, const Canvas& c) {
    const PageState& g = S();
    const float h = metrics::px(kHeaderH);
    dl->AddRectFilled(c.origin, ImVec2(c.origin.x + c.size.x, c.origin.y + h),
                      Palette::toU32(palette.windowBg), metrics::rounding(10),
                      ImDrawFlags_RoundCornersTop);
    for (const auto& col : g.layout.columns) {
        const float x = c.at(col.x, 0).x;
        if (x > c.origin.x + c.size.x || x + g.size.cardW * c.scale < c.origin.x) continue;
        plmTextAt(dl, g_plmHub.titleFont, ImVec2(x, c.origin.y + metrics::px(8)),
                  Palette::toU32(palette.textDim), col.title,
                  (g.size.cardW + g.size.gapX * 0.8f) * c.scale);
    }
    dl->AddLine(ImVec2(c.origin.x, c.origin.y + h), ImVec2(c.origin.x + c.size.x, c.origin.y + h),
                controlBorderU32(0.6f), metrics::stroke(1.0f));
}

void drawCanvas(AppState& st, const ImVec2& size) {
    PageState& g = S();
    Canvas c;
    c.origin = ImGui::GetCursorScreenPos();
    c.size = size;
    relayout();

    ImGui::InvisibleButton("##map", size, ImGuiButtonFlags_MouseButtonLeft |
                                          ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 far1(c.origin.x + size.x, c.origin.y + size.y);
    const float round = metrics::rounding(10);
    dl->AddRectFilled(c.origin, far1, Palette::toU32(palette.windowBg), round);

    if (g.fit) { fitMap(c); g.fit = false; g.shown.clear(); }
    if (hovered && io.MouseWheel != 0.0f) {
        const float was = g.zoom;
        g.zoom = std::clamp(g.zoom * std::pow(1.12f, io.MouseWheel), kZoomMin, kZoomMax);
        const float k = g.zoom / was;
        g.panX = (io.MousePos.x - c.origin.x) * (1 - k) + g.panX * k;
        g.panY = (io.MousePos.y - c.origin.y) * (1 - k) + g.panY * k;
    }
    const bool dragging = active && (ImGui::IsMouseDragging(ImGuiMouseButton_Left) ||
                                     ImGui::IsMouseDragging(ImGuiMouseButton_Middle));
    if (dragging) {
        g.panX += io.MouseDelta.x;
        g.panY += io.MouseDelta.y;
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    c.scale = g.zoom * metrics::scale();
    if (g.center) {
        // Move only as far as it takes to see the card: jumping around loses the overview.
        g.center = false;
        if (const auto it = g.layout.slot.find(indexOf(g.selected)); it != g.layout.slot.end()) {
            const auto& p = g.layout.cards[it->second];
            const float m = metrics::px(24), head = metrics::px(kHeaderH);
            const ImVec2 at = c.at(p.x, p.y);
            const float x = at.x - c.origin.x, y = at.y - c.origin.y;
            const float w = g.size.cardW * c.scale, h = g.size.cardH * c.scale;
            g.panX += std::max(m - x, 0.0f) - std::max(x + w + m - size.x, 0.0f);
            g.panY += std::max(head + m - y, 0.0f) - std::max(y + h + m - size.y, 0.0f);
        }
    }
    animateCards();
    refreshLit();

    dl->PushClipRect(c.origin, far1, true);
    const bool searching = g.search[0] != 0;
    const auto dimmed = [&](int item) {
        if (searching) return !matches(g.map.items[item], g.search);
        return !g.lit.empty() && !g.lit.count(item);
    };
    // Quiet lines first, so the highlighted ones are never crossed out.
    for (const bool pass : {false, true})
        for (const auto& r : g.layout.routes) {
            const plmmap::Edge& e = g.map.edges[r.edge];
            const bool lit = !searching && g.lit.count(e.from) && g.lit.count(e.to);
            if (lit == pass) drawRoute(dl, c, r, lit, searching || !g.lit.empty());
        }
    CardHit hit;
    const bool overCards = hovered && !dragging &&
                           io.MousePos.y > c.origin.y + metrics::px(kHeaderH);
    for (const auto& p : g.layout.cards)
        drawCard(st, dl, c, p, dimmed(p.item), io.MousePos, overCards, hit);
    if (g.layout.looseY >= 0) {
        const ImVec2 at = c.at(0, g.layout.looseY - 30.0f);
        if (g.zoom > 0.34f)
            textAt(dl, g_plmHub.titleFont, ImGui::GetFontSize() * 1.08f * g.zoom, at,
                   Palette::toU32(palette.textDim), "Not connected to anything", 600.0f * c.scale);
    }
    drawColumnTitles(dl, c);
    dl->PopClipRect();
    dl->AddRect(c.origin, far1, controlBorderU32(), round, 0, metrics::stroke(1.0f));

    g.hovered = hit.card;
    // A click is a press and release that did not pan.
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
        ImGui::GetMouseDragDelta(ImGuiMouseButton_Left).x == 0.0f &&
        ImGui::GetMouseDragDelta(ImGuiMouseButton_Left).y == 0.0f) {
        if (!hit.toggle.empty()) {
            if (!g.view.collapsed.erase(hit.toggle)) g.view.collapsed.insert(hit.toggle);
            g.anchor = hit.toggle;
            g.layoutDirty = true;
        } else {
            select(hit.card, false);
            g.center = !hit.card.empty();   // the panel may open over it
        }
    }
    if (hovered && !hit.card.empty() && hit.toggle.empty() &&
        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        openItem(st, g.map.items[indexOf(hit.card)]);
}

void drawHelp() {
    if (!kit::popoverBegin("##map_help", "How to read this", "ask")) return;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + metrics::px(300));
    for (const char* line : {
            "Each card is a file. Lines go from an assembly to the pieces it is built from, and "
            "from a part to its drawings and studies.",
            "A number on a line says how many are used.",
            "Point at a card to follow its connections. Click it for details, double-click to "
            "open it.",
            "Drag to move around, scroll to zoom."}) {
        ImGui::TextUnformatted(line);
        ImGui::Dummy(ImVec2(0, metrics::px(2)));
    }
    ImGui::PopTextWrapPos();
    kit::popoverEnd();
}

// ---- toolbar ------------------------------------------------------------------------------------

// The next control goes beside the last one, or on a new row once the pane is too narrow.
void toolbarNext(float width) {
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <= right)
        ImGui::SameLine();
}
float buttonWidth(const char* label) {
    return ImGui::CalcTextSize(label).x + kit::padX() * 2.0f + metrics::px(6);
}

// A filter chip level with the taller buttons beside it.
bool toolbarChip(const std::string& label, bool* on, const char* help) {
    toolbarNext(ImGui::CalcTextSize(label.c_str()).x + metrics::px(20));
    const float y = ImGui::GetCursorPosY();
    const float chipH = ImGui::GetTextLineHeight() + metrics::U(1);
    ImGui::SetCursorPosY(y + (ImGui::GetFrameHeight() - chipH) * 0.5f);
    const bool changed = kit::toggleChip(label.c_str(), on, kit::Tone::Accent, help);
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::SetCursorPosY(y);
    ImGui::Dummy(ImVec2(metrics::stroke(1.0f), ImGui::GetFrameHeight()));
    return changed;
}

void drawToolbar(AppState& st) {
    PageState& g = S();
    if (g.focusSearch) { ImGui::SetKeyboardFocusHere(); g.focusSearch = false; }
    ImGui::SetNextItemWidth(metrics::px(230));
    const bool enter = ImGui::InputTextWithHint("##map_search", "Find a part or file", g.search,
        sizeof(g.search), ImGuiInputTextFlags_EnterReturnsTrue);
    if (enter && g.search[0]) {
        for (const auto& it : g.map.items)
            if (matches(it, g.search)) { select(it.id, true); break; }
        g.search[0] = '\0';
    }
    kit::itemTooltip("Type to highlight matches, Enter to go to the first one.");
    ImGui::SameLine();
    if (kit::iconButton("##fit", "zoom_fit", "Show the whole map (F)")) g.fit = true;
    if (const int i = indexOf(g.focusId); i >= 0) {
        toolbarNext(buttonWidth("Show everything"));
        if (kit::secondaryButton("Show everything")) {
            g.focusId.clear();
            g.layoutDirty = g.fit = true;
        }
        kit::itemTooltip(("Showing only what is connected to " + g.map.items[i].name).c_str());
    }
    bool anyFold = false;
    for (const auto& it : g.map.items) anyFold = anyFold || (!it.uses.empty() && !it.usedBy.empty());
    if (anyFold) {
        const bool folded = !g.view.collapsed.empty();
        toolbarNext(buttonWidth(folded ? "Expand all" : "Fold sub-assemblies"));
        if (kit::secondaryButton(folded ? "Expand all" : "Fold sub-assemblies")) {
            if (folded) g.view.collapsed.clear();
            else g.view.collapsed = plmmap::defaultCollapsed(g.map, 0);
            g.layoutDirty = g.fit = true;
        }
    }
    if (g.map.looseFiles > 0) {
        const std::string label = "Other files (" + std::to_string(g.map.looseFiles) + ")";
        if (toolbarChip(label, &g.view.looseFiles,
                        "Also show documents that are not connected to a design."))
            g.layoutDirty = g.fit = true;
    }
    if (plmgraph::changesAvailable()) {
        bool on = plmgraph::changesActive();
        const int n = plmgraph::changesCount();
        const std::string label = n > 0 ? "What changed (" + std::to_string(n) + ")"
                                        : std::string("What changed");
        if (toolbarChip(label, &on, "See what was added or removed since the map was last built."))
            plmgraph::toggleChanges(st, g.projectDir, g.linkedProjects);
    }
    toolbarNext(buttonWidth("Options") + metrics::px(26));
    if (kit::popoverBegin("##map_options", "Options", "settings",
                          (int)g.includeArchive + (int)g.linkedProjects)) {
        bool again = kit::fieldCheckbox("archive", "Include archive folders", &g.includeArchive);
        again = kit::fieldCheckbox("linked", "Include linked projects", &g.linkedProjects) || again;
        if (kit::secondaryButton("Read the project again")) again = true;
        if (again) request(st, /*force=*/true);
        kit::popoverEnd();
    }
    toolbarNext(buttonWidth("How to read this") + metrics::px(26));
    drawHelp();
    if (g.loading) { ImGui::SameLine(); kit::spinner("Reading designs"); }
}

// ---- details ------------------------------------------------------------------------------------

// One connected item: picture, name, a word about the connection. Click goes there.
void connectedRow(AppState& st, int item, const std::string& note, const plmmap::Edge* authored) {
    PageState& g = S();
    const Item& it = g.map.items[item];
    ImGui::PushID(item);
    const float h = metrics::px(44);
    const float actions = authored ? metrics::px(30) : 0.0f;
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    if (ImGui::InvisibleButton("##go", ImVec2(w - actions, h))) select(it.id, true);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered())
        glassRowBackground(dl, mn, ImVec2(mn.x + w - actions, mn.y + h), 6.0f);
    const float pad = metrics::px(4), pic = h - pad * 2;
    plmDrawThumb(st, dl, it.path, "", hubKind(it), ImVec2(mn.x + pad, mn.y + pad),
                 ImVec2(mn.x + pad + pic, mn.y + pad + pic));
    const float tx = mn.x + pad + pic + metrics::px(9);
    const float tw = mn.x + w - actions - tx - pad, lh = ImGui::GetTextLineHeight();
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + h * 0.5f - lh - metrics::px(1)),
              Palette::toU32(palette.text), it.name, tw);
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + h * 0.5f + metrics::px(1)),
              Palette::toU32(palette.textDim), note, tw);
    if (authored) {
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (h - ImGui::GetFrameHeight()) * 0.5f);
        if (kit::iconButton("##unlink", "delete", "Remove this link"))
            mutate(st, "cad_graph_link_remove", {{"link_id", authored->linkId}});
    }
    ImGui::PopID();
}

const char* linkWord(Link l, bool forward) {
    switch (l) {
        case Link::Drawing:     return forward ? "Drawing of it" : "Documented here";
        case Link::Study:       return forward ? "Simulation of it" : "Simulated here";
        case Link::Toolpaths:   return forward ? "Toolpaths for it" : "Machined here";
        case Link::DerivedFrom: return forward ? "Made from it" : "Made from this one";
        case Link::Reference:   return forward ? "Refers to it" : "Referred to here";
        case Link::Uses:        break;
    }
    return "";
}

void listSection(const char* title, int count) {
    ImGui::Dummy(ImVec2(0, metrics::px(6)));
    ImGui::PushFont(g_plmHub.titleFont);
    ImGui::TextUnformatted((std::string(title) + " (" + std::to_string(count) + ")").c_str());
    ImGui::PopFont();
}

void drawTagsAndLinks(AppState& st, const Item& it) {
    PageState& g = S();
    for (size_t i = 0; i < it.keywords.size(); ++i) {
        ImGui::PushID((int)i);
        if (i) ImGui::SameLine();
        bool on = true;
        if (kit::toggleChip(it.keywords[i].c_str(), &on, kit::Tone::Accent, "Remove this tag"))
            mutate(st, "cad_graph_keyword_remove",
                   {{"target", it.id}, {"keyword", it.keywords[i]}});
        ImGui::PopID();
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##tag", "Add a tag and press Enter", g.tag, sizeof(g.tag),
                                 ImGuiInputTextFlags_EnterReturnsTrue) && g.tag[0]) {
        mutate(st, "cad_graph_keyword_add", {{"target", it.id}, {"keyword", std::string(g.tag)}});
        g.tag[0] = '\0';
    }
    // Connect two items the designs themselves do not connect, e.g. a part and its datasheet.
    if (kit::popoverBegin("##link", "Connect to another file")) {
        ImGui::BeginChild("##targets", ImVec2(metrics::px(260), metrics::px(260)));
        for (const auto& other : g.map.items) {
            if (other.id == it.id) continue;
            ImGui::PushID(other.id.c_str());
            kit::RowStyle row;
            row.icon = plmKindIcon("", hubKind(other));
            if (kit::row("##target", other.name.c_str(), row)) {
                mutate(st, "cad_graph_link_add", {{"src", other.id}, {"dst", it.id},
                       {"kind", "REFERENCES"}, {"note", ""}, {"origin", "manual"}});
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        kit::popoverEnd();
    }
    bool watched = plmgraph::isWatched(it.id);
    if (plmgraph::changesAvailable() &&
        kit::fieldCheckbox("watch", "Point out when it changes", &watched))
        watched ? plmgraph::watchAdd(st, g.projectDir, it.id)
                : plmgraph::watchRemove(st, g.projectDir, it.id);
}

void drawDetails(AppState& st, int index) {
    PageState& g = S();
    const Item& it = g.map.items[index];
    ImGui::PushID(it.id.c_str());
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = std::min({w * 0.62f, metrics::px(170), ImGui::GetContentRegionAvail().y * 0.45f});
    const ImVec2 p = ImGui::GetCursorScreenPos();
    plmDrawThumb(st, ImGui::GetWindowDrawList(), it.path, "", hubKind(it), p,
                 ImVec2(p.x + std::min(w, h * 1.7f), p.y + h));
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PushFont(g_plmHub.titleFont);
    ImGui::TextWrapped("%s", it.name.c_str());
    ImGui::PopFont();
    std::string facts = itemType(it);
    if (!it.partNumber.empty()) facts += ", " + it.partNumber;
    if (it.lifecycle == "Released") facts += ", released";
    if (it.materials.size() == 1) {
        std::string material = it.materials.front();   // a registry key: aluminum_6061_t6
        std::replace(material.begin(), material.end(), '_', ' ');
        facts += ", " + material;
    }
    kit::dimText(facts.c_str());
    if (kit::primaryButton("Open")) openItem(st, it);
    ImGui::SameLine();
    if (kit::secondaryButton(g.focusId == it.id ? "Show everything" : "Show only this")) {
        g.focusId = g.focusId == it.id ? std::string() : it.id;
        g.layoutDirty = g.fit = true;
    }
    kit::itemTooltip("Hide everything that is not connected to it.");
    ImGui::SameLine();
    if (kit::popoverBegin("##more", "More")) {
        if (!it.itemId.empty() && ImGui::MenuItem("Versions of this file")) {
            auto& H = g_plmHub;
            H.histItemFilter = it.itemId;
            H.histAuthorFilter.clear();
            H.histScope = H.histActor = 0;
            H.histGen = -1;
            H.page = PlmPage::History;
        }
        if (ImGui::MenuItem("Show in folder")) revealInFileManager(plmAbsPath(st, it.path));
        kit::popoverEnd();
    }

    const auto affected = plmmap::affectedBy(g.map, index);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    kit::dimText(affected.empty()
        ? "Nothing else depends on it, so it is safe to change."
        : ("A change here also affects " +
           plmCount((int)affected.size(), "other file.", "other files.")).c_str());

    if (!it.usedBy.empty()) {
        listSection("Used in", (int)it.usedBy.size());
        for (int e : it.usedBy)
            connectedRow(st, g.map.edges[e].from,
                         g.map.edges[e].count == 1 ? std::string("Once")
                             : std::to_string(g.map.edges[e].count) + " times", nullptr);
    }
    if (!it.uses.empty()) {
        listSection("Built from", (int)it.uses.size());
        for (int e : it.uses)
            connectedRow(st, g.map.edges[e].to,
                         g.map.edges[e].count == 1 ? std::string("1 piece")
                             : std::to_string(g.map.edges[e].count) + " pieces", nullptr);
    }
    if (!it.outputs.empty() || !it.sources.empty()) {
        listSection("Related files", (int)(it.outputs.size() + it.sources.size()));
        for (const auto* list : {&it.outputs, &it.sources})
            for (int e : *list) {
                const plmmap::Edge& edge = g.map.edges[e];
                const bool forward = list == &it.outputs;
                connectedRow(st, forward ? edge.to : edge.from,
                             edge.note.empty() ? linkWord(edge.link, forward) : edge.note,
                             edge.linkId.empty() ? nullptr : &edge);
            }
    }
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    if (kit::disclosure("Tags and links", !it.keywords.empty())) drawTagsAndLinks(st, it);
    ImGui::PopID();
}

}  // namespace

// ---- public -------------------------------------------------------------------------------------

bool plmGraphAvailable() { return S().available; }

bool plmGraphLoaded() { return S().loaded && !S().loading && !graphThumbsBusy(); }

void plmGraphPrefetch(AppState& st) {
    PageState& g = S();
    if (!g.loaded && !g.inFlight && g.lastFetch < -1e8) request(st, false);
}

void plmGraphOnProjectChanged() {
    PageState& g = S();
    // Preferences and the session-wide availability survive; the project's data does not.
    PageState fresh;
    fresh.available = g.available;
    fresh.includeArchive = g.includeArchive;
    fresh.linkedProjects = g.linkedProjects;
    fresh.pendingFocus = g.pendingFocus;
    fresh.serial = g.serial + 1;         // an answer still under way belongs to the old project
    g = std::move(fresh);
    graphThumbsReset();
}

void plmGraphFocus(const std::string& query) { S().pendingFocus = query; }

void plmDrawGraphPage(AppState& st) {
    PageState& g = S();
    // Returning to the app is when files are most likely to have changed.
    const bool away = ImGui::GetIO().AppFocusLost;
    if (g.wasAway && !away) g.lastFetch = -1e9;
    g.wasAway = away;
    request(st, false);
    if (!g.err.empty()) {
        if (kit::blockedState("The map could not be read", g.err.c_str(), nullptr, "Try again"))
            request(st, true);
        return;
    }
    if (!g.loaded) { plmSpinner("Reading designs"); return; }
    if (g.map.items.empty()) {
        plmEmptyState("isolate", "Nothing to map yet",
                      "Save parts and an assembly in this project and this page shows how they "
                      "fit together.");
        return;
    }
    if (!g.pendingFocus.empty()) {
        if (const int i = plmmap::find(g.map, g.pendingFocus); i >= 0)
            select(g.map.items[i].id, true);
        g.pendingFocus.clear();
    }

    drawToolbar(st);
    if (g.truncated)
        kit::inlineStatus("This project is too large to read completely, so some files are "
                          "missing here.", kit::Tone::Warn);
    ImGui::Dummy(ImVec2(0, metrics::px(2)));

    if (!ImGui::GetIO().WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_F, false)) g.fit = true;
        if (ImGui::IsKeyPressed(ImGuiKey_Slash, false)) g.focusSearch = true;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g.selected.clear();
    }

    const ImVec2 room = ImGui::GetContentRegionAvail();
    const int sel = indexOf(g.selected);
    const bool changes = plmgraph::changesActive();
    // The map has the whole page until there is something to say about one card.
    const bool panel = sel >= 0 || changes;
    const bool beside = room.x >= metrics::px(700);
    const float gap = metrics::px(12), sideW = metrics::px(280);
    const float below = std::min(room.y * 0.45f, metrics::px(320));
    drawCanvas(st, !panel  ? room
                   : beside ? ImVec2(room.x - sideW - gap, room.y)
                            : ImVec2(room.x, room.y - below - gap));
    if (!panel) return;
    if (beside) ImGui::SameLine(0.0f, gap);
    else ImGui::Dummy(ImVec2(0, gap - ImGui::GetStyle().ItemSpacing.y));
    pushGlassChildStyle(10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metrics::px(14), metrics::px(12)));
    ImGui::BeginChild("##map_side", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (changes) {
        const std::string jump = plmgraph::drawChangesRail(st);
        if (!jump.empty() && indexOf(jump) >= 0) select(jump, true);
    } else {
        drawDetails(st, sel);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    popGlassChildStyle();
}

}  // namespace ui
