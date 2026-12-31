// CHUDWARE_SHOT=simvisual — see simvisual_scenario.h.
#include "simvisual_scenario.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../core/app_state.h"
#include "../core/engine_events.h"
#include "../core/frame_stats.h"
#include "../render/scalar_probe.h"
#include "../result_ramp.h"
#include "anim.h"
#include "doc_tabs.h"
#include "legend.h"
#include "scenarios_internal.h"
#include "sim/launch_levels.h"
#include "sim/loose_note.h"
#include "sim/sim_scene.h"
#include "sim_manager.h"
#include "viewport_panel.h"
#include "widgets/kit.h"

namespace ui {
namespace {

using json = nlohmann::json;
using scenario_detail::pipingNow;

struct State {
    std::string name;
    const char* command = nullptr;                       // creates the study; null keeps the last one
    std::function<bool(AppState&, json&)> edit;          // the setup, on the study's own record
    bool run = false;
    double timeoutS = 900.0;
    const char* view = nullptr;                          // command sent after the edit
    // More pictures of the result, or all of a state without a study: called with 0, 1, 2 ... as the
    // steps finish. A step says it is finished; the last one says Done.
    enum class Step { Again, Next, Done };
    std::function<Step(AppState&, int)> pictures;
};
struct Picture {
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
};

struct Shot {
    bool init = false, want = false, done = false, failed = false;
    int phase = 0, settle = 0, shot = 0;
    size_t index = 0;
    double since = 0.0, started = 0.0;
    int studies = 0;
    bool clicked = false, scrolled = false, tabled = false;
    bool pointed = false;       // the pointer rests on the result
    scenario_detail::SceneShotInput pointer;
    std::string dir, capture;
    int step = -1;              // of State::pictures; -1 = there is nothing to show
    Picture screen;             // the last capture, as written, and the legend in it
    LegendShown legend;
    bool legendDrawn = false;
    render::DocMesh solved;     // the solver's own file of the result on screen
    bool blocks = false;        // the two blocks on the plate are there
    bool arm = false;     // the arm and its stop are in the model
    bool plates = false, rib = false, sandwich = false, can = false;
    int partTab = -1;
    std::string board, network;
    std::vector<std::string> only;
    std::vector<State> states;
    json report;
};
Shot g;

void note(const char* key, const std::string& text) {
    std::printf("simvisual: %s %s: %s\n", g.index < g.states.size() ? g.states[g.index].name.c_str() : "-",
                key, text.c_str());
    std::fflush(stdout);
}
void problem(const std::string& text) {
    g.failed = true;
    g.report["problems"].push_back((g.index < g.states.size() ? g.states[g.index].name + ": " : "") + text);
    note("FAILED", text);
}

bool wanted(const std::string& name) {
    return g.only.empty() || std::any_of(g.only.begin(), g.only.end(), [&](const std::string& part) {
        return name.find(part) != std::string::npos;
    });
}

// ---- the part and its faces ----

json dim(double value) { return {{"value", value}, {"expr", nullptr}}; }

bool applyModel(AppState& st, const json& ops) {
    auto r = st.docMirror.applyOps(st.worker, ops);
    if (r.error_code == "stale_revision") r = st.docMirror.applyOps(st.worker, ops);  // a study was written in between
    std::string err;
    if (!r.ok || r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
        problem("model: " + r.error_message + " " + err);
        return false;
    }
    if (!st.hasDocMesh) {
        problem("the model has no body: " + st.docMirror.tree().dump().substr(0, 4000));
        return false;
    }
    return true;
}

json boxOp(const char* name, const char* mode, double l, double w, double h, json at) {
    return {{"op", "add_feature"},
            {"feature", {{"type", "box"}, {"name", name}, {"mode", mode}, {"at", std::move(at)},
                         {"params", {{"length", dim(l)}, {"width", dim(w)}, {"height", dim(h)}}}}}};
}

bool buildPart(AppState& st) {
    std::string err;
    if (!st.docMirror.newPart(st.worker, err)) {
        problem("new part: " + err);
        return false;
    }
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/false);  // the mesh load binds to its session
    if (!applyModel(st, json::array({boxOp("Base", "new", 100, 60, 12, {0, 0, 0})}))) return false;
    if (!applyModel(st, json::array({boxOp("Wall", "add", 12, 60, 50, {-44, 0, 31})}))) return false;
    return applyModel(st, json::array({{{"op", "add_feature"}, {"feature", {
        {"type", "hole"}, {"name", "Holes"}, {"params", {
            {"style", "simple"}, {"standard", "custom"}, {"diameter", dim(12)}, {"end", "through_all"},
            {"positions", json::array({{35, 18}, {35, -18}})}}},
        {"refs", {{"face", {{"of", "face"}, {"side", "bottom"}}}}}}}}}));
}

// The selector of the face that scores highest; the pane stores the same record.
json faceBy(AppState& st, const std::function<double(const render::FaceRange&, const std::array<float, 6>&)>& score) {
    const auto mesh = st.docMeshAnalysisOwner.lock();
    double best = -DBL_MAX;
    uint32_t body = 0, topo = 0;
    if (mesh)
        for (const auto& b : mesh->bodies)
            for (const auto& f : b.faces) {
                const auto found = st.faceNormalCache.find(uint64_t(b.body_id) << 32 | f.face_id);
                if (found == st.faceNormalCache.end()) continue;
                const double s = score(f, found->second);
                if (s > best) {
                    best = s;
                    body = b.body_id;
                    topo = f.face_id;
                }
            }
    std::string err;
    const std::string text = body ? st.docMirror.resolvePick(st.worker, body, "face", topo, err, true) : "";
    json selector = json::parse(text, nullptr, false);
    if (!selector.is_object()) {
        problem("a face did not resolve: body " + std::to_string(body) + ", face " + std::to_string(topo) + " " + err);
        return json::object();
    }
    selector["_pick"] = {{"body", body}, {"topo", topo}};
    return selector;
}
// Flat face whose normal is `n`, nearest to `p`.
json flat(AppState& st, std::array<float, 3> n, std::array<float, 3> p) {
    return faceBy(st, [=](const render::FaceRange& f, const std::array<float, 6>& v) {
        const double along = v[0] * n[0] + v[1] * n[1] + v[2] * n[2];
        if (f.surf_type != 0 || along < 0.99) return -1e9;
        return -std::hypot(std::hypot(double(v[3] - p[0]), double(v[4] - p[1])), double(v[5] - p[2]));
    });
}
json bore(AppState& st, float x, float y) {
    return faceBy(st, [=](const render::FaceRange& f, const std::array<float, 6>& v) {
        return f.surf_type == 1 ? -std::hypot(double(v[3] - x), double(v[4] - y)) : -1e9;
    });
}
json bottom(AppState& st) { return flat(st, {0, 0, -1}, {0, 0, -6}); }
json baseTop(AppState& st) { return flat(st, {0, 0, 1}, {0, 0, 6}); }
json wallTop(AppState& st) { return flat(st, {0, 0, 1}, {-44, 0, 56}); }
json wallInner(AppState& st) { return flat(st, {1, 0, 0}, {-38, 0, 31}); }
json wallOuter(AppState& st) { return flat(st, {-1, 0, 0}, {-50, 0, 25}); }
json roller(json face) {
    face["dofs"] = json::array({2});
    return face;
}
json gives(json face, const json& stiffness) {
    face["stiffness_n_mm"] = stiffness;
    return face;
}
json force(json face, double x, double y, double z) {
    return {{"type", "force"}, {"vec", {x, y, z}}, {"faces", json::array({std::move(face)})}};
}
json pressure(json face, double mpa) {
    return {{"type", "pressure"}, {"magnitude", mpa}, {"faces", json::array({std::move(face)})}};
}

// ---- the picture against the numbers ----

// The rendered 3D scene without the app around it.
Picture readScene(AppState& st) {
    Picture p;
    p.w = st.renderer->camera().ssWidth;
    p.h = st.renderer->camera().ssHeight;
    p.rgba.resize(size_t(p.w) * p.h * 4);
    st.renderer->beginOverlay();
    GLint buffer = 0, alignment = 0, row = 0;
    glGetIntegerv(GL_READ_BUFFER, &buffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &row);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glReadPixels(0, 0, p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, p.rgba.data());
    glPixelStorei(GL_PACK_ALIGNMENT, alignment);
    glPixelStorei(GL_PACK_ROW_LENGTH, row);
    glReadBuffer(buffer);
    st.renderer->endOverlay(false);
    return p;
}

// Distance from `p` to the triangle a, b, c.
float toTriangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const auto segment = [&](Vec3 u, Vec3 v) {
        const Vec3 e = v - u, w = p - u;
        const float t = std::clamp(dot(w, e) / std::max(dot(e, e), 1e-12f), 0.0f, 1.0f);
        const Vec3 off = w - e * t;
        return std::sqrt(dot(off, off));
    };
    const Vec3 n = cross(b - a, c - a);
    const float area = std::sqrt(dot(n, n));
    if (area > 1e-12f && dot(cross(b - a, p - a), n) >= 0 && dot(cross(c - b, p - b), n) >= 0 &&
        dot(cross(a - c, p - c), n) >= 0)
        return std::fabs(dot(p - a, n)) / area;
    return std::min({segment(a, b), segment(b, c), segment(c, a)});
}
float toModel(Vec3 p, const render::DocMesh& cad) {
    float best = FLT_MAX;
    for (const auto& body : cad.bodies) {
        const auto at = [&](uint32_t i) { return Vec3{body.pos[3 * i], body.pos[3 * i + 1], body.pos[3 * i + 2]}; };
        for (std::size_t t = 0; t + 2 < body.idx.size(); t += 3)
            best = std::min(best, toTriangle(p, at(body.idx[t]), at(body.idx[t + 1]), at(body.idx[t + 2])));
    }
    return best;
}

// Something is drawn over the result beside this pixel: a grey outline of the part, or a sign.
bool overdrawn(const Picture& picture, int ix, int iy) {
    for (int y = std::max(0, iy - 3); y <= std::min(picture.h - 1, iy + 3); ++y)
        for (int x = std::max(0, ix - 3); x <= std::min(picture.w - 1, ix + 3); ++x) {
            const unsigned char* px = &picture.rgba[(size_t(y) * picture.w + x) * 4];
            // No colour of the legend is grey.
            if (std::max({px[0], px[1], px[2]}) - std::min({px[0], px[1], px[2]}) < 24) return true;
            for (int family = 0; family < int(render::BcFamily::Count); ++family) {
                const float* ink = SimManager::conditionColor(render::BcFamily(family));
                float off = 0.0f;
                for (int c = 0; c < 3; ++c) off = std::max(off, std::fabs(px[c] - 255.0f * ink[c]));
                if (off < 10.0f) return true;
            }
        }
    return false;
}

// Drawn pixels against the legend colour of the value they stand for. A surface may be darker than
// the legend by the shading of a result and no more; a line or the legend itself not at all.
struct Tally {
    int points = 0, matched = 0, covered = 0;
    float largest = 0.0f;  // of 255, in the channel that is farthest off
    json wrong = json::array();

    void add(const unsigned char* px, const float want[3], bool shaded, ImVec2 at, float value) {
        float off = FLT_MAX;
        for (float shade = shaded ? 0.60f : 1.0f; shade <= (shaded ? 1.021f : 1.0f); shade += 0.01f) {
            float worst = 0.0f;
            for (int c = 0; c < 3; ++c) worst = std::max(worst, std::fabs(px[c] - 255.0f * want[c] * shade));
            off = std::min(off, worst);
        }
        ++points;
        largest = std::max(largest, off);
        if (off <= 5.0f) ++matched;
        else if (wrong.size() < 12)
            wrong.push_back({{"screen", {at.x, at.y}}, {"value", value}, {"rgb", {px[0], px[1], px[2]}},
                             {"legend_rgb", {255.0f * want[0], 255.0f * want[1], 255.0f * want[2]}}, {"off", off}});
    }
    json report(int least) const {
        return {{"ok", points >= least && matched >= int(0.995 * points)}, {"points", points}, {"covered", covered},
                {"matched", matched}, {"largest_off", largest}, {"wrong", wrong}};
    }
};

// The pixel of a rendered scene under a point of the screen.
struct PixelAt {
    const Picture& picture;
    const simscene::ViewportCtx& vp;
    int x(float at) const { return std::clamp(int((at - vp.imgMin.x) * picture.w / vp.vw), 0, picture.w - 1); }
    int y(float at) const {
        return std::clamp(picture.h - 1 - int((at - vp.imgMin.y) * picture.h / vp.vh), 0, picture.h - 1);
    }
    const unsigned char* operator()(ImVec2 at) const {
        return &picture.rgba[(size_t(y(at.y)) * picture.w + x(at.x)) * 4];
    }
};

