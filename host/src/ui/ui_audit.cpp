// Automated ImGui UI-correctness audit — see ui_audit.h for the detection model.
#include "ui_audit.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ui::audit {
namespace {

using json = nlohmann::json;

// ---- one frame of hook data ----

struct Rec {
    ImGuiWindow* win;
    ImGuiID id;
    ImRect rect;
    bool alt;       // ButtonBehavior() registration of an ID that skipped ItemAdd()
    bool allowDup;  // ImGuiItemFlags_AllowDuplicateId
    int labelOff;   // into Frame::labels (NUL-terminated), -1 = no ItemInfo()
    ImRect clip;
    bool enabled;
    ImGuiItemStatusFlags status = 0;
    ImRect overflowClip{};  // content or chrome bounds captured at submission, before clips change
    int nativeLabelOff = -1;  // first primitive label retains stable IDs behind semantic captions
    std::array<ImGuiID, 4> scope{};  // innermost ID-stack levels at submission, outermost first
};

struct KeyInfo {
    int first, last;  // Frame::recs indices
    int adds, alts;   // ItemAdd() / ButtonBehavior() registrations not flagged AllowDuplicateId
};

struct Frame {
    bool recording = false;
    std::vector<Rec> recs;
    std::unordered_map<std::uint64_t, KeyInfo> keys;  // (window ID, item ID)
    std::vector<std::uint64_t> dups;
    std::vector<int> overflowRecs;
    std::string labels;

    void clear() {
        recs.clear();
        keys.clear();
        dups.clear();
        overflowRecs.clear();
        labels.clear();
    }
};

// ---- ID-stack path resolution (ImGui's ID Stack Tool machinery, driven for a chosen ID) ----

enum class Target { RunConflict, RunOverflow, IdAudit };

struct PathQuery {
    ImGuiID id = 0;
    Target target = Target::RunConflict;
    int index = -1;  // entry in the run's conflicts / overflows, or IdAudit::pending
    int gen = 0;     // run generation the entry belongs to
    bool armed = false;
    int frames = 0;
};

// ---- a bounded audit (begin / active / lastResult) ----

struct Over {
    int rec = -1;  // representative entry index once reported
    int frames = 0, lastFrame = -1;
    ImGuiWindow* win = nullptr;
    ImGuiID id = 0;
    ImRect rect;
    ImRect clip;
    std::string label;
};

// Rendered text that is cut off, collides with other text, or was shortened with "...".
struct TextFinding {
    const char* kind = "";
    int frames = 0, lastFrame = -1;
    json entry;
};

struct Run {
    bool active = false;
    int gen = 0;
    std::string name;
    AuditOptions opt;
    int frames = 0, totalFrames = 0, queries = 0;
    bool findingsFinal = false;
    double t0 = 0.0;
    std::unordered_map<std::uint64_t, int> conflictIdx;
    std::unordered_map<std::uint64_t, Over> overs;
    std::vector<std::uint64_t> overOrder;
    std::unordered_map<std::uint64_t, TextFinding> texts;
    std::vector<std::uint64_t> textOrder;
    std::unordered_set<std::uint64_t> items;
    std::unordered_map<const ImGuiWindow*, unsigned> cls;  // window -> region of its root
    std::vector<const ImGuiWindow*> roots;
    json conflicts = json::array(), overflows = json::array();
};

// ---- whole-run conflict detection (CHUDWARE_IDAUDIT=1) ----

struct IdAudit {
    bool checked = false, on = false, finished = false;
    int conflicts = 0;
    std::unordered_set<std::uint64_t> seen;
    std::vector<json> pending;  // conflicts waiting for their ID-stack path before printing
    std::vector<bool> printed;
};

ImGuiContext* gHookCtx = nullptr;
Frame F;
Run R;
int gGen = 0;
json gLast = json::object();
json gObserved = json::array();
json gObservedWindows = json::array();
bool gObserve = false;
bool gObserveShot = false;
bool gObservedFrameReady = false;
std::deque<PathQuery> gQueries;
IdAudit ID;

double nowS() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::uint64_t itemKey(ImGuiID win, ImGuiID id) { return (std::uint64_t(win) << 32) | id; }

std::string hexId(ImGuiID id) {
    char b[16];
    std::snprintf(b, sizeof(b), "0x%08X", id);
    return b;
}

json rectJson(const ImRect& r) {
    auto q = [](float v) { return std::round(v * 10.0f) / 10.0f; };
    return json::array({q(r.Min.x), q(r.Min.y), q(r.Max.x), q(r.Max.y)});
}

const char* recLabel(const Rec& r) { return r.labelOff >= 0 ? F.labels.c_str() + r.labelOff : ""; }

json observedRecord(const Rec& r) {
    ImRect visible = r.rect;
    visible.ClipWith(r.clip);
    const bool shown = visible.GetWidth() > 0.0f && visible.GetHeight() > 0.0f;
    return {{"id", r.id}, {"label", recLabel(r)},
            {"native_label", r.nativeLabelOff < 0 ? recLabel(r) :
                             F.labels.c_str() + r.nativeLabelOff},
            {"window", r.win->Name}, {"visible", shown}, {"enabled", r.enabled},
            {"text_only", r.id == 0}, {"scope", r.scope}, {"rect", rectJson(shown ? visible : r.rect)},
            {"full_rect", rectJson(r.rect)}, {"clip", rectJson(r.clip)},
            {"openable", (r.status & ImGuiItemStatusFlags_Openable) != 0},
            {"opened", (r.status & ImGuiItemStatusFlags_Opened) != 0},
            {"checkable", (r.status & ImGuiItemStatusFlags_Checkable) != 0},
            {"checked", (r.status & ImGuiItemStatusFlags_Checked) != 0}};
}

// The text ImGui displays for a label: everything before "##" (which also starts "###").
std::string visiblePart(const std::string& s) {
    const size_t p = s.find("##");
    return p == std::string::npos ? s : s.substr(0, p);
}

// A readable name for a finding: the item's own visible label, else the innermost ID-stack level
// with a visible part (PushID("Name") + InputText("##v") reads "Name"), else the raw label.
std::string displayLabel(const std::string& raw, const std::string& path) {
    std::string v = visiblePart(raw);
    if (!v.empty()) return v;
    size_t end = path.size();
    while (end > 0) {
        const size_t slash = path.rfind('/', end - 1);
        const size_t begin = slash == std::string::npos ? 0 : slash + 1;
        v = visiblePart(path.substr(begin, end - begin));
        if (!v.empty() && v != "???") return v;
        if (slash == std::string::npos) break;
        end = slash;
    }
    return raw;
}

unsigned classify(const ImGuiWindow* w) {
    const ImGuiWindow* root = w->RootWindow ? w->RootWindow : w;
    if (root->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal)) return RegionFloating;
    if (std::strcmp(root->Name, "FeatureManager##LeftPane") == 0 ||
        std::strcmp(root->Name, "SimulationManager##LeftPane") == 0) return RegionLeftPane;
    if (std::strcmp(root->Name, "##RibbonBar") == 0) return RegionRibbon;
    if (std::strstr(root->Name, "###Viewport")) return RegionViewport;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    if (root->Size.x >= vp->Size.x * 0.9f && root->Size.y <= vp->Size.y * 0.15f) return RegionChrome;
    return RegionFloating;
}

