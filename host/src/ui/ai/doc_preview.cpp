// See doc_preview.h. A 3D document's picture is rendered from the parsed mesh its DocSession
// already holds (DocSession::cachedDocMesh, refreshed on every pushed revision by
// engine_events.cpp), so previewing never asks the engine for anything.
//
// Pipeline (GL thread, all plain statics):
//   draw  -> resolvePreview() registers a Want {docId, source key, mesh} for each visible slot
//   pump  -> renders at most ONE want per frame through render::renderDocThumbnail, or, when a
//            doc's AICM path has sat unparsed past a grace period (the app's own prewarm usually
//            lands first), starts one background loadAicmFile so the slot can show the mesh or
//            the parse failure. Textures are keyed by docId and re-rendered only when the
//            source key (revision + AICM path) changes; closed docs free theirs, LRU caps the rest.
// Drawings, schematics and boards are painted straight from their document each frame.
#include "doc_preview.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui_internal.h"   // ImRect

#include "core/app_state.h"
#include "render/aicm_loader.h"
#include "render/doc_thumbnail.h"
#include "ui_theme.h"      // ui::palette / uiScale / adaptivePanel / glassPanel / glassCardWash
#include "ui/anim.h"
#include "ui/metrics.h"    // cpMenu* rhythm tokens (gutter / row pad / gap / corner)
#include "ui/copilot/copilot_internal.h" // convProjectDir, project path normalization
#include "ui/drawing_panel.h"
#include "ui/ecad/ecad_panel.h"
#include "ui/plm/graph_thumbs.h"
#include "ui/widgets/kit.h"

namespace ui {

bool agentDocInProject(const std::string& path, const std::string& originProjectDir,
                       const std::string& activeProjectDir) {
    const std::string root = convProjectKey(activeProjectDir);
    if (root.empty()) return false;
    if (path.empty()) return !originProjectDir.empty() &&
                             convProjectKey(originProjectDir) == root;
    std::filesystem::path file = lexicalPath(path);
    if (!file.is_absolute())
        file = (lexicalPath(activeProjectDir) / file).lexically_normal();
    const std::string key = comparablePath(file);
    return key == root || (key.size() > root.size() &&
        key.compare(0, root.size(), root) == 0 &&
        (root.back() == '/' || key[root.size()] == '/'));
}

namespace {

using Clock = std::chrono::steady_clock;

// glassPanel / glassCardWash take a LOGICAL dp radius (they multiply by uiScale themselves),
// so hand them the shared cpMenu corner converted back to dp — one source of truth for the
// corner without double-scaling it.
inline float chipRoundDp() { return ui::metrics::cpMenuChipRound() / ui::uiScale; }

inline ImVec4 role(const float c[4], float a) { return ImVec4(c[0], c[1], c[2], a); }

// How long a doc's AICM may sit unparsed (the app's prewarm normally lands well inside this)
// before the preview parses it itself to learn the mesh or the failure reason.
constexpr double kParseGraceS = 1.5;
constexpr size_t kMaxThumbs = 48;     // GPU preview textures kept (LRU beyond this)

bool isModelTab(const AppState::DocTab& t) {
    return t.kind == AppState::DocTab::TabKind::Part ||
           t.kind == AppState::DocTab::TabKind::Assembly;
}

// ---------------------------------------------------------------- live preview cache

enum class PrevState { Ready, Loading, Empty, Failed, NoGeometry };

struct Thumb {
    unsigned int tex = 0;
    int          w = 0, h = 0;
    std::string  srcKey;          // revision + AICM path the texture shows
    uint64_t     styleHash = 0;   // viewport palette the backdrop was drawn with
    std::string  failKey, failErr;
    uint64_t     lastUsed = 0;
};
std::unordered_map<std::string, Thumb> s_thumbs;   // docId

struct Parsed {
    std::shared_ptr<const render::DocMesh> mesh;
    std::string                            err;
};
struct ParseJob {
    std::string         docId, srcKey;
    std::future<Parsed> fut;
};
std::optional<ParseJob> s_parseJob;
std::unordered_map<std::string, std::pair<std::string, Parsed>> s_parsed;   // docId -> (srcKey, result)
std::unordered_map<std::string, std::pair<std::string, Clock::time_point>> s_pendingSince;

struct Want {
    std::string                            docId, srcKey, aicm;
    std::shared_ptr<const render::DocMesh> mesh;
    int                                    w = 0, h = 0;
};
std::vector<Want> s_wants;   // rebuilt every frame by the painters, consumed by the pump
uint64_t          s_frame = 0;

render::DocThumbStyle thumbStyle() {
    render::DocThumbStyle s;
    for (int i = 0; i < 3; ++i) {
        s.bgTop[i] = palette.viewportTop[i];
        s.bgMid[i] = palette.viewportMid[i];
        s.bgBot[i] = palette.viewportBottom[i];
        s.edge[i]  = palette.modelEdge[i];
    }
    return s;
}

uint64_t styleHash(const render::DocThumbStyle& s) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const float* v) {
        for (int i = 0; i < 3; ++i) {
            h ^= (uint64_t)(uint32_t)(v[i] * 65535.0f);
            h *= 1099511628211ull;
        }
    };
    mix(s.bgTop); mix(s.bgMid); mix(s.bgBot); mix(s.edge);
    return h;
}