json checkPicture(AppState& st, bool colour) {
    simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    if (!scenario_detail::sceneShotViewport(st, vp) || !viewportClearRect(lo, hi))
        return {{"ok", false}, {"reason", "no viewport"}};
    const DocSession* session = st.activeSession();
    const auto cad = session ? session->cachedDocMesh : nullptr;
    float vmin = 0.0f, vmax = 1.0f;
    const bool ranged = st.renderer->scalarRange(vmin, vmax);
    const Picture picture = colour ? readScene(st) : Picture{};
    const auto all = [](Vec3) { return true; };
    constexpr float kStep = 7.0f;
    const PixelAt pixel{picture, vp};
    Tally drawn;
    int rays = 0, both = 0, cadOnly = 0, resultOnly = 0;
    double depth = 0.0;
    Vec3 farthest;
    const auto hitResult = [&](float x, float y, Vec3& at, float& value) {
        float o[3], d[3];
        Vec3 offset;
        simscene::screenRay(vp, {x, y}, o, d);
        return st.renderer->probeScalar(st.activeScalarField, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, at, offset, value);
    };
    for (float y = lo.y + 40.0f; y < hi.y - 20.0f; y += kStep)
        for (float x = lo.x + 20.0f; x < hi.x - 20.0f; x += kStep) {
            ++rays;
            Vec3 at;
            float value = 0.0f;
            const bool result = hitResult(x, y, at, value);
            if (!colour) {
                float o[3], d[3];
                simscene::screenRay(vp, {x, y}, o, d);
                render::ScalarHit hit;
                if (cad)
                    for (const auto& body : cad->bodies) {
                        const std::vector<float> none(body.pos.size() / 3, 0.0f);
                        render::probeTriangles(body.pos, body.idx, none, {}, 0.0f, {o[0], o[1], o[2]},
                                               {d[0], d[1], d[2]}, all, hit);
                    }
                const bool model = std::isfinite(hit.value);
                both += model && result;
                cadOnly += model && !result;
                resultOnly += result && !model;
                if (model && result) {
                    const double off = toModel(at, *cad);
                    if (off > depth) {
                        depth = off;
                        farthest = at;
                    }
                }
                continue;
            }
            if (!result || !ranged) continue;
            // Only where the value is steady over a pixel or two, and clear of drawn edges.
            Vec3 near;
            float around = 0.0f;
            bool steady = true;
            for (const ImVec2 side : {ImVec2(-2, 0), ImVec2(2, 0), ImVec2(0, -2), ImVec2(0, 2)})  // gui-lint: allow pixels of the picture, not of the layout
                steady = steady && hitResult(x + side.x, y + side.y, near, around) &&
                         std::fabs(std::clamp(around, vmin, vmax) - std::clamp(value, vmin, vmax)) <
                             0.02f * (vmax - vmin) &&
                         std::sqrt(dot(near - at, near - at)) < 6.0f * st.renderer->worldPerPixel(vp.vh);
            if (!steady) continue;
            if (overdrawn(picture, pixel.x(x), pixel.y(y))) {
                ++drawn.covered;
                continue;
            }
            float want[3];
            result_ramp::color(st.renderer->scalarDisplay(), value, vmin, vmax, want);
            drawn.add(pixel({x, y}), want, true, {x, y}, value);
        }
    double diagonal = 0.0;
    if (cad)
        for (const auto& b : cad->bodies) diagonal = std::max(diagonal, double(length(b.bbMax - b.bbMin)));
    // The elements at a hole cut its arc by less than this.
    if (!colour)
        return {{"ok", both > 200 && cadOnly + resultOnly <= std::max(3, both / 200) && depth < 0.001 * diagonal}, {"rays", rays}, {"both", both},
                {"cad_only", cadOnly}, {"result_only", resultOnly}, {"max_gap_mm", depth}, {"gap_at", {farthest.x, farthest.y, farthest.z}}};
    json report = drawn.report(201);
    report["range"] = {vmin, vmax};
    return report;
}


// Puts the pointer on the part: the middle one of the points where the result is seen.
bool pointAtResult(AppState& st) {
    simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    if (!scenario_detail::sceneShotViewport(st, vp) || !viewportClearRect(lo, hi)) return false;
    std::vector<ImVec2> seen;
    for (float y = lo.y + 40.0f; y < hi.y - 20.0f; y += 12.0f)
        for (float x = lo.x + 20.0f; x < hi.x - 20.0f; x += 12.0f) {
            float o[3], d[3], value = 0.0f;
            Vec3 at, offset;
            simscene::screenRay(vp, {x, y}, o, d);
            if (st.renderer->probeScalar(st.activeScalarField, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, at, offset, value))
                seen.push_back({x, y});
        }
    if (seen.empty()) return false;
    const ImVec2 at = seen[seen.size() / 2];
    ImGui::GetIO().AddMousePosEvent(at.x, at.y);
    return true;
}

// ---- the run ----

void buildStates();

void begin(AppState& st) {
    g.init = true;
    const char* mode = std::getenv("CHUDWARE_SHOT");
    g.want = st.shot && mode && std::strcmp(mode, "simvisual") == 0;
    if (!g.want) return;
    const char* out = std::getenv("CHUDWARE_SIMVISUAL_OUT");
    const char* repo = std::getenv("CHUDWARE_REPO");
    g.dir = out && *out ? out : std::string(repo ? repo : ".") + "/scratch/simvisual";
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(g.dir), ec);
    st.settings.colorBlindResults = std::getenv("CHUDWARE_SIMVISUAL_COLORBLIND") != nullptr;
    if (const char* only = std::getenv("CHUDWARE_SIMVISUAL_ONLY")) {
        std::stringstream names(only);
        for (std::string n; std::getline(names, n, ',');)
            if (!n.empty()) g.only.push_back(n);
    }
    g.report = {{"scenario", "simvisual"}, {"problems", json::array()}, {"states", json::array()}};
    g.started = pipingNow();
    buildStates();
}

void capture(const std::string& name) {
    char file[200];
    std::snprintf(file, sizeof(file), "%s/%02d_%s.png", g.dir.c_str(), ++g.shot, name.c_str());
    g.capture = file;
}
void to(int phase, int settle = 0) {
    g.phase = phase;
    g.settle = settle;
    g.since = pipingNow();
}
// One frame of a real click on a control of the panel; sets `clicked` once it is done.
void clickItem(const char* label) {
    const json* item = scenario_detail::shotItem(label);
    if (!item && !g.pointer.phase) {
        scenario_detail::shotScrollTo(label);
        return;
    }
    if (!g.pointer.click(item ? scenario_detail::shotPoint(*item) : g.pointer.point)) return;
    g.clicked = true;
    g.settle = 25;
}
bool idle(AppState& st) {
    return !st.rpc.busy() && st.rebuildsInFlight == 0 && !st.simManager->runUi().running;
}

// ---- the legend ----

// "×10⁻³ m/s" -> 1e-3 and "m/s"; "µm" -> 1e-3 and "mm"; any other unit -> 1 and the unit itself.
double legendMultiplier(const std::string& unit, std::string& rest) {
    static const std::string kTimesTen = "\xc3\x97" "10", kMinus = "\xe2\x81\xbb";
    static const char* const kDigits[] = {"\xe2\x81\xb0", "\xc2\xb9", "\xc2\xb2", "\xc2\xb3", "\xe2\x81\xb4",
                                          "\xe2\x81\xb5", "\xe2\x81\xb6", "\xe2\x81\xb7", "\xe2\x81\xb8", "\xe2\x81\xb9"};
    rest = unit;
    if (rest == "\xc2\xb5m") {  // what the legend makes of a small number of mm
        rest = "mm";
        return 1e-3;
    }
    if (rest.rfind(kTimesTen, 0) != 0) return 1.0;
    rest.erase(0, kTimesTen.size());
    const bool minus = rest.rfind(kMinus, 0) == 0;
    if (minus) rest.erase(0, kMinus.size());
    int power = 0;
    for (bool found = true; found;) {
        found = false;
        for (int d = 0; d < 10 && !found; ++d)
            if (rest.rfind(kDigits[d], 0) == 0) {
                power = 10 * power + d;
                rest.erase(0, std::strlen(kDigits[d]));
                found = true;
            }
    }
    if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    return std::pow(10.0, minus ? -power : power);
}

struct Scale {
    std::string title, unit;
    double lo = 0.0, hi = 1.0;
    std::string note;  // a line that has to stand under the title
};
// The legend in the last capture: its colour bar against the colours of the scale, and what it says
// against what is drawn.
void checkLegend(AppState& st, const Scale* want = nullptr) {
    if (!g.legendDrawn) {
        problem("coloured values are on screen without a legend");
        return;
    }
    const LegendShown& shown = g.legend;
    std::string unit;
    const double times = legendMultiplier(shown.unit, unit);
    json report = {{"title", shown.title}, {"unit", shown.unit}, {"min", shown.min}, {"max", shown.max}, {"notes", shown.notes}};
    std::string text = shown.title + shown.unit;
    for (const auto& line : shown.notes) text += line;
    for (const char *c = text.c_str(), *end = c + text.size(); c < end;) {
        unsigned int letter = 0;
        c += ImTextCharFromUtf8(&letter, c, end);
        if (!ImGui::GetFont()->FindGlyphNoFallback(ImWchar(letter))) {
            problem("the legend shows a character that its font does not have: " + shown.unit);
            break;
        }
    }
    // The colour bar, as captured.
    const result_ramp::Display display = st.colormapOn ? st.renderer->scalarDisplay() : result_ramp::Display{};
    const ImGuiViewport* view = ImGui::GetMainViewport();
    Tally bar;
    const float x = 0.5f * (shown.barMin.x + shown.barMax.x);
    for (float y = shown.barMin.y + 3.0f; y < shown.barMax.y - 3.0f; y += 2.0f) {
        const int ix = std::clamp(int((x - view->Pos.x) * g.screen.w / view->Size.x), 0, g.screen.w - 1);
        const int iy = std::clamp(g.screen.h - 1 - int((y - view->Pos.y) * g.screen.h / view->Size.y), 0, g.screen.h - 1);
        const double value = shown.max + (shown.min - shown.max) * (y - shown.barMin.y) / (shown.barMax.y - shown.barMin.y);
        if (display.failBelow > 0.0f && std::fabs(value - display.failBelow) < 0.02 * (shown.max - shown.min)) continue;
        float rgb[3];
        result_ramp::color(display, float(value), float(shown.min), float(shown.max), rgb);
        bar.add(&g.screen.rgba[(size_t(iy) * g.screen.w + ix) * 4], rgb, false, {x, y}, float(value));
    }
    report["bar"] = bar.report(20);
    if (!bar.report(20).value("ok", false)) problem("the legend's colour bar does not have the colours of its scale");
    if (want) {
        const double tolerance = 1e-3 * std::max(std::fabs(want->lo), std::fabs(want->hi));
        if (shown.title != want->title || unit != kit::unitText(want->unit.c_str()))
            problem("the legend says '" + shown.title + "' in '" + shown.unit + "' for " + want->title + " in " + want->unit);
        if (std::fabs(shown.min * times - want->lo) > tolerance || std::fabs(shown.max * times - want->hi) > tolerance)
            problem("the legend runs from " + std::to_string(shown.min) + " to " + std::to_string(shown.max) + " " + shown.unit +
                    ", the values from " + std::to_string(want->lo) + " to " + std::to_string(want->hi));
        bool said = want->note.empty();
        for (const auto& line : shown.notes) said = said || line.find(want->note) != std::string::npos;
        if (!said) problem("the legend does not say: " + want->note);
        report["expected"] = {{"title", want->title}, {"unit", want->unit}, {"min", want->lo}, {"max", want->hi}};
    }
    note("legend", report.dump());
    g.report["states"].back()["legends"].push_back(std::move(report));
}

void record(const char* what, json result, const char* failure) {
    note(what, result.dump());
    if (!result.value("ok", false)) problem(failure);
    g.report["states"].back()[what] = std::move(result);
}

// The mark of the highest value stands on that value, unless it says that the part hides the point.
void checkMark(AppState& st) {
    simscene::ViewportCtx vp;
    float at[2], solved = 0.0f, vmin = 0.0f, vmax = 1.0f, off = FLT_MAX;
    bool hidden = false;
    if (!st.simManager->resultMark(at, solved, hidden) || !st.renderer->scalarRange(vmin, vmax) ||
        !scenario_detail::sceneShotViewport(st, vp))
        return;
    for (int y = -12; y <= 12; ++y)  // quarters of a pixel: beside a corner the value falls within a few
        for (int x = -12; x <= 12; ++x) {
            float o[3], d[3], value = 0.0f;
            Vec3 point, offset;
            simscene::screenRay(vp, {at[0] + 0.25f * x, at[1] + 0.25f * y}, o, d);
            if (st.renderer->probeScalar(st.activeScalarField, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, point, offset, value))
                off = std::min(off, std::fabs(std::clamp(value, vmin, vmax) - std::clamp(solved, vmin, vmax)) / (vmax - vmin));
        }
    record("mark", {{"ok", hidden || off < 0.1f}, {"hidden", hidden}, {"off_share", off}},
           "the mark of the highest value stands on another value");
}

// The axes drawn in the corner run the way the model's own axes run on the screen.
void checkAxes(AppState& st) {
    static const char* const kNames[] = {"Axis X", "Axis Y", "Axis Z"};
    if (g.report.contains("axes") || !scenario_detail::shotItem(kNames[0])) return;
    simscene::ViewportCtx vp;
    if (!scenario_detail::sceneShotViewport(st, vp)) return;
    ImVec2 label[3], model[3], origin;
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    simscene::worldToScreen(vp, zero, origin);
    for (int a = 0; a < 3; ++a) {
        const json* item = scenario_detail::shotItem(kNames[a]);
        float tip[3] = {0.0f, 0.0f, 0.0f};
        tip[a] = 1.0f;
        if (!item || !simscene::worldToScreen(vp, tip, model[a])) return;
        label[a] = scenario_detail::shotPoint(*item);
        model[a] = ImVec2(model[a].x - origin.x, model[a].y - origin.y);
    }
    // Z stands upright through the corner's own origin, so the other two are measured against it.
    json report = {{"ok", true}};
    const auto lower = [](const ImVec2 at[3]) { return at[0].y > at[1].y; };
    report["model"] = {{"x", {model[0].x, model[0].y}}, {"y", {model[1].x, model[1].y}}, {"z", {model[2].x, model[2].y}}};
    report["corner"] = {{"x", {label[0].x, label[0].y}}, {"y", {label[1].x, label[1].y}}, {"z", {label[2].x, label[2].y}}};
    for (int a = 0; a < 2; ++a)
        if ((label[a].x > label[2].x) != (model[a].x > model[2].x)) report["ok"] = false;
    if (lower(label) != lower(model)) report["ok"] = false;
    note("axes", report.dump());
    if (!report["ok"].get<bool>()) problem("the axes in the corner do not run like those of the model");
    g.report["axes"] = std::move(report);
}

// ---- lines in a flow ----

bool insideModel(Vec3 p, const render::DocMesh& cad) {
    const Vec3 ray = normalize({0.5773f, 0.2113f, 0.7887f});
    int crossed = 0;
    for (const auto& body : cad.bodies) {
        const auto at = [&](uint32_t i) { return Vec3{body.pos[3 * i], body.pos[3 * i + 1], body.pos[3 * i + 2]}; };
        for (std::size_t t = 0; t + 2 < body.idx.size(); t += 3) {
            const Vec3 a = at(body.idx[t]), e1 = at(body.idx[t + 1]) - a, e2 = at(body.idx[t + 2]) - a, h = cross(ray, e2);
            const float det = dot(e1, h);
            if (det == 0.0f) continue;
            const Vec3 s = p - a, q = cross(s, e1);
            const float u = dot(s, h) / det, v = dot(ray, q) / det;
            crossed += u >= 0 && v >= 0 && u + v <= 1 && dot(e2, q) / det > 0;
        }
    }
    return crossed % 2 == 1;
}