bool runCovers(const ImGuiWindow* w) {
    auto it = R.cls.find(w);
    if (it == R.cls.end()) {
        it = R.cls.emplace(w, classify(w)).first;
        const ImGuiWindow* root = w->RootWindow ? w->RootWindow : w;
        if ((it->second & R.opt.regions) && std::find(R.roots.begin(), R.roots.end(), root) == R.roots.end())
            R.roots.push_back(root);
    }
    return (it->second & R.opt.regions) != 0;
}

// ---- hooks ----

// The window's own resize grips and borders sit on its edges by design.
bool isResizeHandle(ImGuiWindow* w, ImGuiID id) {
    for (int n = 0; n < 4; ++n)
        if (id == ImGui::GetWindowResizeCornerID(w, n) || id == ImGui::GetWindowResizeBorderID(w, (ImGuiDir)n))
            return true;
    return false;
}

// Scrollbars are window decorations: Begin() renders them under the host/ancestor clip before
// pushing InnerClipRect, whose right edge deliberately excludes the scrollbar gutter. Hash the
// renderer's root-window IDs without invoking GetID()/the ID-stack query hook.
bool isWindowScrollbar(const ImGuiWindow* w, ImGuiID id) {
    return (w->ScrollbarX && id == ImHashStr("#SCROLLX", 0, w->ID)) ||
           (w->ScrollbarY && id == ImHashStr("#SCROLLY", 0, w->ID));
}

// Item rect reaching right of what its renderer shows. ScrollMax.x is no content filter:
// ImGui sets it from the content width whether or not the window can scroll.
void checkOverflow(const ImGuiContext& g, ImGuiWindow* w, int idx) {
    if (w->Hidden || w->Appearing || (w->Flags & ImGuiWindowFlags_DockNodeHost)) return;
    Rec& rec = F.recs[idx];
    const ImRect& r = rec.rect;
    if (isWindowScrollbar(w, rec.id)) {
        rec.overflowClip = w->OuterRectClipped;
        rec.overflowClip.ClipWith(rec.clip);  // actual decoration clip, including child ancestors
        if (r.Max.y <= rec.overflowClip.Min.y || r.Min.y >= rec.overflowClip.Max.y) return;
        if (r.Max.x > rec.overflowClip.Max.x + 1.0f) F.overflowRecs.push_back(idx);
        return;
    }
    if (w->ScrollbarX || w->Scroll.x != 0.0f ||
        (w->Flags & ImGuiWindowFlags_AlwaysHorizontalScrollbar)) return;
    const ImRect& clip = w->InnerClipRect;
    rec.overflowClip = clip;
    if (r.Max.y <= clip.Min.y || r.Min.y >= clip.Max.y) return;  // scrolled out / title or menu bar
    if (w->ClipRect.Max.x < clip.Max.x - 1.0f) return;           // inside a narrower pushed clip region
    const float limit = std::max(clip.Max.x, w->WorkRect.Max.x + g.Style.ItemSpacing.x * 0.5f) + 1.0f;
    if (r.Max.x > limit && !isResizeHandle(w, rec.id)) F.overflowRecs.push_back(idx);
}

void onItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item) {
    if (!F.recording || ctx != gHookCtx || id == 0) return;
    ImGuiContext& g = *ctx;
    ImGuiWindow* w = g.CurrentWindow;
    if (!w) return;
    const bool alt = item == nullptr;
    if (alt && id == w->ID) return;  // Begin() registering the window itself
    if (w->IsFallbackWindow) return;  // the implicit "Debug##Default" window's own decorations
    const ImGuiItemFlags flags = alt ? g.CurrentItemFlags : item->ItemFlags;
    const bool allowDup = (flags & ImGuiItemFlags_AllowDuplicateId) != 0;
    const int idx = (int)F.recs.size();
    F.recs.push_back({w, id, alt ? bb : item->Rect, alt, allowDup, -1,
                      w->ClipRect, (flags & ImGuiItemFlags_Disabled) == 0});
    if (gObserve) {
        auto& scope = F.recs.back().scope;
        const int n = ImMin(w->IDStack.Size, (int)scope.size());
        for (int i = 0; i < n; ++i) scope[scope.size() - n + i] = w->IDStack[w->IDStack.Size - n + i];
    }
    const std::uint64_t k = itemKey(w->ID, id);
    KeyInfo& ki = F.keys.try_emplace(k, KeyInfo{idx, idx, 0, 0}).first->second;
    ki.last = idx;
    if (!allowDup && ++(alt ? ki.alts : ki.adds) == 2) F.dups.push_back(k);
    if (R.active && !alt && R.frames < R.opt.frames) checkOverflow(g, w, idx);
}

void onItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    if (!F.recording || ctx != gHookCtx || !label) return;
    ImGuiWindow* w = ctx->CurrentWindow;
    if (!w) return;
    int idx = -1;
    if (id == 0) {
        // Status text is real rendered geometry, not an interactive ID. Observe it only
        // for the bounded shot snapshot; never register it in the duplicate-ID index.
        if (!gObserve || ctx->LastItemData.ID != 0 || F.recs.size() >= 4096) return;
        idx = (int)F.recs.size();
        F.recs.push_back({w, 0, ctx->LastItemData.Rect, false, false, -1, w->ClipRect,
                          (ctx->LastItemData.ItemFlags & ImGuiItemFlags_Disabled) == 0});
    } else if (!F.recs.empty() && F.recs.back().id == id && F.recs.back().win == w) {
        idx = (int)F.recs.size() - 1;
    } else {
        auto it = F.keys.find(itemKey(w->ID, id));
        if (it != F.keys.end()) idx = it->second.last;
    }
    if (idx < 0) return;
    F.recs[idx].status = flags;  // The final semantic annotation owns the actual disclosure state.
    if (F.recs[idx].labelOff >= 0 && std::strcmp(recLabel(F.recs[idx]), label) == 0) return;
    // A kit's explicit semantic annotation follows the primitive's internal ID label.
    // Keep that final label, including card/footer IDs without an invisible "##" prefix.
    F.recs[idx].labelOff = (int)F.labels.size();
    if (F.recs[idx].nativeLabelOff < 0) F.recs[idx].nativeLabelOff = F.recs[idx].labelOff;
    F.labels.append(label);
    F.labels.push_back('\0');
}

const char* findItemLabel(const ImGuiContext* ctx, ImGuiID id) {
    if (ctx != gHookCtx) return nullptr;
    for (size_t i = F.recs.size(); i-- > 0;)
        if (F.recs[i].id == id && F.recs[i].labelOff >= 0) return recLabel(F.recs[i]);
    return nullptr;
}

// ---- findings ----

void queuePath(ImGuiID id, Target target, int index) {
    gQueries.push_back({id, target, index, R.gen, false, 0});
}

void printIdAudit(size_t i) {
    if (ID.printed[i]) return;
    ID.printed[i] = true;
    const json& e = ID.pending[i];
    std::printf("idaudit: conflict window=%s label=%s id=%s count=%d path=%s\n",
                e.value("window", std::string()).c_str(), e.value("label", std::string()).c_str(),
                e.value("id", std::string()).c_str(), e.value("count", 0),
                e["id_path"].is_string() ? e["id_path"].get<std::string>().c_str() : "?");
    std::fflush(stdout);
}

void applyPath(const PathQuery& q, const std::string& path) {
    json* e = nullptr;
    if (q.target == Target::IdAudit) {
        if (q.index < 0 || q.index >= (int)ID.pending.size()) return;
        e = &ID.pending[q.index];
    } else {
        if (!R.active || q.gen != R.gen) return;
        json& list = q.target == Target::RunConflict ? R.conflicts : R.overflows;
        if (q.index < 0 || q.index >= (int)list.size()) return;
        e = &list[q.index];
    }
    if (!path.empty()) {
        (*e)["id_path"] = path;
        (*e)["label"] = displayLabel(e->value("item_label", std::string()), path);
    }
    if (q.target == Target::IdAudit) printIdAudit(q.index);
}

// EndChild() ItemAdd()s the child into its parent under ChildId on every BeginChild()/EndChild()
// pair, so appending to a child twice in a frame (legal) and a multiline InputText (its own
// ItemAdd() plus its child's) both register that ID twice.
bool isChildItem(const ImGuiWindow* parent, ImGuiID id) {
    for (const ImGuiWindow* c : parent->DC.ChildWindows)
        if (c->ChildId == id) return true;
    return false;
}

void recordConflicts() {
    std::sort(F.dups.begin(), F.dups.end());
    F.dups.erase(std::unique(F.dups.begin(), F.dups.end()), F.dups.end());
    for (const std::uint64_t k : F.dups) {
        const KeyInfo& ki = F.keys[k];
        const Rec& head = F.recs[ki.first];
        if (isChildItem(head.win, head.id)) continue;
        const int count = std::max(ki.adds, ki.alts);
        json items = json::array();
        std::string raw;
        for (int i = ki.first; i <= ki.last; ++i) {
            const Rec& r = F.recs[i];
            if (r.win != head.win || r.id != head.id || r.allowDup) continue;
            items.push_back({{"window", r.win->Name}, {"rect", rectJson(r.rect)}, {"label", recLabel(r)}});
            if (raw.empty()) raw = recLabel(r);
        }
        json e = {{"window", head.win->Name},
                  {"root_window", head.win->RootWindow ? head.win->RootWindow->Name : head.win->Name},
                  {"id", hexId(head.id)},
                  {"count", count},
                  {"label", displayLabel(raw, "")},
                  {"item_label", raw},
                  {"id_path", nullptr},
                  {"frames", 1},
                  {"items", items}};
        if (R.active && runCovers(head.win)) {
            auto [it, fresh] = R.conflictIdx.try_emplace(k, (int)R.conflicts.size());
            if (fresh) {
                R.conflicts.push_back(e);
                if (R.queries < R.opt.maxPathQueries) {
                    ++R.queries;
                    queuePath(head.id, Target::RunConflict, it->second);
                }
            } else {
                json& c = R.conflicts[it->second];
                c["frames"] = c.value("frames", 0) + 1;
                if (count > c.value("count", 0)) {
                    c["count"] = count;
                    c["items"] = std::move(items);
                }
            }
        }
        if (ID.on && !ID.finished && ID.seen.insert(k).second) {
            ++ID.conflicts;
            ID.pending.push_back(std::move(e));
            ID.printed.push_back(false);
            queuePath(head.id, Target::IdAudit, (int)ID.pending.size() - 1);
        }
    }
}