std::string sourceKey(int rev, const std::string& aicm) {
    if (rev < 0 && aicm.empty()) return std::string();
    return std::to_string(rev) + '\x1f' + aicm;
}

bool sizeDrifted(const Thumb& th, int w, int h) {
    return std::abs(th.w - w) * 4 > std::max(w, 1) || std::abs(th.h - h) * 4 > std::max(h, 1);
}

struct Preview {
    PrevState    state = PrevState::NoGeometry;
    unsigned int tex = 0;
    int          w = 0, h = 0;
    bool         stale = false;     // texture shows an older revision; a newer one is loading
    bool         diskFit = false;   // saved-file worker render: letterbox, don't crop
    std::string  reason;            // Failed
};

// Pixel size a preview rect needs (framebuffer px, quantized so small layout jitter never
// re-renders).
void targetPx(ImVec2 p0, ImVec2 p1, int& w, int& h) {
    const float fb = std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f);
    auto q = [](float v) { return std::clamp(((int)v + 15) / 16 * 16, 64, 1024); };
    w = q((p1.x - p0.x) * fb);
    h = q((p1.y - p0.y) * fb);
}

Preview resolvePreview(AppState& st, const AppState::DocTab& t, ImVec2 p0, ImVec2 p1,
                       const std::string& projectDir) {
    Preview pv;
    if (t.docId.empty()) return pv;

    int pw = 0, ph = 0;
    targetPx(p0, p1, pw, ph);
    const render::DocThumbStyle style = thumbStyle();
    const uint64_t sh = styleHash(style);

    const DocSession* s = t.session.get();
    std::shared_ptr<const render::DocMesh> mesh;
    std::string srcKey, aicm;
    if (s) {
        aicm = s->cachedAicmPath;
        srcKey = sourceKey(s->cachedRevision, aicm);
        mesh = s->cachedDocMesh;
        if (mesh && srcKey.empty()) {
            char buf[40];
            std::snprintf(buf, sizeof(buf), "mesh@%p", (const void*)mesh.get());
            srcKey = buf;
        }
    }

    Thumb* th = nullptr;
    if (auto it = s_thumbs.find(t.docId); it != s_thumbs.end()) th = &it->second;
    if (th && th->tex) {
        th->lastUsed = s_frame;
        pv.tex = th->tex;
        pv.w = th->w;
        pv.h = th->h;
    }
    const bool current = th && th->tex && !srcKey.empty() && th->srcKey == srcKey;

    if (srcKey.empty()) {
        // No revision/mesh parked. While the agent is actively writing, the first tessellation
        // is on its way -> loading. A revision pushed WITHOUT a tessellation (mates, pose
        // writers) only arrives when the tab is activated: keep the last picture drawn rather
        // than shimmer forever.
        if (t.aiPulse) {
            pv.state = PrevState::Loading;
            pv.stale = pv.tex != 0;
            return pv;
        }
        if (pv.tex) { pv.state = PrevState::Ready; return pv; }
        if (t.meshCacheInvalidated) {
            pv.state = PrevState::NoGeometry;
            pv.reason = "Open to refresh the preview";
            return pv;
        }
        if (!t.path.empty() && !projectDir.empty()) {
            const GraphGridThumb g =
                graphThumbEnsure(st, projectDir, graphThumbKey(std::string(), 0.0, t.path), t.path);
            if (g.tex) {
                pv.state = PrevState::Ready;
                pv.tex = g.tex; pv.w = g.w; pv.h = g.h;
                pv.diskFit = true;
                return pv;
            }
            if (g.pending) { pv.state = PrevState::Loading; return pv; }
        }
        pv.state = PrevState::NoGeometry;
        return pv;
    }

    // Parsed by the pump itself (prewarm never landed): mesh or failure for this source.
    if (!mesh) {
        if (auto it = s_parsed.find(t.docId); it != s_parsed.end() && it->second.first == srcKey) {
            if (!it->second.second.err.empty()) {
                pv.state = PrevState::Failed;
                pv.reason = it->second.second.err;
                pv.stale = false;
                pv.tex = 0;
                return pv;
            }
            mesh = it->second.second.mesh;
        }
    }
    if (mesh && mesh->empty()) { pv.state = PrevState::Empty; pv.tex = 0; return pv; }
    if (th && th->failKey == srcKey && !current) {
        pv.state = PrevState::Failed;
        pv.reason = th->failErr;
        pv.tex = 0;
        return pv;
    }

    if (current) {
        pv.state = PrevState::Ready;
        if (mesh && (sizeDrifted(*th, pw, ph) || th->styleHash != sh))
            s_wants.push_back({t.docId, srcKey, aicm, mesh, pw, ph});
        return pv;
    }
    pv.state = PrevState::Loading;
    pv.stale = pv.tex != 0;
    if (mesh) {
        s_wants.push_back({t.docId, srcKey, aicm, mesh, pw, ph});
    } else if (!aicm.empty()) {
        auto& pend = s_pendingSince[t.docId];
        if (pend.first != srcKey) pend = {srcKey, Clock::now()};
        s_wants.push_back({t.docId, srcKey, aicm, nullptr, pw, ph});
    }
    return pv;
}

