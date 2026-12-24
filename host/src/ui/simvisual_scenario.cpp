// CHUDWARE_SHOT=simvisual — see simvisual_scenario.h.
#include "simvisual_scenario.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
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
#include <sstream>
#include <string>
#include <vector>

#include "../core/app_state.h"
#include "../core/engine_events.h"
#include "../core/frame_stats.h"
#include "../render/scalar_probe.h"
#include "../result_ramp.h"
#include "anim.h"
#include "scenarios_internal.h"
#include "sim/sim_scene.h"
#include "sim_manager.h"
#include "viewport_panel.h"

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
};

struct Shot {
    bool init = false, want = false, done = false, failed = false;
    int phase = 0, settle = 0, shot = 0;
    size_t index = 0;
    double since = 0.0, started = 0.0;
    int studies = 0;
    bool clicked = false;
    scenario_detail::SceneShotInput pointer;
    std::string dir, capture;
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
    const auto r = st.docMirror.applyOps(st.worker, ops);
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
json force(json face, double x, double y, double z) {
    return {{"type", "force"}, {"vec", {x, y, z}}, {"faces", json::array({std::move(face)})}};
}
json pressure(json face, double mpa) {
    return {{"type", "pressure"}, {"magnitude", mpa}, {"faces", json::array({std::move(face)})}};
}

void buildStates() {
    auto& s = g.states;
    const auto bracket = [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18), roller(bottom(st))});
        d["loads"] = json::array({force(wallTop(st), 400, 0, -300), pressure(wallInner(st), 0.5)});
        d["mesh_fineness"] = 0.4;
        return true;
    };
    // These two need a solver that may not be set up here, so their commands can refuse; the setup
    // view does not. Thermal CFD comes first, while no flow study can be picked instead.
    s.push_back({"thermal_cfd", "sim_new_thermal", nullptr});
    s.push_back({"contact", "sim_new_static", [](AppState&, json&) { return true; }});
    s.push_back({"static_empty", "sim_new_static", nullptr});
    s.push_back({"static_incomplete", nullptr, [](AppState& st, json& d) {
        d["fixtures"] = json::array({bore(st, 35, 18), bore(st, 35, -18)});
        json none = force(json::object(), 400, 0, -300);
        none["faces"] = json::array();
        d["loads"] = json::array({pressure(wallInner(st), 0.0), none});
        return true;
    }});
    s.push_back({"static", nullptr, bracket, true});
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
        d["mesh_fineness"] = 0.4;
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
    // Slow enough for the built-in solver to accept.
    s.push_back({"flow", "sim_new_flow", [](AppState&, json& d) {
        d["flow"]["fluid"] = 1;  // water
        d["flow"]["speed"] = 0.001;
        d["flow"]["cells"] = 24;
        return true;
    }, true, 1500});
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
    }, true});
    s.push_back({"bolts", "sim_new_static", [](AppState& st, json& d) {
        d["fixtures"] = json::array({roller(bottom(st))});
        d["loads"] = json::array({force(wallTop(st), 400, 0, 0)});
        d["bolts"] = json::array({{{"head", {35, 18, 6}}, {"nut", {35, 18, -6}}, {"size", "M10"}, {"grade", "8.8"}, {"preload_n", 20000}},
                                  {{"head", {35, -18, 6}}, {"nut", {35, -18, -6}}, {"size", "M10"}, {"grade", "8.8"}, {"torque_nm", 40}}});
        return true;
    }});
}

// ---- the picture against the numbers ----

struct Picture {
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
};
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