// ---- rendered text (cut / overlapping) ----
//
// Item hooks never see plain text (id 0) or draw-list text, so this reads what was actually drawn:
// every glyph quad in a window's draw list is matched back to its font glyph by atlas UV, glyphs are
// joined into lines, and each line is compared with the clip rectangle it was drawn under.

// A glyph by one corner of its atlas rectangle. ImGui's fine clipping moves the cut edge's UV, so a
// clipped glyph still matches on the corner that was left alone.
struct GlyphRef {
    ImFont* font;
    const ImFontGlyph* glyph;
};
struct GlyphIndex {
    const ImFontAtlas* atlas = nullptr;
    int glyphs = 0;
    std::unordered_map<std::uint64_t, GlyphRef> corner[4];  // TL, TR, BR, BL (ImGui's quad order)
};
GlyphIndex gGlyphs;

std::uint64_t uvKey(float u, float v) {
    std::uint32_t a, b;
    std::memcpy(&a, &u, sizeof(a));
    std::memcpy(&b, &v, sizeof(b));
    return (std::uint64_t(a) << 32) | b;
}

void indexGlyphs(const ImFontAtlas* atlas) {
    int count = 0;
    for (const ImFont* font : atlas->Fonts) count += font->Glyphs.Size;
    if (gGlyphs.atlas == atlas && gGlyphs.glyphs == count) return;
    gGlyphs = GlyphIndex();
    gGlyphs.atlas = atlas;
    gGlyphs.glyphs = count;
    for (ImFont* font : atlas->Fonts)
        for (const ImFontGlyph& g : font->Glyphs) {
            if (!g.Visible) continue;
            const GlyphRef ref{font, &g};
            gGlyphs.corner[0].try_emplace(uvKey(g.U0, g.V0), ref);
            gGlyphs.corner[1].try_emplace(uvKey(g.U1, g.V0), ref);
            gGlyphs.corner[2].try_emplace(uvKey(g.U1, g.V1), ref);
            gGlyphs.corner[3].try_emplace(uvKey(g.U0, g.V1), ref);
        }
}

struct TextLine {
    std::string text;
    ImRect rect{FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};  // ink bounds as submitted
    ImRect clip;
    float top = 0.0f, penX = 0.0f, scale = 1.0f, space = 0.0f;
    float cutX = 0.0f, cutY = 0.0f;  // px hidden by the clip (or by ImGui's fine clip)
};

void appendUtf8(std::string& out, unsigned int c) {
    char b[5];
    out += ImTextCharToUtf8(b, c);
}

// The lines of text drawn into `dl`, in submission order.
std::vector<TextLine> textLines(const ImDrawList& dl, ImTextureID fontTex) {
    std::vector<TextLine> lines;
    for (const ImDrawCmd& cmd : dl.CmdBuffer) {
        if (cmd.UserCallback || cmd.GetTexID() != fontTex || cmd.ElemCount < 6) continue;
        const ImRect clip(cmd.ClipRect);
        bool open = false;  // lines never continue across commands with different clips
        const unsigned end = cmd.IdxOffset + cmd.ElemCount;
        for (unsigned i = cmd.IdxOffset; i + 6 <= end;) {
            const ImDrawIdx* q = &dl.IdxBuffer.Data[i];
            const unsigned b = q[0];
            if (q[1] != b + 1 || q[2] != b + 2 || q[3] != b || q[4] != b + 2 || q[5] != b + 3) { i += 3; continue; }
            const ImDrawVert* v = &dl.VtxBuffer.Data[cmd.VtxOffset + b];
            GlyphRef ref{nullptr, nullptr};
            for (int k = 0; k < 4 && !ref.glyph; ++k) {
                const auto it = gGlyphs.corner[k].find(uvKey(v[k].uv.x, v[k].uv.y));
                if (it != gGlyphs.corner[k].end()) ref = it->second;
            }
            if (!ref.glyph || v[0].pos.y != v[1].pos.y || v[0].pos.x != v[3].pos.x) { i += 3; continue; }
            i += 6;
            if ((v[0].col >> IM_COL32_A_SHIFT) < 24) continue;  // invisible or fading out
            const ImFontGlyph& g = *ref.glyph;
            const float du = g.U1 - g.U0, dv = g.V1 - g.V0;
            const float w = v[1].pos.x - v[0].pos.x, h = v[3].pos.y - v[0].pos.y;
            const float shownU = (v[1].uv.x - v[0].uv.x) / du, shownV = (v[3].uv.y - v[0].uv.y) / dv;
            if (shownU <= 0.0f || shownV <= 0.0f || g.X1 <= g.X0) continue;
            // Undo the fine clip: the rectangle the whole glyph would have covered.
            const float fullW = w / shownU, fullH = h / shownV, scale = fullW / (g.X1 - g.X0);
            const ImVec2 at(v[0].pos.x - fullW * (v[0].uv.x - g.U0) / du,
                            v[0].pos.y - fullH * (v[0].uv.y - g.V0) / dv);
            const ImRect full(at, ImVec2(at.x + fullW, at.y + fullH));
            const float top = at.y - g.Y0 * scale, pen = at.x - g.X0 * scale;
            const ImFontGlyph* sp = ref.font->FindGlyph(' ');
            const float space = std::max(1.0f, (sp ? sp->AdvanceX : g.AdvanceX) * scale);
            TextLine* line = open ? &lines.back() : nullptr;
            const float gap = line ? pen - line->penX : 0.0f;
            if (!line || std::fabs(top - line->top) > 1.5f || std::fabs(scale - line->scale) > 0.05f ||
                gap < -1.5f || gap > space * 2.5f) {
                lines.emplace_back();
                line = &lines.back();
                line->clip = clip;
                line->top = top;
                line->scale = scale;
                line->space = space;
                open = true;
            } else if (gap > space * 0.6f) {
                line->text += ' ';
            }
            appendUtf8(line->text, g.Codepoint);
            line->penX = pen + g.AdvanceX * scale;
            line->rect.Add(full);
            const float right = std::max(full.Max.x - v[1].pos.x, full.Max.x - clip.Max.x);
            const float left = std::max(v[0].pos.x - full.Min.x, clip.Min.x - full.Min.x);
            const float below = std::max(full.Max.y - v[3].pos.y, full.Max.y - clip.Max.y);
            const float above = std::max(v[0].pos.y - full.Min.y, clip.Min.y - full.Min.y);
            line->cutX = std::max(line->cutX, std::max(left, right));
            line->cutY = std::max(line->cutY, std::max(above, below));
        }
    }
    return lines;
}