// Loading shimmer: one soft highlight band sweeping across the slot (ui::anim phase, so the
// frame loop keeps drawing only while a shimmering card is on screen).
void paintShimmer(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const AdaptiveSurface& surf,
                  float strength) {
    const float w = p1.x - p0.x;
    if (w <= 0.0f) return;
    const float band = w * 0.45f;
    const float x = p0.x - band + (w + band) * ui::anim::phase(ui::anim::kBreathe * 0.6f);
    ImVec4 hi = surf.textPrimary;
    hi.w = 0.12f * strength;
    ImVec4 lo = hi;
    lo.w = 0.0f;
    const ImU32 cHi = ImGui::ColorConvertFloat4ToU32(hi);
    const ImU32 cLo = ImGui::ColorConvertFloat4ToU32(lo);
    dl->PushClipRect(p0, p1, true);
    const float mid = x + band * 0.5f;
    dl->AddRectFilledMultiColor(ImVec2(x, p0.y), ImVec2(mid, p1.y), cLo, cHi, cHi, cLo);
    dl->AddRectFilledMultiColor(ImVec2(mid, p0.y), ImVec2(x + band, p1.y), cHi, cLo, cLo, cHi);
    dl->PopClipRect();
}

const char* kindTag(const AppState::DocTab& t) {
    switch (t.kind) {
        case AppState::DocTab::TabKind::Part:      return "PART";
        case AppState::DocTab::TabKind::Assembly:  return "ASM";
        case AppState::DocTab::TabKind::Drawing:   return "DWG";
        case AppState::DocTab::TabKind::Schematic: return "SCH";
        case AppState::DocTab::TabKind::PCB:       return "PCB";
    }
    return "DOC";
}

void centeredText(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float dy, const char* text, ImVec4 col) {
    const ImVec2 ts = ImGui::CalcTextSize(text);
    dl->AddText(ImVec2(p0.x + (p1.x - p0.x - ts.x) * 0.5f, p0.y + (p1.y - p0.y - ts.y) * 0.5f + dy),
                ImGui::ColorConvertFloat4ToU32(col), text);
}