// One set of lines of the solved file, `streamlines` or `slices`, as drawn: every segment in the
// colour the legend gives its speed, none of them inside the part.
json checkLines(AppState& st, const char* set, float top) {
    simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    const DocSession* session = st.activeSession();
    const auto cad = session ? session->cachedDocMesh : nullptr;
    if (!cad || !scenario_detail::sceneShotViewport(st, vp) || !viewportClearRect(lo, hi))
        return {{"ok", false}, {"reason", "no viewport or no part"}};
    const Picture picture = readScene(st);
    const PixelAt pixel{picture, vp};
    struct Dot { ImVec2 at; float speed; };
    static constexpr float kCell = 8.0f;
    std::unordered_map<int, std::vector<Dot>> dots;
    const auto cell = [](float x, float y) { return int(x / kCell) * 4096 + int(y / kCell); };
    struct Piece { Vec3 middle; float speed; };
    std::vector<Piece> pieces;
    std::set<std::array<float, 6>> solved;
    int inside = 0, points = 0;
    double deepest = 0.0, slowest = 1e30, fastest = 0.0, sideLow = 1e30, sideHigh = -1e30;
    for (const auto& lines : g.solved.lines) {
        if (lines.name != set || !lines.has_scalar) continue;
        std::size_t first = 0;
        for (const uint32_t count : lines.pts_per_line) {
            for (std::size_t i = first; i < first + count; ++i) {
                const Vec3 p{lines.pts[3 * i], lines.pts[3 * i + 1], lines.pts[3 * i + 2]};
                ++points;
                slowest = std::min(slowest, double(lines.scalar[i]));
                fastest = std::max(fastest, double(lines.scalar[i]));
                sideLow = std::min(sideLow, double(p.y));
                sideHigh = std::max(sideHigh, double(p.y));
                if (insideModel(p, *cad)) {
                    ++inside;
                    deepest = std::max(deepest, double(toModel(p, *cad)));
                }
                if (i == first) continue;
                const Vec3 before{lines.pts[3 * i - 3], lines.pts[3 * i - 2], lines.pts[3 * i - 1]};
                pieces.push_back({(p + before) * 0.5f, 0.5f * (lines.scalar[i] + lines.scalar[i - 1])});
                solved.insert({before.x, before.y, before.z, p.x, p.y, p.z});
                ImVec2 a, b;
                if (!simscene::worldToScreen(vp, &before.x, a) || !simscene::worldToScreen(vp, &p.x, b)) continue;
                const int steps = 1 + int(std::hypot(b.x - a.x, b.y - a.y) / 1.5f);
                for (int s = 0; s <= steps; ++s) {
                    const float t = float(s) / steps;
                    const ImVec2 at(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
                    dots[cell(at.x, at.y)].push_back({at, lines.scalar[i - 1] + (lines.scalar[i] - lines.scalar[i - 1]) * t});
                }
            }
            first += count;
        }
    }
    // Arrow heads and the marks of the inlet and outlet show no speed: nothing is read beside them.
    std::vector<SimManager::FlowLineBatch> onScreen;
    st.simManager->collectFlowResultLines(st, onScreen);
    std::vector<float> arrows, inlet, outlet;
    if (st.simManager->flowSetupActive(st)) st.simManager->collectFlowSetup(st, arrows, inlet, outlet);
    std::vector<const std::vector<float>*> drawnLines{&arrows, &inlet, &outlet};
    for (const auto& batch : onScreen) drawnLines.push_back(batch.segs);
    for (const auto* segs : drawnLines)
        for (std::size_t i = 0; i + 5 < segs->size(); i += 6) {
            const float* s = segs->data() + i;
            if (solved.count({s[0], s[1], s[2], s[3], s[4], s[5]})) continue;
            ImVec2 a, b;
            if (!simscene::worldToScreen(vp, s, a) || !simscene::worldToScreen(vp, s + 3, b)) continue;
            const int steps = 1 + int(std::hypot(b.x - a.x, b.y - a.y) / 1.5f);
            for (int k = 0; k <= steps; ++k) {
                const ImVec2 at(a.x + (b.x - a.x) * k / steps, a.y + (b.y - a.y) * k / steps);
                dots[cell(at.x, at.y)].push_back({at, std::numeric_limits<float>::quiet_NaN()});
            }
        }
    double diagonal = 0.0;
    for (const auto& b : cad->bodies) diagonal = std::max(diagonal, double(length(b.bbMax - b.bbMin)));
    constexpr float clear = 4.0f;
    Tally drawn;
    int hidden = 0, crowded = 0;
    const auto all = [](Vec3) { return true; };
    for (const Piece& piece : pieces) {
        ImVec2 at;
        if (!simscene::worldToScreen(vp, &piece.middle.x, at) || at.x < lo.x + 10 || at.x > hi.x - 10 || at.y < lo.y + 10 ||
            at.y > hi.y - 10)
            continue;
        bool alone = true;
        for (float y = at.y - clear; alone && y < at.y + clear + kCell; y += kCell)
            for (float x = at.x - clear; alone && x < at.x + clear + kCell; x += kCell)
                if (const auto found = dots.find(cell(x, y)); found != dots.end())
                    for (const Dot& other : found->second)
                        alone = alone && (std::hypot(other.at.x - at.x, other.at.y - at.y) > clear ||
                                          std::fabs(other.speed - piece.speed) < 0.005f * top);
        if (!alone) {
            ++crowded;
            continue;
        }
        float o[3], d[3];
        simscene::screenRay(vp, at, o, d);
        render::ScalarHit hit;
        for (const auto& body : cad->bodies) {
            const std::vector<float> none(body.pos.size() / 3, 0.0f);
            render::probeTriangles(body.pos, body.idx, none, {}, 0.0f, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, all, hit);
        }
        if (dot(piece.middle - Vec3{o[0], o[1], o[2]}, {d[0], d[1], d[2]}) > hit.distance - 0.002f * float(diagonal)) {
            ++hidden;
            continue;
        }
        float want[3];
        result_ramp::color({}, piece.speed, 0.0f, top, want);
        drawn.add(pixel(at), want, false, at, piece.speed);
    }
    json report = drawn.report(100);
    report.update({{"line_points", points}, {"hidden", hidden}, {"beside_another_speed", crowded}, {"slowest_mps", slowest},
                   {"fastest_mps", fastest}, {"legend_top_mps", top}, {"points_in_the_part", inside}, {"deepest_mm", deepest},
                   {"side_mm", {sideLow, sideHigh}}});
    // The drawing of the part is itself up to 0.05 mm off its curved faces.
    if (deepest > 0.05 || fastest > top * 1.0001) report["ok"] = false;
    return report;
}

State::Step flowPictures(AppState& st, int step) {
    using Step = State::Step;
    SimManager& sm = *st.simManager;
    const auto press = [&](const char* label) {
        clickItem(label);
        if (!g.clicked && pipingNow() - g.since > 20.0) {
            problem(std::string("could not click ") + label);
            return Step::Done;
        }
        return g.clicked ? Step::Next : Step::Again;
    };
    const float top = float(sm.flowLinesMaxSpeed());
    const std::string peak = kit::fmtQuantity(top, "m/s", 3);
    switch (step) {
    case 0: {
        std::string err;
        g.solved = {};
        if (!render::loadAicmFile(sm.activeOverlayPath(), g.solved, err)) {
            problem("the solved file: " + err);
            return Step::Done;
        }
        return press("Show streamlines");
    }
    case 1: capture("flow_streamlines"); return Step::Next;
    case 2: {
        record("streamlines", checkLines(st, "streamlines", top), "the streamlines are not what was solved");
        const Scale scale{"Pressure coefficient (Cp)", "", st.legendMin, st.legendMax, peak};
        checkLegend(st, &scale);
        return Step::Next;
    }
    case 3: return press("Show streamlines");
    case 4: return press("Show velocity slices");
    case 5: capture("flow_slices"); return Step::Next;
    case 6: {
        const json slices = checkLines(st, "slices", top);
        record("slices", slices, "the velocity slices are not what was solved");
        // The stream runs along X, so the slice through the middle of the part stands at Y = 0.
        const auto side = slices.value("side_mm", std::vector<double>{1.0, 1.0});
        if (std::max(std::fabs(side[0]), std::fabs(side[1])) > 0.05) problem("the slice is not in the middle of the part");
        return Step::Next;
    }
    case 7:
        if (!sm.showResultField(st, "velocity")) problem("the velocity cannot be shown");
        g.settle = 25;
        return Step::Next;
    case 8: capture("flow_velocity"); return Step::Next;
    default: {
        const Scale scale{"Velocity", "m/s", 0.0, top, ""};
        checkLegend(st, &scale);
        record("velocity", checkLines(st, "slices", top), "the velocity view does not show the solved speed");
        return Step::Done;
    }
    }
}

// ---- a part that yields ----

// Where it yields and what stays once the load is gone, each with the solver's own number.
State::Step yieldPictures(AppState& st, int step) {
    using Step = State::Step;
    SimManager& sm = *st.simManager;
    const json law = sm.activeStudyResult().value("plasticity", json::object());
    const double left = law.value("permanent_disp_mm", 0.0);
    switch (step) {
    case 0:
        if (!sm.showResultField(st, "plastic_strain")) problem("the plastic strain cannot be shown");
        g.settle = 25;
        return Step::Next;
    case 1: capture("yielding_strain"); return Step::Next;
    case 2: {
        // The picture holds node averages, which stay below the highest single value.
        const double most = law.value("max_equivalent_plastic_strain", 0.0);
        const json strain = {{"ok", st.legendMax > 0.0 && st.legendMax <= most * 1.0001}, {"shown", st.legendMax},
                             {"solved", most}};
        record("plastic_strain", strain, "the plastic strain shown is not what was solved");
        if (!sm.showResultField(st, "permanent_disp")) problem("the movement that stays cannot be shown");
        g.settle = 25;
        return Step::Next;
    }
    case 3: capture("yielding_stays"); return Step::Next;
    default:
        record("stays", {{"ok", left > 0.0 && std::fabs(st.legendMax / left - 1.0) < 0.01}, {"shown", st.legendMax},
                         {"solved", left}},
               "the movement that stays is not what was solved");
        // It carries the load, so it collapses under more than that.
        const json times = law.value("collapse_factor", json());
        record("collapse", {{"ok", times.is_number() && times.get<double>() > 1.0}, {"times", times}},
               "the load at which it collapses was not found");
        sm.showResultField(st, "von_mises");
        return Step::Done;
    }
}

// ---- a part that meets a stop inside its load cycle ----

// 120 x 20 x 10 mm with a stop 0.1 mm under its middle. By beam theory it touches at 48 E I g / (5 L^3).
constexpr double kStopModulus = 200000.0, kTouchLoad = 48.0 * kStopModulus * (20.0 * 1000.0 / 12.0) * 0.1 / (5.0 * 1728000.0);

State::Step stopPictures(AppState& st, int) {
    const json summary = st.simManager->activeStudySummary();
    if (g.states[g.index].name == "static_stop") {
        const json before = summary.value("higher_before", json::object());
        record("before", {{"ok", std::fabs(before.value("load", 0.0) * 1.6 - 1.0) < 0.05}, {"told", before}},
               "the higher stress on the way was not found");
        return State::Step::Done;
    }
    if (g.states[g.index].name == "static_edge") {
        // Beam theory over the edge of the stop, 60 mm from the load: 333 MPa, a factor of 1.05.
        const json rest = summary.value("contact_edges", json::object()).value("elsewhere", json::object());
        record("edge", {{"ok", std::fabs(rest.value("min_fos", 0.0) - 1.05) < 0.08}, {"elsewhere", rest.value("min_fos", json())},
                        {"at_edge", summary.value("min_fos", json())}},
               "the stress beside the edge was not marked");
        return State::Step::Done;
    }
    const json worst = summary.value("crit_loads", json::array());
    record("turns", {{"ok", worst.size() == 2 && worst[0] == 0.0 && std::fabs(worst[1].get<double>() * 1.6 - 1.0) < 0.05}, {"between", worst},
                     {"solved", summary.value("cycle_loads", json())}},
           "the load at which the arm meets its stop was not found");
    return State::Step::Done;
}

// ---- bolts ----

// A tight bolt squeezes the metal under its head. The bolt check judges that, and the safety factor says what is left.
State::Step boltPictures(AppState& st, int) {
    const json summary = st.simManager->activeStudySummary();
    const json rest = summary.value("bolt_squeeze", json::object()).value("elsewhere", json::object());
    record("squeeze", {{"ok", rest.value("min_fos", 0.0) > 1.2 * summary.value("min_fos", 0.0)}, {"without", rest.value("min_fos", json())},
                       {"with", summary.value("min_fos", json())}},
           "the squeeze under the bolts was not marked");
    return State::Step::Done;
}

// The metal of a welded rib lasts for good under this load. Its weld does not, and the result has to say so.
State::Step weldPictures(AppState& st, int) {
    const json result = st.simManager->activeStudyResult();
    const json welds = result.value("welds", json::object());
    record("weld_life", {{"ok", welds.value("cycles", 0.0) > 1e4 && welds.value("endurance_factor", 9.0) < 1.0},
                         {"headline", welds.value("headline", json())}},
           "the weld has no life of its own");
    // Contact refines the mesh, and the picture has to be drawn on that mesh.
    record("weld_colors", {{"ok", st.docMeshHasScalar}, {"field", st.activeScalarField}}, "the result has no colors");
    return State::Step::Done;
}

// ---- parts that touch ----

constexpr double kWeldLeg = 5.0;  // mm
constexpr double kFriction = 0.3, kSidePush = 60.0;  // N, on the resting block of the second study

// The two blocks stand on the plate at z = 6, 24 x 20 mm each, and touch nothing else: Body2 at
// y = 15, glued in the first study and resting in the second; Body3 at y = -15, resting in the first
// and welded along y = -25 and y = -5 in the second.
State::Step contactPictures(AppState& st, int step) {
    using Step = State::Step;
    SimManager& sm = *st.simManager;
    const std::string& name = g.states[g.index].name;
    const bool welded = name == "contact";
    if (step == 0) {
        json report = {{"ok", true}, {"joints", json::array()}};
        for (const auto& c : sm.collectConditions(st)) {
            if (c.sign.kind != render::BcKind::Contact && c.sign.kind != render::BcKind::Bond) continue;
            const bool second = c.title == "Body1 and Body2";
            const float side = second ? 15.0f : -15.0f;
            double off = 0.0;
            for (const auto& at : c.patch.points)
                off = std::max({off, double(std::fabs(at.point[2] - 6.0f)), double(std::fabs(at.point[0]) - 12.0f),
                                double(std::fabs(at.point[1] - side) - 10.0f)});
            report["joints"].push_back({{"title", c.title}, {"value", c.value}, {"points", c.patch.points.size()},
                                        {"farthest_from_the_touching_faces_mm", off}});
            const bool glued = second && !welded;
            if (c.patch.points.empty() || off > 0.01 || glued != (c.sign.kind == render::BcKind::Bond)) report["ok"] = false;
        }
        if (report["joints"].size() != 2) report["ok"] = false;
        record("joints", report, "a joint is drawn away from the faces that touch");

        // The faces under a resting block press with the whole load on it, and touch nowhere else.
        const json result = sm.activeStudyResult();
        const double load = welded ? 400.0 : 200.0;
        json press = {{"ok", false}, {"load_n", load}, {"pairs", json::array()}};
        if (result.contains("contact")) press["pairs"] = result["contact"].value("pairs", json::array());
        for (const auto& pair : press["pairs"])
            if (pair.value("bodies", json()) == json::array({0, welded ? 1 : 2}))
                press["ok"] = std::fabs(pair.value("contact_force_n", 0.0) - load) < 0.01 * load &&
                              pair.value("contact_area_mm2", 1e9) < 24.0 * 20.0 * 1.01;  // shared by unlike meshes
        record("press", press, "the resting block does not press with the load on it");

        if (welded) {
            // Friction carries the side push, and could carry 0.3 x 400 N.
            json grip = {{"ok", false}, {"side_push_n", kSidePush}, {"slip_safety", kFriction * load / kSidePush}};
            for (const auto& pair : press["pairs"]) {
                if (pair.value("bodies", json()) != json::array({0, 1})) continue;
                const json f = grip["friction"] = pair.value("friction", json::object());
                const json safety = f.value("slip_safety_factor", json());
                grip["ok"] = std::fabs(f.value("force_n", 0.0) - kSidePush) < 0.01 * kSidePush && safety.is_number() &&
                             std::fabs(safety.get<double>() - grip["slip_safety"].get<double>()) < 0.04 &&
                             f.value("state", "slides") != "slides";
            }
            record("friction", grip, "friction does not carry the side push on the resting block");
        }

        if (welded) {
            std::vector<float> lines;
            sm.collectWeldSegments(lines);
            double off = 0.0;
            for (std::size_t i = 0; i + 2 < lines.size(); i += 3) {
                const double y = std::min(std::fabs(lines[i + 1] + 25.0), std::fabs(lines[i + 1] + 5.0));
                off = std::max({off, std::fabs(lines[i]) - 12.0, y - 0.7 * kWeldLeg, std::fabs(lines[i + 2] - 6.0) - 0.7 * kWeldLeg});
            }
            record("welds", {{"ok", !lines.empty() && off < 0.01}, {"points", lines.size() / 3}, {"farthest_from_the_seams_mm", off},
                             {"solved", result.value("welds", json())}},
                   "a weld is drawn away from its seam");
        }
        if (!sm.showResultField(st, "displacement_mag")) problem("the displacement cannot be shown");
        g.settle = 25;
        return Step::Next;
    }
    if (step == 1) {
        capture(name + "_displacement");
        return Step::Next;
    }
    float lo = 0.0f, hi = 0.0f;
    st.renderer->scalarRange(lo, hi);
    const Scale scale{"Displacement magnitude", "mm", lo, hi, ""};
    checkLegend(st, &scale);
    record("displacement", checkPicture(st, true), "a drawn colour is not the legend colour of the solved value");
    return Step::Done;
}

// ---- a study saved, closed and opened again ----

State::Step reopenedPictures(AppState& st, int step) {
    using Step = State::Step;
    static json warnings;
    static std::string study;
    static int saved;
    const std::string file = g.states[g.index].name + ".step+", path = g.dir + "/" + file;
    const auto shown = [&] {
        for (const json& warning : warnings) {
            const std::string text = loosenote::sentence(warning.get<std::string>());
            if (!scenario_detail::shotItem(text.c_str(), false)) return false;
        }
        return !warnings.empty();
    };
    switch (step) {
    case 0: {
        const json record = st.simManager->activeStudyDefinition();
        warnings = record.value("warnings", json::array());
        study = record.value("id", std::string());
        if (warnings.empty()) {
            problem("the solver gave no warning to save");
            return Step::Done;
        }
        std::string err;
        if (!st.simManager->flushPendingEdits(st, st.docMirror.docId())) problem("the study was not written");
        saved = -1;
        saveCadDocument(st, st.docMirror.docId(), path, false, [](TabSaveResult result) { saved = int(result); });
        return Step::Next;
    }
    case 1:
        if (saved < 0 || !idle(st)) return Step::Again;
        if (saved != int(TabSaveResult::Saved)) {
            problem("the document was not saved");
            return Step::Done;
        }
        st.closeDocTab(st.activeTab);
        g.settle = 20;
        return Step::Next;
    case 2:
        if (!idle(st)) return Step::Again;
        for (const auto& tab : st.docTabs)
            if (tab.path == path) problem("the document is still open");
        st.requestOpenPath = path;
        return Step::Next;
    case 3: {
        const bool open = st.activeTab >= 0 && st.activeTab < int(st.docTabs.size()) &&
            std::filesystem::u8path(st.docTabs[st.activeTab].path).filename() == file;
        if (!open || !st.hasDocMesh || !idle(st) || st.simManager->studyCount() == 0) return Step::Again;
        if (!st.simManager->selectStudyById(st, study)) {
            problem("the study is not in the reopened document");
            return Step::Done;
        }
        st.simManager->handleCommand(st, "sim_results");
        g.settle = 30;
        return Step::Next;
    }
    case 4: capture(g.states[g.index].name + "_again"); return Step::Next;
    default: {
        if (!shown() && pipingNow() - g.since < 5.0) return Step::Again;
        const json kept = st.simManager->activeStudyDefinition().value("warnings", json());
        record("reopened", {{"ok", kept == warnings && shown() && !legendShown()}, {"solved", warnings}, {"kept", kept},
                            {"on_screen", shown()}, {"legend", legendShown() != nullptr}},
               "the reopened study does not show the warnings of its solver");
        return Step::Done;
    }
    }
}

// ---- a circuit board ----

State::Step boardPictures(AppState& st, int step) {
    using Step = State::Step;
    const auto fail = [&](const std::string& text) {
        problem(text);
        return Step::Done;
    };
    json res, applied;
    std::string err;
    const auto call = [&](const char* method, json args) {
        res = json::object();
        if (st.worker.call(method, args, res, err) && res.is_object() && !res.contains("code")) return true;
        problem(std::string(method) + ": " + (err.empty() ? res.dump() : err));
        return false;
    };
    switch (step) {
    case 0: {
        g.partTab = st.activeTab;
        if (!call("ecad_new", {{"kind", "pcb"}, {"name", "Heat check"}})) return Step::Done;
        g.board = res.value("doc_id", std::string());
        json outline = json::array();
        const double corner[5][2] = {{0, 0}, {80, 0}, {80, 50}, {0, 50}, {0, 0}};
        for (int i = 0; i < 4; ++i)
            outline.push_back({{"type", "line"}, {"p1", {corner[i][0], corner[i][1]}}, {"p2", {corner[i + 1][0], corner[i + 1][1]}}});
        if (!call("ecad_apply_ops", {{"doc_id", g.board}, {"base_revision", res.value("revision", 0)},
                  {"ops", json::array({{{"op", "pcb_set_outline"}, {"closed", true}, {"shapes", outline}}})}}))
            return Step::Done;
        const int revision = res.value("revision", 0);
        if (!call("ecad_tree", {{"doc_id", g.board}})) return Step::Done;
        json board = res["tree"];
        // Not in the middle: a picture that is mirrored or turned shows.
        const auto part = [&](const char* id, const char* ref, double x, double y, double pad, double watts) {
            board["footprints"].push_back(
                {{"id", id}, {"ref", ref}, {"fpid", std::string("Check:") + ref}, {"pos", {x, y}},
                 {"angle", 0.0}, {"side", "top"}, {"fields", {{"height", 2.0}}},
                 {"pads", json::array({{{"id", "p1"}, {"number", "1"}, {"pin", "1"}, {"pos", {0.0, 0.0}}, {"angle", 0.0},
                                        {"shape", "rect"}, {"size", {pad, pad}}, {"type", "smd"}, {"layers", json::array({"F.Cu"})}}})},
                 {"eng_overrides", {{"power_w", {{"typ", watts}, {"max", watts}}}, {"sources", json::array({"heat check"})}}}});
        };
        part("fp1", "U1", 22.0, 15.0, 8.0, 1.5);
        part("fp2", "U2", 60.0, 34.0, 6.0, 0.4);
        if (!call("ecad_swap_doc", {{"doc_id", g.board}, {"doc", board}, {"base_revision", revision}})) return Step::Done;
        st.addEcadTab("pcb", g.board, res.value("revision", 0), "Heat check");
        st.switchToTab(g.partTab);
        return Step::Next;
    }
    case 1:
        if (st.rpc.busy() || st.activeTab != g.partTab || !st.simManager) return Step::Again;
        st.simManager->handleCommand(st, "sim_board_thermal_setup");
        g.settle = 30;
        return Step::Next;
    case 2: capture("board_setup"); return Step::Next;
    case 3:
        clickItem("Send board to thermal FEA");
        return g.clicked ? Step::Next : Step::Again;
    case 4:
        if (st.rpc.busy() || st.simManager->boardOverlay().empty() || !st.docMeshHasScalar) {
            const json& result = st.simManager->boardResult();
            if (!st.rpc.busy() && result.is_object() && result.contains("ok") && !result.value("ok", false))
                return fail("the board was not solved: " + result.dump().substr(0, 600));
            return Step::Again;
        }
        g.settle = 40;
        return Step::Next;
    case 5: capture("board_result"); return Step::Next;
    default: {
        g.solved = {};
        if (!render::loadAicmFile(st.simManager->boardOverlay(), g.solved, err)) return fail("the solved file: " + err);
        const json& result = st.simManager->boardResult();
        float lo = FLT_MAX, hi = -FLT_MAX;
        for (const auto& field : g.solved.scalars)
            if (field.name == "temperature")
                for (const float t : field.values) { lo = std::min(lo, t); hi = std::max(hi, t); }
        const Scale scale{"Temperature", "\xc2\xb0" "C", lo, hi, ""};
        checkLegend(st, &scale);
        record("colour", checkPicture(st, true), "a drawn colour is not the legend colour of the solved value");
        json places = {{"ok", std::fabs(result.value("board_max_temp_c", 0.0) - hi) < 0.02}, {"reported_max_c", result["board_max_temp_c"]},
                       {"drawn_max_c", hi}, {"components", json::array()}};
        const auto down = [&](double x, double y, Vec3& at, float& value) {
            Vec3 shift;
            return st.renderer->probeScalar("temperature", {float(x), float(y), 500.0f}, {0, 0, -1}, at, shift, value);
        };
        for (const auto& row : result.value("components", json::array())) {
            const bool first = row.value("ref", std::string()) == "U1";
            const double x = first ? 22.0 : 60.0, y = first ? 15.0 : 34.0, half = first ? 4.0 : 3.0;
            Vec3 top, beside;
            float hot = 0.0f, cool = 0.0f;
            const bool found = down(x, y, top, hot) && down(x + half + 2.0, y, beside, cool);
            // The thermal solid keeps 1 mm of these 2 mm tall bodies (services/ecad/threed.py).
            const bool right = found && std::fabs(top.z - beside.z - 1.0f) < 0.05f && hot > cool;
            places["components"].push_back({{"ref", row["ref"]}, {"on_top_c", hot}, {"beside_c", cool}, {"top_z_mm", top.z},
                                            {"board_z_mm", beside.z}, {"row", row}, {"ok", right}});
            if (!right) places["ok"] = false;
        }
        if (places["components"].size() != 2) places["ok"] = false;
        record("places", places, "the components of the board are not drawn where they stand and heat it");
        return Step::Done;
    }
    }
}

// ---- pipes ----

constexpr double kOil = 900.0;   // kg/m3; thick enough (0.1 Pa s) to flow without turbulence
constexpr double kGravity = 9.80665;

// The drawn pipes in the colours of `value`, at points of the straight pipe clear of bends, joints
// and the line along the middle.
json checkPipes(AppState& st, float lo, float hi, const std::function<double(const json& run, double travel, double z)>& value) {
    simscene::ViewportCtx vp;
    ImVec2 clearLo, clearHi;
    simscene::Scene scene;
    pipescene::collect(st, scene);
    const auto pipes = std::find_if(scene.lit.begin(), scene.lit.end(), [](const simscene::LitBatch& b) { return b.key == 0x1000; });
    if (pipes == scene.lit.end() || !scenario_detail::sceneShotViewport(st, vp) || !viewportClearRect(clearLo, clearHi))
        return {{"ok", false}, {"reason", "no pipes on screen"}};
    std::vector<uint32_t> corners(pipes->xyz->size() / 3);
    for (uint32_t i = 0; i < corners.size(); ++i) corners[i] = i;
    const std::vector<float> none(corners.size(), 0.0f);
    const Picture picture = readScene(st);
    const PixelAt pixel{picture, vp};
    const json runs = st.simManager->piping().network().value("runs", json::array());
    const auto hitPipe = [&](float x, float y, Vec3& at) {
        float o[3], d[3];
        simscene::screenRay(vp, {x, y}, o, d);
        render::ScalarHit hit;
        render::probeTriangles(*pipes->xyz, corners, none, {}, 0.0f, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, [](Vec3) { return true; }, hit);
        at = hit.point;
        return std::isfinite(hit.value);
    };
    Tally drawn;
    for (float y = clearLo.y + 40.0f; y < clearHi.y - 20.0f; y += 5.0f)
        for (float x = clearLo.x + 20.0f; x < clearHi.x - 20.0f; x += 5.0f) {
            Vec3 at, side;
            if (!hitPipe(x, y, at)) continue;
            bool edge = false;
            for (const ImVec2 by : {ImVec2(-3, 0), ImVec2(3, 0), ImVec2(0, -3), ImVec2(0, 3)})  // gui-lint: allow pixels of the picture, not of the layout
                edge = edge || !hitPipe(x + by.x, y + by.y, side) || length(side - at) > 40.0f;
            double nearest = 1e30, travel = 0.0, height = 0.0, corner = 1e30;
            const json* on = nullptr;
            ImVec2 middle;
            for (const auto& run : runs) {
                const auto path = run["path"].get<std::vector<std::array<float, 3>>>();
                double whole = 0.0;
                for (std::size_t k = 1; k < path.size(); ++k)
                    whole += std::hypot(std::hypot(path[k][0] - path[k - 1][0], path[k][1] - path[k - 1][1]), path[k][2] - path[k - 1][2]);
                double before = 0.0;
                for (std::size_t k = 0; k < path.size(); ++k) {
                    const Vec3 b{path[k][0], path[k][1], path[k][2]};
                    corner = std::min(corner, double(length(b - at)));
                    if (k == 0) continue;
                    const Vec3 a{path[k - 1][0], path[k - 1][1], path[k - 1][2]}, along = b - a;
                    const float t = std::clamp(dot(at - a, along) / dot(along, along), 0.0f, 1.0f);
                    const Vec3 q = a + along * t;
                    if (const double off = length(at - q); off < nearest) {
                        nearest = off;
                        travel = (before + t * length(along)) / whole;
                        height = q.z;
                        on = &run;
                        simscene::worldToScreen(vp, &q.x, middle);
                    }
                    before += length(along);
                }
            }
            if (!on || corner < 130.0) continue;  // of a bend or an end
            if (edge || std::hypot(middle.x - x, middle.y - y) < 4.0f) {
                ++drawn.covered;
                continue;
            }
            const float is = float(value(*on, travel, height));
            float want[3];
            result_ramp::color({}, is, lo, hi, want);
            drawn.add(pixel({x, y}), want, true, {x, y}, is);
        }
    return drawn.report(100);
}

State::Step pipePictures(AppState& st, int step) {
    using Step = State::Step;
    const auto fail = [&](const std::string& text) {
        problem(text);
        return Step::Done;
    };
    std::string err;
    if (step > 0 && !st.simManager) return Step::Again;
    const auto busy = [&] { return st.rpc.busy() || st.simManager->piping().busy() || st.simManager->piping().editPending(); };
    const auto solved = [&](const json& link, const char* end, const char* key) {
        for (const auto& node : st.simManager->piping().solveResult().value("nodes", json::array()))
            if (node["id"] == link[end]) return node.value(key, 0.0);
        return 0.0;
    };
    const auto linkOf = [&](const json& run) {
        for (const auto& link : st.simManager->piping().solveResult().value("links", json::array()))
            if (link["id"] == run["id"]) return link;
        return json::object();
    };
    switch (step) {
    case 0:  // an empty part: the pipes stand alone
        if (!st.docMirror.newPart(st.worker, err)) return fail("new part: " + err);
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        g.settle = 20;
        return Step::Next;
    case 1:
        if (st.rpc.busy()) return Step::Again;
        st.simManager->handleCommand(st, "sim_piping_new");
        return Step::Next;
    case 2: {  // up a riser and along, then a narrower pipe to the side
        if (busy()) return Step::Again;
        const json ops = json::array(
            {{{"op", "add_run"}, {"nps", 2}, {"schedule", "40"}, {"path", {{0, 0, 0}, {0, 0, 600}, {1000, 0, 600}}}},
             {{"op", "add_run"}, {"nps", 1.5}, {"schedule", "40"}, {"path", {{1000, 0, 600}, {1000, 500, 600}}}}});
        if (!st.simManager->piping().submitEdit(st, ops, "Check pipes")) return fail(st.simManager->piping().lastError());
        return Step::Next;
    }
    case 3: {
        if (busy()) return Step::Again;
        auto& piping = st.simManager->piping();
        const auto& runs = piping.network().value("runs", json::array());
        if (runs.size() != 2) return fail("the pipes were not drawn: " + piping.lastError());
        const float lowest[3] = {-60.0f, -60.0f, -60.0f}, highest[3] = {1060.0f, 560.0f, 660.0f};
        std::copy(lowest, lowest + 3, st.zoomToBBoxMin);
        std::copy(highest, highest + 3, st.zoomToBBoxMax);
        st.zoomToBBoxRequested = true;
        st.simManager->handleCommand(st, "sim_piping_solve");
        json setup = piping.setupDefinition(PipingPanel::Form::Solve);
        setup["fluid"] = {{"name", "custom"}, {"rho", kOil}, {"mu", 0.1}};
        setup["boundary"] = json::array({{{"run", runs[0]["id"]}, {"end", "start"}, {"pressure", 200.0}},
                                         {{"run", runs[1]["id"]}, {"end", "end"}, {"demand", 7.8}}});
        if (!piping.configureSetup(st, PipingPanel::Form::Solve, setup, err)) return fail("pipe setup: " + err);
        g.settle = 20;
        return Step::Next;
    }
    case 4: capture("pipe_setup"); return Step::Next;
    case 5:
        if (busy()) return Step::Again;
        if (!st.simManager->piping().runSolve(st)) return fail("pipe solve: " + st.simManager->piping().lastError());
        return Step::Next;
    case 6:
        if (busy()) return Step::Again;
        if (!st.simManager->piping().solveResult().value("converged", false))
            return fail("the pipes were not solved: " + st.simManager->piping().lastError());
        g.report["states"].back()["solve"] = st.simManager->piping().solveResult();
        st.simManager->piping().setColorBy(1);
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // a pipe under the pointer is highlighted
        g.settle = 40;
        return Step::Next;
    case 7: capture("pipe_pressure"); return Step::Next;
    case 8: {
        // Total head falls evenly along a run; the pressure is what is left of it above the pipe.
        const auto pressure = [&](const json& run, double travel, double z) {
            const json link = linkOf(run);
            const double head = solved(link, "from", "head_m") * (1.0 - travel) + solved(link, "to", "head_m") * travel;
            return kOil * kGravity * (head - z / 1000.0) / 1000.0;
        };
        double lo = 1e30, hi = -1e30;
        for (const auto& run : st.simManager->piping().network().value("runs", json::array())) {
            const auto path = run["path"].get<std::vector<std::array<double, 3>>>();
            double whole = 0.0, travel = 0.0;
            const auto leg = [&](std::size_t k) {
                return std::hypot(std::hypot(path[k][0] - path[k - 1][0], path[k][1] - path[k - 1][1]), path[k][2] - path[k - 1][2]);
            };
            for (std::size_t k = 1; k < path.size(); ++k) whole += leg(k);
            for (std::size_t k = 0; k < path.size(); ++k) {
                if (k) travel += leg(k);
                const double p = pressure(run, travel / whole, path[k][2]);
                lo = std::min(lo, p);
                hi = std::max(hi, p);
            }
        }
        const Scale scale{"Network solve: pressure", "kPa gauge", lo, hi, ""};
        checkLegend(st, &scale);
        record("pressure", checkPipes(st, float(lo), float(hi), pressure), "a pipe is not in the legend colour of its pressure");
        st.simManager->piping().setColorBy(2);
        g.settle = 20;
        return Step::Next;
    }
    case 9: capture("pipe_velocity"); return Step::Next;
    case 10: {
        double lo = 1e30, hi = -1e30;
        for (const auto& link : st.simManager->piping().solveResult().value("links", json::array())) {
            lo = std::min(lo, std::fabs(link.value("velocity_ms", 0.0)));
            hi = std::max(hi, std::fabs(link.value("velocity_ms", 0.0)));
        }
        const Scale scale{"Network solve: velocity", "m/s", lo, hi, ""};
        checkLegend(st, &scale);
        record("velocity", checkPipes(st, float(lo), float(hi), [&](const json& run, double, double) {
            return std::fabs(linkOf(run).value("velocity_ms", 0.0));
        }), "a pipe is not in the legend colour of its velocity");
        st.simManager->piping().setColorBy(1);
        return Step::Next;
    }
    case 11: {  // the same oil in the solver that divides the bore into cells
        auto& piping = st.simManager->piping();
        st.simManager->handleCommand(st, "sim_piping_flow");
        json setup = piping.setupDefinition(PipingPanel::Form::Flow);
        for (const char* key : {"fluid", "flow_m3s"}) setup.erase(key);
        setup.update({{"voxel_mm", 4.4}, {"density_kgm3", kOil}, {"viscosity_pas", 0.1}, {"mean_velocity_ms", 1.0}});
        if (!piping.configureSetup(st, PipingPanel::Form::Flow, setup, err)) return fail("pipe CFD setup: " + err);
        g.settle = 20;
        return Step::Next;
    }
    case 12: capture("pipe_cfd_setup"); return Step::Next;
    case 13:
        if (busy()) return Step::Again;
        if (!st.simManager->piping().runFlow(st)) return fail("pipe CFD: " + st.simManager->piping().lastError());
        return Step::Next;
    case 14:
        if (busy()) return Step::Again;
        if (!st.simManager->piping().flowResult().is_object())
            return fail("pipe CFD gave no result: " + st.simManager->piping().lastError());
        g.settle = 40;
        return Step::Next;
    case 15: capture("pipe_cfd_result"); return Step::Next;
    case 16:
        scenario_detail::shotScrollTo("##plot", nullptr, true);
        if (pipingNow() - g.since < 6.0) return Step::Again;
        g.settle = 20;
        return Step::Next;
    case 17: capture("pipe_cfd_profile"); return Step::Next;
    default: {
        const auto& piping = st.simManager->piping();
        const json& flow = piping.flowResult();
        const json profile = flow.value("pressure_profile", json::array());
        json report = {{"ok", profile.size() > 5}, {"points", profile.size()}, {"dp_pa", flow["dp_pa"]},
                       {"dp_run_ends_pa", flow.value("dp_run_ends_pa", json())}, {"mean_velocity_ms", flow["mean_velocity_ms"]},
                       {"profile", profile}, {"marks", json::array()}};
        // Oil flowing this slowly loses 32 mu u / D^2 along a straight pipe, whatever the solver.
        const double bore = flow.value("hydraulic_diameter_mm", 0.0) / 1000.0;
        const double exact = 32.0 * 0.1 * flow.value("mean_velocity_ms", 0.0) / (bore * bore) / 1000.0;
        double from = 0.0, to = 0.0, first = 0.0, last = 0.0;
        for (std::size_t i = 0; i < profile.size(); ++i) {
            const double s = profile[i].value("s_mm", 0.0), p = profile[i].value("p_pa", 0.0);
            if (i && s < profile[i - 1].value("s_mm", 0.0)) report["ok"] = false;
            if (s < 100.0 || s > 400.0) continue;  // in the riser
            if (first == 0.0) { first = s; from = p; }
            last = s;
            to = p;
        }
        report["riser_pa_per_mm"] = last > first ? (from - to) / (last - first) : 0.0;
        report["exact_pa_per_mm"] = exact;
        if (std::fabs(report["riser_pa_per_mm"].get<double>() / exact - 1.0) > 0.03) report["ok"] = false;
        // The marks stand on the ends of the run and point the way the oil moves.
        const auto path = piping.network()["runs"][0]["path"].get<std::vector<std::array<double, 3>>>();
        int marks = 0;
        for (const auto& mark : piping.endMarks()) {
            const bool inlet = mark.caption.rfind("Inlet", 0) == 0;
            if (!inlet && mark.caption != "Outlet") continue;
            const auto& end = inlet ? path.front() : path.back();
            double off = 0.0;
            for (int k = 0; k < 3; ++k) off = std::max(off, std::fabs(end[k] - mark.point[k]));
            const double along = inlet ? mark.dir[2] : mark.dir[0];
            report["marks"].push_back({{"caption", mark.caption}, {"off_mm", off}, {"along_the_flow", along}});
            if (off > 0.01 || along < 0.999) report["ok"] = false;
            ++marks;
        }
        if (marks != 2) report["ok"] = false;
        record("cfd", report, "the pipe CFD picture is not what was solved");
        return Step::Done;
    }
    }
}

// ---- what is set up and shown ----

void buildStates() {
    auto& s = g.states;
    const auto bracket = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), roller(bottom(st))});
        d["loads"] = json::array({force(wallTop(st), 400, 0, -300), pressure(wallInner(st), 0.5)});
        d["mesh_fineness"] = 0.4;
        return true;
    };
    // This needs a solver that may not be set up here, so its command can refuse; the setup view
    // does not. It comes first, while no flow study can be picked instead.
    s.push_back({"thermal_cfd", "sim_new_thermal", nullptr});
    s.push_back({"static_empty", "sim_new_static", nullptr});
    s.push_back({"static_incomplete", nullptr, [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        json none = force(json::object(), 400, 0, -300);
        none["faces"] = json::array();
        d["loads"] = json::array({pressure(wallInner(st), 0.0), none});
        return true;
    }});
    s.push_back({"static", nullptr, bracket, true});
    // The same bracket pushed far enough that part of the wall yields.
    s.push_back({"yielding", "sim_new_static", [bracket](AppState& st, json& d) {
        bracket(st, d);
        d["loads"] = json::array({force(wallTop(st), 10000, 0, 0)});
        d["material"] = {{"name", "Test steel"}, {"E_mpa", 210000.0}, {"nu", 0.3}, {"density_g_cm3", 7.85},
                         {"yield_mpa", 250.0}, {"plasticity", {{"enabled", true}}}};
        return true;
    }, true, 900, nullptr, yieldPictures});
    s.push_back({"static_load_selected", "sim_new_static", bracket, false, 60, "@Loads"});
    s.push_back({"static_remote", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), roller(bottom(st))});
        json remote = force(wallTop(st), 0, 0, -300);
        remote["at"] = {-90, 0, 75};
        json twist = force(wallOuter(st), 0, 0, 0);
        twist["moment"] = {0, 0, 5000};
        d["loads"] = json::array({remote, twist});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"fatigue", "sim_new_fatigue", [bracket](AppState& st, json& d) {
        return bracket(st, d);
    }, true});
    s.push_back({"modal", "sim_new_modal", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        json points;
        std::string err;
        json face = wallTop(st), clean = face;
        clean.erase("_pick");
        if (!st.worker.call("doc_face_points", {{"doc_id", st.docMirror.docId()}, {"selector", clean}}, points, err)) {
            problem("face points: " + err);
            return false;
        }
        points["_pick"] = face["_pick"];
        d["masses"] = json::array({{{"faces", points}, {"mass_g", 250.0}, {"at", {-44, 0, 80}}}});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"vibration", "sim_new_freqresp", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["adv"]["fr_dir"] = 0;
        d["adv"]["fr_base_g"] = 2.0;
        d["psd_breakpoints"] = {{20.0, 0.01}, {2000.0, 0.01}};
        d["vibration_spec"] = {{"max_peak_accel_g", 10.0}, {"max_grms", 500.0}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    // A motor shakes the plate it stands on: its force grows with the square of the speed, and its weight stays.
    const auto swings = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array({{{"faces", json::array({wallInner(st)})}, {"type", "force"}, {"force", {20, 0, 0}}, {"swings", true}},
                                  {{"faces", json::array({wallInner(st)})}, {"type", "force"}, {"force", {0, 0, -50}}}});
        d["sine_levels"] = {{20, 0.0001}, {2000, 1.0}};
        d["scatter"] = {{"shaking", 20}, {"damping", 30}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"vibration_force", "sim_new_freqresp", swings, true});
    s.push_back({"vibration_force_setup", "sim_new_freqresp", swings, false});
    // The same hanging free, with the force as the tools write it.
    const auto adrift = [](AppState& st, json& d) {
        d["fixtures"] = json::array();
        d["loads"] = json::array();
        d["force"] = json::array({{{"face", wallInner(st)}, {"force", {20, 0, 0}}}});
        d["psd_breakpoints"] = {{20.0, 0.001}, {2000.0, 0.001}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"vibration_force_free", "sim_new_freqresp", adrift, true});
    s.push_back({"vibration_force_loads", "sim_new_freqresp", adrift, false, 60, "@Loads"});
    const auto weight = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["gravity_g"] = {0, 0, -5};
        d["rotation"] = {{"axis", {0, 0, 1}}, {"at", {0, 0, 0}}, {"rpm", 3000}, {"alpha_rad_s2", {0, 0, 4000}}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"weight", "sim_new_static", weight, true});
    s.push_back({"weight_settings", "sim_new_static", weight, false, 60, "@Loads"});
    // Something bolted to the top of the bracket's wall that is not in the model, saved the way an assistant saves it.
    const auto motor = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["masses"] = json::array({{{"face", {{"of", "face"}, {"side", "top"}, {"count", 1}}}, {"mass_g", 2500.0}, {"at", {-44, 0, 74}}, {"size_mm", {30, 50, 36}}}});
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"modal_mass", "sim_new_modal", motor, true});
    s.push_back({"modal_mass_settings", "sim_new_modal", motor, false, 60, "@Loads"});
    // The wall carries a load while it vibrates, which lowers its frequencies.
    const auto carries = [motor](AppState& st, json& d) {
        if (!motor(st, d)) return false;
        d["loads"] = json::array({{{"faces", json::array({wallInner(st)})}, {"force", {0, 0, -5000}}}});
        d["gravity_g"] = {0, 0, -1};
        return true;
    };
    s.push_back({"modal_load", "sim_new_modal", carries, true});
    s.push_back({"modal_load_settings", "sim_new_modal", carries, false, 60, "@Loads"});
    // Bolted down, on a surface that its base can slide on.
    const auto slides = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), roller(bottom(st))});
        d["loads"] = json::array();
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"modal_slide", "sim_new_modal", slides, true});
    s.push_back({"modal_slide_settings", "sim_new_modal", slides, false, 60, "@Fixtures"});
    s.push_back({"modal_orbit", "sim_new_modal", [](AppState&, json& d) {  // nothing holds it
        d["fixtures"] = json::array();
        d["loads"] = json::array();
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    // It turns about its foot, which stiffens it, and its points run in ellipses.
    const auto turns = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["rotation"] = {{"axis", {0, 0, 1}}, {"at", {35, 0, 0}}, {"rpm", 12000}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"modal_turning", "sim_new_modal", turns, true});
    s.push_back({"modal_turning_settings", "sim_new_modal", turns, false, 60, "@Loads"});
    // Swept through its resonances so hard that it lasts only so many sweeps.
    s.push_back({"vibration_load", "sim_new_freqresp", [carries](AppState& st, json& d) {
        if (!carries(st, d)) return false;
        d["loads"][0]["force"] = {0, 0, -1000};
        d["base_accel_g"] = 3.5;
        d["sweep_oct_min"] = 2.0;
        d["sweeps"] = 4;
        d["life_used"] = 0.1;
        return true;
    }, true});
    // A launch: a sine as in a launcher's user guide, and NASA's general random levels for two minutes. What the bracket
    // carries makes it tire.
    s.push_back({"vibration_launch", "sim_new_freqresp", [](AppState& st, json& d) {
        d["masses"] = json::array({{{"faces", json::array({wallInner(st)})}, {"mass_g", 1500.0}, {"at", {-15, 0, 35}}}});
        d["duration_s"] = 120.0;
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["adv"]["fr_dir"] = 0;
        d["sine_levels"] = {{5, 1.0}, {20, 10.0}, {100, 10.0}};
        d["psd_breakpoints"] = chudware::sim::launch_levels("gevs_qualification");
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    // The same along all three axes, one after the other, with the sine of a sweep.
    const auto threeAxes = [](AppState& st, json& d) {
        d["masses"] = json::array({{{"faces", json::array({wallInner(st)})}, {"mass_g", 500.0}, {"at", {-15, 0, 35}}}});
        d["duration_s"] = 120.0;
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["adv"]["fr_dir"] = 3;
        d["sweep_oct_min"] = 2.0;
        d["psd_breakpoints"] = chudware::sim::launch_levels("gevs_acceptance");
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"vibration_axes", "sim_new_freqresp", threeAxes, true});
    s.push_back({"vibration_axes_setup", "sim_new_freqresp", threeAxes, false});
    const auto watched = [threeAxes](AppState& st, json& d) {
        if (!threeAxes(st, d)) return false;
        d["response_at"] = {{-30, 0, 60}, {30, 0, 10}};
        return true;
    };
    s.push_back({"vibration_sensors", "sim_new_freqresp", watched, true});
    // The same shaking with inputs that are not known exactly, and a static study and one of the frequencies too.
    const auto uncertain = [threeAxes](AppState& st, json& d) {
        if (!threeAxes(st, d)) return false;
        d["adv"]["fr_dir"] = 0;
        d["scatter"] = {{"stiffness", 3}, {"masses", 5}, {"damping", 30}};
        return true;
    };
    s.push_back({"vibration_ranges", "sim_new_freqresp", uncertain, true});
    s.push_back({"vibration_ranges_setup", "sim_new_freqresp", uncertain, false});
    s.push_back({"modal_ranges", "sim_new_modal", [](AppState& st, json& d) {
        d["masses"] = json::array({{{"faces", json::array({wallInner(st)})}, {"mass_g", 500.0}, {"at", {-15, 0, 35}}}});
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["scatter"] = {{"stiffness", 3}, {"density", 2}, {"masses", 5}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    // Feet that give way: signs, settings and what they do to the frequencies.
    const auto elastic = [](AppState& st, json& d) {
        d["masses"] = json::array({{{"faces", json::array({wallInner(st)})}, {"mass_g", 500.0}, {"at", {-15, 0, 35}}}});
        d["fixtures"] = json::array({gives(bore(st, 35, 18), 5e4), gives(bore(st, 35, -18), 5e4)});
        d["scatter"] = {{"supports", 50}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"modal_elastic", "sim_new_modal", elastic, true});
    s.push_back({"modal_elastic_setup", "sim_new_modal", elastic, false, 60, "@Fixtures"});
    const auto fibres = [](AppState& st, json& d) {  // they all run along x
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["material"] = {{"name", "Fibres along X"}, {"E1_mpa", 120000.0}, {"E2_mpa", 8000.0}, {"E3_mpa", 8000.0}, {"G12_mpa", 4500.0}, {"G13_mpa", 4500.0},
                         {"G23_mpa", 3000.0}, {"nu12", 0.3}, {"nu13", 0.3}, {"nu23", 0.35}, {"density_g_cm3", 1.55}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"modal_fibres", "sim_new_modal", fibres, true});
    s.push_back({"modal_fibres_settings", "sim_new_modal", fibres, false, 60, "@Material"});
    s.push_back({"vibration_fibres", "sim_new_freqresp", [fibres](AppState& st, json& d) {
        fibres(st, d);
        d["material"]["strength_mpa"] = {{"1", 900.0}, {"2", 40.0}, {"3", 40.0}, {"12", 60.0}, {"13", 60.0}};
        d["adv"]["fr_dir"] = 0;
        d["adv"]["fr_base_g"] = 20.0;
        return true;
    }, true});
    s.push_back({"vibration_fibres_settings", "sim_new_freqresp", [fibres](AppState& st, json& d) {
        fibres(st, d);
        d["material"]["strength_mpa"] = {{"1", 900.0}, {"13", 60.0}};
        return true;
    }, false, 60, "@Material"});
    s.push_back({"static_fibres", "sim_new_static", [fibres](AppState& st, json& d) {
        fibres(st, d);
        d["fixtures"] = json::array({bottom(st)});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -8000)});
        d["material"]["strength_mpa"] = {{"1", 900.0}, {"2", 40.0}, {"3", 40.0}, {"12", 60.0}, {"13", 60.0}};
        return true;
    }, true});
    s.push_back({"static_elastic", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({gives(bottom(st), {2e4, 2e4, 5e4})});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -1000)});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"static_ranges", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st)});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -1000)});
        d["scatter"] = {{"loads", 10}, {"strength", 5}, {"stiffness", 3}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"fatigue_ranges", "sim_new_fatigue", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st)});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -45000)});  // endless as entered, not with both off
        d["scatter"] = {{"loads", 10}, {"strength", 8}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"vibration_sensors_setup", "sim_new_freqresp", watched, false});
    s.push_back({"vibration_shock", "sim_new_freqresp", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["adv"]["fr_dir"] = 0;
        d["adv"]["fr_zeta"] = 0.05;
        d["shock_levels"] = {{100, 20.0}, {1000, 1000.0}, {10000, 1000.0}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"weight_mass", "sim_new_static", [motor](AppState& st, json& d) {
        d["loads"] = json::array();
        d["gravity_g"] = {0, 0, -5};
        if (!motor(st, d)) return false;
        d["masses"] = json::array({{{"faces", json::array({wallInner(st)})}, {"mass_g", 2500.0}, {"at", {-15, 0, 35}}}});
        return true;
    }, true});
    s.push_back({"buckling", "sim_new_buckling", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st)});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -1000)});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    const auto heat = [](AppState& st, json& d) {
        json cold = bottom(st);
        cold["temp_c"] = 20.0;
        const auto load = [](json face, int kind, double flux, double h, double air) {
            return json{{"type", "force"}, {"vec", {0, 0, 0}}, {"faces", json::array({std::move(face)})},
                        {"thermal_kind", kind}, {"flux_w_m2", flux}, {"h_w_m2k", h}, {"t_amb_c", air}};
        };
        d["fixtures"] = json::array({cold});
        d["loads"] = json::array({load(wallOuter(st), 0, 20000, 10, 25), load(wallInner(st), 1, 0, 25, 30)});
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"thermal", "sim_new_thermal_fea", heat, true});
    s.push_back({"thermal_transient", "sim_new_thermal_fea", [heat](AppState& st, json& d) {
        d["adv"]["therm_transient"] = true;
        d["adv"]["therm_t_end_s"] = 30.0;
        d["adv"]["therm_dt_s"] = 3.0;
        return heat(st, d);
    }, true});
    // The wall is hot outside and the machine under it is cold, and the bolt holes keep it from growing.
    const auto hot = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        d["temperature"] = {{"hot_faces", json::array({{{"face", wallOuter(st)}, {"temperature", 120.0}}})},
                            {"cold_faces", json::array({{{"face", bore(st, 35, 18)}, {"temperature", 20.0}},
                                                         {{"face", bore(st, 35, -18)}, {"temperature", 20.0}}})},
                            {"loads", json::array({{{"face", wallInner(st)}, {"h_w_m2k", 25.0}, {"t_amb_c", 30.0}}})},
                            {"conductivity_w_mk", 167.0}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"heat_stress", "sim_new_static", hot, true});
    s.push_back({"heat_stress_settings", "sim_new_static", hot, false, 60, "@Loads"});
    // The same heat in the studies where it presses on the part.
    s.push_back({"modal_heat", "sim_new_modal", hot, true});
    s.push_back({"modal_heat_settings", "sim_new_modal", hot, false, 60, "@Loads"});
    s.push_back({"buckling_heat", "sim_new_buckling", [hot](AppState& st, json& d) {
        hot(st, d);
        d["fixtures"].push_back(wallTop(st));
        return true;
    }, true});
    // The same temperatures from a heat study of the part.
    static std::string source, linked;
    s.push_back({"heat_stress_source", "sim_new_thermal_fea", [=](AppState& st, json& d) {
        source = st.simManager->activeStudyId();
        json cold = bore(st, 35, 18), other = bore(st, 35, -18), warm = wallOuter(st);
        cold["temp_c"] = other["temp_c"] = 20.0;
        warm["temp_c"] = 120.0;
        d["fixtures"] = json::array({cold, other, warm});
        d["loads"] = json::array({{{"type", "force"}, {"vec", {0, 0, 0}}, {"faces", json::array({wallInner(st)})},
                                   {"thermal_kind", 1}, {"h_w_m2k", 25.0}, {"t_amb_c", 30.0}}});
        return true;
    }});
    s.push_back({"heat_stress_linked", "sim_new_static", [=](AppState& st, json& d) {
        hot(st, d);
        d["temperature"] = {{"heat_study", source}};
        linked = st.simManager->activeStudyId();
        return true;
    }, true});
    // A hotter wall in that heat study makes the stress above out of date.
    s.push_back({"heat_stress_outdated", nullptr, nullptr, false, 60, nullptr, [](AppState& st, int) {
        auto& sm = *st.simManager;
        std::string err;
        const bool had = sm.selectStudyById(st, linked) && sm.activeStudySolved();
        json d = sm.selectStudyById(st, source) ? sm.activeStudyDefinition() : json();
        if (!had || !d.is_object()) problem("the solved study or its heat study is gone");
        else {
            for (auto& face : d["fixtures"]) if (face.value("temp_c", 0.0) > 100.0) face["temp_c"] = 150.0;
            if (!sm.configureActiveStudy(st, d, err)) problem("the heat study could not be changed: " + err);
            else if (!sm.selectStudyById(st, linked) || sm.activeStudySolved())
                problem("the stress of the old temperatures is still shown as solved");
        }
        return State::Step::Done;
    }});
    // Slow enough for the built-in solver to accept.
    s.push_back({"flow", "sim_new_flow", [](AppState&, json& d) {
        d["flow"]["fluid"] = 1;  // water
        d["flow"]["speed"] = 0.001;
        d["flow"]["cells"] = 24;
        return true;
    }, true, 1500, nullptr, flowPictures});
    s.push_back({"topology", "sim_new_topology", [](AppState& st, json& d) {
        d["fixtures"] = json::array({{{"faces", json::array({bore(st, 35, 18), bore(st, 35, -18)})}}});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -500)});
        d["preserve"] = json::array({{{"faces", json::array({wallInner(st)})}, {"thickness_mm", 2.0}}});
        d["topology"]["volume_fraction"] = 0.4;
        return true;
    }, true});
    // Two more bodies on the base plate: one glued, one only resting there.
    s.push_back({"joints", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 15, 21}), 0, 0, -400),
                                  force(flat(st, {0, 0, 1}, {0, -15, 21}), 0, 0, -200)});
        d["contact"] = {{"enabled", true}};
        d["interfaces"] = {{"default", "contact"}, {"bonded", json::array({{1, 2}})}};
        d["mesh_fineness"] = 0.4;
        return true;
    }, true, 900, nullptr, contactPictures});
    // The same blocks in a contact study, with the plate on rollers: friction alone keeps one from sliding,
    // two welds hold the other.
    s.push_back({"contact", "sim_new_contact", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), roller(bottom(st))});
        d["contact"]["friction"] = kFriction;
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 15, 21}), kSidePush, 0, -400),
                                  force(flat(st, {0, 0, 1}, {0, -15, 21}), 300, 0, -200)});
        d["welds"] = json::array();
        for (const int y : {-25, -5})
            d["welds"].push_back({{"path", {{-12, y, 6}, {12, y, 6}}}, {"leg_mm", kWeldLeg}});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true, 900, nullptr, contactPictures});
    // Parts of three metals that touch vibrate as one, and enough modes to see how much of the mass they move.
    s.push_back({"modal_bodies", "sim_new_modal", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        d["loads"] = json::array();
        const auto metal = [](double e, double nu, double density) {
            return json{{"E_mpa", e}, {"nu", nu}, {"density_g_cm3", density}};
        };
        d["material"] = {{"default", metal(68900, 0.33, 2.7)},
                         {"per_body", {{"1", metal(68900, 0.33, 2.7)}, {"2", metal(200000, 0.29, 7.85)}, {"3", metal(113800, 0.34, 4.43)}}}};
        d["n_modes"] = 6;
        d["mass_percent"] = 90;
        d["mesh_fineness"] = 0.4;
        return true;
    }, true});
    s.push_back({"bolts", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({roller(bottom(st))});
        d["loads"] = json::array({force(wallTop(st), 400, 0, 0)});
        d["bolts"] = json::array({{{"head", {35, 18, 6}}, {"nut", {35, 18, -6}}, {"size", "M10"}, {"grade", "8.8"}, {"preload_n", 20000}},
                                  {{"head", {35, -18, 6}}, {"nut", {35, -18, -6}}, {"size", "M10"}, {"grade", "8.8"}, {"torque_nm", 40}}});
        return true;
    }});
    // These leave the bracket's studies, so they come last. The load is far more than steel
    // could carry: the wall moves so far that the solver warns.
    s.push_back({"reopened", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), roller(bottom(st))});
        d["loads"] = json::array({force(wallTop(st), 250000, 0, 0)});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true, 900, nullptr, reopenedPictures});
    // A block 0.05 mm beside the wall: the mesh fills the gap, and the solver says so.
    s.push_back({"reopened_buckling", "sim_new_buckling", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st)});
        d["loads"] = json::array({force(wallTop(st), 0, 0, -1000)});
        d["mesh_fineness"] = 0.4;
        return true;
    }, true, 900, nullptr, reopenedPictures});
    const auto onStop = [](AppState& st, json& d, double load = 1.6) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {-1, 0, 0}, {-60, 100, 50}),
                                     flat(st, {0, 0, -1}, {-5, 100, 24.9})});
        d["loads"] = json::array({force(flat(st, {1, 0, 0}, {60, 100, 50}), 0, 0, -load * kTouchLoad)});
        d["material"] = {{"name", "Test steel"}, {"E_mpa", kStopModulus}, {"nu", 0.3}, {"density_g_cm3", 7.85},
                         {"yield_mpa", 350.0}, {"ultimate_mpa", 500.0}, {"endurance_mpa", 250.0}};
        d["contact"] = {{"enabled", true}, {"max_gap_mm", 0.5}};
        d["interfaces"] = {{"default", "contact"}};
        d["mesh_fineness"] = 0.4;
        return true;
    };
    s.push_back({"static_stop", "sim_new_static", [onStop](AppState& st, json& d) { return onStop(st, d); }, true, 900,
                 nullptr, stopPictures});
    s.push_back({"static_edge", "sim_new_static", [onStop](AppState& st, json& d) { return onStop(st, d, 10.0); }, true,
                 900, nullptr, stopPictures});
    s.push_back({"fatigue_stop", "sim_new_fatigue", [onStop](AppState& st, json& d) {
        d["fatigue"]["load_type"] = 1;  // zero to full
        return onStop(st, d);
    }, true, 900, nullptr, stopPictures});
    // Two plates of soft steel under a hard M5 bolt, which presses them past yield, and a light pull.
    // A panel of two thin facings on a foam core, held at one end: the facing that is pressed wrinkles before it yields.
    const auto sandwich = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st)});
        for (const float z : {50.0f, 55.25f, 60.5f}) d["fixtures"].push_back(flat(st, {-1, 0, 0}, {-60, 100, z}));
        const auto metal = [](double e, double nu, double density, double yield) {
            return json{{"E_mpa", e}, {"nu", nu}, {"density_g_cm3", density}, {"yield_mpa", yield}};
        };
        const json skin = metal(68900, 0.33, 2.7, 900);
        d["material"] = {{"name", "Panel"}, {"E_mpa", 68900.0}, {"nu", 0.33}, {"density_g_cm3", 2.7}, {"yield_mpa", 900.0},
                         {"per_body", {{"1", skin}, {"2", skin}, {"3", metal(20, 0.3, 0.05, 2)}, {"4", skin}}}};
        d["interfaces"] = {{"default", "bonded"}};
        d["target_size_mm"] = 3.0;  // the thin facings would ask for far smaller ones everywhere
        return true;
    };
    s.push_back({"static_sandwich", "sim_new_static", [sandwich](AppState& st, json& d) {
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 100, 60.75}), 0, 0, -340)});
        return sandwich(st, d);
    }, true, 900});
    s.push_back({"vibration_sandwich", "sim_new_freqresp", [sandwich](AppState& st, json& d) {
        d["adv"]["fr_dir"] = 2;
        d["adv"]["fr_base_g"] = 20.0;
        return sandwich(st, d);
    }, true, 900});
    // A thin can beside the bracket, its rim free. A perfect one would stand at one and a half times this load, a real one would not.
    s.push_back({"buckling_can", "sim_new_buckling", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bottom(st), flat(st, {0, 0, -1}, {0, 200, 0})});
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 200, 60}), 0, 0, -74000)});
        d["material"] = {{"name", "Test steel"}, {"E_mpa", 205000.0}, {"nu", 0.29}, {"density_g_cm3", 7.85}, {"yield_mpa", 1500.0}};
        return true;
    }, true});
    s.push_back({"bolted_plates", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {-1, 0, 0}, {-18, 200, 57.5})});
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 200, 77}), 0, 0, 1000)});
        d["material"] = {{"name", "steel_a36"}, {"E_mpa", 200000.0}, {"nu", 0.29}, {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}};
        d["contact"] = {{"enabled", true}, {"max_gap_mm", 0.1}};
        d["interfaces"] = {{"default", "contact"}};
        d["bolts"] = json::array({{{"head", {0, 200, 77}}, {"nut", {0, 200, 50}}, {"size", "M5"}, {"grade", "12.9"}, {"preload_n", 10300}}});
        d["mesh_fineness"] = 0.5;
        return true;
    }, true, 900, nullptr, boltPictures});
    // The same plates swing: joined only where the bolt presses them together.
    s.push_back({"modal_bolted", "sim_new_modal", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {-1, 0, 0}, {-18, 200, 57.5})});
        d["loads"] = json::array();
        d["material"] = {{"name", "steel_a36"}, {"E_mpa", 200000.0}, {"nu", 0.29}, {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}};
        d["bolts"] = json::array({{{"head", {0, 200, 77}}, {"nut", {0, 200, 50}}, {"size", "M5"}, {"grade", "8.8"}}});
        d["masses"] = json::array({{{"faces", json::array({flat(st, {0, 0, 1}, {0, 200, 77})})}, {"mass_g", 20000.0}, {"at", {0, 200, 97}}}});
        d["n_modes"] = 4;
        d["mesh_fineness"] = 0.5;
        return true;
    }, true});
    // And shaken from side to side, so hard that the joint slips in the random part.
    s.push_back({"vibration_bolted", "sim_new_freqresp", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {-1, 0, 0}, {-18, 200, 57.5})});
        d["loads"] = json::array();
        d["material"] = {{"name", "steel_a36"}, {"E_mpa", 200000.0}, {"nu", 0.29}, {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}};
        d["bolts"] = json::array({{{"head", {0, 200, 77}}, {"nut", {0, 200, 50}}, {"size", "M5"}, {"grade", "8.8"}}});
        d["masses"] = json::array({{{"faces", json::array({flat(st, {0, 0, 1}, {0, 200, 77})})}, {"mass_g", 5000.0}, {"at", {0, 200, 97}}}});
        d["adv"]["fr_dir"] = 0;
        d["sine_levels"] = {{5, 1.0}, {20, 5.0}, {100, 5.0}};
        d["damping_levels"] = {{100, 0.01}, {1000, 0.03}};
        d["psd_breakpoints"] = chudware::sim::launch_levels("gevs_qualification");
        d["mesh_fineness"] = 0.5;
        return true;
    }, true});
    // A rib on a plate, welded along both sides and pushed to and fro.
    s.push_back({"welded_rib", "sim_new_fatigue", [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {0, 0, -1}, {0, 300, 50})});
        d["loads"] = json::array({force(flat(st, {0, 0, 1}, {0, 300, 98}), 0, 450, 0)});
        d["material"] = {{"name", "6061-T6"}, {"E_mpa", 68900.0}, {"nu", 0.33}, {"density_g_cm3", 2.7},
                         {"yield_mpa", 276.0}, {"ultimate_mpa", 310.0}, {"endurance_mpa", 97.0}};
        d["welds"] = json::array();
        for (const double y : {296.0, 304.0})
            d["welds"].push_back({{"path", {{-30, y, 58}, {30, y, 58}}}, {"leg_mm", 5.5}, {"thickness_mm", 8}});
        d["mesh_fineness"] = 0.5;
        return true;
    }, true, 900, nullptr, weldPictures});
    // The same rib with a motor on top, on a shaker.
    for (const bool shaken : {false, true})
        s.push_back({shaken ? "vibration_welded" : "modal_welded", shaken ? "sim_new_freqresp" : "sim_new_modal", [shaken](AppState& st, json& d) {
            d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), flat(st, {0, 0, -1}, {0, 300, 50})});
            d["loads"] = json::array();
            d["material"] = {{"name", "6061-T6"}, {"E_mpa", 68900.0}, {"nu", 0.33}, {"density_g_cm3", 2.7},
                             {"yield_mpa", 276.0}, {"ultimate_mpa", 310.0}, {"endurance_mpa", 97.0}};
            d["masses"] = json::array({{{"faces", json::array({flat(st, {0, 0, 1}, {0, 300, 98})})}, {"mass_g", 800.0}, {"at", {0, 300, 110}}}});
            d["welds"] = json::array();
            for (const double y : {296.0, 304.0})
                d["welds"].push_back({{"path", {{-30, y, 58}, {30, y, 58}}}, {"leg_mm", 5.5}, {"thickness_mm", 8}});
            if (shaken) {
                d["adv"]["fr_dir"] = 1;
                d["sine_levels"] = {{5, 1.0}, {20, 5.0}, {100, 5.0}};
                d["psd_breakpoints"] = chudware::sim::launch_levels("gevs_qualification");
            } else {
                d["n_modes"] = 4;
            }
            d["mesh_fineness"] = 0.5;
            return true;
        }, true});
    s.push_back({"board", nullptr, nullptr, false, 600, nullptr, boardPictures});
    s.push_back({"pipes", nullptr, nullptr, false, 900, nullptr, pipePictures});
}

}  // namespace