bool scrollsVertically(const ImGuiWindow* w) {
    for (; w; w = w->ParentWindow) {
        if (w->ScrollMax.y > 0.0f || w->Scroll.y > 0.0f) return true;
        if (!(w->Flags & ImGuiWindowFlags_ChildWindow)) break;
    }
    return false;
}

bool scrollsHorizontally(const ImGuiWindow* w) {
    return w->ScrollbarX || w->Scroll.x != 0.0f || (w->Flags & ImGuiWindowFlags_HorizontalScrollbar) != 0;
}

// The text field being typed in scrolls with its cursor; its draft is not a cut value.
bool inActiveField(const ImGuiContext& g, const ImGuiWindow* w, const ImRect& r) {
    if (!g.ActiveId) return false;
    for (const Rec& rec : F.recs)
        if (rec.win == w && rec.id == g.ActiveId && rec.rect.Overlaps(r)) return true;
    return false;
}

void noteText(ImGuiWindow* w, const char* kind, const std::string& text, const ImRect& rect, const ImRect& clip,
              float px, const std::string& other = std::string()) {
    const std::uint64_t k = itemKey(w->ID, ImHashStr((std::string(kind) + '\n' + text + '\n' + other).c_str()));
    auto [it, fresh] = R.texts.try_emplace(k);
    TextFinding& t = it->second;
    if (fresh) R.textOrder.push_back(k);
    if (t.lastFrame == R.frames) return;
    t.lastFrame = R.frames;
    ++t.frames;
    t.kind = kind;
    t.entry = {{"window", w->Name},
               {"root_window", w->RootWindow ? w->RootWindow->Name : w->Name},
               {"text", text},
               {"rect", rectJson(rect)},
               {"clip", rectJson(clip)},
               {"px", std::round(px * 10.0f) / 10.0f}};
    if (!other.empty()) t.entry["over"] = other;
}

// Runs at the end of a recorded frame, while every window's draw list is still intact.
void recordText(const ImGuiContext& g) {
    const ImFontAtlas* atlas = g.IO.Fonts;
    indexGlyphs(atlas);
    constexpr float kCutPx = 1.0f;       // antialiased side bearings may touch the clip edge
    constexpr size_t kMaxOverlapLines = 1500;
    for (ImGuiWindow* w : g.Windows) {
        if (!w->Active || w->Hidden || w->Appearing || (w->Flags & ImGuiWindowFlags_Tooltip) || !runCovers(w)) continue;
        std::vector<TextLine> lines = textLines(*w->DrawList, atlas->TexID);
        std::vector<const TextLine*> shown;
        for (const TextLine& l : lines) {
            ImRect vis = l.rect;
            vis.ClipWith(l.clip);
            // Fully scrolled out above or below its clip: not part of what is on screen.
            if (l.rect.Max.y <= l.clip.Min.y || l.rect.Min.y >= l.clip.Max.y) continue;
            // A line whose next glyph fell wholly past the edge was dropped by ImGui before it
            // reached the draw list; the window's own content extent still tells. Text inside a
            // clip of its own (number cells, ribbon captions) was fitted there by its widget.
            const bool ownClip = l.clip.Max.x < w->InnerClipRect.Max.x - 1.5f;
            const bool dropped = !ownClip && w->DC.CursorMaxPos.x > l.clip.Max.x + 2.0f && l.penX < l.clip.Max.x + l.space &&
                                 l.penX + l.space * 1.5f > l.clip.Max.x;
            const bool cut = l.cutX > kCutPx || dropped;
            if (cut && !scrollsHorizontally(w) && !inActiveField(g, w, l.rect))
                noteText(w, "cut", l.text, l.rect, l.clip, dropped ? w->DC.CursorMaxPos.x - l.clip.Max.x : l.cutX);
            else if (l.cutY > kCutPx * 1.5f && !scrollsVertically(w))
                noteText(w, "cut", l.text, l.rect, l.clip, l.cutY);
            const std::string& s = l.text;
            if ((s.size() >= 3 && s.compare(s.size() - 3, 3, "...") == 0) ||
                (s.size() >= 3 && s.compare(s.size() - 3, 3, "\xE2\x80\xA6") == 0))
                noteText(w, "shortened", l.text, l.rect, l.clip, 0.0f);
            if (vis.GetWidth() > 0.0f && vis.GetHeight() > 0.0f && shown.size() < kMaxOverlapLines) shown.push_back(&l);
        }
        for (size_t i = 0; i < shown.size(); ++i)
            for (size_t j = i + 1; j < shown.size(); ++j) {
                const TextLine &a = *shown[i], &b = *shown[j];
                ImRect o = a.rect;
                o.ClipWithFull(b.rect);
                o.ClipWithFull(a.clip);
                o.ClipWithFull(b.clip);
                const float minH = std::min(a.rect.GetHeight(), b.rect.GetHeight());
                // Same text twice is a drawn shadow or halo, not a collision.
                if (o.GetWidth() > 2.0f && o.GetHeight() > std::max(2.0f, minH * 0.3f) && a.text != b.text)
                    noteText(w, "overlap", a.text, o, a.clip, o.GetWidth(), b.text);
            }
    }
}