void paintPreview(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const Preview& pv,
                  const AppState::DocTab& t, const AdaptiveSurface& surf) {
    const float rnd = ui::metrics::cpMenuChipRound();
    if (pv.tex && !pv.diskFit) {
        // Cover-fit: crop the texture's uv to the slot aspect so a stale-size render never
        // stretches (the next render matches the slot exactly).
        const float ta = (float)std::max(pv.w, 1) / (float)std::max(pv.h, 1);
        const float ra = (p1.x - p0.x) / std::max(p1.y - p0.y, 1.0f);
        ImVec2 uv0(0, 0), uv1(1, 1);
        if (ta > ra) { const float c = 0.5f * (1.0f - ra / ta); uv0.x = c; uv1.x = 1.0f - c; }
        else         { const float c = 0.5f * (1.0f - ta / ra); uv0.y = c; uv1.y = 1.0f - c; }
        dl->AddImageRounded((ImTextureID)(intptr_t)pv.tex, p0, p1, uv0, uv1, IM_COL32_WHITE, rnd);
        if (pv.stale) paintShimmer(dl, p0, p1, surf, 0.7f);
        return;
    }
    const float acc[3] = {palette.accent[0], palette.accent[1], palette.accent[2]};
    glassCardWash(dl, p0, p1, chipRoundDp(), acc, t.aiPulse ? 0.16f : 0.09f);
    if (pv.tex) {   // saved-file worker render: letterbox inside the wash
        const float pad = ui::metrics::cpMenuRowPadY();
        const float maxW = (p1.x - p0.x) - pad * 2.0f, maxH = (p1.y - p0.y) - pad * 2.0f;
        const float sc = std::min(maxW / std::max((float)pv.w, 1.0f), maxH / std::max((float)pv.h, 1.0f));
        const float tw = pv.w * sc, thh = pv.h * sc;
        const ImVec2 ip0(p0.x + ((p1.x - p0.x) - tw) * 0.5f, p0.y + ((p1.y - p0.y) - thh) * 0.5f);
        dl->AddImage((ImTextureID)(intptr_t)pv.tex, ip0, ImVec2(ip0.x + tw, ip0.y + thh));
        return;
    }
    const float lh = ImGui::GetTextLineHeight();
    switch (pv.state) {
        case PrevState::Loading:
            paintShimmer(dl, p0, p1, surf, 1.0f);
            centeredText(dl, p0, p1, 0.0f, kindTag(t), surf.textTertiary);
            break;
        case PrevState::Empty:
            centeredText(dl, p0, p1, 0.0f, "Empty", surf.textSecondary);
            break;
        case PrevState::Failed: {
            centeredText(dl, p0, p1, -lh * 0.5f, "Preview failed", role(palette.statusErr, 1.0f));
            const float maxW = (p1.x - p0.x) - ui::metrics::cpMenuRowPadX() * 2.0f;
            const std::string why = ui::kit::elide(pv.reason.c_str(), maxW);
            centeredText(dl, p0, p1, lh * 0.6f, why.c_str(), surf.textTertiary);
            break;
        }
        case PrevState::NoGeometry:
            centeredText(dl, p0, p1, 0.0f,
                         pv.reason.empty() ? "No geometry yet" : pv.reason.c_str(),
                         surf.textTertiary);
            break;
        case PrevState::Ready: break;
    }
}

double secondsSince(Clock::time_point t, Clock::time_point now) {
    if (t == Clock::time_point{}) return std::numeric_limits<double>::infinity();
    return std::chrono::duration<double>(now - t).count();
}

void freeThumb(Thumb& th) { render::deleteDocThumbnail(th.tex); }

// Drop cached state for docs no longer open, then LRU-trim the texture set.
void sweepClosed(const AppState& st) {
    std::unordered_set<std::string> open;
    for (const auto& t : st.docTabs)
        if (!t.docId.empty()) open.insert(t.docId);
    for (auto it = s_thumbs.begin(); it != s_thumbs.end();) {
        if (open.count(it->first)) { ++it; continue; }
        freeThumb(it->second);
        it = s_thumbs.erase(it);
    }
    auto prune = [&open](auto& m) {
        for (auto it = m.begin(); it != m.end();)
            it = open.count(it->first) ? std::next(it) : m.erase(it);
    };
    prune(s_parsed);
    prune(s_pendingSince);
    while (s_thumbs.size() > kMaxThumbs) {
        auto lru = s_thumbs.begin();
        for (auto it = s_thumbs.begin(); it != s_thumbs.end(); ++it)
            if (it->second.lastUsed < lru->second.lastUsed) lru = it;
        freeThumb(lru->second);
        s_thumbs.erase(lru);
    }
}