// The pixel is the legend colour of `value`, darkened by no more than the shading of a result does.
bool colourOf(const unsigned char* px, float value, float lo, float hi, const result_ramp::Display& display) {
    float want[3];
    result_ramp::color(display, value, lo, hi, want);
    for (float shade = 0.60f; shade <= 1.021f; shade += 0.01f) {
        float worst = 0.0f;
        for (int c = 0; c < 3; ++c) worst = std::max(worst, std::fabs(px[c] - 255.0f * want[c] * shade));
        if (worst <= 10.0f) return true;
    }
    return false;
}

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
    int rays = 0, both = 0, cadOnly = 0, resultOnly = 0, coloured = 0, matched = 0, covered = 0;
    double depth = 0.0;
    Vec3 farthest;
    json wrong = json::array();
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
            const int ix = std::clamp(int((x - vp.imgMin.x) * picture.w / vp.vw), 0, picture.w - 1);
            const int iy = std::clamp(picture.h - 1 - int((y - vp.imgMin.y) * picture.h / vp.vh), 0, picture.h - 1);
            const unsigned char* px = &picture.rgba[(size_t(iy) * picture.w + ix) * 4];
            if (overdrawn(picture, ix, iy)) {
                ++covered;
                continue;
            }
            ++coloured;
            if (colourOf(px, value, vmin, vmax, st.renderer->scalarDisplay())) ++matched;
            else if (wrong.size() < 12)
                wrong.push_back({{"screen", {x, y}}, {"value", value}, {"rgb", {px[0], px[1], px[2]}}});
        }
    double diagonal = 0.0;
    if (cad)
        for (const auto& b : cad->bodies) diagonal = std::max(diagonal, double(length(b.bbMax - b.bbMin)));
    // The solved elements cut across a hole by about this much; the study warns about it itself.
    if (!colour)
        return {{"ok", both > 200 && cadOnly + resultOnly <= std::max(3, both / 200) && depth < 0.015 * diagonal}, {"rays", rays}, {"both", both},
                {"cad_only", cadOnly}, {"result_only", resultOnly}, {"max_gap_mm", depth}, {"gap_at", {farthest.x, farthest.y, farthest.z}}};
    return {{"ok", coloured > 200 && matched >= int(0.995 * coloured)}, {"points", coloured}, {"covered", covered}, {"matched", matched},
            {"range", {vmin, vmax}}, {"wrong", wrong}};
}

// ---- the run ----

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
    if (!item && !g.pointer.phase) return;
    if (!g.pointer.click(item ? scenario_detail::shotPoint(*item) : g.pointer.point)) return;
    g.clicked = true;
    g.settle = 25;
}
bool idle(AppState& st) {
    return !st.rpc.busy() && st.rebuildsInFlight == 0 && !st.simManager->runUi().running;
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
        g.clicked = false;
        to(1, 4);
    };
    st.activeWorkspace = AppState::Workspace::Simulate;
    st.leftPaneTab = AppState::LP_Simulation;
    // Studies that share a record run in order even when only a later one is captured.
    const bool takesPart = wanted(s.name) ||
        (g.index + 1 < g.states.size() && s.command && !g.states[g.index + 1].command && wanted(g.states[g.index + 1].name));
    switch (g.phase) {
    case 1:
        if (!takesPart) {
            next();
            return;
        }
        if (!idle(st) && pipingNow() - g.since < 60.0) return;
        if (s.name == "joints") {
            sm.handleCommand(st, "sim_material");  // away from a result: its mesh has no model faces
            if (!applyModel(st, json::array({boxOp("Glued block", "new", 24, 20, 15, {0, 15, 13.5})})) ||
                !applyModel(st, json::array({boxOp("Loose block", "new", 24, 20, 15, {0, -15, 13.5})}))) {
                next();
                return;
            }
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
            if (s.name == "contact") {
                json changed;
                const json id = definition.value("id", json());
                definition["type"] = "contact";
                definition["name"] = "Contact 1";
                if (!st.worker.call("sim_study_edit", {{"doc_id", st.docMirror.docId()}, {"study_id", id},
                                    {"study", definition}}, changed, err))
                    problem("contact study: " + err);
                sm.refresh(st);
            } else if (!s.edit(st, definition) || !sm.configureActiveStudy(st, definition, err)) {
                problem("setup refused: " + err);
                next();
                return;
            }
        }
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
        capture(s.name + "_result");
        to(7, 4);
        return;
    case 7: {
        if (!st.colormapOn) {
            to(9);
            return;
        }
        // Streamlines pass in front of the part in the colours of the speed: hide them to read the surface.
        if (s.name == "flow" && !g.clicked && pipingNow() - g.since < 20.0) {
            clickItem("Show streamlines");
            return;
        }
        if (s.name == "flow" && !g.clicked) problem("could not click Show streamlines");
        const json colour = checkPicture(st, true);
        g.report["states"].back()["colour"] = colour;
        note("colour", colour.dump());
        if (!colour.value("ok", false)) problem("a drawn colour is not the legend colour of the solved value");
        if (s.name == "topology") {  // an optimised shape is not meant to match the part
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
        to(9);
        return;
    }
    default:
        next();
        return;
    }
}

bool simVisualEndFrame(AppState& st, int dw, int dh, bool& breakLoop) {
    if (!g.want) return false;
    ++st.frame;
    if (!g.capture.empty()) {
        if (!scenario_detail::writeBackbufferPng(g.capture.c_str(), dw, dh)) problem("could not write " + g.capture);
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