void recordRunFrame(const ImGuiContext& g) {
    ++R.frames;
    recordText(g);
    for (const Rec& r : F.recs)
        if (runCovers(r.win)) R.items.insert(itemKey(r.win->ID, r.id));
    for (const int idx : F.overflowRecs) {
        const Rec& r = F.recs[idx];
        if (!runCovers(r.win)) continue;
        const std::uint64_t k = itemKey(r.win->ID, r.id);
        auto [it, fresh] = R.overs.try_emplace(k);
        Over& o = it->second;
        if (fresh) R.overOrder.push_back(k);
        if (o.lastFrame == R.frames) continue;  // the same ID twice in a frame (a conflict) counts once
        o.lastFrame = R.frames;
        ++o.frames;
        o.win = r.win;
        o.id = r.id;
        o.rect = r.rect;
        o.clip = r.overflowClip;
        if (r.labelOff >= 0) o.label = recLabel(r);
    }
}

// Overflows persisting through at least two recorded frames become findings.
void finalizeOverflows(bool withQueries) {
    R.findingsFinal = true;
    const int need = std::min(2, std::max(1, R.opt.frames));
    for (const std::uint64_t k : R.overOrder) {
        Over& o = R.overs[k];
        if (o.frames < need) continue;
        const float over = o.rect.Max.x - o.clip.Max.x;
        o.rec = (int)R.overflows.size();
        R.overflows.push_back({{"window", o.win->Name},
                               {"root_window", o.win->RootWindow ? o.win->RootWindow->Name : o.win->Name},
                               {"id", hexId(o.id)},
                               {"rect", rectJson(o.rect)},
                               {"clip_x", json::array({o.clip.Min.x, o.clip.Max.x})},
                               {"overflow_px", std::round(over)},
                               {"label", displayLabel(o.label, "")},
                               {"item_label", o.label},
                               {"id_path", nullptr},
                               {"frames", o.frames}});
        if (withQueries && R.queries < R.opt.maxPathQueries) {
            ++R.queries;
            queuePath(o.id, Target::RunOverflow, o.rec);
        }
    }
}

void resetStackTool(ImGuiContext& g) {
    g.DebugIDStackTool.QueryId = 0;
    g.DebugIDStackTool.StackLevel = -1;
    g.DebugIDStackTool.Results.resize(0);
    g.DebugHookIdInfo = 0;
}

void dropRunQueries(ImGuiContext& g) {
    for (auto it = gQueries.begin(); it != gQueries.end();) {
        if (it->target == Target::IdAudit) {
            ++it;
            continue;
        }
        if (it == gQueries.begin() && it->armed) resetStackTool(g);
        it = gQueries.erase(it);
    }
}

bool runHasQueries() {
    for (const PathQuery& q : gQueries)
        if (q.target != Target::IdAudit && q.gen == R.gen) return true;
    return false;
}

void finishRun(ImGuiContext& g, bool truncated) {
    if (!R.findingsFinal) finalizeOverflows(false);
    dropRunQueries(g);
    for (const json& c : R.conflicts) {
        std::printf("ui_audit: [%s] ID conflict %s x%d label='%s' path=%s window='%s'\n", R.name.c_str(),
                    c.value("id", std::string()).c_str(), c.value("count", 0),
                    c.value("label", std::string()).c_str(),
                    c["id_path"].is_string() ? c["id_path"].get<std::string>().c_str() : "?",
                    c.value("window", std::string()).c_str());
    }
    for (const json& o : R.overflows) {
        std::printf("ui_audit: [%s] clipped item %s label='%s' window='%s' overflow=%.0f px\n", R.name.c_str(),
                    o.value("id", std::string()).c_str(), o.value("label", std::string()).c_str(),
                    o.value("window", std::string()).c_str(), o.value("overflow_px", 0.0));
    }
    // Like overflows, a text finding has to survive a second frame (auto-resize lag).
    json cut = json::array(), overlaps = json::array(), shortened = json::array();
    for (const std::uint64_t k : R.textOrder) {
        const TextFinding& t = R.texts[k];
        if (t.frames < std::min(2, R.opt.frames)) continue;
        const std::string window = t.entry.value("window", std::string()), text = t.entry.value("text", std::string());
        if (std::strcmp(t.kind, "shortened") == 0) {
            shortened.push_back(t.entry);
        } else if (std::strcmp(t.kind, "overlap") == 0) {
            overlaps.push_back(t.entry);
            std::printf("ui_audit: [%s] text '%s' overlaps '%s' window='%s'\n", R.name.c_str(), text.c_str(),
                        t.entry.value("over", std::string()).c_str(), window.c_str());
        } else {
            cut.push_back(t.entry);
            std::printf("ui_audit: [%s] cut text '%s' window='%s' hidden=%.1f px\n", R.name.c_str(), text.c_str(),
                        window.c_str(), t.entry.value("px", 0.0));
        }
    }
    std::fflush(stdout);
    json windows = json::array();
    for (const ImGuiWindow* w : R.roots) windows.push_back(w->Name);
    gLast = {{"name", R.name},
             {"conflicts", R.conflicts},
             {"overflows", R.overflows},
             {"cut_text", std::move(cut)},
             {"text_overlaps", std::move(overlaps)},
             {"shortened_text", std::move(shortened)},
             {"frames", R.totalFrames},
             {"recorded_frames", R.frames},
             {"seconds", std::round((nowS() - R.t0) * 100.0) / 100.0},
             {"items_seen", R.items.size()},
             {"windows_seen", R.roots.size()},
             {"windows", std::move(windows)},
             {"regions", R.opt.regions},
             {"truncated", truncated}};
    R = Run();
}

// ---- ID-stack path resolution, one query at a time, one stack level per frame ----

// NewFramePost (after ImGui's own UpdateDebugToolStackQueries() cleared the hook): point
// DebugHookIdInfo at the ID (stack capture) or at the stack level being described.
void armQuery(ImGuiContext& g) {
    if (gQueries.empty()) return;
    ImGuiIDStackTool& tool = g.DebugIDStackTool;
    if (tool.LastActiveFrame + 2 >= g.FrameCount) return;  // the ID Stack Tool window owns the hook
    PathQuery& q = gQueries.front();
    if (!q.armed) {
        resetStackTool(g);
        tool.QueryId = q.id;
        q.armed = true;
    }
    ++q.frames;
    if (tool.StackLevel == -1) {
        g.DebugHookIdInfo = q.id;
    } else if (tool.StackLevel < tool.Results.Size) {
        ImGuiStackLevelInfo& info = tool.Results[tool.StackLevel];
        if (info.QueryFrameCount < 100) ++info.QueryFrameCount;
        g.DebugHookIdInfo = info.ID;
    }
}