void simVisualTick(AppState& st) {
    if (!g.init) begin(st);
    if (!g.want || g.done) return;
    ui::anim::requestFrames();
    if (!st.workerStarted || st.frame < 5 || !g.capture.empty()) return;
    if (g.settle > 0) {
        --g.settle;
        return;
    }
    if (g.phase == 0) {
        glfwSetWindowSize(st.win, 1600, 1000);
        if (!buildPart(st)) {
            g.done = true;
            return;
        }
        st.yaw = 40;
        st.pitch = 26;
        st.zoom = 1.0f;
        st.showRibbon = true;
        st.showSimulationTools = true;
        to(1, 12);
        return;
    }
    if (!st.simManager) {
        if (pipingNow() - g.since > 30.0) {
            problem("no simulation manager");
            g.done = true;
        }
        return;
    }
    if (g.index >= g.states.size()) {
        g.done = true;
        return;
    }
    SimManager& sm = *st.simManager;
    const State& s = g.states[g.index];
    const auto next = [&] {
        ++g.index;
        g.step = -1;
        g.clicked = false;
        to(1, 4);
    };
    st.activeWorkspace = AppState::Workspace::Simulate;
    st.leftPaneTab = AppState::LP_Simulation;
    // Studies that share a record run in order even when only a later one is captured.
    const bool takesPart = wanted(s.name) ||
        (g.index + 1 < g.states.size() && s.command && !g.states[g.index + 1].command && g.states[g.index + 1].edit &&
         wanted(g.states[g.index + 1].name));
    switch (g.phase) {
    case 1: {
        if (!takesPart) {
            next();
            return;
        }
        if (!idle(st) && pipingNow() - g.since < 60.0) return;
        if (s.pictures && !s.run) {
            g.report["states"].push_back({{"name", s.name}});
            g.step = 0;
            to(9);
            return;
        }
        if (s.name == "reopened_buckling") {
            sm.handleCommand(st, "sim_material");
            if (!applyModel(st, json::array({boxOp("Close block", "add", 8, 20, 15, {-33.95, 15, 13.5})}))) {
                next();
                return;
            }
        }
        // Bodies that an earlier scene added would hang loose in this one, so another set starts on a part of its own.
        bool anew = false;
        const auto adds = [&](bool& there) {
            if (there) return false;
            sm.handleCommand(st, "sim_material");  // away from a result: its mesh has no model faces
            const bool others = g.blocks || g.arm || g.plates || g.rib || g.sandwich || g.can;
            g.blocks = g.arm = g.plates = g.rib = g.sandwich = g.can = false;
            there = true;
            anew = others;
            return !others || buildPart(st);
        };
        if ((s.name == "joints" || s.name == "contact" || s.name == "modal_bodies") && adds(g.blocks)) {
            if (!applyModel(st, json::array({boxOp("Glued block", "new", 24, 20, 15, {0, 15, 13.5})})) ||
                !applyModel(st, json::array({boxOp("Loose block", "new", 24, 20, 15, {0, -15, 13.5})}))) {
                next();
                return;
            }
        }
        if ((s.name == "static_stop" || s.name == "static_edge" || s.name == "fatigue_stop") && adds(g.arm)) {
            if (!applyModel(st, json::array({boxOp("Arm", "new", 120, 20, 10, {0, 100, 50})})) ||
                !applyModel(st, json::array({boxOp("Stop", "new", 10, 20, 20, {-5, 100, 34.9})}))) {
                next();
                return;
            }
        }
        if ((s.name == "bolted_plates" || s.name == "modal_bolted" || s.name == "vibration_bolted") && adds(g.plates)) {
            const auto plate = [&](const char* name, double height, double z) {
                return applyModel(st, json::array({boxOp(name, "new", 36, 36, height, {0, 200, z})})) &&
                       applyModel(st, json::array({{{"op", "add_feature"}, {"feature", {
                           {"type", "cylinder"}, {"name", std::string(name) + " hole"}, {"mode", "cut"}, {"at", {0, 200, z}},
                           {"params", {{"radius", dim(2.75)}, {"height", dim(height + 2)}}}}}}}));
            };
            if (!plate("Lower plate", 15, 57.5) || !plate("Upper plate", 12, 71)) {
                next();
                return;
            }
        }
        if ((s.name == "welded_rib" || s.name == "modal_welded" || s.name == "vibration_welded") && adds(g.rib)) {
            if (!applyModel(st, json::array({boxOp("Welded plate", "new", 100, 70, 8, {0, 300, 54})})) ||
                !applyModel(st, json::array({boxOp("Rib", "new", 60, 8, 40, {0, 300, 78})}))) {
                next();
                return;
            }
        }
        if (s.name == "buckling_can" && adds(g.can)) {
            const auto round = [&](const char* name, const char* mode, double radius, double height) {
                return applyModel(st, json::array({{{"op", "add_feature"}, {"feature", {
                    {"type", "cylinder"}, {"name", name}, {"mode", mode}, {"at", {0, 200, 30}},
                    {"params", {{"radius", dim(radius)}, {"height", dim(height)}}}}}}}));
            };
            if (!round("Can", "new", 60.3, 60) || !round("Can bore", "cut", 59.7, 62)) {
                next();
                return;
            }
        }
        if ((s.name == "static_sandwich" || s.name == "vibration_sandwich") && adds(g.sandwich)) {
            if (!applyModel(st, json::array({boxOp("Lower facing", "new", 120, 40, 0.5, {0, 100, 50})})) ||
                !applyModel(st, json::array({boxOp("Core", "new", 120, 40, 10, {0, 100, 55.25})})) ||
                !applyModel(st, json::array({boxOp("Upper facing", "new", 120, 40, 0.5, {0, 100, 60.5})}))) {
                next();
                return;
            }
        }
        if (anew) {  // its list of studies has to load before one is added
            to(1, 30);
            return;
        }
        if (s.name == "bolts") sm.handleCommand(st, "sim_material");  // the model returns while the next study is added
        g.studies = sm.studyCount();
        if (s.name == "thermal_cfd") {
            json added;
            std::string err;
            if (!st.worker.call("sim_study_add", {{"doc_id", st.docMirror.docId()},
                                {"study", {{"type", "thermal"}, {"name", "Thermal 1"}}}}, added, err))
                problem("adding the study: " + err);
            sm.refresh(st);
        } else if (s.command) sm.handleCommand(st, s.command);
        else if (s.edit) sm.handleCommand(st, "sim_material");
        to(2, 12);
        return;
    }
    case 2: {
        if ((!idle(st) || (s.command && sm.studyCount() == g.studies)) && pipingNow() - g.since < 60.0) {
            // Refused while the study list still loads after a model edit: ask again.
            if (idle(st) && s.command && s.name != "thermal_cfd") {
                sm.handleCommand(st, s.command);
                g.settle = 60;
            }
            return;
        }
        if (s.command && sm.studyCount() == g.studies) {
            problem("the study was not created: " + st.status);
            next();
            return;
        }
        // The model comes back a moment after a result has left the view; its faces are picked below.
        if (s.edit && !st.docMeshAnalysisOwner.lock() && pipingNow() - g.since < 90.0) return;
        if (s.edit) {
            json definition = sm.activeStudyDefinition();
            std::string err;
            if (!s.edit(st, definition) || !sm.configureActiveStudy(st, definition, err)) {
                problem("setup refused: " + err);
                next();
                return;
            }
        }
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // a face under the pointer is highlighted
        if (s.view && s.view[0] != '@') sm.handleCommand(st, s.view);
        if (s.name == "thermal_cfd") sm.handleCommand(st, "sim_fluid");
        to(3, 25);
        return;
    }
    case 3:
        if (!idle(st) && pipingNow() - g.since < 60.0) return;
        if (s.view && s.view[0] == '@' && !g.clicked && pipingNow() - g.since < 20.0) {  // a real click
            clickItem(s.view + 1);
            return;
        }
        if (s.view && s.view[0] == '@' && !g.clicked) problem(std::string("could not click ") + (s.view + 1));
        if ((s.name == "heat_stress_settings" || s.name == "modal_heat_settings" || s.name == "modal_mass_settings" ||
             s.name == "vibration_ranges_setup" || s.name == "vibration_fibres_settings") && !g.scrolled) {  // the card stands below the first screen
            if (s.name == "modal_mass_settings") scenario_detail::shotScrollTo("##kit_check", nullptr, true);  // stands above the size
            else scenario_detail::shotScrollTo(s.name == "vibration_ranges_setup" ? "Face matching" : s.name == "vibration_fibres_settings" ? "Reset to defaults" : "Expansion");
            if (pipingNow() - g.since < 12.0) return;
            g.scrolled = true;
        }
        capture(s.name + "_setup");
        g.report["states"].push_back({{"name", s.name}});
        to(s.run && wanted(s.name) ? 4 : 9);
        return;
    case 4:
        sm.handleCommand(st, "sim_run");
        to(5, 10);
        return;
    case 5: {
        const bool solved = s.name == "flow" ? sm.flowHasResult() : sm.activeStudySolved();
        if (sm.runUi().running || st.rpc.busy()) {
            if (pipingNow() - g.since > s.timeoutS) {
                problem("the run did not finish in time");
                sm.requestCancel(st);
                to(9, 60);
            }
            return;
        }
        if (!solved) {
            if (pipingNow() - g.since < 5.0) return;
            problem("no result: " + st.status + " " + sm.runUi().stage);
            capture(s.name + "_no_result");
            to(9);
            return;
        }
        sm.handleCommand(st, "sim_results");
        to(6, 40);
        return;
    }
    case 6:
        if (st.rpc.busy() && pipingNow() - g.since < 60.0) return;
        if (!g.tabled) capture(s.name + "_result");
        // These stand below the first screen.
        if (const char* below = s.name == "modal_bodies" || s.name == "modal_bolted" ? "Mode" : s.name == "vibration_bolted" ? "Clamped faces"
                                : s.name == "vibration_welded" ? "Welds in the random vibration"
                                : s.name == "vibration_fibres" || s.name == "static_fibres" || s.name == "static_sandwich" || s.name == "vibration_sandwich" ? "Direction" : s.name == "vibration_launch" ? "Random vibration" : s.name == "vibration_axes" ? "Axis" : s.name == "vibration_sensors" ? "Place" : s.name == "vibration_load" ? "Copy data as CSV" : s.name == "weight_mass" ? "At rest"
                                : s.name.find("_ranges") != std::string::npos ? "Range" : nullptr) {
            if (!std::exchange(g.tabled, true)) g.since = pipingNow();
            if (pipingNow() - g.since < (s.name == "modal_bodies" || s.name == "modal_bolted" ? 12.0 : 40.0)) {
                scenario_detail::shotScrollTo(below, nullptr, true);
                return;
            }
            capture(s.name + "_table");
        }
        g.step = 0;
        g.pointed = g.tabled = false;
        to(7, 4);
        return;
    case 7: {
        if (!st.colormapOn) {
            checkAxes(st);
            // The answer of a vibration study can be a curve alone, without a field for the part.
            if (!sm.activeOverlayPath().empty() || std::string(s.command ? s.command : "") != "sim_new_freqresp") problem("the result is on screen without colours");
            to(9);
            return;
        }
        // Streamlines pass in front of the part in the colours of the speed: hide them to read the surface.
        if (s.name == "flow" && !g.clicked && pipingNow() - g.since < 20.0) {
            clickItem("Show streamlines");
            return;
        }
        if (s.name == "flow" && !g.clicked) problem("could not click Show streamlines");
        // The colours are read with the pointer resting on the part, as it does while someone looks.
        if (!g.pointed) {
            g.pointed = true;
            if (!pointAtResult(st)) problem("the pointer could not be put on the result");
            g.settle = 20;
            return;
        }
        checkAxes(st);
        const json colour = checkPicture(st, true);
        g.report["states"].back()["colour"] = colour;
        note("colour", colour.dump());
        if (!colour.value("ok", false)) {
            problem("a drawn colour is not the legend colour of the solved value");
            capture(s.name + "_wrong_colour");
        }
        checkLegend(st);
        checkMark(st);
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        // An optimised shape is not meant to match the part, and a mesh that filled a gap does not.
        if (s.name == "topology" || s.name == "reopened_buckling") {
            g.clicked = false;
            to(9);
            return;
        }
        st.renderer->setDeformScale(0.0f);
        to(8, 6);
        return;
    }
    case 8: {
        const json surface = checkPicture(st, false);
        g.report["states"].back()["surface"] = surface;
        note("surface", surface.dump());
        if (!surface.value("ok", false)) problem("the result surface is not the part");
        capture(s.name + "_result_undeformed");
        g.clicked = false;
        to(9);
        return;
    }
    default:
        if (s.pictures && g.step >= 0) {
            const State::Step done = pipingNow() - g.since > s.timeoutS ? State::Step::Done : s.pictures(st, g.step);
            if (pipingNow() - g.since > s.timeoutS) problem("step " + std::to_string(g.step) + " did not finish in time");
            if (done == State::Step::Again) return;
            if (done == State::Step::Next) {
                ++g.step;
                g.clicked = false;
                to(9, g.settle);
                return;
            }
        }
        next();
        return;
    }
}

bool simVisualEndFrame(AppState& st, int dw, int dh, bool& breakLoop) {
    if (!g.want) return false;
    ++st.frame;
    if (!g.capture.empty()) {
        if (!scenario_detail::writeBackbufferPng(g.capture.c_str(), dw, dh)) problem("could not write " + g.capture);
        g.screen.w = dw;
        g.screen.h = dh;
        g.screen.rgba.resize(size_t(dw) * dh * 4);
        glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, g.screen.rgba.data());
        const LegendShown* legend = legendShown();
        g.legendDrawn = legend != nullptr;
        if (legend) g.legend = *legend;
        g.capture.clear();
    }
    scenario_detail::swapScenarioFrame(st.win);
    if (g.done) {
        g.report["ok"] = !g.failed;
        g.report["seconds"] = pipingNow() - g.started;
        std::ofstream out(std::filesystem::u8path(g.dir + "/report.json"), std::ios::trunc);
        out << g.report.dump(2) << '\n';
        out.close();
        std::printf("simvisual: report -> %s/report.json ok=%d\n", g.dir.c_str(), int(!g.failed));
        std::fflush(stdout);
        if (g.failed || !out) {
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

}  // namespace ui