void pumpPreviews() {
    // Collect a finished background parse.
    if (s_parseJob && s_parseJob->fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        s_parsed[s_parseJob->docId] = {s_parseJob->srcKey, s_parseJob->fut.get()};
        s_parseJob.reset();
    }
    std::unordered_set<std::string> seen;
    bool rendered = false;
    const Clock::time_point now = Clock::now();
    for (const Want& w : s_wants) {
        if (!seen.insert(w.docId).second) continue;
        if (w.mesh) {
            if (rendered) continue;
            Thumb& th = s_thumbs[w.docId];
            const render::DocThumbStyle style = thumbStyle();
            std::string err;
            if (render::renderDocThumbnail(*w.mesh, w.w, w.h, style, th.tex, err)) {
                th.w = w.w;
                th.h = w.h;
                th.srcKey = w.srcKey;
                th.styleHash = styleHash(style);
                th.failKey.clear();
                th.failErr.clear();
            } else {
                th.failKey = w.srcKey;
                th.failErr = err;
            }
            th.lastUsed = s_frame;
            if (auto it = s_parsed.find(w.docId); it != s_parsed.end() && it->second.first == w.srcKey)
                s_parsed.erase(it);   // texture made — the parsed copy has no further use
            rendered = true;
            continue;
        }
        if (s_parseJob || w.aicm.empty()) continue;
        const auto pend = s_pendingSince.find(w.docId);
        if (pend == s_pendingSince.end() || pend->second.first != w.srcKey ||
            secondsSince(pend->second.second, now) < kParseGraceS)
            continue;
        if (auto it = s_parsed.find(w.docId); it != s_parsed.end() && it->second.first == w.srcKey)
            continue;   // already parsed (failed, or awaiting its render)
        const std::string path = w.aicm;
        s_parseJob = ParseJob{w.docId, w.srcKey, std::async(std::launch::async, [path]() {
            Parsed p;
            auto doc = std::make_shared<render::DocMesh>();
            std::string err;
            if (render::loadAicmFile(path, *doc, err)) p.mesh = std::move(doc);
            else p.err = err.empty() ? std::string("mesh could not be read") : err;
            return p;
        })};
    }
    s_wants.clear();
}

}  // namespace

void docPreviewPump(AppState& st) {
    ++s_frame;
    if (s_frame % 30 == 0) sweepClosed(st);
    pumpPreviews();
    // Saved docs with no live mesh fall back to the PLM worker render of the file on disk.
    graphThumbsPump(st);
}

void openDocInWorkspace(AppState& st, int tabIdx) {
    if (tabIdx < 0 || tabIdx >= (int)st.docTabs.size()) return;
    const AppState::DocTab::TabKind kind = st.docTabs[(size_t)tabIdx].kind;
    st.switchToTab(tabIdx);   // keeps the AI page open: leaving it is this function's own step
    switch (kind) {
        case AppState::DocTab::TabKind::Drawing:
            st.activeWorkspace = AppState::Workspace::Drawing; break;
        case AppState::DocTab::TabKind::Schematic:
        case AppState::DocTab::TabKind::PCB:
            st.activeWorkspace = AppState::Workspace::Electronics; break;
        default:
            st.activeWorkspace = AppState::Workspace::Model; break;
    }
}

void drawDocPreview(AppState& st, int tabIdx, ImVec2 p0, ImVec2 p1) {
    if (tabIdx < 0 || tabIdx >= (int)st.docTabs.size()) return;
    const AppState::DocTab& t = st.docTabs[(size_t)tabIdx];
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!isModelTab(t)) {
        const float* bg = palette.viewportBottom;
        dl->AddRectFilled(p0, p1, ImGui::ColorConvertFloat4ToU32(role(bg, 1.0f)),
                          ui::metrics::cpMenuChipRound());
        dl->PushClipRect(p0, p1, true);
        const bool drawn = t.kind == AppState::DocTab::TabKind::Drawing
            ? paintDrawingPreview(t.drawingDoc, dl, p0, p1)
            : ecadPaintPreview(st, tabIdx, dl, p0, p1);
        dl->PopClipRect();
        if (!drawn) {
            ImVec4 ink = maxContrastTextOn(role(bg, 1.0f));
            ink.w = 0.6f;
            centeredText(dl, p0, p1, 0.0f, "Nothing drawn yet", ink);
        }
        return;
    }
    const ImVec2 wp = ImGui::GetWindowPos();
    const AdaptiveSurface& surf = adaptivePanel(
        panelId("ai_doc_preview_glass"),
        ImRect(wp, ImVec2(wp.x + ImGui::GetWindowSize().x, wp.y + ImGui::GetWindowSize().y)),
        GlassGroup::Global);
    paintPreview(dl, p0, p1, resolvePreview(st, t, p0, p1, convProjectDir(st)), t, surf);
}

}  // namespace ui