std::string levelDesc(const ImGuiStackLevelInfo& info, int n) {
    if (n == 0 && info.Desc[0] == 0)
        if (const ImGuiWindow* w = ImGui::FindWindowByID(info.ID)) return w->Name;
    if (info.QuerySuccess) return info.Desc;
    if (const char* l = ImGuiTestEngine_FindItemDebugLabel(gHookCtx, info.ID); l && *l) return l;
    return "???";
}

// EndFramePost: collect what DebugHookIdInfo() wrote this frame and advance.
void stepQuery(ImGuiContext& g) {
    if (gQueries.empty() || !gQueries.front().armed) return;
    PathQuery& q = gQueries.front();
    ImGuiIDStackTool& tool = g.DebugIDStackTool;
    bool done = false;
    if (tool.StackLevel == -1) {
        done = q.frames >= 3;  // the ID was not hashed again (the item is gone)
    } else {
        const int level = tool.StackLevel;
        if (level < tool.Results.Size &&
            (tool.Results[level].QuerySuccess || tool.Results[level].QueryFrameCount > 2))
            ++tool.StackLevel;
        // Level 0 is the window: its ID never goes through GetID(), the window name describes it.
        if (tool.StackLevel == 0 && tool.Results.Size > 0 && ImGui::FindWindowByID(tool.Results[0].ID))
            ++tool.StackLevel;
        done = tool.StackLevel >= tool.Results.Size || q.frames > 3 * (tool.Results.Size + 2);
    }
    if (!done) return;
    std::string path;
    for (int n = 0; n < tool.Results.Size; ++n) path += (n ? "/" : "") + levelDesc(tool.Results[n], n);
    const PathQuery finished = q;
    gQueries.pop_front();
    resetStackTool(g);
    applyPath(finished, path);
}

// ---- context hooks ----

void onNewFramePre(ImGuiContext* ctx, ImGuiContextHook*) {
    gObservedFrameReady = false;
    F.clear();
    if (gObserve && !gObserveShot && !R.active) gObserve = false;
    F.recording = gObserve || R.active || (ID.on && !ID.finished);
    ctx->TestEngineHookItems = F.recording;
}

void onNewFramePost(ImGuiContext* ctx, ImGuiContextHook*) { armQuery(*ctx); }

void onEndFramePost(ImGuiContext* ctx, ImGuiContextHook*) {
    ImGuiContext& g = *ctx;
    if (F.recording) {
        if (gObserve) {
            gObserved = json::array();
            gObservedWindows = json::array();
            for (ImGuiWindow* w : g.Windows) {
                if (gObservedWindows.size() >= 256) break;
                if (!w->Active || w->Hidden) continue;
                ImRect clip = w->InnerClipRect;
                clip.ClipWith(w->ClipRect);
                if (clip.GetWidth() <= 0.0f || clip.GetHeight() <= 0.0f) continue;
                ImVec2 wheelPoint = clip.GetCenter();
                if (w->ScrollbarY) {
                    const ImVec2 scrollbarPoint(w->InnerRect.Max.x + w->ScrollbarSizes.x * 0.5f,
                                                wheelPoint.y);
                    if (w->OuterRectClipped.Contains(scrollbarPoint)) wheelPoint = scrollbarPoint;
                }
                else if (w->ScrollMax.y > 0.0f) {
                    // NoScrollbar bodies may draw their own gutter. Hover inside the outer
                    // content edge, not the center where an independently scrolling editor sits.
                    const ImVec2 edgePoint(clip.Max.x - 0.5f, wheelPoint.y);
                    if (w->OuterRectClipped.Contains(edgePoint)) wheelPoint = edgePoint;
                }
                gObservedWindows.push_back({{"id", w->ID}, {"window", w->Name},
                    {"parent", w->ParentWindow ? w->ParentWindow->Name : ""},
                    {"rect", rectJson(clip)}, {"wheel_point", {wheelPoint.x, wheelPoint.y}},
                    {"scroll_y", w->Scroll.y},
                    {"scroll_max_y", w->ScrollMax.y},
                    // Same displacement used by ImGui::UpdateMouseWheel, in screen pixels.
                    {"wheel_step_y", ImTrunc(ImMin(5.0f * w->CalcFontSize(), w->InnerRect.GetHeight() * 0.67f))},
                    {"wheel_enabled", (w->Flags & ImGuiWindowFlags_NoScrollWithMouse) == 0}});
            }
            for (const Rec& r : F.recs) {
                if (gObserved.size() >= 4096) break;
                if (r.alt || r.win->Hidden || r.labelOff < 0) continue;
                gObserved.push_back(observedRecord(r));
            }
            gObservedFrameReady = true;
        }
        recordConflicts();
        if (R.active) {
            ++R.totalFrames;
            if (R.frames < R.opt.frames) recordRunFrame(g);
        }
    }
    F.recording = false;
    stepQuery(g);
    if (!R.active) return;
    if (!R.findingsFinal && R.frames >= R.opt.frames) finalizeOverflows(true);
    const bool capped = R.opt.maxFrames > 0 && R.totalFrames >= R.opt.maxFrames;
    if (R.findingsFinal && !runHasQueries()) finishRun(g, false);
    else if (capped) finishRun(g, true);
}

void onShutdown(ImGuiContext* ctx, ImGuiContextHook*) {
    if (ctx != gHookCtx) return;
    ctx->TestEngineHookItems = false;
    gHookCtx = nullptr;
    gObserve = false;
    gObserveShot = false;
    gObservedFrameReady = false;
    gObserved = json::array();
    gObservedWindows = json::array();
    if (idAuditFinish() > 0) {
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
}

void installHooks(ImGuiContext* ctx) {
    if (gHookCtx == ctx) return;
    const struct {
        ImGuiContextHookType type;
        ImGuiContextHookCallback cb;
    } hooks[] = {{ImGuiContextHookType_NewFramePre, onNewFramePre},
                 {ImGuiContextHookType_NewFramePost, onNewFramePost},
                 {ImGuiContextHookType_EndFramePost, onEndFramePost},
                 {ImGuiContextHookType_Shutdown, onShutdown}};
    for (const auto& h : hooks) {
        ImGuiContextHook hook;
        hook.Type = h.type;
        hook.Callback = h.cb;
        ImGui::AddContextHook(ctx, &hook);
    }
    gHookCtx = ctx;
}

}  // namespace

bool begin(const std::string& name, const AuditOptions& opt) {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || R.active) return false;
    installHooks(ctx);
    R = Run();
    R.gen = ++gGen;
    R.name = name;
    R.opt = opt;
    R.opt.frames = std::max(1, opt.frames);
    R.t0 = nowS();
    R.active = true;
    return true;
}

bool active() { return R.active; }

const nlohmann::json& lastResult() { return gLast; }

void nameItem(std::uint32_t id, const char* label) {
    if (F.recording) onItemInfo(ImGui::GetCurrentContext(), id, label, 0);
}

const nlohmann::json& observedItems() {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    const char* shot = std::getenv("CHUDWARE_SHOT");
    const bool pointerShot = shot && (std::strcmp(shot, "siminteractive") == 0 ||
                                      (std::strcmp(shot, "fea") == 0 && std::getenv("CHUDWARE_FEA_PROBE")) ||
                                      std::strcmp(shot, "uxquality") == 0 ||
                                      std::strcmp(shot, "featuredrag") == 0 ||
                                      std::strcmp(shot, "demoreview") == 0 ||
                                      std::strcmp(shot, "scad_edit") == 0 ||
                                      std::strcmp(shot, "parts_catalog") == 0 ||
                                      std::strcmp(shot, "omp_gui") == 0 ||
                                      std::strcmp(shot, "agent_live") == 0 ||
                                      std::strcmp(shot, "simaudit") == 0 ||
                                      std::strcmp(shot, "simvisual") == 0 ||
                                      std::strcmp(shot, "pipedraw") == 0 ||
                                      std::strcmp(shot, "simclick") == 0 ||
                                      std::strcmp(shot, "hydraulics3d") == 0 ||
                                      std::strcmp(shot, "chat_inline") == 0 ||
                                      std::strcmp(shot, "compact_ui") == 0 ||
                                      std::strcmp(shot, "composer_spell") == 0 ||
                                      std::strcmp(shot, "composer_row") == 0 ||
                                      std::strcmp(shot, "copilot_ui") == 0 ||
                                      std::strcmp(shot, "copilot_showcase") == 0 ||
                                      std::strcmp(shot, "settings_routes") == 0 ||
                                      std::strcmp(shot, "selection_actions") == 0 ||
                                      std::strcmp(shot, "ribbon_choices") == 0 ||
                                      std::strcmp(shot, "left_column") == 0 ||
                                      std::strcmp(shot, "controls") == 0 ||
                                      std::strcmp(shot, "section") == 0 ||
                                      std::strcmp(shot, "nothing_open") == 0 ||
                                      std::strcmp(shot, "ai_page") == 0 ||
                                      std::strcmp(shot, "design_calc") == 0 ||
                                      std::strcmp(shot, "contact_joints") == 0 ||
                                      std::strcmp(shot, "model_settings") == 0 ||
                                      std::strcmp(shot, "model_history") == 0 ||
                                      std::strcmp(shot, "toolnest") == 0 ||
                                      std::strcmp(shot, "dwgopen") == 0 ||
                                      std::strcmp(shot, "flow") == 0);
    if (ctx && (R.active || pointerShot)) {
        installHooks(ctx);
        gObserve = true;
        gObserveShot = pointerShot;
    }
    return gObserved;
}

bool observedItemById(std::uint32_t id, const std::string& window, nlohmann::json& item) {
    observedItems();
    if (!id || !gObservedFrameReady || ImGui::GetCurrentContext() != gHookCtx) return false;
    for (const Rec& r : F.recs) {
        if (r.alt || r.id != id || r.win->Hidden || window != r.win->Name) continue;
        item = observedRecord(r);
        return true;
    }
    return false;
}

const nlohmann::json& observedWindows() {
    observedItems();  // The same shot/audit-only opt-in; no ordinary-frame collection.
    return gObservedWindows;
}

void idAuditAutoStart() {
    if (ID.checked) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx) return;
    ID.checked = true;
    const char* on = std::getenv("CHUDWARE_IDAUDIT");
    const char* shot = std::getenv("CHUDWARE_SHOT");
    if (!on || !*on || std::strcmp(on, "0") == 0 || !shot || !*shot) return;
    installHooks(ctx);
    ID.on = true;
    std::printf("idaudit: enabled (scenario=%s)\n", shot);
    std::fflush(stdout);
}

int idAuditFinish() {
    if (!ID.on) return 0;
    if (!ID.finished) {
        ID.finished = true;
        for (size_t i = 0; i < ID.pending.size(); ++i) printIdAudit(i);  // still waiting for a path
        std::printf("idaudit: done conflicts=%d\n", ID.conflicts);
        std::fflush(stdout);
    }
    return ID.conflicts;
}

}  // namespace ui::audit

// ---- test-engine hook definitions (global namespace, called from the imgui sources) ----

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item_data) {
    ui::audit::onItemAdd(ctx, id, bb, item_data);
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    ui::audit::onItemInfo(ctx, id, label, flags);
}

// Only reached with ImGuiDebugLogFlags_OutputToTestEngine set, which nothing here enables.
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

// The ItemInfo() label of `id` in the current frame (the ID Stack Tool's fallback description).
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext* ctx, ImGuiID id) {
    return ui::audit::findItemLabel(ctx, id);
}
