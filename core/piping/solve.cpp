// core/piping/solve.cpp — steady pipe-network solve (liquid and isothermal gas).
// The solve is the hydraulic analogue of nodal analysis: nodal heads play the
// role of node voltages, the pipe dQ/dH conductance is the MNA conductance
// stamp, a fixed-head node is ground. Newton–Raphson with Reynolds-refreshed
// friction + backtracking line search. Heads are total heads: fitting K values
// are total-pressure losses, so no velocity-head change is added at a size step.
#define _USE_MATH_DEFINES  // MSVC needs this before <cmath> for M_PI (mirrors cam/feeds.cpp)
#include "piping/solve.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <sstream>

#include "doc/native_policy.h"
#include "piping/catalog.h"
#include "piping/fluid_properties.h"
#include "piping/schema.h"

namespace chudware::piping {
namespace {

using pyutil::fmt_f;
using pyutil::fmt_g;
using pyutil::jerr;
using pyutil::py_float;
using pyutil::py_repr;
using pyutil::py_truthy;
using pyutil::pyround;

constexpr double kMinAbsQ = 1e-9;    // m³/s flow floor for friction Reynolds
constexpr double kQJacFloor = 1e-5;  // m³/s |Q| floor in the dQ/dH Jacobian only

// Absolute roughness ε (m) by material family (advisory; drives friction only).
double roughness_for(const std::string& mat) {
    if (mat == "A106-B" || mat == "A53-B" || mat == "A333-6") return 4.6e-5;
    if (mat == "A312-304" || mat == "A312-316") return 1.5e-5;
    if (mat == "copper" || mat == "PVC" || mat == "CPVC") return 1.5e-6;
    return 4.6e-5;  // commercial steel
}

// ── geometry helpers ─────────────────────────────────────────────────────────

using Vec3 = std::array<double, 3>;

double dist3(const Vec3& a, const Vec3& b) {
    double s = 0.0;
    for (int i = 0; i < 3; ++i) s += (a[i] - b[i]) * (a[i] - b[i]);
    return std::sqrt(s);
}

Vec3 to_vec3(const ojson& p) {
    Vec3 out{0.0, 0.0, 0.0};
    for (int i = 0; i < 3 && i < static_cast<int>(p.size()); ++i)
        out[i] = pyutil::to_double(p[i]);
    return out;
}

double polyline_length_mm(const ojson& path) {
    double L = 0.0;
    for (size_t i = 0; i + 1 < path.size(); ++i) L += dist3(to_vec3(path[i]), to_vec3(path[i + 1]));
    return L;
}

double seg_dist(const Vec3& p, const Vec3& a, const Vec3& b) {
    Vec3 ab{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    Vec3 ap{p[0] - a[0], p[1] - a[1], p[2] - a[2]};
    double denom = 0.0, dot = 0.0;
    for (int i = 0; i < 3; ++i) {
        denom += ab[i] * ab[i];
        dot += ap[i] * ab[i];
    }
    const double t = denom == 0.0 ? 0.0 : std::max(0.0, std::min(1.0, dot / denom));
    Vec3 proj{a[0] + t * ab[0], a[1] + t * ab[1], a[2] + t * ab[2]};
    return dist3(p, proj);
}

bool point_on_polyline(const Vec3& pt, const ojson& path, double tol) {
    for (size_t i = 0; i + 1 < path.size(); ++i)
        if (seg_dist(pt, to_vec3(path[i]), to_vec3(path[i + 1])) <= tol) return true;
    return false;
}

// ── network assembly ─────────────────────────────────────────────────────────

// A fitting on a link: `at` is +1 at the link's start node, -1 at its end node, 0 in between.
struct LinkFitting {
    ojson ft;
    int at = 0;
    bool coupled = false;  // a tee whose loss follows the flow split (NetCtx::tees)
};

struct Node {
    std::string id;
    Vec3 xyz{0, 0, 0};  // mm
    int idx = 0;
    bool fixed = false;
    double head = 0.0;    // m (liquid) / P² (gas), set for fixed nodes
    double demand = 0.0;  // m³/s (liquid) / kg/s (gas) leaving the system
    bool fitted = false;  // an elbow or tee sits here
};

struct Link {
    std::string id;
    int a = 0, b = 0;
    double length_m = 0.0;
    double d_m = 0.0;  // inner diameter (m)
    double area = 0.0;
    double eps = 4.6e-5;
    double kfit = 0.0;  // summed fitting K
    std::vector<ojson> kbreak;
    std::vector<LinkFitting> fittings;
    double bend_r_mm = 0.0;       // swept corner radius (run.bend_radius, null = 1.5·OD)
    Vec3 dir_a{}, dir_b{};        // from each end node into the pipe
    ojson pump = nullptr;  // optional pump dict (head-vs-flow)
    double flow = 1e-4;    // m³/s (liquid) / kg/s (gas) current iterate
    double fd = 0.02;
    double mu = 0.0;   // fluid viscosity (0 = unknown → laminar closed form off)
    double rho = 0.0;
    bool mass_flow = false;
    double tee_dh = 0.0;  // loss of split tees, in head (m) or P² (gas), a→b positive
    int check = 0;            // check valve: +1 passes a→b only, -1 b→a only
    bool closed = false;      // its check valve is shut
    std::vector<std::pair<double, double>> profile;  // (fraction of length, z in m) at vertices
};

// A tee whose three legs meet at one node. Legs 0 and 1 are the straight-through pair.
struct Tee {
    std::string id;
    std::array<int, 3> link{};   // index into NetCtx::links
    std::array<int, 3> end{};    // +1 the leg starts at the tee, -1 it ends there
    std::array<double, 3> loss{};  // loss from the tee to each leg over density (m²/s²)
    std::string method;
};

struct NetCtx {
    bool ok = false;
    ojson err;
    std::vector<Node> nodes;
    std::vector<Link> links;
    std::vector<Tee> tees;
    std::vector<Tee> fixed_tees;  // at a boundary or a crossing: plain K on each leg, see tee_warnings
    std::vector<std::string> warnings;
};

void snap_nodes(const ojson& runs, double tol, NetCtx& ctx,
                std::map<int, std::pair<int, int>>& run_ep) {
    auto get = [&](const Vec3& xyz) -> int {
        for (const auto& nd : ctx.nodes)
            if (dist3(nd.xyz, xyz) <= tol) return nd.idx;
        const int idx = static_cast<int>(ctx.nodes.size());
        Node nd;
        nd.id = "n" + std::to_string(idx);
        nd.xyz = xyz;
        nd.idx = idx;
        ctx.nodes.push_back(nd);
        return idx;
    };
    for (int ri = 0; ri < static_cast<int>(runs.size()); ++ri) {
        const ojson& path = runs[ri]["path"];
        run_ep[ri] = {get(to_vec3(path[0])), get(to_vec3(path[path.size() - 1]))};
    }
}

// Default fitting K-factors (Crane TP-410 order of magnitude); the report
// always records which method produced each K.
constexpr double kKTeeRun = 0.6, kKTeeBranch = 1.3, kKFlange = 0.0, kKReducer = 0.10;
// Friction and bend losses are laminar below kReLaminar, turbulent above kReTurbulent and
// blended in between, so head loss is a continuous function of flow.
constexpr double kReLaminar = 2100.0, kReTurbulent = 4000.0;
constexpr double kGasLikeRho = 200.0;  // kg/m³; no pipeline liquid is lighter
constexpr int kTeeAuto = -1, kTeeRun = 0, kTeeBranch = 1;  // fitting_K tee_path

// fluids.fittings.bend_rounded, Rennels method (fd given).
double bend_rounded_rennels(double Di, double angle_deg, double fd, double bend_diameters) {
    constexpr double kPi = 3.14159265358979323846;
    const double angle = angle_deg * kPi / 180.0;  // radians(angle)
    const double rc = Di * bend_diameters;
    const double sin_term = std::sin(0.5 * angle);
    return fd * angle * rc / Di + (0.10 + 2.4 * fd) * sin_term +
           6.6 * fd * (std::sqrt(sin_term) + sin_term) /
               std::pow(rc / Di, 4.0 * angle / kPi);
}

// Elbow / bend K at any Reynolds number. Rennels is a turbulent correlation; below Re 2100 the
// loss follows Hooper's 2-K method, K = K1/Re + Kinf·(1 + 1/D_in), with the coefficients of
// W. B. Hooper, "The two-K method predicts head losses in pipe fittings", Chemical Engineering,
// 24 Aug 1981, for flanged/welded elbows: 90° K1 = 800, 45° K1 = 500, 180° K1 = 1000 and
// Kinf = 0.20 / 0.15 / 0.30 at R/D = 1.5 (0.05 more at R/D = 1). Other angles and radii are
// interpolated. Re 2100-4000 blends the two, so K has no step.
double bend_K(double d_m, double angle_deg, double fd, double bend_diameters, double Re) {
    const double turbulent = bend_rounded_rennels(d_m, angle_deg, fd, bend_diameters);
    if (Re >= kReTurbulent) return turbulent;
    const auto at_angle = [&](double k45, double k90, double k180) {
        if (angle_deg <= 45) return k45 * angle_deg / 45;
        if (angle_deg <= 90) return k45 + (k90 - k45) * (angle_deg - 45) / 45;
        return k90 + (k180 - k90) * (angle_deg - 90) / 90;
    };
    const double tight = std::clamp((1.5 - bend_diameters) / 0.5, 0.0, 1.0);  // 1 at R/D = 1
    const double kinf = at_angle(0.15, 0.20, 0.30) + tight * at_angle(0.05, 0.05, 0.05);
    const double laminar = at_angle(500, 800, 1000) / std::max(Re, 1e-6) +
                           kinf * (1 + 0.0254 / d_m);
    const double w = std::max(0.0, (Re - kReLaminar) / (kReTurbulent - kReLaminar));
    return (1 - w) * laminar + w * turbulent;
}
// Hooper's laminar term K1/Re for valves and tees, whose Crane K is a turbulent value. It fades
// out over Re 2100-4000. K1 from the same 1981 table as bend_K.
double laminar_K(double K1, double Re) {
    if (Re >= kReTurbulent) return 0.0;
    const double w = std::max(0.0, (Re - kReLaminar) / (kReTurbulent - kReLaminar));
    return (1 - w) * K1 / std::max(Re, 1e-6);
}
std::string bend_method(double Re, const std::string& what) {
    return (Re >= kReTurbulent ? "bend_rounded(" :
            Re > kReLaminar    ? "Hooper two_k/bend_rounded blend(" :
                                 "Hooper two_k laminar(") + what + ")";
}

// fluids.fittings.contraction_conical, Rennels method (fd + cone length given).
double contraction_conical_rennels(double Di1, double Di2, double l, double fd) {
    constexpr double kPi = 3.14159265358979323846;
    const double beta = Di2 / Di1;
    const double angle_rad = l != 0.0 ? 2.0 * std::atan((Di1 - Di2) / (2.0 * l)) : kPi;
    const double beta2 = beta * beta;
    const double beta4 = beta2 * beta2;
    const double beta5 = beta4 * beta;
    const double lbd = 1.0 + 0.622 * std::pow(angle_rad / kPi, 0.8) *
                                  (1.0 - 0.215 * beta2 - 0.785 * beta5);
    const double sin_half_angle = std::sin(0.5 * angle_rad);
    const double K_fr2 = fd * (1.0 - beta4) / (8.0 * sin_half_angle);
    const double K_conv2 =
        0.0696 * sin_half_angle * (1.0 - beta5) * lbd * lbd + (lbd - 1.0) * (lbd - 1.0);
    return K_fr2 + K_conv2;
}

// Evaluate one k_model override object; nullopt for an unknown kind (validated upstream).
// `key` names the params entry it came from: "k_model" keeps the historical method
// strings, the tee path keys (k_model_run / k_model_branch) label their method.
std::optional<std::pair<double, std::string>> k_model_K(const ojson& km, double d_in, double Re,
                                                         const std::string& key) {
    const std::string kind = km.value("kind", "");
    const std::string tag = key == "k_model" ? "" : " [" + key + "]";
    if (kind == "constant") return std::pair{km["K"].get<double>(), key + "(constant)"};
    if (kind == "two_k")
        return std::pair{km["K1"].get<double>() / std::max(Re, 1e-6) +
                             km["Kinf"].get<double>() * (1 + 1 / d_in),
                         "Hooper(two_k)" + tag};
    if (kind == "three_k")
        return std::pair{km["K1"].get<double>() / std::max(Re, 1e-6) +
                             km["Ki"].get<double>() * (1 + km["Kd"].get<double>() / std::pow(d_in, 0.3)),
                         "Darby(three_k)" + tag};
    if (kind == "cv")
        return std::pair{890.3 * std::pow(d_in, 4) / std::pow(km["Cv"].get<double>(), 2),
                         "Cv(US)" + tag};
    if (kind == "table") {
        const auto& points = km["points"];
        double K = points.front()["K"].get<double>();
        for (size_t i = 1; i < points.size(); ++i) {
            const double lo = points[i-1]["re"].get<double>();
            const double hi = points[i]["re"].get<double>();
            if (Re <= lo) break;
            const double t = std::clamp(std::log(Re / lo) / std::log(hi / lo), 0.0, 1.0);
            K = points[i-1]["K"].get<double>() +
                t * (points[i]["K"].get<double>() - points[i-1]["K"].get<double>());
            if (Re <= hi) break;
        }
        return std::pair{K, "table(log-Re," + km.value("source", "user") + ")" + tag};
    }
    return std::nullopt;
}

// K-factor for a fitting on a pipe of inner-dia d_m (m) at friction fd.
// Tees: `tee_path` forces the straight-through (kTeeRun) or branch (kTeeBranch) path;
// kTeeAuto derives it from attribution (branch_run == run_id) or, for legacy
// unattributed tees, from a reducing branch_nps. A tee's params.k_model_run /
// params.k_model_branch override that path; params.k_model overrides both.
// `leaving`: the flow leaves the owner pipe through the fitting (reducers only).
std::pair<double, std::string> fitting_K(const ojson& ft, double d_m, double fd,
                                         double Re, const std::string& run_id = "",
                                         int tee_path = kTeeAuto, bool leaving = true) {
    const std::string ftype = ft.value("type", std::string());
    const ojson params = ft.value("params", ojson::object());
    const auto getp = [&](const char* k) -> ojson {
        return params.is_object() ? params.value(k, ojson(nullptr)) : ojson(nullptr);
    };

    const double d_in = d_m / 0.0254;
    const double fT = 1.0 / std::pow(-2.0 * std::log10(0.0000457 / (3.7 * d_m)), 2);
    const auto km = getp("k_model");
    if (ftype == "tee") {
        const bool attributed = ft.value("run_id", ojson(nullptr)).is_string() &&
                                getp("branch_run").is_string() && getp("run_ids").is_array();
        bool branch = tee_path == kTeeBranch;
        if (tee_path == kTeeAuto) {
            if (attributed) {
                branch = params["branch_run"] == run_id;
            } else {
                const ojson branch_nps = getp("branch_nps");
                const ojson nps = ft.value("nps", ojson(nullptr));
                const double nps_v = py_truthy(nps) ? pyutil::to_double(nps) : 0.0;
                branch = !branch_nps.is_null() && pyutil::to_double(branch_nps) < nps_v;
            }
        }
        const char* path_key = branch ? "k_model_branch" : "k_model_run";
        const auto path_model = getp(path_key);
        if (path_model.is_object())
            if (auto k = k_model_K(path_model, d_in, Re, path_key)) return *k;
        if (km.is_object())
            if (auto k = k_model_K(km, d_in, Re, "k_model")) return *k;
        if (attributed || tee_path != kTeeAuto)
            return {(branch ? 60 : 20) * fT + laminar_K(branch ? 800 : 150, Re),
                    branch ? "Crane TP-410(tee_branch)" : "Crane TP-410(tee_run)"};
        return branch ? std::pair{kKTeeBranch, std::string("default(tee_branch)")}
                      : std::pair{kKTeeRun, std::string("default(tee_run)")};
    }
    if (km.is_object())
        if (auto k = k_model_K(km, d_in, Re, "k_model")) return *k;
    if (ftype == "valve") {
        const std::string type = params.value("valve_type", "gate");
        double factor = 8, K1 = 300;
        if (type == "globe") factor = 340, K1 = 1500;
        else if (type == "angle") factor = 150, K1 = 1000;
        else if (type == "ball") factor = 3;
        else if (type == "plug") factor = 18;
        else if (type == "butterfly") {
            const double nps = ft.value("nps", 2.0);
            factor = nps <= 8 ? 45 : nps < 16 ? 35 : 25;
            K1 = 800;
        } else if (type == "check_swing") factor = 100, K1 = 1500;
        else if (type == "check_lift") factor = 600, K1 = 2000;
        return {factor * fT + laminar_K(K1, Re),
                "Crane TP-410(" + type + (Re < kReTurbulent ? ") + Hooper K1/Re" : ")")};
    }
    if (ftype == "orifice") {
        const auto beta_value = getp("beta");
        const double beta = beta_value.is_number() ? beta_value.get<double>() :
                            params["bore_mm"].get<double>() / (d_m * 1000);
        constexpr double C = 0.61;
        const double ratio = std::sqrt(1 - std::pow(beta, 4) * (1 - C*C)) / (C * beta * beta);
        return {std::pow(ratio - 1, 2), "sharp-edged orifice (Rennels, C=0.61)"};
    }
    if (ftype == "elbow") {
        const ojson angj = getp("angle");
        // params.get("angle", 90) or 90 — the resolved value feeds both the
        // K formula and the method string.
        const ojson angle_v = py_truthy(angj) ? angj : ojson(90);
        const double angle = pyutil::to_double(angle_v);
        const ojson radj = getp("radius");
        const std::string radius =
            py_truthy(radj) ? radj.get<std::string>() : std::string("LR");
        std::string up = radius;
        std::transform(up.begin(), up.end(), up.begin(),
                       [](unsigned char c) { return std::toupper(c); });
        const auto radius_mm = getp("radius_mm");
        const double bd = radius_mm.is_number() ? radius_mm.get<double>() / (d_m * 1000) :
                                                up == "LR" ? 1.5 : 1.0;
        try {
            return {bend_K(d_m, angle, fd, bd, Re),
                    bend_method(Re, radius + "," + pyutil::py_str(angle_v) + "deg")};
        } catch (...) {
        }
    }
    if (ftype == "bend") {  // a swept path corner with no elbow fitting (build_network)
        const double angle = params["angle"].get<double>();
        const double rd = params["radius_mm"].get<double>() / (d_m * 1000.0);
        return {bend_K(d_m, angle, fd, rd, Re),
                bend_method(Re, "path corner," + fmt_g(angle, 4) + "deg,r/D=" + fmt_g(rd, 3))};
    }
    if (ftype == "reducer") {
        try {
            const std::string sched = ft.value("schedule", std::string("40"));
            const ojson nps = ft.value("nps", ojson(nullptr)), nps2 = ft.value("nps2", ojson(nullptr));
            const ojson p1 = nearest_pipe(nps, sched), p2 = nearest_pipe(nps2, sched);
            if (p1.value("ok", false) && p2.value("ok", false)) {
                const double id1 = p1["inner_dia"].get<double>() / 1000.0;
                const double id2 = p2["inner_dia"].get<double>() / 1000.0;
                const double big = std::max(id1, id2), small = std::min(id1, id2);
                if (big - small < 1e-6) return {0.0, "reducer(equal bores)"};
                const ojson dims = reducer_dims(nps, nps2);
                const bool listed = dims.value("length", ojson(nullptr)).is_number();
                // B16.9 reducers are about one large-end diameter long.
                const double L = listed ? dims["length"].get<double>() / 1000.0 : big;
                const bool owner_big = std::abs(d_m - big) < std::abs(d_m - small);
                const bool contraction = owner_big == leaving;
                double K;
                if (contraction) {
                    K = contraction_conical_rennels(big, small, L, fd);
                } else {
                    // Crane TP-410 gradual enlargement, K on the small bore.
                    const double beta2 = small * small / (big * big);
                    const double sin_half = std::sin(std::atan((big - small) / (2.0 * L)));
                    K = std::min(1.0, 2.6 * sin_half) * (1 - beta2) * (1 - beta2);
                }
                // Both K values are on the small-bore velocity; the link uses its own.
                return {K * std::pow(d_m / small, 4),
                        std::string(contraction ? "contraction_conical" : "Crane TP-410(enlargement)") +
                            (listed ? "" : " [length assumed]")};
            }
        } catch (...) {
        }
        return {kKReducer, "default(reducer)"};
    }
    if (ftype == "flange") return {kKFlange, "default(flange)"};
    if (ftype == "elbow") return {0.3, "default(elbow)"};  // fluids-absent fallback
    return {0.0, "default(none)"};
}

bool attributed_tee(const ojson& ft) {
    const ojson params = ft.value("params", ojson::object());
    return ft.value("type", std::string()) == "tee" && ft.value("run_id", ojson(nullptr)).is_string() &&
           params.value("run_ids", ojson(nullptr)).is_array() && params["run_ids"].size() == 2 &&
           params.value("branch_run", ojson(nullptr)).is_string();
}

// K of one fitting for flow in the link's own direction (forward) or against it. nullopt: a
// through leg feeding the tee. The straight-through loss belongs to each through leg that
// carries flow away from the tee, so it follows the flow and is never charged upstream.
std::optional<std::pair<double, std::string>> link_fitting_K(const Link& lk, const LinkFitting& lf,
                                                             double fd, double Re, bool forward) {
    if (attributed_tee(lf.ft) && lf.ft["params"]["branch_run"] != lk.id) {
        const bool away = lf.at == 0 ? lf.ft["params"]["run_ids"][1] == lk.id
                                     : (lf.at > 0) == forward;
        if (!away) return std::nullopt;
    }
    const bool leaving = lf.at > 0 ? !forward : forward;
    return fitting_K(lf.ft, lk.d_m, fd, Re, lk.id, kTeeAuto, leaving);
}

double Re_of(const Link& lk) {
    return lk.mu > 0 && lk.area > 0 ?
        std::abs(lk.flow) * lk.d_m * (lk.mass_flow ? 1.0 : lk.rho) / (lk.area * lk.mu) : 1e5;
}

void refresh_link_fittings(Link& lk) {
    lk.kfit = 0.0;
    lk.kbreak.clear();
    const double Re = Re_of(lk);
    for (const auto& lf : lk.fittings) {
        if (lf.coupled) continue;  // refresh_tees
        const auto k = link_fitting_K(lk, lf, lk.fd, Re, lk.flow >= 0);
        if (!k) continue;
        lk.kfit += k->first;
        ojson kb = ojson::object();
        kb["fitting"] = lf.ft.value("id", ojson(nullptr));
        kb["type"] = lf.ft.value("type", ojson(nullptr));
        kb["K"] = pyround(k->first, 4);
        kb["method"] = k->second;
        lk.kbreak.push_back(std::move(kb));
    }
}

// ── tees: loss from the flow split ───────────────────────────────────────────

// Loss coefficients of a 90-degree tee on the velocity of the leg that carries all the flow,
// at branch share y = Qb/Qc and branch/run diameter ratio beta. Crane TP-410 (2009) chapter 2
// with its published errata; checked against Crane examples 7-35 and 7-36.
double tee_dividing_branch(double y, double beta) {
    const double b2 = beta * beta;
    const double G = b2 <= 2.0 / 3 ? 1.0 : 1.0 + 0.3 * y * y;
    const double H = beta <= 2.0 / 3 ? 1.0 : 0.3;
    return G * (1 + H * (y / b2) * (y / b2));
}
double tee_dividing_run(double y, double beta) {
    const double M = beta * beta <= 0.4 ? 0.4 : y <= 0.5 ? 2 * (2 * y - 1) : 0.3 * (2 * y - 1);
    return M * y * y;
}
// Crane switches C from 0.9(1 - y) to 0.55 at y = 0.4, a 2 % step; it switches where they meet.
double tee_combining_branch(double y, double beta) {
    const double b2 = beta * beta;
    const double C = b2 <= 0.35 ? 1.0 : std::max(0.9 * (1 - y), 0.55);
    return C * (1 + (y / b2) * (y / b2) - 2 * (1 - y) * (1 - y));
}
double tee_combining_run(double y) { return 1.55 * y - y * y; }

// Total-pressure loss over density (m²/s²) from the tee to the far side of each leg, positive
// away from the tee, for volume flows q (m³/s, positive away from the tee, summing to zero).
// The leg carrying all the flow is the reference (0). `method` names the correlation.
std::array<double, 3> tee_split_loss(const std::array<double, 3>& q, const std::array<double, 3>& area,
                                     std::string* method) {
    int c = 0;
    for (int i = 1; i < 3; ++i)
        if (std::abs(q[i]) > std::abs(q[c])) c = i;
    std::array<double, 3> loss{};
    const double qc = std::abs(q[c]);
    if (qc <= 0) return loss;
    const bool dividing = q[c] < 0;
    const double vc = qc / area[c], half = 0.5 * vc * vc;
    const double sign = dividing ? 1.0 : -1.0;
    if (c == 2) {  // all of it in the branch: the two through legs are opposed
        for (int i = 0; i < 2; ++i) {
            const double v = std::abs(q[i]) / area[i];
            // Combining is the momentum balance along the branch, K = 1 + (v/vc)². Dividing has
            // no published source behind it here: 1 + 0.3 (v/vc)² is Idelchik's form as
            // remembered, chosen because it meets Crane's 1.3 at full flow. tee_warnings says so.
            loss[i] = sign * half * (1 + (dividing ? 0.3 : 1.0) * (v / vc) * (v / vc));
        }
        if (method) *method = dividing ? "estimate, no published source: tee(branch feeds both runs)" : "tee momentum(both runs to branch)";
        return loss;
    }
    const double y = std::abs(q[2]) / qc, beta = std::sqrt(area[2] / area[c]);
    loss[1 - c] = sign * half * (dividing ? tee_dividing_run(y, beta) : tee_combining_run(y));
    loss[2] = sign * half * (dividing ? tee_dividing_branch(y, beta) : tee_combining_branch(y, beta));
    if (method)
        *method = std::string("Crane TP-410 tee(") + (dividing ? "dividing" : "combining") +
                  ", branch share " + fmt_f(y, 2) + ")";
    return loss;
}

// tee_split_loss made continuous where the smallest leg reverses: within 10 % of the total flow
// the losses are interpolated between the two flow patterns on either side.
std::array<double, 3> tee_loss(const std::array<double, 3>& q, const std::array<double, 3>& area,
                               std::string* method) {
    constexpr double kBand = 0.1;
    int c = 0, m = 0;
    for (int i = 1; i < 3; ++i) {
        if (std::abs(q[i]) > std::abs(q[c])) c = i;
        if (std::abs(q[i]) < std::abs(q[m])) m = i;
    }
    const double qc = std::abs(q[c]);
    auto loss = tee_split_loss(q, area, method);
    if (qc <= 0 || c == m || std::abs(q[m]) >= kBand * qc) return loss;
    const int o = 3 - c - m;
    // At a zero-flow leg the leg that carries all the flow is ambiguous; each side takes its own.
    const auto at = [&](double share) {
        std::array<double, 3> s{};
        s[m] = share * qc;
        s[c] = q[c] - (share * qc * q[c] > 0 ? share * qc : 0.0);
        s[o] = -s[c] - s[m];
        return tee_split_loss(s, area, nullptr);
    };
    const auto lo = at(-kBand), hi = at(kBand);
    // Each pattern is relative to its own full-flow leg. Keeping that, rather than moving both to
    // leg c, leaves no step in the node's head when the two large legs trade places.
    const double w = (q[m] / qc + kBand) / (2 * kBand);
    for (int i = 0; i < 3; ++i) loss[i] = (1 - w) * lo[i] + w * hi[i];
    return loss;
}

// Put every split tee's loss on its legs for the current flows. density(link) turns the link's
// flow into volume flow; scale(link) turns m²/s² into the solver's potential.
template <class Density, class Scale>
void refresh_tees(NetCtx& ctx, Density&& density, Scale&& scale) {
    for (auto& lk : ctx.links) lk.tee_dh = 0.0;
    for (auto& t : ctx.tees) {
        std::array<double, 3> q{}, area{};
        for (int i = 0; i < 3; ++i) {
            const Link& lk = ctx.links[t.link[i]];
            q[i] = t.end[i] * lk.flow / density(lk);
            area[i] = lk.area;
        }
        // Mid-iteration flows need not balance: spread the difference over the legs.
        const double sum = q[0] + q[1] + q[2];
        for (double& v : q) v -= sum / 3;
        t.loss = tee_loss(q, area, &t.method);
        for (int i = 0; i < 3; ++i) {
            Link& lk = ctx.links[t.link[i]];
            lk.tee_dh += t.end[i] * scale(lk) * t.loss[i];
        }
    }
}

// Report each solved tee's losses relative to the leg that carries the most flow, as handbooks
// do, moving the tee node's potential to match. The flows and the leg-to-leg losses stay.
template <class Scale>
void reference_tees(NetCtx& ctx, std::vector<double>& u, Scale&& scale) {
    for (auto& t : ctx.tees) {
        int c = 0;
        for (int i = 1; i < 3; ++i)
            if (std::abs(ctx.links[t.link[i]].flow) > std::abs(ctx.links[t.link[c]].flow)) c = i;
        const double shift = t.loss[c];
        if (shift == 0.0) continue;
        const Link& main = ctx.links[t.link[c]];
        u[t.end[c] > 0 ? main.a : main.b] -= scale(main) * shift;
        for (int i = 0; i < 3; ++i) {
            Link& lk = ctx.links[t.link[i]];
            lk.tee_dh -= t.end[i] * scale(lk) * shift;
            t.loss[i] -= shift;
        }
    }
}

// Break the tee losses out per link, each on the link's own velocity.
void add_tee_breakdown(NetCtx& ctx, const std::function<double(const Link&)>& density) {
    for (const auto& t : ctx.tees)
        for (int i = 0; i < 3; ++i) {
            Link& lk = ctx.links[t.link[i]];
            const double v = t.end[i] * lk.flow / density(lk) / lk.area, dyn = 0.5 * v * v;
            if (t.loss[i] == 0.0 || dyn < 1e-14) continue;
            ojson kb = ojson::object();
            kb["fitting"] = t.id;
            kb["type"] = "tee";
            kb["K"] = pyround((v >= 0 ? t.loss[i] : -t.loss[i]) / dyn, 6);
            kb["method"] = t.method;
            lk.kbreak.push_back(std::move(kb));
        }
}

// White's handbook K for flow turning through the branch of a small threaded tee, the highest
// published value found (Robinson, OSTI 5354448, table 4, 1 in; Crane gives 1.38 there).
constexpr double kTeeBranchWorst = 1.8;

// Say where a tee's loss is not a published split-dependent one, and how far off it may be.
// Call with the solved flows; density(link) as in refresh_tees; rho 0 takes it from there too.
void tee_warnings(NetCtx& ctx, const std::function<double(const Link&)>& density, double rho) {
    const auto kpa = [&](double loss, const Link& lk) {
        const double at = rho > 0 ? rho : density(lk);
        return fmt_g(at * loss / 1000.0, 2);
    };
    for (const auto& t : ctx.tees) {
        const Link& branch = ctx.links[t.link[2]];
        const double vb = branch.flow / density(branch) / branch.area;
        double worst = 0.0;
        for (int i = 0; i < 2; ++i) worst = std::max(worst, kTeeBranchWorst * 0.5 * vb * vb - t.loss[i]);
        if (t.end[2] * branch.flow >= 0 || t.end[0] * ctx.links[t.link[0]].flow <= 0 ||
            t.end[1] * ctx.links[t.link[1]].flow <= 0 || worst <= 0)
            continue;
        ctx.warnings.push_back("tee " + t.id + ": its branch feeds both runs; that loss is an "
                               "estimate (K 1.0 to 1.3) with no published source, and a threaded tee "
                               "may lose up to " + kpa(worst, branch) + " kPa more");
    }
    for (const auto& t : ctx.fixed_tees) {
        std::array<double, 3> q{}, area{}, plain{};
        double sum = 0.0;
        for (int i = 0; i < 3; ++i) {
            const Link& lk = ctx.links[t.link[i]];
            q[i] = t.end[i] * lk.flow / density(lk);
            area[i] = lk.area;
            sum += q[i];
            for (const auto& kb : lk.kbreak)
                if (pyutil::py_str(kb["fitting"]) == t.id)
                    plain[i] = kb["K"].get<double>() * 0.5 * q[i] * std::abs(q[i]) / (area[i] * area[i]);
        }
        // The fourth flow has no place in a tee correlation: let it ride with each leg in turn and
        // take the largest difference in the loss from one leg to another.
        double worst = 0.0;
        for (int j = 0; j < 3; ++j) {
            auto three = q;
            three[j] -= sum;
            const auto split = tee_loss(three, area, nullptr);
            for (int i = 0; i < 3; ++i)
                worst = std::max(worst, std::abs((split[i] - split[(i + 1) % 3]) -
                                                 (plain[i] - plain[(i + 1) % 3])));
        }
        ctx.warnings.push_back("tee " + t.id + " sits where flow enters, leaves or is held by a boundary, "
                               "or where another pipe joins; no published tee loss covers that, so each "
                               "leg takes Crane's fixed K, which may be off by about " +
                               kpa(worst, ctx.links[t.link[0]]) +
                               " kPa at these flows. Put the boundary at the end of a short run of its "
                               "own, away from the tee, for a loss that follows the flow split");
    }
}

// From here on the split tees' losses come from refresh_tees, not from a plain K on each leg.
void split_tees(NetCtx& ctx) {
    for (const auto& t : ctx.tees)
        for (int li : t.link)
            for (auto& lf : ctx.links[li].fittings)
                if (attributed_tee(lf.ft) && pyutil::py_str(lf.ft.value("id", ojson(nullptr))) == t.id)
                    lf.coupled = true;
}

// Find the tees whose three legs end at one node. A tee with its own k_model keeps the plain
// per-leg K the caller gave, and so does one at a boundary node.
void collect_tees(NetCtx& ctx) {
    std::map<std::string, std::array<std::pair<int, int>, 3>> found;
    std::map<std::string, std::vector<LinkFitting*>> uses;
    for (int li = 0; li < static_cast<int>(ctx.links.size()); ++li)
        for (auto& lf : ctx.links[li].fittings) {
            if (!attributed_tee(lf.ft) || lf.at == 0) continue;
            const ojson& p = lf.ft["params"];
            if (p.contains("k_model") || p.contains("k_model_run") || p.contains("k_model_branch"))
                continue;
            const std::string& id = ctx.links[li].id;
            const int leg = p["branch_run"] == id ? 2 : p["run_ids"][0] == id ? 0 : 1;
            const std::string key = pyutil::py_str(lf.ft.value("id", ojson(nullptr)));
            found[key][leg] = {li, lf.at};
            uses[key].push_back(&lf);
        }
    for (auto& [key, legs] : found) {
        if (uses[key].size() != 3) continue;
        Tee t;
        t.id = key;
        std::array<int, 3> node{};
        for (int i = 0; i < 3; ++i) {
            t.link[i] = legs[i].first;
            t.end[i] = legs[i].second;
            const Link& lk = ctx.links[t.link[i]];
            node[i] = t.end[i] > 0 ? lk.a : lk.b;
        }
        if (t.end[0] == 0 || t.end[1] == 0 || t.end[2] == 0 || node[0] != node[1] ||
            node[0] != node[2] ||
            std::count_if(ctx.links.begin(), ctx.links.end(), [&](const Link& lk) {
                return lk.a == node[0] || lk.b == node[0];
            }) != 3 ||
            ctx.nodes[node[0]].demand != 0.0 || ctx.nodes[node[0]].fixed) {
            ctx.fixed_tees.push_back(std::move(t));
            continue;
        }
        ctx.tees.push_back(std::move(t));
    }
}

LinkFitting swept_bend(double angle_deg, double radius_mm, int at) {
    return {ojson{{"id", nullptr}, {"type", "bend"},
                  {"params", {{"angle", angle_deg}, {"radius_mm", radius_mm}}}}, at};
}

Vec3 toward(const Vec3& from, const Vec3& to) {
    const double d = dist3(from, to);
    if (d <= 0) return {};
    return {(to[0] - from[0]) / d, (to[1] - from[1]) / d, (to[2] - from[2]) / d};
}

// Two pipes that meet at an angle with no elbow fitting still turn the flow. Only at a joint
// with no boundary flow of its own; call once the boundary is on the nodes.
void add_joint_bends(NetCtx& ctx) {
    for (const auto& nd : ctx.nodes) {
        if (nd.fixed || nd.demand != 0.0 || nd.fitted) continue;
        std::vector<std::pair<Link*, int>> ends;
        for (auto& lk : ctx.links) {
            if (lk.a == nd.idx) ends.emplace_back(&lk, 1);
            if (lk.b == nd.idx) ends.emplace_back(&lk, -1);
        }
        if (ends.size() != 2) continue;
        const auto dir = [](const std::pair<Link*, int>& e) {
            return e.second > 0 ? e.first->dir_a : e.first->dir_b;
        };
        const Vec3 u = dir(ends[0]), w = dir(ends[1]);
        const double turn =
            180.0 - std::acos(std::clamp(u[0] * w[0] + u[1] * w[1] + u[2] * w[2], -1.0, 1.0)) *
                        180.0 / M_PI;
        if (turn < 0.5 || turn > 179.5) continue;
        Link& lk = *ends[1].first;
        lk.fittings.push_back(swept_bend(turn, lk.bend_r_mm, ends[1].second));
        refresh_link_fittings(lk);
    }
}

NetCtx build_network(const ojson& doc, const ojson& fluid, double tol) {
    NetCtx ctx;
    ojson runs_all = doc.value("runs", ojson::array());
    ojson runs = ojson::array();
    for (const auto& r : runs_all)
        if (!r.value("suppressed", false)) runs.push_back(r);
    if (runs.empty()) {
        ctx.err = jerr("no (unsuppressed) pipe runs to solve",
                       "add at least one run to the piping document");
        return ctx;
    }

    std::map<int, std::pair<int, int>> run_ep;
    snap_nodes(runs, tol, ctx, run_ep);
    const ojson doc_material = doc.value("material", ojson(nullptr));

    for (int ri = 0; ri < static_cast<int>(runs.size()); ++ri) {
        const ojson& run = runs[ri];
        Link lk;
        lk.id = run.value("id", "r" + std::to_string(ri));
        lk.a = run_ep[ri].first;
        lk.b = run_ep[ri].second;
        lk.length_m = polyline_length_mm(run["path"]) / 1000.0;
        if (!std::isfinite(lk.length_m)) {
            ctx.err = jerr(lk.id + ": run length calculation overflowed",
                           "use finite coordinates with physically meaningful magnitudes");
            return ctx;
        }
        const ojson bore_override = run.value("bore_mm", ojson(nullptr));
        double od_mm = 0.0;
        if (py_truthy(bore_override)) {
            // Explicit inner diameter (mm) — externally-supplied networks (e.g.
            // the hydraulic→piping handoff) bypass the schedule lookup.
            lk.d_m = pyutil::to_double(bore_override) / 1000.0;
            od_mm = lk.d_m * 1000.0;
        } else {
            const ojson spec = nearest_pipe(run.value("nps", ojson(nullptr)),
                                            run.value("schedule", std::string("40")));
            if (!spec.value("ok", false)) {
                ctx.err = jerr(
                    lk.id + ": pipe size/schedule has no catalog dimensions",
                    spec.value("reason", std::string()) +
                        "; supply a valid catalog NPS/schedule or explicit bore_mm");
                return ctx;
            } else {
                lk.d_m = spec["inner_dia"].get<double>() / 1000.0;
                od_mm = spec["outer_dia"].get<double>();
            }
        }
        const ojson br = run.value("bend_radius", ojson(nullptr));
        lk.bend_r_mm = br.is_number() && br.get<double>() > 0 ? br.get<double>() : 1.5 * od_mm;
        lk.area = M_PI * lk.d_m * lk.d_m / 4.0;
        if (!std::isfinite(lk.d_m) || lk.d_m <= 0 ||
            !std::isfinite(lk.area) || lk.area <= 0) {
            ctx.err = jerr(lk.id + ": pipe bore/area calculation is invalid",
                           "use a finite positive bore_mm or supported catalog size");
            return ctx;
        }
        const ojson mat = run.value("material", ojson(nullptr));
        const ojson mat_eff = py_truthy(mat) ? mat : doc_material;
        const ojson rough = run.value("roughness_mm", ojson(nullptr));
        lk.eps = rough.is_number() ? rough.get<double>() / 1000.0
                                   : roughness_for(mat_eff.is_string() ? mat_eff.get<std::string>() : "");
        // fluid props on the link so link_flow can pick the regime-consistent
        // (laminar vs square-law) local head-flow relation
        lk.mu = fluid.is_object() && py_truthy(fluid.value("mu", ojson(nullptr)))
                    ? pyutil::to_double(fluid["mu"])
                    : 0.0;
        lk.rho = fluid.is_object() && py_truthy(fluid.value("rho", ojson(nullptr)))
                     ? pyutil::to_double(fluid["rho"])
                     : 0.0;
        lk.mass_flow = fluid.value("phase", std::string()) == "gas";
        if (lk.length_m <= 0) {
            ctx.warnings.push_back(lk.id + ": zero-length run skipped");
            continue;
        }
        const ojson& path = run["path"];
        lk.dir_a = toward(to_vec3(path[0]), to_vec3(path[1]));
        lk.dir_b = toward(to_vec3(path[path.size() - 1]), to_vec3(path[path.size() - 2]));
        double along = 0.0;
        for (size_t k = 0; k < path.size(); ++k) {
            const Vec3 here = to_vec3(path[k]);
            if (k > 0) along += dist3(to_vec3(path[k - 1]), here) / 1000.0;
            lk.profile.emplace_back(along / lk.length_m, here[2] / 1000.0);
        }
        ctx.links.push_back(std::move(lk));
    }

    if (ctx.links.empty()) {
        ctx.err = jerr("no solvable links (all runs zero-length or unresolved)",
                       "check run paths and nps/schedule");
        return ctx;
    }

    // Attach fittings to the run(s) they lie on (K-factor loss elements).
    std::vector<const ojson*> nonzero_runs;
    for (const auto& r : runs)
        if (polyline_length_mm(r["path"]) > 0) nonzero_runs.push_back(&r);
    std::vector<Vec3> elbows;
    for (ojson ft : doc.value("fittings", ojson::array())) {
        if (!fitting_active(doc, ft, tol)) continue;
        const Vec3 origin = to_vec3(ft.value("origin", ojson::array({0.0, 0.0, 0.0})));
        const std::string type = ft.value("type", std::string());
        const std::string fid = pyutil::py_str(ft.value("id", ojson(nullptr)));
        if (type == "elbow" || type == "tee")
            for (auto& nd : ctx.nodes)
                if (dist3(nd.xyz, origin) <= tol) nd.fitted = true;
        if (type == "elbow") {
            elbows.push_back(origin);
            const double turn = turn_angle_deg(doc, ft["origin"], tol);
            ojson params = ft.value("params", ojson::object());
            const ojson stored = params.value("angle", ojson(nullptr));
            const double angle = py_truthy(stored) ? pyutil::to_double(stored) : 90.0;
            if (turn > 0.5 && turn < 179.5 && std::abs(angle - turn) > 0.5) {
                params["angle"] = pyround(turn, 4);
                ft["params"] = params;
                ctx.warnings.push_back("fitting " + fid + ": angle " + fmt_g(angle, 4) +
                                       " deg does not match the " + fmt_g(turn, 4) +
                                       " deg turn of the pipe; the pipe's angle was used");
            }
        }
        bool placed = false;
        const auto owner = ft.value("run_id", ojson(nullptr));
        const bool tee = attributed_tee(ft);
        for (size_t i = 0; i < ctx.links.size() && i < nonzero_runs.size(); ++i) {
            Link& lk = ctx.links[i];
            const auto& ids = tee ? ft["params"]["run_ids"] : owner;
            const bool owns = tee ? ft["params"]["branch_run"] == lk.id || ids[0] == lk.id ||
                                        ids[1] == lk.id :
                owner.is_string() ? owner == lk.id :
                point_on_polyline(origin, (*nonzero_runs[i])["path"], tol);
            if (owns) {
                const int at = dist3(ctx.nodes[lk.a].xyz, origin) <= tol ? 1 :
                               dist3(ctx.nodes[lk.b].xyz, origin) <= tol ? -1 : 0;
                lk.fittings.push_back({ft, at});
                placed = true;
                const std::string valve = type == "valve"
                    ? pyutil::py_str(ft["params"].value("valve_type", ojson("gate"))) : "";
                if (valve == "check_swing" || valve == "check_lift") {
                    const ojson way = ft["params"].value("flow_direction", ojson(nullptr));
                    if (way.is_null()) {
                        ctx.warnings.push_back(
                            "check valve " + fid + " has no params.flow_direction ('a_to_b' or "
                            "'b_to_a' along run " + lk.id + "), so it is only a loss here and "
                            "does not stop reverse flow");
                    } else {
                        const int dir = way == "b_to_a" ? -1 : 1;
                        if (lk.check != 0 && lk.check != dir) {
                            ctx.err = jerr("run " + lk.id + " has check valves facing each other");
                            return ctx;
                        }
                        lk.check = dir;
                    }
                }
                if (!tee) break;
            }
        }
        if (!placed) {
            ctx.warnings.push_back("fitting " + fid + " at " +
                                   py_repr(ft.value("origin", ojson(nullptr))) +
                                   " not on any run — K ignored");
        }
    }
    // A path corner with no elbow fitting is still a swept bend in the bore (as
    // services/piping/threed.py and cfd_handoff.py sweep it) and turns the flow.
    for (size_t i = 0; i < ctx.links.size() && i < nonzero_runs.size(); ++i) {
        const ojson& path = (*nonzero_runs[i])["path"];
        for (size_t k = 1; k + 1 < path.size(); ++k) {
            const Vec3 at = to_vec3(path[k]);
            const Vec3 u = toward(to_vec3(path[k - 1]), at), w = toward(at, to_vec3(path[k + 1]));
            const double cosang = u[0] * w[0] + u[1] * w[1] + u[2] * w[2];
            if (dist3(u, {}) <= 0 || dist3(w, {}) <= 0) continue;
            const double turn = std::acos(std::clamp(cosang, -1.0, 1.0)) * 180.0 / M_PI;
            if (turn < 0.5 || std::any_of(elbows.begin(), elbows.end(), [&](const Vec3& e) {
                    return dist3(e, at) <= tol; }))
                continue;
            ctx.links[i].fittings.push_back(swept_bend(turn, ctx.links[i].bend_r_mm, 0));
        }
    }
    for (const auto& w : joint_warnings(doc, tol)) ctx.warnings.push_back(w);
    for (auto& lk : ctx.links) refresh_link_fittings(lk);

    ctx.ok = true;
    return ctx;
}

// ── boundary-condition resolution ────────────────────────────────────────────

// Resolve a BC node reference: {"node": "n0"} / {"at": [x,y,z]} (nearest
// within tol) / {"run": "r1", "end": "start"|"end"}. -1 = unresolved.
int resolve_node(const ojson& ref, const NetCtx& ctx, double tol) {
    if (ref.is_object() && ref.contains("node")) {
        const std::string want = ref["node"].is_string() ? ref["node"].get<std::string>() : "";
        for (const auto& nd : ctx.nodes)
            if (nd.id == want) return nd.idx;
        return -1;
    }
    if (ref.is_object() && ref.contains("at")) {
        const Vec3 at = to_vec3(ref["at"]);
        int best = -1;
        double bd = tol;
        for (const auto& nd : ctx.nodes) {
            const double d = dist3(nd.xyz, at);
            if (d <= bd) {
                best = nd.idx;
                bd = d;
            }
        }
        return best;
    }
    if (ref.is_object() && ref.contains("run")) {
        const std::string want = ref["run"].is_string() ? ref["run"].get<std::string>() : "";
        for (const auto& lk : ctx.links)
            if (lk.id == want)
                return ref.value("end", std::string("start")) == "start" ? lk.a : lk.b;
        return -1;
    }
    return -1;
}

bool finite_number(const ojson& value) {
    return value.is_number() && !value.is_boolean() &&
           std::isfinite(value.get<double>());
}

ojson boundary_list(const ojson& boundary) {
    if (boundary.is_array()) return boundary;
    if (boundary.is_object() && boundary.value("nodes", ojson(nullptr)).is_array())
        return boundary["nodes"];
    return nullptr;
}

ojson validate_boundary_ref(const ojson& bc) {
    if (!bc.is_object()) return jerr("each boundary condition must be an object");
    const int refs = static_cast<int>(bc.contains("node")) +
                     static_cast<int>(bc.contains("at")) +
                     static_cast<int>(bc.contains("run"));
    if (refs != 1) {
        return jerr("each boundary condition must use exactly one node reference",
                    "use one of 'node', 'at', or 'run'+'end'");
    }
    if (bc.contains("node") &&
        (!bc["node"].is_string() || bc["node"].get<std::string>().empty()))
        return jerr("boundary node must be a non-empty string");
    if (bc.contains("at")) {
        const ojson at = bc["at"];
        if (!at.is_array() || at.size() != 3)
            return jerr("boundary at must be a finite [x,y,z] point in mm");
        for (const auto& coordinate : at)
            if (!finite_number(coordinate))
                return jerr("boundary at must be a finite [x,y,z] point in mm");
    }
    if (bc.contains("run")) {
        if (!bc["run"].is_string() || bc["run"].get<std::string>().empty())
            return jerr("boundary run must be a non-empty string");
        const std::string end = bc.value("end", std::string("start"));
        if (end != "start" && end != "end")
            return jerr("boundary run end must be 'start' or 'end'");
    }
    return nullptr;
}

ojson apply_boundary(NetCtx& ctx, const ojson& boundary, double tol, double rho) {
    const ojson bcs = boundary_list(boundary);
    if (!bcs.is_array() || bcs.empty())
        return jerr("boundary conditions must be a non-empty list");
    int n_fixed = 0;
    std::map<int, std::string> assigned;
    for (const auto& bc : bcs) {
        if (ojson err = validate_boundary_ref(bc); !err.is_null()) return err;
        const int conditions = static_cast<int>(bc.contains("head")) +
                               static_cast<int>(bc.contains("pressure")) +
                               static_cast<int>(bc.contains("demand")) +
                               static_cast<int>(bc.contains("demand_lps"));
        if (conditions != 1) {
            return jerr(
                "each liquid boundary condition must specify exactly one value",
                "use one of head, pressure, demand, or demand_lps");
        }
        const char* key = bc.contains("head")       ? "head"
                          : bc.contains("pressure") ? "pressure"
                          : bc.contains("demand")   ? "demand"
                                                   : "demand_lps";
        if (!finite_number(bc[key]))
            return jerr(std::string("boundary ") + key + " must be finite");
        if (std::string(key) == "pressure" &&
            bc[key].get<double>() <= -P_ATM / 1000.0) {
            return jerr("boundary gauge pressure implies non-positive absolute pressure");
        }

        const int idx = resolve_node(bc, ctx, tol);
        if (idx < 0) {
            return jerr("boundary reference " + py_repr(bc) + " did not resolve to a node",
                        "use {'node':'n0'} / {'at':[x,y,z]} / {'run':'r1','end':'start'}");
        }
        Node& nd = ctx.nodes[idx];
        const bool fixed = std::string(key) == "head" || std::string(key) == "pressure";
        auto prior = assigned.find(idx);
        if (prior != assigned.end() &&
            (fixed || prior->second == "fixed")) {
            return jerr("node " + nd.id +
                        " has conflicting or duplicate fixed/demand boundary conditions");
        }
        if (fixed) {
            assigned[idx] = "fixed";
            const double z = nd.xyz[2] / 1000.0;
            nd.fixed = true;
            nd.head = std::string(key) == "head"
                          ? bc[key].get<double>()
                          : z + bc[key].get<double>() * 1000.0 / (rho * kG);
            const double pressure_pa = rho * kG * (nd.head - z);
            if (!std::isfinite(nd.head) || !std::isfinite(pressure_pa)) {
                return jerr("liquid boundary pressure/head conversion overflowed");
            }
            ++n_fixed;
        } else {
            assigned[idx] = "demand";
            nd.demand += std::string(key) == "demand"
                             ? bc[key].get<double>() / 3600.0
                             : bc[key].get<double>() / 1000.0;
        }
    }
    if (n_fixed == 0) {
        return jerr("network under-constrained: no fixed-head/pressure node",
                    "give at least one boundary with 'pressure' (kPa) or 'head' (m)");
    }
    return nullptr;
}

ojson validate_anchored_components(const NetCtx& ctx,
                                   const std::string& pressure_kind) {
    std::vector<std::vector<int>> adjacent(ctx.nodes.size());
    for (const auto& lk : ctx.links) {
        adjacent[lk.a].push_back(lk.b);
        adjacent[lk.b].push_back(lk.a);
    }
    std::vector<bool> seen(ctx.nodes.size(), false);
    for (const auto& start : ctx.nodes) {
        if (seen[start.idx]) continue;
        std::vector<int> stack{start.idx};
        seen[start.idx] = true;
        bool anchored = false;
        for (size_t cursor = 0; cursor < stack.size(); ++cursor) {
            const int node = stack[cursor];
            anchored = anchored || ctx.nodes[node].fixed;
            for (int next : adjacent[node]) {
                if (!seen[next]) {
                    seen[next] = true;
                    stack.push_back(next);
                }
            }
        }
        if (!anchored) {
            return jerr("disconnected network component at " + start.id +
                            " has no fixed-" + pressure_kind + " boundary",
                        "each connected component must contain a fixed pressure/head node");
        }
    }
    return nullptr;
}

// ── pump curves ───────────────────────────────────────────────────────────────

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::vector<std::string> split_csv_line(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (c == ',') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

std::string lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

// Python float(): trims whitespace; accepts inf/nan like strtod.
bool py_float_parse(const std::string& s, double& out) {
    const std::string t = trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    out = std::strtod(t.c_str(), &end);
    return end != t.c_str() && *end == '\0';
}

}  // namespace

// os.path.isfile(src) raises TypeError for a non-path input; the oracle wraps
// that as "cannot read pump curve: <exc>". Mirror it for non-string sources.
ojson load_pump_curve_json(const ojson& src, double speed_ratio,
                           const std::string& flow_col, const std::string& head_col) {
    if (src.is_string()) return load_pump_curve(src.get<std::string>(), speed_ratio,
                                                flow_col, head_col);
    const char* kind = src.is_object()   ? "dict"
                       : src.is_array()  ? "list"
                       : src.is_number() ? "float"
                                         : "NoneType";
    return pyutil::jerr("cannot read pump curve: stat: path should be string, bytes, "
                        "os.PathLike or integer, not " +
                        std::string(kind));
}

ojson load_pump_curve(const std::string& csv_source, double speed_ratio,
                      const std::string& flow_col, const std::string& head_col) {
    if (!std::isfinite(speed_ratio) || speed_ratio <= 0) {
        return jerr("pump curve speed_ratio must be finite and > 0");
    }
    // Inline CSV must be classified before any path lookup, including in cells.
    std::string text;
    if (csv_source.find_first_of(",\r\n") == std::string::npos) {
        try {
            const std::string path = doc::native_policy::resolve_reference(csv_source);
            std::ifstream fh(path);
            if (fh.good()) {
                std::ostringstream ss;
                ss << fh.rdbuf();
                text = ss.str();
            } else {
                text = csv_source;
            }
        } catch (const std::exception& exc) {
            return jerr("cannot read pump curve: " + std::string(exc.what()));
        }
    } else {
        text = csv_source;
    }

    std::vector<std::string> lines;
    {
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    if (lines.empty() || lines[0].empty()) {
        return jerr("pump curve CSV is empty",
                    "need a header row with flow,head columns");
    }
    const std::vector<std::string> fieldnames = split_csv_line(lines[0]);
    std::map<std::string, std::string> fmap;
    for (const auto& c : fieldnames) fmap[lower_str(trim(c))] = c;
    auto find_col = [&](const std::string& want) -> std::string {
        auto it = fmap.find(lower_str(want));
        return it != fmap.end() ? it->second : "";
    };
    std::string fk = find_col(flow_col);
    if (fk.empty()) fk = find_col("q");
    if (fk.empty()) fk = find_col("flow_m3h");
    std::string hk = find_col(head_col);
    if (hk.empty()) hk = find_col("h");
    if (hk.empty()) hk = find_col("head_m");
    if (fk.empty() || hk.empty()) {
        ojson cols = ojson::array();
        for (const auto& c : fieldnames) cols.push_back(c);
        return jerr("pump curve needs '" + flow_col + "' and '" + head_col + "' columns",
                    "found columns: " + py_repr(cols));
    }

    const double r = speed_ratio;
    std::vector<std::array<double, 2>> pts;
    for (size_t li = 1; li < lines.size(); ++li) {
        if (trim(lines[li]).empty()) continue;
        const auto cells = split_csv_line(lines[li]);
        std::string qstr, hstr;
        bool have_q = false, have_h = false;
        for (size_t i = 0; i < fieldnames.size() && i < cells.size(); ++i) {
            if (fieldnames[i] == fk) {
                qstr = cells[i];
                have_q = true;
            }
            if (fieldnames[i] == hk) {
                hstr = cells[i];
                have_h = true;
            }
        }
        double q = 0.0, h = 0.0;
        if (!have_q || !have_h || !py_float_parse(qstr, q) ||
            !py_float_parse(hstr, h) || !std::isfinite(q) ||
            !std::isfinite(h)) {
            return jerr("pump curve row " + std::to_string(li + 1) +
                            " has missing, non-numeric, or non-finite data",
                        "every non-empty row must provide finite flow/head values");
        }
        if (q < 0 || h < 0) {
            return jerr("pump curve flow/head values must be >= 0");
        }
        const double scaled_q = q * r;
        const double scaled_h = h * r * r;
        if (!std::isfinite(scaled_q) || !std::isfinite(scaled_h))
            return jerr("pump curve affinity scaling overflowed");
        pts.push_back({scaled_q, scaled_h});
    }
    if (pts.size() < 2) {
        return jerr("pump curve needs >= 2 valid points", "check numeric flow/head cells");
    }
    std::stable_sort(pts.begin(), pts.end(),
                     [](const auto& a, const auto& b) { return a[0] < b[0]; });
    const bool npshr = lower_str(head_col).find("npshr") != std::string::npos;
    for (size_t i = 1; i < pts.size(); ++i) {
        if (!(pts[i][0] > pts[i - 1][0])) {
            return jerr("pump curve flow values must be strictly increasing and unique");
        }
        if ((!npshr && pts[i][1] > pts[i - 1][1]) ||
            (npshr && pts[i][1] < pts[i - 1][1])) {
            return jerr(npshr
                            ? "NPSHr curve must be non-decreasing with flow"
                            : "pump head curve must be non-increasing with flow");
        }
    }
    ojson points = ojson::array();
    for (const auto& p : pts) points.push_back(ojson::array({p[0], p[1]}));
    ojson out = ojson::object();
    out["ok"] = true;
    out["points"] = std::move(points);
    out["shutoff_head"] = pts[0][1];
    out["max_flow"] = pts.back()[0];
    out["speed_ratio"] = r;
    return out;
}

namespace {
ojson validate_curve_object(const ojson& curve, bool npshr = false) {
    const ojson pts = curve.value("points", ojson(nullptr));
    if (!curve.is_object() || !curve.value("ok", false) ||
        !pts.is_array() || pts.size() < 2) {
        return jerr("pump curve object must contain >= 2 points");
    }
    double prior_q = -1.0;
    double prior_y = 0.0;
    for (size_t i = 0; i < pts.size(); ++i) {
        const ojson point = pts[i];
        if (!point.is_array() || point.size() != 2 ||
            !finite_number(point[0]) || !finite_number(point[1]) ||
            point[0].get<double>() < 0 || point[1].get<double>() < 0) {
            return jerr("pump curve points must be finite non-negative [flow, value] pairs");
        }
        const double q = point[0].get<double>();
        const double y = point[1].get<double>();
        if (i > 0 && (!(q > prior_q) ||
                      (!npshr && y > prior_y) ||
                      (npshr && y < prior_y))) {
            return jerr(npshr
                            ? "NPSHr curve needs strictly increasing flow and "
                              "non-decreasing NPSHr"
                            : "pump curve needs strictly increasing flow and "
                              "non-increasing head");
        }
        prior_q = q;
        prior_y = y;
    }
    const ojson speed = curve.value("speed_ratio", ojson(1.0));
    if (!finite_number(speed) || speed.get<double>() <= 0)
        return jerr("pump curve speed_ratio must be finite and > 0");
    return nullptr;
}


// The curve at `speed` times the speed the CSV was measured at (affinity laws Q~n, H~n²).
// A loaded curve remembers the ratio it already carries, so it is never scaled twice.
ojson curve_at_speed(ojson curve, double speed) {
    const double r = speed / curve.value("speed_ratio", 1.0);
    if (r != 1.0)
        for (auto& p : curve["points"]) {
            p[0] = p[0].get<double>() * r;
            p[1] = p[1].get<double>() * r * r;
        }
    curve["speed_ratio"] = speed;
    curve["shutoff_head"] = curve["points"][0][1];
    curve["max_flow"] = curve["points"].back()[0];
    return curve;
}

// Above this kinematic viscosity (m²/s) a centrifugal pump no longer follows its water curve.
constexpr double kPumpWaterNu = 1e-5;

// The curve on a liquid of kinematic viscosity nu (m²/s) from the curve on water, by the
// Hydraulic Institute method (ANSI/HI 9.6.7): B from the water best-efficiency point per stage at
// the running speed, then flow and head factors. `bep` {flow_m3h, head_m, speed_rpm, stages} is
// for the speed the curve was measured at. Returns null, or the refusal.
ojson correct_for_viscosity(ojson& pump, const ojson& bep, double nu) {
    if (!bep.is_object()) return jerr("pump bep must be an object",
                                      "bep={'flow_m3h','head_m','speed_rpm','stages':1} on water");
    const auto positive = [&](const char* key, double def) {
        const ojson v = bep.value(key, ojson(def));
        return finite_number(v) && v.get<double>() > 0 ? v.get<double>() : 0.0;
    };
    const double r = pump.value("speed_ratio", 1.0), stages = positive("stages", 1.0);
    const double q = positive("flow_m3h", 0) * r, n = positive("speed_rpm", 0) * r;
    if (q <= 0 || n <= 0 || stages <= 0 || positive("head_m", 0) <= 0)
        return jerr("pump bep needs positive flow_m3h, head_m and speed_rpm (and stages)",
                    "the best-efficiency point of the pump on water, at the speed of its curve");
    const double h = positive("head_m", 0) * r * r / stages, cst = 1e6 * nu;
    const double B = 16.5 * std::sqrt(cst) * std::pow(h, 0.0625) /
                     (std::pow(q, 0.375) * std::pow(n, 0.25));
    if (B >= 40)
        return jerr("the liquid is too thick (" + fmt_f(cst, 0) + " cSt, B = " + fmt_f(B, 1) +
                        ") for the Hydraulic Institute viscosity correction, which stops at B = 40",
                    "use the maker's measured curve on this liquid, or a positive-displacement pump");
    const double cq = B <= 1 ? 1.0 : std::exp(-0.165 * std::pow(std::log10(B), 3.15));
    const double ce = B <= 1 ? 1.0 : std::pow(B, -0.0547 * std::pow(B, 0.69));
    for (auto& p : pump["points"]) {
        const double qw = p[0].get<double>();
        p[1] = p[1].get<double>() * std::max(0.0, 1 - (1 - cq) * std::pow(qw / q, 0.75));
        p[0] = qw * cq;
    }
    pump["shutoff_head"] = pump["points"][0][1];
    pump["max_flow"] = pump["points"].back()[0];
    ojson out = {{"method", "ANSI/HI 9.6.7"}, {"viscosity_cst", pyround(cst, 3)},
                 {"B", pyround(B, 3)}, {"c_q", pyround(cq, 4)}, {"c_h_bep", pyround(cq, 4)},
                 {"c_eta", pyround(ce, 4)}, {"warnings", ojson::array()}};
    const double ns = n * std::sqrt(q / 3600) / std::pow(h, 0.75);
    if (q < 7.2 || q > 280 || h < 9 || h > 130 || cst > 3000 || ns < 6 || ns > 45)
        out["warnings"].push_back(
            "the viscosity correction is outside the tests behind it (7.2-280 m³/h, 9-130 m a stage, "
            "specific speed 6-45, up to 3000 cSt); expect more than its usual error");
    pump["viscosity_correction"] = std::move(out);
    return nullptr;
}

// Pump head (m) and slope d(head)/dQ (m per m³/s) at a flow through the pump (m³/s, negative
// backwards): piecewise-linear, constant below the first point, and past the last point the
// last segment carried on (the solve warns there). Never increasing, so a link has one flow.
std::pair<double, double> pump_head_and_slope(const ojson& pump, double flow_m3s) {
    const double q = flow_m3s * 3600.0;  // m³/h
    const ojson& pts = pump["points"];
    const auto q_at = [&](size_t i) { return pts[i][0].get<double>(); };
    const auto h_at = [&](size_t i) { return pts[i][1].get<double>(); };
    const size_t n = pts.size();
    if (q <= q_at(0)) return {h_at(0), 0.0};
    for (size_t i = 0; i + 1 < n; ++i) {
        const double q0 = q_at(i), h0 = h_at(i);
        const double q1 = q_at(i + 1), h1 = h_at(i + 1);
        if (q <= q1 || i + 2 == n) {
            const double slope_per_m3h = (h1 - h0) / (q1 - q0);
            return {h0 + (q - q0) * slope_per_m3h, slope_per_m3h * 3600.0};
        }
    }
    return {h_at(n - 1), 0.0};
}

double pump_head(const ojson& pump, double flow_m3s) {
    return pump_head_and_slope(pump, flow_m3s).first;
}

ojson attach_pumps(NetCtx& ctx, const ojson& pumps) {
    if (pumps.is_null()) return nullptr;
    if (!pumps.is_array()) return jerr("pumps must be a list");
    std::map<std::string, bool> attached;
    for (const auto& spec : pumps) {
        if (!spec.is_object()) return jerr("each pump specification must be an object");
        const ojson run = spec.value("run", ojson(nullptr));
        if (!run.is_string() || run.get<std::string>().empty())
            return jerr("pump run must be a non-empty string");
        const std::string run_id = run.get<std::string>();
        if (attached[run_id])
            return jerr("multiple pumps on run " + py_repr(run_id) + " are ambiguous");
        Link* lk = nullptr;
        for (auto& l : ctx.links)
            if (l.id == run_id) lk = &l;
        if (lk == nullptr) {
            ojson ids = ojson::array();
            for (const auto& l : ctx.links) ids.push_back(l.id);
            return jerr("pump references unknown run " + py_repr(run_id),
                        "runs available: " + py_repr(ids));
        }
        const std::string direction = spec.value("direction", std::string("a_to_b"));
        if (direction != "a_to_b" && direction != "b_to_a")
            return jerr("pump direction must be 'a_to_b' or 'b_to_a'");
        const ojson speed_in = spec.value("speed_ratio", ojson(nullptr));
        const ojson speed = speed_in.is_null() ? ojson(1.0) : speed_in;
        if (!finite_number(speed) || speed.get<double>() <= 0)
            return jerr("pump speed_ratio must be finite and > 0");

        const ojson curve = spec.value("curve", ojson(nullptr));
        ojson pump = nullptr;
        if (curve.is_object() && curve.value("ok", false)) {
            if (ojson err = validate_curve_object(curve); !err.is_null()) return err;
            pump = speed_in.is_null() ? curve : curve_at_speed(curve, speed.get<double>());
        } else if (py_truthy(curve)) {
            pump = load_pump_curve_json(curve, speed.get<double>(), "flow", "head");
        }
        if (pump.is_null() || !pump.value("ok", false)) {
            return pump.is_object() ? pump : jerr("pump missing 'curve'");
        }
        if (const ojson bep = spec.value("bep", ojson(nullptr)); !bep.is_null())
            if (ojson err = correct_for_viscosity(pump, bep, lk->mu / lk->rho); !err.is_null())
                return err;
        pump["sign"] = direction == "b_to_a" ? -1.0 : 1.0;
        lk->pump = std::move(pump);
        attached[run_id] = true;
    }
    return nullptr;
}

// ── friction + solve ──────────────────────────────────────────────────────────

// fluids.friction.Clamond (fast=False) — the exact Colebrook solution the
// oracle's friction_factor() default evaluates.
double clamond(double Re, double eD) {
    const double X1 = eD * Re * 0.1239681863354175460160858261654858382699;
    const double X2 = std::log(Re) - 0.7793974884556819406441139701653776731705;
    double F = X2 - 0.2;
    double X1F = X1 + F;
    double X1F1 = 1.0 + X1F;
    double E = (std::log(X1F) - 0.2) / X1F1;
    F = F - (X1F1 + 0.5 * E) * E * X1F / (X1F1 + E * (1.0 + (1.0 / 3.0) * E));
    X1F = X1 + F;
    X1F1 = 1.0 + X1F;
    E = (std::log(X1F) + F - X2) / X1F1;
    const double b = X1F1 + E * (1.0 + (1.0 / 3.0) * E);
    F = b / (b * F - ((X1F1 + 0.5 * E) * E * X1F));
    return 1.325474527619599502640416597148504422899 * (F * F);
}

// fluids.Reynolds(V, D, rho, mu): nu = mu/rho; V*D/nu (same op order as the
// oracle for bit-parity).
double reynolds(double V, double D, double rho, double mu) {
    const double nu = mu / rho;
    return V * D / nu;
}

// Darcy friction factor: 64/Re laminar, Colebrook turbulent, linear in Re between.
double darcy_friction(double Re, double eD) {
    if (Re < kReLaminar) return std::max(64.0 / std::max(Re, 1e-6), 1e-4);
    if (Re >= kReTurbulent) return clamond(Re, eD);
    const double w = (Re - kReLaminar) / (kReTurbulent - kReLaminar);
    return (1 - w) * 64.0 / kReLaminar + w * clamond(kReTurbulent, eD);
}

// Between Re 2100 and 4000 the flow may be laminar or turbulent; say how much higher the friction
// is if it trips.
ojson transition_warning(const Link& lk) {
    const double Re = Re_of(lk);
    if (Re < kReLaminar || Re >= kReTurbulent) return nullptr;
    return lk.id + ": Reynolds number " + fmt_f(Re, 0) +
           " is in the laminar-turbulent transition (2100-4000), where friction is not "
           "repeatable; fully turbulent flow would lose " +
           fmt_f(100 * (clamond(Re, lk.eps / lk.d_m) / lk.fd - 1), 0) + " % more in the pipe";
}

double friction_factor_lk(const Link& lk, double q_abs, double mu, double rho) {
    const double v = q_abs / lk.area;
    return darcy_friction(reynolds(std::max(v, 1e-9), lk.d_m, rho, mu), lk.eps / lk.d_m);
}

// r such that friction+fitting headloss h = r·Q² (m), at the current fd + K.
double resistance(const Link& lk) {
    const double c_pipe = lk.fd * lk.length_m / (2.0 * kG * lk.d_m * lk.area * lk.area);
    const double c_fit = lk.kfit / (2.0 * kG * lk.area * lk.area);
    return c_pipe + c_fit;
}

// Flow a shut check valve still lets through, per metre of head: far below any solver
// tolerance, but it keeps a node behind the valve connected.
constexpr double kShutConductance = 1e-13;

// Flow q (m³/s, a→b positive) and conductance p = dq/d(ΔH) for a head difference. Laminar
// links use Hagen-Poiseuille, which is linear in Q: the square law with a lagging friction
// factor would oscillate there. Pump links solve their own head balance, which rises
// monotonically with q, by Newton steps kept inside a bracket.
std::pair<double, double> open_link_flow(Link& lk, double dH) {
    const double r = resistance(lk);
    if (r <= 0) return {0.0, 0.0};
    const bool props = lk.mu > 0.0 && lk.rho > 0.0;
    const double c_lam =
        props ? 128.0 * lk.mu * lk.length_m / (lk.rho * kG * M_PI * std::pow(lk.d_m, 4)) : 0.0;
    const double q_lam = props ? kReLaminar * lk.mu * lk.area / (lk.rho * lk.d_m) : 0.0;
    const double r_fit = lk.kfit / (2.0 * kG * lk.area * lk.area);
    if (lk.pump.is_null()) {
        if (props) {
            const double q_mag =
                r_fit > 0.0 ? (-c_lam + std::sqrt(c_lam * c_lam + 4.0 * r_fit * std::abs(dH))) /
                                  (2.0 * r_fit)
                            : std::abs(dH) / c_lam;
            if (q_mag < q_lam) {
                const double re = kReLaminar * q_mag / q_lam;
                lk.fd = std::max(64.0 / std::max(re, 1e-6), 1e-4);
                return {std::copysign(q_mag, dH), 1.0 / (c_lam + 2.0 * r_fit * q_mag)};
            }
        }
        const double q = std::copysign(std::sqrt(std::abs(dH) / r), dH);
        const double floor = props ? std::min(kQJacFloor, q_lam) : kQJacFloor;
        return {q, 1.0 / (2.0 * r * std::max(std::abs(q), floor))};
    }
    const double sign = lk.pump["sign"].get<double>();
    const auto balance = [&](double q) {
        const auto [hp, slope] = pump_head_and_slope(lk.pump, sign * q);
        const double a = std::abs(q);
        const bool laminar = a < q_lam;
        const double loss = laminar ? (c_lam + r_fit * a) * q : r * a * q;
        const double dloss = laminar ? c_lam + 2.0 * r_fit * a : 2.0 * r * a;
        return std::pair{loss - sign * hp - dH, dloss - slope};
    };
    double lo = -1e-3, hi = 1e-3;
    while (balance(lo).first > 0 && lo > -1e6) lo *= 4;
    while (balance(hi).first < 0 && hi < 1e6) hi *= 4;
    double q = std::clamp(lk.flow, lo, hi);
    for (int i = 0; i < 200; ++i) {
        const auto [f, df] = balance(q);
        (f > 0 ? hi : lo) = q;
        double next = df > 0 ? q - f / df : lo;
        if (!(next > lo && next < hi)) next = 0.5 * (lo + hi);
        const double step = std::abs(next - q);
        q = next;
        if (step < 1e-14 + 1e-13 * std::abs(q)) break;
    }
    return {q, 1.0 / std::max(balance(q).second, 1e-9)};
}

std::pair<double, double> link_flow(Link& lk, double dH_in) {
    const double dH = dH_in - lk.tee_dh;
    auto out = open_link_flow(lk, dH);
    lk.closed = lk.check != 0 && out.first * lk.check < 0;
    if (lk.closed) out = {kShutConductance * dH, kShutConductance};
    return out;
}

// Dense LU solve with partial pivoting (the LAPACK dgesv analogue numpy uses).
// Returns false on a singular system.
bool lu_solve(std::vector<std::vector<double>>& A, std::vector<double>& b,
              std::vector<double>& x) {
    const int n = static_cast<int>(b.size());
    x.assign(n, 0.0);
    for (int col = 0; col < n; ++col) {
        int piv = col;
        for (int r = col + 1; r < n; ++r)
            if (std::abs(A[r][col]) > std::abs(A[piv][col])) piv = r;
        if (A[piv][col] == 0.0) return false;
        if (piv != col) {
            std::swap(A[piv], A[col]);
            std::swap(b[piv], b[col]);
        }
        for (int r = col + 1; r < n; ++r) {
            const double f = A[r][col] / A[col][col];
            if (f == 0.0) continue;
            for (int c = col; c < n; ++c) A[r][c] -= f * A[col][c];
            b[r] -= f * b[col];
        }
    }
    for (int r = n - 1; r >= 0; --r) {
        double s = b[r];
        for (int c = r + 1; c < n; ++c) s -= A[r][c] * x[c];
        x[r] = s / A[r][r];
    }
    return true;
}

double max_abs(const std::vector<double>& v) {
    double m = 0.0;
    for (double x : v) m = std::max(m, std::abs(x));
    return m;
}

void refresh_liquid_tees(NetCtx& ctx) {
    refresh_tees(ctx, [](const Link&) { return 1.0; }, [](const Link&) { return 1.0 / kG; });
}

// From benchmarks/piping/network_verification.py: measured_friction, fittings, tee_sources.
constexpr const char* kLossSpread =
    "friction is within about 5 % of measured pipe when the roughness is right (the steel default, "
    "0.046 mm, reads 7 to 10 % high on new pipe); published fitting losses differ by 10 to 40 % for "
    "bends and valves and by more for reducers, tees and butterfly valves, so allow for it where "
    "fittings make up most of the loss";

// Newton's method on link flows and node potentials together. The nodal solve above cannot carry
// a loss that depends on several flows at once, as a tee's does, and a pipe whose loss hardly
// changes with its flow makes it swing; here continuity is linear and holds after one step.
// drop(l, q, ua, ub) is link l's own equation, (ua − ub) − loss(q) in potential units, without
// tee losses; tees() refreshes Link::tee_dh from Link::flow. Starts from Link::flow and u.
// inertia_min > 0 takes implicit time steps instead (see solve_or_march).
// Returns the iterations used, or 0 when it did not converge.
int solve_flows_and_potentials(NetCtx& ctx, std::vector<double>& u, const std::map<int, int>& pos,
                               const std::function<double(size_t, double, double, double)>& drop,
                               const std::function<void()>& tees, int max_iter, double inertia_min = 0.0) {
    double inertia = inertia_min;
    auto& links = ctx.links;
    const size_t nl = links.size(), nf = pos.size(), n = nl + nf;
    const bool gas = links.front().mass_flow;
    double qs = 1e-15;
    for (const auto& nd : ctx.nodes) qs = std::max(qs, std::abs(nd.demand));
    for (const auto& lk : links) qs = std::max(qs, std::abs(lk.flow));
    double us = 0.0;  // potential scale: what the pipes and tees lose, never below round-off
    const auto residual = [&](std::vector<double>& e) {
        e.assign(n, 0.0);
        tees();
        for (size_t l = 0; l < nl; ++l) {
            const Link& lk = links[l];
            e[l] = drop(l, lk.flow, u[lk.a], u[lk.b] + lk.tee_dh);
            if (auto it = pos.find(lk.a); it != pos.end()) e[nl + it->second] -= lk.flow;
            if (auto it = pos.find(lk.b); it != pos.end()) e[nl + it->second] += lk.flow;
        }
        for (const auto& [node, k] : pos) e[nl + k] -= ctx.nodes[node].demand;
    };
    const auto merit = [&](const std::vector<double>& e) {
        double m = 0.0;
        for (size_t i = 0; i < n; ++i) {
            if (!std::isfinite(e[i])) return std::numeric_limits<double>::infinity();
            m = std::max(m, std::abs(e[i]) / (i < nl ? us : qs));
        }
        return m;
    };
    std::vector<double> e, trial, x;
    for (int it = 1; it <= max_iter; ++it) {
        residual(e);
        double top = 0.0;
        us = 0.0;
        for (double v : u) top = std::max(top, std::abs(v));
        for (const auto& lk : links)
            us = std::max({us, std::abs(u[lk.a] - u[lk.b]), std::abs(lk.tee_dh)});
        us = std::max({us, 1e-6 * top, 1e-12});
        if (merit(e) < 1e-8) return it;
        std::vector<std::vector<double>> J(n, std::vector<double>(n, 0.0));
        for (size_t l = 0; l < nl; ++l) {
            const Link& lk = links[l];
            const double ua = u[lk.a], ub = u[lk.b] + lk.tee_dh;
            const double hq = 1e-6 * std::max(std::abs(lk.flow), 1e-4 * qs), hu = 1e-6 * us;
            J[l][l] = (drop(l, lk.flow + hq, ua, ub) - drop(l, lk.flow - hq, ua, ub)) / (2 * hq);
            const double da = (drop(l, lk.flow, ua + hu, ub) - drop(l, lk.flow, ua - hu, ub)) / (2 * hu);
            const double db = (drop(l, lk.flow, ua, ub + hu) - drop(l, lk.flow, ua, ub - hu)) / (2 * hu);
            if (auto k = pos.find(lk.a); k != pos.end()) {
                J[l][nl + k->second] += da;
                J[nl + k->second][l] -= 1.0;
            }
            if (auto k = pos.find(lk.b); k != pos.end()) {
                J[l][nl + k->second] += db;
                J[nl + k->second][l] += 1.0;
            }
        }
        for (const auto& t : ctx.tees)
            for (int j : t.link) {
                const double keep = links[j].flow, hq = 1e-6 * std::max(std::abs(keep), 1e-3 * qs);
                std::array<double, 3> lo{}, hi{};
                links[j].flow = keep + hq;
                tees();
                for (int i = 0; i < 3; ++i) hi[i] = links[t.link[i]].tee_dh;
                links[j].flow = keep - hq;
                tees();
                for (int i = 0; i < 3; ++i) lo[i] = links[t.link[i]].tee_dh;
                links[j].flow = keep;
                for (int i = 0; i < 3; ++i) {
                    // A link shared by two tees gets each tee's derivative; the finite
                    // difference over tee_dh already sums them, so count a pair once.
                    const int l = t.link[i];
                    const double g = -(hi[i] - lo[i]) / (2 * hq);
                    const bool seen = std::any_of(ctx.tees.begin(), ctx.tees.end(), [&](const Tee& o) {
                        return &o < &t && std::count(o.link.begin(), o.link.end(), l) &&
                               std::count(o.link.begin(), o.link.end(), j);
                    });
                    if (!seen) J[l][j] += g;
                }
            }
        for (double& v : e) v = -v;
        for (size_t i = 0; i < n; ++i) {  // rows in comparable units for the pivoting
            const double w = i < nl ? 1.0 / us : 1.0 / qs;
            for (size_t j = 0; j < n; ++j) J[i][j] *= w * (j < nl ? qs : us);
            e[i] *= w;
        }
        const double before = max_abs(e);
        for (size_t l = 0; l < nl; ++l) J[l][l] -= inertia;
        if (!lu_solve(J, e, x)) return 0;
        const std::vector<double> u0 = u;
        std::vector<double> q0(nl);
        for (size_t l = 0; l < nl; ++l) q0[l] = links[l].flow;
        double first = 1.0;
        if (gas)  // a gas node's potential is its pressure squared: never step through vacuum
            for (const auto& [node, k] : pos)
                if (us * x[nl + k] < 0) first = std::min(first, -0.9 * u0[node] / (us * x[nl + k]));
        for (double factor = first;; factor *= 0.5) {
            for (size_t l = 0; l < nl; ++l) links[l].flow = q0[l] + factor * qs * x[l];
            for (const auto& [node, k] : pos) u[node] = u0[node] + factor * us * x[nl + k];
            residual(trial);
            if (inertia > 0 || merit(trial) < before || factor < 0.02) break;
        }
        if (inertia > 0) {  // longer steps as it settles, never past `inertia_min` while far off
            const double now = merit(trial), ratio = now / before;
            inertia *= ratio > 1 ? 2.0 : ratio < 0.5 ? std::max(ratio, 0.1) : 1.0;
            if (now > 1e-3 || inertia > inertia_min) inertia = inertia_min;
        }
        for (double v : u)
            if (!std::isfinite(v)) return 0;
    }
    return 0;
}

// Newton first. Where a tee's loss falls as its flow rises Newton can circle between two flow
// patterns; then follow the flow in time from the same start instead, each pipe's water
// accelerating under its head error, to the steady flow the network settles into.
constexpr int kFullIterations = 100;  // the default budget; the marching below spends more

int solve_or_march(NetCtx& ctx, std::vector<double>& u, const std::map<int, int>& pos,
                   const std::function<double(size_t, double, double, double)>& drop,
                   const std::function<void()>& tees, int max_iter) {
    const std::vector<double> u0 = u;
    std::vector<double> q0;
    for (const auto& lk : ctx.links) q0.push_back(lk.flow);
    if (const int used = solve_flows_and_potentials(ctx, u, pos, drop, tees, max_iter)) return used;
    if (max_iter < kFullIterations) return 0;  // the caller capped the work
    int spent = max_iter;
    for (const double inertia : {0.1, 1.0, 10.0, 100.0}) {  // shorter time steps each try
        u = u0;
        for (size_t l = 0; l < q0.size(); ++l) {
            ctx.links[l].flow = q0[l];
            drop(l, q0[l], u[ctx.links[l].a], u[ctx.links[l].b]);  // the tees read its gas state
        }
        const int limit = 5 * max_iter;
        if (const int used = solve_flows_and_potentials(ctx, u, pos, drop, tees, limit, inertia))
            return spent + used;
        spent += limit;
    }
    return 0;
}

// Shut each check valve the flow runs against, open each one the head pushes open.
// Returns true when none moved.
bool settle_check_valves(std::vector<Link>& links, const std::vector<double>& u) {
    bool settled = true;
    for (auto& lk : links) {
        if (lk.check == 0) continue;
        const bool shut = lk.closed ? (u[lk.a] - u[lk.b]) * lk.check <= 0 : lk.flow * lk.check < 0;
        if (shut != lk.closed) settled = false;
        lk.closed = shut;
        if (shut) lk.flow = 0.0;
    }
    return settled;
}

double worst_imbalance(const NetCtx& ctx) {
    std::vector<double> e(ctx.nodes.size(), 0.0);
    for (const auto& nd : ctx.nodes) e[nd.idx] = -nd.demand;
    for (const auto& lk : ctx.links) e[lk.b] += lk.flow, e[lk.a] -= lk.flow;
    double m = 0.0;
    for (const auto& nd : ctx.nodes)
        if (!nd.fixed) m = std::max(m, std::abs(e[nd.idx]));
    return m;
}

// Iterate the flow<->friction fixed point at converged heads; returns the max
// free-node mass imbalance (m³/s), or infinity if the flows never settled.
double finalize_flows(NetCtx& ctx, const std::vector<double>& H, double mu, double rho) {
    std::vector<Node>& nodes = ctx.nodes;
    std::vector<Link>& links = ctx.links;
    bool settled = false;
    for (int i = 0; i < 200 && !settled; ++i) {
        double dmax = 0.0, qmax = 0.0;
        for (auto& lk : links) {
            lk.fd = friction_factor_lk(lk, std::max(std::abs(lk.flow), kMinAbsQ), mu, rho);
            refresh_link_fittings(lk);
            const double q = link_flow(lk, H[lk.a] - H[lk.b]).first;
            dmax = std::max(dmax, std::abs(q - lk.flow));
            qmax = std::max(qmax, std::abs(q));
            lk.flow = q;
        }
        settled = dmax <= 1e-9 * qmax;
    }
    if (!settled) return std::numeric_limits<double>::infinity();
    std::map<int, double> imbalance;
    for (const auto& nd : nodes)
        imbalance[nd.idx] = nd.fixed ? 0.0 : -nd.demand;
    for (const auto& lk : links) {
        imbalance[lk.b] += lk.flow;
        imbalance[lk.a] -= lk.flow;
    }
    double m = 0.0;
    for (const auto& nd : nodes)
        if (!nd.fixed) m = std::max(m, std::abs(imbalance[nd.idx]));
    return m;
}

// Warn where the static absolute pressure falls below the vapour pressure (or absolute zero):
// at the nodes, and at every high point along a run, where a siphon breaks first.
void pressure_warnings(const std::vector<Node>& nodes, const std::vector<Link>& links,
                       const std::vector<double>& H, const ojson& fl, ojson& warnings) {
    const double rho = fl["rho"].get<double>();
    const ojson pv = fl.value("pvap", ojson(nullptr));
    const double pvap = pv.is_number() ? pv.get<double>() : 0.0;
    std::vector<double> vmax(nodes.size(), 0.0);
    for (const auto& lk : links)
        for (int n : {lk.a, lk.b}) vmax[n] = std::max(vmax[n], std::abs(lk.flow) / lk.area);
    const auto check = [&](const std::string& where, double head, double z, double v) {
        const double p = P_ATM + rho * (kG * (head - z) - 0.5 * v * v);
        if (p > pvap && p > 0) return;
        if (p <= 0)
            warnings.push_back(where + ": pressure " + fmt_f((p - P_ATM) / 1000.0, 1) +
                               " kPa gauge is below absolute zero, so this flow cannot be "
                               "reached; raise the supply pressure or cut the demand or losses");
        else
            warnings.push_back(where + ": static pressure " + fmt_f(p / 1000.0, 2) +
                               " kPa absolute is below the vapour pressure " +
                               fmt_f(pvap / 1000.0, 2) +
                               " kPa; the liquid boils there (cavitation, column separation) and "
                               "the solved flow is not reachable");
    };
    for (const auto& nd : nodes)
        check("node " + nd.id, H[nd.idx], nd.xyz[2] / 1000.0, vmax[nd.idx]);
    for (const auto& lk : links) {
        if (lk.closed) continue;
        // Head along the run, losses spread evenly; a pump is taken at the downstream end.
        const double v = lk.flow / lk.area;
        const double loss = resistance(lk) * lk.flow * std::abs(lk.flow);
        double worst = std::numeric_limits<double>::infinity(), head = 0.0, z = 0.0;
        for (size_t k = 1; k + 1 < lk.profile.size(); ++k) {
            const auto [s, zk] = lk.profile[k];
            double h = H[lk.a] + s * (H[lk.b] - H[lk.a]);
            if (!lk.pump.is_null()) h = v >= 0 ? H[lk.a] - s * loss : H[lk.b] + (1 - s) * loss;
            if (h - zk < worst) worst = h - zk, head = h, z = zk;
        }
        const double ends = std::min(H[lk.a] - nodes[lk.a].xyz[2] / 1000.0,
                                     H[lk.b] - nodes[lk.b].xyz[2] / 1000.0);
        if (worst < ends) check("run " + lk.id + " at height " + fmt_f(z, 2) + " m", head, z, v);
    }
}

ojson assemble_result(const NetCtx& ctx, const std::vector<Node>& nodes,
                      const std::vector<Link>& links, const std::vector<double>& H,
                      const ojson& fl, bool converged, int it, double max_imbalance) {
    const double rho = fl["rho"].get<double>();
    ojson node_out = ojson::array();
    for (const auto& nd : nodes) {
        const double z = nd.xyz[2] / 1000.0;
        const double head = H[nd.idx];
        ojson row = ojson::object();
        row["id"] = nd.id;
        row["xyz"] = ojson::array({nd.xyz[0], nd.xyz[1], nd.xyz[2]});
        row["fixed"] = nd.fixed;
        row["head_m"] = pyround(head, 4);
        row["pressure_kpa"] = pyround(rho * kG * (head - z) / 1000.0, 3);
        row["demand_m3h"] = pyround(nd.demand * 3600.0, 4);
        node_out.push_back(std::move(row));
    }
    ojson link_out = ojson::array();
    for (const auto& lk : links) {
        const double q = lk.flow;
        const double v = lk.area ? q / lk.area : 0.0;
        const double r = resistance(lk);
        // Signed like the flow; a tee can make it negative (one stream speeds up another).
        const double headloss = lk.closed ? 0.0 : r * q * std::abs(q) + lk.tee_dh;
        const double Re =
            lk.area ? reynolds(std::abs(v), lk.d_m, rho, fl["mu"].get<double>()) : 0.0;
        ojson row = ojson::object();
        row["id"] = lk.id;
        row["from"] = nodes[lk.a].id;
        row["to"] = nodes[lk.b].id;
        row["length_mm"] = pyround(lk.length_m * 1000.0, 2);
        row["id_mm"] = pyround(lk.d_m * 1000.0, 3);
        row["flow_m3h"] = pyround(q * 3600.0, 10);
        row["velocity_ms"] = pyround(v, 6);
        row["dynamic_pressure_kpa"] = pyround(0.5 * rho * v * v / 1000.0, 3);
        row["reynolds"] = pyround(Re, 1);
        row["friction_factor"] = pyround(lk.fd, 5);
        row["headloss_m"] = pyround(headloss, 4);
        row["dp_kpa"] = pyround(rho * kG * headloss / 1000.0, 3);
        const double k_tee = std::abs(v) > 0 ? lk.tee_dh * 2.0 * kG / (v * std::abs(v)) : 0.0;
        row["k_total"] = pyround(lk.kfit + k_tee, 4);
        const double sign = lk.pump.is_null() ? 0.0 : lk.pump["sign"].get<double>();
        row["pump_head_m"] =
            lk.pump.is_null() ? ojson(0.0) : ojson(pyround(sign * pump_head(lk.pump, sign * q), 3));
        if (lk.pump.contains("viscosity_correction")) {
            row["viscosity_correction"] = lk.pump["viscosity_correction"];
            row["viscosity_correction"].erase("warnings");
        }
        if (lk.check != 0) row["check_valve"] = lk.closed ? "closed" : "open";
        link_out.push_back(std::move(row));
    }
    ojson warnings = ctx.warnings;
    for (const auto& row : link_out) {
        const double velocity = std::abs(row["velocity_ms"].get<double>());
        const Link& lk = links[&row - &link_out[0]];
        if (ojson w = transition_warning(lk); !w.is_null()) warnings.push_back(std::move(w));
        if (velocity > 3.0) {
            warnings.push_back(
                row["id"].get<std::string>() + ": liquid velocity " +
                fmt_f(velocity, 2) +
                " m/s exceeds the 3 m/s general erosion/noise advisory limit");
        }
    }
    pressure_warnings(nodes, links, H, fl, warnings);
    if (rho < kGasLikeRho) {
        // Constant-density flow against isothermal gas flow over the same pressures is high by
        // sqrt(2 / (1 + P2/P1)) when the density is the inlet's.
        double hi = 0.0, lo = std::numeric_limits<double>::infinity();
        for (const auto& nd : nodes) {
            const double pn = P_ATM + rho * kG * (H[nd.idx] - nd.xyz[2] / 1000.0);
            hi = std::max(hi, pn), lo = std::min(lo, pn);
        }
        const double drop = 1.0 - std::max(lo, 0.0) / hi;
        if (drop > 0.02)
            warnings.push_back("this fluid is a gas and its pressure falls by " +
                               fmt_f(100 * drop, 0) + " % across the network; constant density "
                               "puts the flow about " +
                               fmt_f(100 * (std::sqrt(2 / (2 - drop)) - 1), 1) +
                               " % too high (pressure loss about " + fmt_f(50 * drop, 0) +
                               " % too low): use network_type='gas'");
    }
    for (const auto& lk : links) {
        if (lk.pump.is_null()) continue;
        const double through = lk.pump["sign"].get<double>() * lk.flow * 3600.0;
        const ojson& pts = lk.pump["points"];
        if (through < -1e-6)
            warnings.push_back("pump on " + lk.id + ": " + fmt_g(-through, 4) +
                               " m³/h flows backwards through it; the pump cannot hold this head. "
                               "The result assumes shutoff head against the reverse flow");
        else if (through > pts.back()[0].get<double>())
            warnings.push_back("pump on " + lk.id + ": " + fmt_g(through, 4) +
                               " m³/h is past the last point of its curve (" +
                               fmt_g(pts.back()[0].get<double>(), 4) +
                               " m³/h); the head there is extrapolated and the pump may be in runout");
        else if (through < pts[0][0].get<double>())
            warnings.push_back("pump on " + lk.id + ": " + fmt_g(through, 4) +
                               " m³/h is below the first point of its curve; the head there is held "
                               "constant");
        if (lk.pump.contains("viscosity_correction")) {
            for (const auto& w : lk.pump["viscosity_correction"]["warnings"])
                warnings.push_back("pump on " + lk.id + ": " + w.get<std::string>());
        } else if (lk.mu / rho > kPumpWaterNu) {
            warnings.push_back("pump on " + lk.id + ": the fluid is " + fmt_f(1e6 * lk.mu / rho, 0) +
                               " cSt; a curve measured on water overstates head and flow above about "
                               "10 cSt. Give the pump's best-efficiency point on water as bep to "
                               "correct the curve, or use the maker's viscosity-corrected curve");
        }
    }
    ojson hint = nullptr;
    ojson next_actions = ojson::array();
    if (!converged) {
        hint = "solver did not converge in " + std::to_string(it) +
               " iterations (max node imbalance " + fmt_g(max_imbalance * 3600.0, 3) +
               " m³/h) — check connectivity / boundary conditions";
        next_actions.push_back("verify every run endpoint meets another run or a boundary node");
    } else {
        next_actions.push_back("call piping_report for the per-segment K-factor pressure-drop table");
    }
    ojson fluid_out = ojson::object();
    fluid_out["name"] = fl.value("name", std::string("custom"));
    fluid_out["rho"] = fl["rho"];
    fluid_out["mu"] = fl["mu"];
    fluid_out["source"] = fl.value("source", ojson(nullptr));
    fluid_out["phase"] = fl.value("phase", std::string("liquid"));

    ojson out = ojson::object();
    out["ok"] = converged;
    if (!converged) out["reason"] = "piping solver did not converge";
    out["converged"] = converged;
    out["iterations"] = it;
    out["max_imbalance_m3h"] =
        std::isfinite(max_imbalance) ? ojson(pyround(max_imbalance * 3600.0, 9)) : ojson(nullptr);
    out["fluid"] = std::move(fluid_out);
    out["nodes"] = std::move(node_out);
    out["links"] = std::move(link_out);
    out["warnings"] = std::move(warnings);
    out["assumptions"] = ojson::array(
        {"steady, incompressible flow; pressure surge (water hammer) from closing valves or "
         "stopping pumps is not computed",
         "pressure_kpa and head_m are total values (static pressure = pressure_kpa minus the "
         "pipe's dynamic_pressure_kpa)",
         "pipe entrances, exits and equipment lose nothing unless a fitting with a k_model says "
         "so (sharp entrance K=0.5, exit K=1)",
         "clean pipe roughness by material; allow for ageing", kLossSpread});
    out["hint"] = hint;
    out["next_actions"] = next_actions;
    return out;
}

}  // namespace

ojson solve(const ojson& doc, const ojson& boundary, const ojson& fluid,
            const ojson& pumps, const std::string& network_type, double tol_mm,
            int max_iter, double tol_head) {
    std::string nt = network_type;
    std::transform(nt.begin(), nt.end(), nt.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (nt != "liquid" && nt != "incompressible" &&
        nt != "gas" && nt != "compressible") {
        return jerr("network_type must be 'liquid' or 'gas'");
    }
    if (!std::isfinite(tol_mm) || tol_mm <= 0 ||
        max_iter <= 0 || !std::isfinite(tol_head) || tol_head <= 0) {
        return jerr("tol_mm, max_iter, and solver tolerance must be finite and > 0");
    }
    if (nt == "gas" || nt == "compressible") {
        if (py_truthy(pumps))
            return jerr("pumps are not supported by the gas-network solver");
        return solve_gas(doc, boundary, fluid, tol_mm, max_iter);
    }
    const auto verrs = validate_piping(doc);
    if (!verrs.empty()) {
        ojson errs = ojson::array();
        for (const auto& e : verrs) errs.push_back(e);
        ojson out = jerr("piping document failed schema validation",
                         "run engine.piping.schema.validate(doc) and fix the errors");
        out["errors"] = std::move(errs);
        return out;
    }

    const ojson fl = resolve_solver_fluid(fluid);
    if (!fl.value("ok", true) && fl.contains("reason")) return fl;
    if (fl.value("phase", std::string("liquid")) == "gas") {
        return jerr("a gas needs network_type='gas'",
                    "the liquid solver assumes incompressible density");
    }
    const double rho = fl["rho"].get<double>();
    const double mu = fl["mu"].get<double>();

    NetCtx ctx = build_network(doc, fl, tol_mm);
    if (!ctx.ok) return ctx.err;
    if (ojson err = apply_boundary(ctx, boundary, tol_mm, rho); !err.is_null()) return err;
    if (ojson err = validate_anchored_components(ctx, "head/pressure"); !err.is_null())
        return err;
    add_joint_bends(ctx);
    collect_tees(ctx);
    if (ojson err = attach_pumps(ctx, pumps); !err.is_null()) return err;

    std::vector<Node>& nodes = ctx.nodes;
    std::vector<Link>& links = ctx.links;
    std::vector<int> free_idx;
    for (const auto& nd : nodes)
        if (!nd.fixed) free_idx.push_back(nd.idx);
    std::map<int, int> pos;  // node idx -> reduced row
    for (int k = 0; k < static_cast<int>(free_idx.size()); ++k) pos[free_idx[k]] = k;
    const int nfree = static_cast<int>(free_idx.size());

    // initial heads: fixed at BC, free at mean fixed head
    double h0 = 0.0;
    int nfixed = 0;
    for (const auto& nd : nodes)
        if (nd.fixed) {
            h0 += nd.head;
            ++nfixed;
        }
    h0 /= nfixed;
    std::vector<double> H(nodes.size());
    for (const auto& nd : nodes) H[nd.idx] = nd.fixed ? nd.head : h0;

    // Newton–Raphson on the nodal mass-balance residual e(H) = inflow − outflow
    // − demand; the Jacobian is the (negated) weighted graph Laplacian with
    // edge weight p = dQ/dH. Friction refreshes each iteration; a backtracking
    // line search on ‖e‖∞ keeps the square-law solve globally convergent.
    auto residual = [&](const std::vector<double>& Hv, std::vector<double>& e) {
        std::fill(e.begin(), e.end(), 0.0);
        for (auto& lk : links) {
            const double q = link_flow(lk, Hv[lk.a] - Hv[lk.b]).first;
            lk.flow = q;
            auto ia = pos.find(lk.a), ib = pos.find(lk.b);
            if (ia != pos.end()) e[ia->second] -= q;
            if (ib != pos.end()) e[ib->second] += q;
        }
        for (const auto& nd : nodes) {
            auto it = pos.find(nd.idx);
            if (it != pos.end()) e[it->second] -= nd.demand;
        }
    };

    bool converged = nfree == 0;
    int it = 0;
    // Mass-balance tolerance (m³/s): one part in a million of the largest flow, so capillary
    // tubing is held to the same relative accuracy as a water main.
    const auto tol_q = [&] {
        double q_scale = 0.0;
        for (const auto& nd : nodes) q_scale = std::max(q_scale, std::abs(nd.demand));
        for (const auto& lk : links) q_scale = std::max(q_scale, std::abs(lk.flow));
        return std::min(tol_head, std::max(1e-6 * q_scale, 1e-15));
    };

    if (nfree) {
        for (it = 1; it <= max_iter; ++it) {
            for (auto& lk : links) {
                lk.fd =
                    friction_factor_lk(lk, std::max(std::abs(lk.flow), kMinAbsQ), mu, rho);
                refresh_link_fittings(lk);
            }

            std::vector<std::vector<double>> J(nfree, std::vector<double>(nfree, 0.0));
            std::vector<double> e(nfree, 0.0);
            for (auto& lk : links) {
                auto [q, p] = link_flow(lk, H[lk.a] - H[lk.b]);
                lk.flow = q;
                const int a = lk.a, b = lk.b;
                auto ia = pos.find(a), ib = pos.find(b);
                if (ia != pos.end()) {
                    e[ia->second] -= q;
                    J[ia->second][ia->second] -= p;
                    if (ib != pos.end()) J[ia->second][ib->second] += p;
                }
                if (ib != pos.end()) {
                    e[ib->second] += q;
                    J[ib->second][ib->second] -= p;
                    if (ia != pos.end()) J[ib->second][ia->second] += p;
                }
            }
            for (const auto& nd : nodes) {
                auto itp = pos.find(nd.idx);
                if (itp != pos.end()) e[itp->second] -= nd.demand;
            }

            const double enorm = max_abs(e);
            if (enorm < tol_q()) {
                // Balanced at the previous iterate's friction. Converged only if it still
                // balances with friction and K settled at these heads; else keep iterating.
                converged = finalize_flows(ctx, H, mu, rho) <= tol_q();
                if (converged) break;
                continue;
            }
            std::vector<double> neg_e(e.begin(), e.end());
            for (double& v : neg_e) v = -v;
            std::vector<double> dH;
            if (!lu_solve(J, neg_e, dH)) {
                ojson out = jerr("singular hydraulic system (disconnected network?)",
                                 "check that every node connects to a fixed-head node");
                out["iterations"] = it;
                return out;
            }

            // backtracking line search on the mass-imbalance residual
            const std::vector<double> base = H;
            double factor = 1.0;
            std::vector<double> etmp(nfree, 0.0);
            for (int ls = 0; ls < 30; ++ls) {
                for (int idx : free_idx) H[idx] = base[idx] + factor * dH[pos[idx]];
                residual(H, etmp);
                if (max_abs(etmp) < enorm || factor < 1e-6) break;
                factor *= 0.5;
            }
            // convergence is decided solely by the residual at the top of the
            // loop — never by a small step (a stalled line search must not
            // masquerade as converged).
        }
    }

    double max_imbalance = 0.0;
    int iterations_run = nfree ? std::min(it, max_iter) : 0;
    if (nfree && (!ctx.tees.empty() || !converged)) {
        split_tees(ctx);
        const auto drop = [&](size_t i, double q, double Ha, double Hb) {
            Link& lk = links[i];
            if (lk.closed) return Ha - Hb - q / kShutConductance;
            const double keep = lk.flow;
            lk.flow = q;
            lk.fd = friction_factor_lk(lk, std::max(std::abs(q), 1e-15), mu, rho);
            refresh_link_fittings(lk);
            const double sign = lk.pump.is_null() ? 0.0 : lk.pump["sign"].get<double>();
            const double gain = sign == 0.0 ? 0.0 : sign * pump_head(lk.pump, sign * q);
            const double out = Ha - Hb + gain - resistance(lk) * q * std::abs(q);
            lk.flow = keep;
            return out;
        };
        converged = false;
        for (int pass = 0; pass < 20 && !converged; ++pass) {
            const int used = solve_or_march(
                ctx, H, pos, drop, [&] { refresh_liquid_tees(ctx); }, max_iter);
            iterations_run += used;
            if (used == 0) break;
            converged = settle_check_valves(links, H);
        }
        reference_tees(ctx, H, [](const Link&) { return 1.0 / kG; });
        for (auto& lk : links) {
            lk.fd = friction_factor_lk(lk, std::max(std::abs(lk.flow), 1e-15), mu, rho);
            refresh_link_fittings(lk);
        }
        max_imbalance = worst_imbalance(ctx);
        converged = converged && max_imbalance <= tol_q();
    } else {
        max_imbalance = finalize_flows(ctx, H, mu, rho);
        converged = converged && max_imbalance <= tol_q();
    }
    if (converged) tee_warnings(ctx, [](const Link&) { return 1.0; }, rho);
    return assemble_result(ctx, nodes, links, H, fl, converged,
                           iterations_run, max_imbalance);
}

nlohmann::json run_loss_1d(const nlohmann::json& doc_in, const std::string& run_id, double rho,
                           double mu, double flow_m3s, double roughness_mm) {
    auto fail = [](const std::string& reason, const std::string& hint) {
        return nlohmann::json{{"ok", false}, {"reason", reason}, {"hint", hint}};
    };
    if (!doc_in.is_object() || !doc_in.value("runs", nlohmann::json()).is_array())
        return fail("invalid_piping", "piping must be an aicad.piping/1 document with runs");
    if (!(std::isfinite(rho) && rho > 0 && std::isfinite(mu) && mu > 0 &&
          std::isfinite(flow_m3s) && flow_m3s > 0))
        return fail("invalid_params", "the 1-D estimate needs positive rho, mu and flow");
    const ojson doc(doc_in);
    const ojson* run = nullptr;
    ojson ids = ojson::array();
    for (const auto& r : doc["runs"]) {
        if (!r.is_object() || r.value("suppressed", false)) continue;
        ids.push_back(r.value("id", ojson(nullptr)));
        if (r.value("id", ojson(nullptr)) == ojson(run_id)) run = &r;
    }
    if (!run)
        return fail("unknown_run", "no unsuppressed run '" + run_id + "' in the piping document; "
                                   "runs: " + ids.dump());
    ojson fluid = ojson::object();
    fluid["rho"] = rho;
    fluid["mu"] = mu;
    NetCtx ctx = build_network(doc, fluid, kSnapTolMm);
    if (!ctx.ok)
        return fail("invalid_piping", ctx.err.value("reason", std::string("piping network build "
                                                                          "failed")) +
                                          "; " + ctx.err.value("hint", std::string()));
    auto lk_it = std::find_if(ctx.links.begin(), ctx.links.end(),
                              [&](const Link& l) { return l.id == run_id; });
    if (lk_it == ctx.links.end())
        return fail("degenerate_run", "run '" + run_id + "' has zero length");
    const Link& lk = *lk_it;

    // Same friction law and fitting K-factors piping_solve applies to this link, evaluated at
    // the given flow. roughness_mm < 0 keeps the run's material roughness.
    const double v = flow_m3s / lk.area;
    const double Re = reynolds(v, lk.d_m, rho, mu);
    const double eps_m = roughness_mm >= 0.0 ? roughness_mm * 1e-3 : lk.eps;
    const double fd = darcy_friction(Re, eps_m / lk.d_m);
    const double q = 0.5 * rho * v * v;

    // Friction over the run's centreline measured corner to corner — the length piping_solve
    // (and Crane practice) uses — plus the K of every fitting and swept corner on the run.
    const double bend_r_mm = lk.bend_r_mm;
    const ojson& path = (*run)["path"];
    const double poly_mm = polyline_length_mm(path);
    int bends = 0;
    nlohmann::json fittings = nlohmann::json::array();
    double k_sum = 0.0;
    nlohmann::json warnings = nlohmann::json::array();
    auto add_fitting = [&](const nlohmann::json& id, const std::string& type, double K,
                           const std::string& method) {
        k_sum += K;
        fittings.push_back({{"id", id}, {"type", type}, {"K", K}, {"method", method},
                            {"dp_pa", K * q}});
    };
    for (const auto& lf : lk.fittings) {
        const auto k = link_fitting_K(lk, lf, fd, Re, true);
        if (!k) continue;
        add_fitting(nlohmann::json(lf.ft.value("id", ojson(nullptr))),
                    lf.ft.value("type", std::string()), k->first, k->second);
        if (!attributed_tee(lf.ft) || k->second.rfind("Crane", 0) != 0) continue;
        // One pipe alone does not say how the flow splits. Show what the split could make of it.
        const ojson& tp = lf.ft["params"];
        const auto area_of = [&](const ojson& id, double fallback) {
            for (const auto& l : ctx.links)
                if (ojson(l.id) == id) return l.area;
            return fallback;
        };
        const bool branch = tp["branch_run"] == ojson(run_id);
        const double a_run = branch ? area_of(tp["run_ids"][0], lk.area) : lk.area;
        const double beta = std::sqrt((branch ? lk.area : area_of(tp["branch_run"], lk.area)) / a_run);
        double lo = k->first, hi = k->first;
        for (int i = 0; i <= 10; ++i) {
            const double y = branch ? 0.5 + 0.05 * i : 0.05 * i;  // this pipe takes half or more
            const double ratio = branch ? beta * beta / y : 1 / (1 - y);  // main over own velocity
            for (const double K : {branch ? tee_dividing_branch(y, beta) : tee_dividing_run(y, beta),
                                   branch ? tee_combining_branch(y, beta) : tee_combining_run(y)})
                lo = std::min(lo, K * ratio * ratio), hi = std::max(hi, K * ratio * ratio);
        }
        warnings.push_back("tee " + pyutil::py_str(lf.ft.value("id", ojson(nullptr))) + " is given " +
                           "Crane's fixed K " + fmt_f(k->first, 2) + " (" + fmt_g(k->first * q, 3) +
                           " Pa) because one pipe alone does not say how the flow splits; with this "
                           "pipe carrying half the tee's flow or more it is between " + fmt_f(lo, 2) +
                           " and " + fmt_f(hi, 2) + " (" + fmt_g(lo * q, 3) + " to " +
                           fmt_g(hi * q, 3) + " Pa). piping_solve uses the solved split");
    }
    // Swept-arc take-out R·tan(θ/2) at each corner: what is left of the straight end legs.
    std::vector<double> takeout(path.size(), 0.0);
    for (size_t i = 1; i + 1 < path.size(); ++i) {
        const Vec3 a = to_vec3(path[i - 1]), b = to_vec3(path[i]), c = to_vec3(path[i + 1]);
        const double lab = dist3(a, b), lbc = dist3(b, c);
        if (lab <= 0.0 || lbc <= 0.0) continue;
        double cosang = 0.0;
        for (int k = 0; k < 3; ++k) cosang += (b[k] - a[k]) * (c[k] - b[k]);
        cosang = std::clamp(cosang / (lab * lbc), -1.0, 1.0);
        const double theta_deg = std::acos(cosang) * 180.0 / M_PI;
        if (theta_deg < 0.5) continue;
        ++bends;
        takeout[i] = bend_r_mm * std::tan(0.5 * theta_deg * M_PI / 180.0);
    }
    // Straight run from each end to the first bend's tangent point (the whole path if none).
    auto end_straight = [&](bool from_start) {
        double s = 0.0;
        const size_t n = path.size();
        for (size_t k = 1; k < n; ++k) {
            const size_t i = from_start ? k : n - 1 - k;  // vertex reached
            const size_t j = from_start ? k - 1 : n - k;  // vertex left
            s += dist3(to_vec3(path[j]), to_vec3(path[i]));
            if (takeout[i] > 0.0) return std::max(0.0, s - takeout[i]);
        }
        return s;
    };
    const double friction_pa = fd * (poly_mm * 1e-3) / lk.d_m * q;
    return {{"ok", true},
            {"run_id", run_id},
            {"inner_dia_mm", lk.d_m * 1000.0},
            {"velocity_ms", v},
            {"reynolds", Re},
            {"friction_factor", fd},
            {"roughness_mm", eps_m * 1000.0},
            {"material_roughness_mm", lk.eps * 1000.0},
            {"dynamic_pressure_pa", q},
            {"centreline_length_mm", poly_mm},
            {"bend_radius_mm", bend_r_mm},
            {"bends", bends},
            {"inlet_straight_mm", end_straight(true)},
            {"outlet_straight_mm", end_straight(false)},
            {"friction_pa", friction_pa},
            {"fittings", fittings},
            {"fittings_K", k_sum},
            {"fittings_pa", k_sum * q},
            {"total_pa", friction_pa + k_sum * q},
            {"warnings", warnings}};
}

ojson pressure_drop_report(const ojson& doc, const ojson& result_in,
                           const ojson& boundary, const ojson& fluid,
                           const ojson& pumps, double tol_mm) {
    if (!std::isfinite(tol_mm) || tol_mm <= 0)
        return jerr("tol_mm must be finite and > 0");
    ojson result = result_in;
    if (result.is_null()) {
        if (boundary.is_null()) {
            return jerr(
                "pressure_drop_report needs a solved 'result' or a 'boundary' to solve",
                "pass boundary=[{'node':'n0','pressure':<kPa>}, ...]");
        }
        result = solve(doc, boundary, fluid, pumps, "liquid", tol_mm);
    }
    if (!result.value("ok", false)) return result;
    if (!result.value("converged", false))
        return jerr("cannot report a non-converged piping solve",
                    "rerun piping_solve with valid connected boundaries");

    const ojson report_fluid =
        py_truthy(fluid) ? fluid : result.value("fluid", ojson(nullptr));
    const ojson fl = resolve_solver_fluid(report_fluid);
    if (!fl.value("ok", true) && fl.contains("reason")) return fl;
    const double rho = fl["rho"].get<double>();
    const double mu = fl["mu"].get<double>();
    NetCtx ctx = build_network(doc, fl, tol_mm);
    if (!ctx.ok) return ctx.err;

    std::map<std::string, ojson> link_res;
    for (const auto& lk : result["links"]) link_res[lk["id"].get<std::string>()] = lk;

    // The solve's own boundary nodes decide which open joints turn the flow.
    for (const auto& row : result.value("nodes", ojson::array()))
        for (auto& nd : ctx.nodes)
            if (row["id"] == nd.id) {
                nd.fixed = row.value("fixed", false);
                nd.demand = row.value("demand_m3h", 0.0);
            }
    add_joint_bends(ctx);
    collect_tees(ctx);
    for (auto& lk : ctx.links) {
        auto it = link_res.find(lk.id);
        if (it != link_res.end()) lk.flow = it->second["flow_m3h"].get<double>() / 3600.0;
    }
    split_tees(ctx);
    refresh_liquid_tees(ctx);
    std::vector<double> heads(ctx.nodes.size());  // the result already carries the node heads
    reference_tees(ctx, heads, [](const Link&) { return 1.0 / kG; });
    for (auto& lk : ctx.links) {
        lk.fd = friction_factor_lk(lk, std::max(std::abs(lk.flow), kMinAbsQ), mu, rho);
        refresh_link_fittings(lk);
    }
    add_tee_breakdown(ctx, [](const Link&) { return 1.0; });

    ojson segments = ojson::array();
    std::map<std::string, double> segment_loss_kpa;
    for (auto& lk : ctx.links) {
        auto it = link_res.find(lk.id);
        if (it == link_res.end()) {
            return jerr("solve result is missing link " + py_repr(lk.id),
                        "report doc and solve result must describe the same network");
        }
        const ojson& lr = it->second;
        const double q = lr["flow_m3h"].get<double>() / 3600.0;
        const double v = lk.area ? q / lk.area : 0.0;
        // friction component (fluids K_from_f / dP_from_K)
        const double k_fric = lk.d_m ? lk.fd * lk.length_m / lk.d_m : 0.0;
        const double dp_fric = k_fric * 0.5 * rho * std::abs(v) * std::abs(v);
        ojson breakdown = ojson::array();
        {
            ojson b = ojson::object();
            b["item"] = "pipe friction";
            b["K"] = pyround(k_fric, 4);
            b["dp_kpa"] = pyround(dp_fric / 1000.0, 4);
            b["method"] = std::string(Re_of(lk) < kReLaminar ? "laminar 64/Re fd=" : Re_of(lk) < kReTurbulent
                              ? "transition blend fd=" : "Colebrook fd=") + fmt_f(lk.fd, 5) +
                          ", L/D=" + fmt_f(lk.length_m / lk.d_m, 1);
            breakdown.push_back(std::move(b));
        }
        double seg_dp = dp_fric, k_fit = 0.0;
        // per-fitting K at the segment's fd, then its dP
        for (const auto& fb : lk.kbreak) {
            k_fit += fb["K"].get<double>();
            const double dp_k = fb["K"].get<double>() * 0.5 * rho * std::abs(v) * std::abs(v);
            ojson b = ojson::object();
            b["item"] = fb["type"];
            b["fitting"] = fb["fitting"];
            b["K"] = fb["K"];
            b["dp_kpa"] = pyround(dp_k / 1000.0, 4);
            b["method"] = fb["method"];
            breakdown.push_back(std::move(b));
            seg_dp += dp_k;
        }
        const double seg_dp_kpa = seg_dp / 1000.0;
        segment_loss_kpa[lk.id] = seg_dp_kpa;
        ojson seg = ojson::object();
        seg["id"] = lk.id;
        seg["from"] = lr["from"];
        seg["to"] = lr["to"];
        seg["length_mm"] = lr["length_mm"];
        seg["id_mm"] = lr["id_mm"];
        seg["flow_m3h"] = lr["flow_m3h"];
        seg["velocity_ms"] = lr["velocity_ms"];
        seg["k_friction"] = pyround(k_fric, 4);
        seg["k_fittings"] = pyround(k_fit, 4);
        seg["dp_kpa"] = pyround(seg_dp_kpa, 4);
        seg["breakdown"] = std::move(breakdown);
        segments.push_back(std::move(seg));
    }

    // Resolve the actual source-to-terminal topology from signed solved flow.
    // A network total is a path sum, never the sum of every link in the model.
    struct ReportArc {
        std::string link_id;
        std::string to;
        double loss_kpa = 0.0;
    };
    constexpr double kReportFlowEpsM3h = 1e-9;
    std::map<std::string, std::vector<ReportArc>> downstream;
    std::map<std::string, double> net_outflow_m3h;
    ojson diagnostics = ojson::array();
    for (const auto& lr : result["links"]) {
        const std::string id = lr["id"].get<std::string>();
        const std::string from = lr["from"].get<std::string>();
        const std::string to = lr["to"].get<std::string>();
        const double q_m3h = lr["flow_m3h"].get<double>();
        if (!std::isfinite(q_m3h)) {
            diagnostics.push_back("link " + id +
                                  " has non-finite solved flow; path direction is undefined");
            continue;
        }
        if (std::abs(q_m3h) <= kReportFlowEpsM3h) {
            diagnostics.push_back("link " + id +
                                  " has zero solved flow and was excluded from path totals");
            continue;
        }
        const bool forward = q_m3h > 0.0;
        const std::string& upstream = forward ? from : to;
        const std::string& downstream_node = forward ? to : from;
        auto loss_it = segment_loss_kpa.find(id);
        if (loss_it == segment_loss_kpa.end()) {
            return jerr("solve result contains unknown link " + py_repr(id),
                        "report doc and solve result must describe the same network");
        }
        downstream[upstream].push_back({id, downstream_node, loss_it->second});
        net_outflow_m3h[upstream] += std::abs(q_m3h);
        net_outflow_m3h[downstream_node] -= std::abs(q_m3h);
    }

    std::vector<std::string> sources;
    std::vector<std::string> terminals;
    std::map<std::string, std::string> terminal_kind;
    for (const auto& node : result.value("nodes", ojson::array())) {
        const std::string id = node["id"].get<std::string>();
        const double demand_m3h = node.value("demand_m3h", 0.0);
        const bool fixed = node.value("fixed", false);
        const double net_out = net_outflow_m3h[id];
        if ((fixed && net_out > kReportFlowEpsM3h) ||
            demand_m3h < -kReportFlowEpsM3h) {
            sources.push_back(id);
        }
        if (demand_m3h > kReportFlowEpsM3h) {
            terminals.push_back(id);
            terminal_kind[id] = "demand";
        } else if (fixed && net_out < -kReportFlowEpsM3h) {
            terminals.push_back(id);
            terminal_kind[id] = "fixed_pressure_sink";
        }
    }
    if (sources.empty()) {
        diagnostics.push_back(
            "no solved-flow source could be identified (expected a fixed node with net "
            "outflow or a negative-demand injection)");
    }
    if (terminals.empty()) {
        diagnostics.push_back(
            "no demand terminal or fixed-pressure sink could be identified");
    }

    constexpr size_t kMaxReportPaths = 4096;
    ojson paths = ojson::array();
    std::map<std::string, bool> reached_terminal;
    std::vector<std::string> link_path;
    std::vector<std::string> node_path;
    std::map<std::string, bool> visited;
    bool truncated = false;
    double governing_total = -1.0;
    ojson governing_path = nullptr;
    for (const std::string& source : sources) {
        for (const std::string& terminal : terminals) {
            link_path.clear();
            node_path = {source};
            visited.clear();
            visited[source] = true;
            std::function<void(const std::string&, double)> walk =
                [&](const std::string& node, double total_kpa) {
                    if (paths.size() >= kMaxReportPaths) {
                        truncated = true;
                        return;
                    }
                    if (node == terminal) {
                        ojson path = ojson::object();
                        path["source_node"] = source;
                        path["terminal_node"] = terminal;
                        path["terminal_kind"] = terminal_kind[terminal];
                        path["link_ids"] = link_path;
                        path["node_ids"] = node_path;
                        path["total_dp_kpa"] = pyround(total_kpa, 4);
                        reached_terminal[terminal] = true;
                        if (total_kpa > governing_total) {
                            governing_total = total_kpa;
                            governing_path = path;
                        }
                        paths.push_back(std::move(path));
                        return;
                    }
                    auto it = downstream.find(node);
                    if (it == downstream.end()) return;
                    for (const ReportArc& arc : it->second) {
                        if (visited[arc.to]) continue;
                        visited[arc.to] = true;
                        link_path.push_back(arc.link_id);
                        node_path.push_back(arc.to);
                        walk(arc.to, total_kpa + arc.loss_kpa);
                        node_path.pop_back();
                        link_path.pop_back();
                        visited[arc.to] = false;
                        if (truncated) return;
                    }
                };
            walk(source, 0.0);
            if (truncated) break;
        }
        if (truncated) break;
    }
    if (truncated) {
        diagnostics.push_back(
            "source-to-terminal path enumeration exceeded 4096 simple paths; "
            "the governing path is not proven");
    }
    for (const std::string& terminal : terminals) {
        if (!reached_terminal[terminal]) {
            diagnostics.push_back("terminal " + terminal +
                                  " has no directed solved-flow path from an identified source");
        }
    }
    bool every_terminal_reached = !terminals.empty();
    for (const std::string& terminal : terminals)
        every_terminal_reached = every_terminal_reached && reached_terminal[terminal];
    const bool path_complete = !paths.empty() && !truncated && every_terminal_reached;

    ojson fluid_out = ojson::object();
    fluid_out["name"] = fl.value("name", std::string("custom"));
    fluid_out["rho"] = fl["rho"];
    fluid_out["mu"] = fl["mu"];
    fluid_out["source"] = fl.value("source", ojson(nullptr));
    fluid_out["phase"] = fl.value("phase", std::string("liquid"));

    ojson warnings = ctx.warnings;
    for (const auto& diagnostic : diagnostics) warnings.push_back(diagnostic);
    ojson path_analysis = ojson::object();
    path_analysis["complete"] = path_complete;
    path_analysis["sources"] = sources;
    path_analysis["terminals"] = terminals;
    path_analysis["path_count"] = paths.size();
    path_analysis["diagnostics"] = diagnostics;

    ojson out = ojson::object();
    out["ok"] = path_complete;
    out["fluid"] = std::move(fluid_out);
    out["segments"] = std::move(segments);
    out["path_totals"] = std::move(paths);
    out["governing_path"] = governing_path;
    out["total_dp_kpa"] =
        path_complete ? ojson(pyround(governing_total, 4)) : ojson(nullptr);
    out["path_analysis"] = std::move(path_analysis);
    out["converged"] = true;
    out["warnings"] = std::move(warnings);
    out["hint"] =
        path_complete
            ? ojson(nullptr)
            : ojson("select or correct a source-to-demand flow path before sizing a pump");
    if (!path_complete) {
        out["reason"] =
            "pressure-drop path total is ambiguous or incomplete; per-segment details remain "
            "available";
    }
    out["next_actions"] = ojson::array(
        {"use governing_path.total_dp_kpa for the worst resolved source-to-demand path"});
    return out;
}

// ── compressible (gas) network solve ──────────────────────────────────────────
// Isothermal-compressible sibling of the head solve: the nodal potential is φ = P_abs² (Pa²).
// Each link follows the exact isothermal relation for a real gas,
//   (ṁ/A)²·(Z·R·T/M)·[(f·L/D + ΣK)·(eˢ−1)/s + 2·ln(P1/P2)] = P1² − eˢ·P2²,
//   s = 2·g·(z2−z1)·M/(Z·R·T),
// up to the pressure where the outlet velocity reaches sqrt(Z·R·T/M) and the pipe chokes. Z is
// taken at the link's mean pressure; fitting losses are spread along the pipe.

namespace {

constexpr double kPhiJacFloorFrac = 1e-9;  // |Δφ| floor fraction in the Jacobian only

struct GasModelRef {
    std::string name;  // canonical name, "" for a caller-supplied gas (Z = 1, constant mu)
    double M = 0.0, T = 0.0, mu = 0.0;
};

struct GasLinkState {
    double mdot = 0.0;             // kg/s, a→b positive
    double dma = 0.0, dmb = 0.0;   // dṁ/dφ_a, dṁ/dφ_b
    double Z = 1.0;
    double p_exit = 0.0;           // absolute pressure at the pipe's outlet end (Pa)
    bool choked = false;
};

double gas_friction_factor(const Link& lk, double mdot_abs) {
    if (lk.area <= 0) return 0.02;
    return darcy_friction(mdot_abs * lk.d_m / (lk.area * lk.mu), lk.eps / lk.d_m);
}

double gas_mean_pressure(double p1, double p2) {
    return 2.0 / 3.0 * (p1 + p2 - p1 * p2 / (p1 + p2));
}

// `drop` (optional) receives the link equation for the flow lk.flow in P² units: zero when the
// flow fits the two end potentials.
GasLinkState gas_link_flow(Link& lk, double phi_a, double phi_b, double rise_ab,
                           const GasModelRef& gas, double phi_floor, double* drop = nullptr) {
    phi_a = std::max(phi_a, 1.0), phi_b = std::max(phi_b, 1.0);
    GasLinkState out;
    const double K = lk.fd * lk.length_m / lk.d_m + lk.kfit;
    const double pa = std::sqrt(phi_a), pb = std::sqrt(phi_b);
    if (!gas.name.empty())
        out.Z = gas_state(gas.name, gas.T, gas_mean_pressure(pa, pb)).Z;
    const auto solve = [&] {
        const double rt = out.Z * R_UNIVERSAL * gas.T / gas.M;  // c² of isothermal sound
        const double s_ab = 2.0 * kG * rise_ab / rt;
        const bool fwd = phi_a >= std::exp(s_ab) * phi_b;
        const double s = fwd ? s_ab : -s_ab, es = std::exp(s);
        const double p1 = fwd ? pa : pb, p2_in = fwd ? pb : pa;
        const double Ke = std::max(K, 1e-6) * (std::abs(s) > 1e-9 ? (es - 1) / s : 1.0);
        // Choked outlet ratio x = P2/P1: x²·(Ke − 2·ln x + eˢ) = 1.
        double lo = 1e-12, hi = 1.0;
        for (int i = 0; i < 60; ++i) {
            const double x = 0.5 * (lo + hi);
            (x * x * (Ke - 2.0 * std::log(x) + es) < 1.0 ? lo : hi) = x;
        }
        const double p2c = lo * p1;
        out.choked = p2_in < p2c;
        const double p2 = out.choked ? p2c : p2_in;
        out.p_exit = p2;
        const double drive = std::max(p1 * p1 - es * p2 * p2, 0.0);
        const double c = rt / (lk.area * lk.area), D = c * (Ke + 2.0 * std::log(p1 / p2));
        const double m = std::sqrt(drive / D);
        if (drop) {
            const double want = lk.flow;
            const double loss = c * Ke * want * std::abs(want);
            const double speed_up = c * 2.0 * std::log(pa / pb) * want * want;
            *drop = out.choked ? ((fwd ? m : -m) - want) * 2.0 * D * m
                               : phi_a - std::exp(s_ab) * phi_b -
                                     (s_ab == s ? 1.0 : std::exp(s_ab)) * loss - speed_up;
        }
        double d1, d2;  // dṁ/dφ at the upstream and downstream ends
        double mag = m;
        if (out.choked) {
            // Constant for a given inlet pressure; a hair of slope keeps the Jacobian regular.
            const double back = 1.0 - (p2_in * p2_in) / (p2c * p2c);
            mag = m * (1.0 + 1e-7 * back);
            d1 = m / (2.0 * p1 * p1);
            d2 = -1e-7 * m / (p2c * p2c);
        } else {
            const double mf = std::sqrt(std::max(drive, phi_floor) / D);
            d1 = (1.0 / D - drive / (D * D) * c / (p1 * p1)) / (2.0 * mf);
            d2 = -(es / D - drive / (D * D) * c / (p2 * p2)) / (2.0 * mf);
        }
        out.mdot = fwd ? mag : -mag;
        out.dma = fwd ? d1 : -d2;
        out.dmb = fwd ? d2 : -d1;
        return fwd ? gas_mean_pressure(p1, p2) : gas_mean_pressure(p2, p1);
    };
    const double pm = solve();
    if (out.choked && !gas.name.empty()) {  // Z at the pressure the pipe really runs at
        out.Z = gas_state(gas.name, gas.T, pm).Z;
        solve();
    }
    lk.closed = lk.check != 0 && out.mdot * lk.check < 0;
    if (lk.closed) {
        const double g = 1e-9 * std::max(out.dma, -out.dmb);
        out.mdot = g * (phi_a - phi_b);
        out.dma = g, out.dmb = -g;
        out.choked = false;
    }
    return out;
}

// Fixed absolute-pressure² nodes + mass demands; reuses Node.head for φ and
// Node.demand for the mass demand (kg/s leaving).
ojson apply_gas_boundary(NetCtx& ctx, const ojson& boundary, double tol,
                         double rho_std) {
    const ojson bcs = boundary_list(boundary);
    if (!bcs.is_array() || bcs.empty())
        return jerr("gas boundary conditions must be a non-empty list");
    int n_fixed = 0;
    std::map<int, std::string> assigned;
    for (const auto& bc : bcs) {
        if (ojson err = validate_boundary_ref(bc); !err.is_null()) return err;
        const int conditions = static_cast<int>(bc.contains("pressure_abs")) +
                               static_cast<int>(bc.contains("pressure")) +
                               static_cast<int>(bc.contains("mass_demand")) +
                               static_cast<int>(bc.contains("std_demand")) +
                               static_cast<int>(bc.contains("demand"));
        if (conditions != 1) {
            return jerr(
                "each gas boundary condition must specify exactly one value",
                "use pressure_abs, pressure, mass_demand, std_demand, or demand");
        }
        const char* key = bc.contains("pressure_abs") ? "pressure_abs"
                          : bc.contains("pressure")   ? "pressure"
                          : bc.contains("mass_demand") ? "mass_demand"
                          : bc.contains("std_demand")  ? "std_demand"
                                                       : "demand";
        if (!finite_number(bc[key]))
            return jerr(std::string("gas boundary ") + key + " must be finite");
        double p_abs = 0.0;
        const bool fixed = std::string(key) == "pressure_abs" ||
                           std::string(key) == "pressure";
        if (fixed) {
            p_abs = std::string(key) == "pressure_abs"
                        ? bc[key].get<double>() * 1000.0
                        : bc[key].get<double>() * 1000.0 + P_ATM;
            if (!std::isfinite(p_abs) || p_abs <= 0)
                return jerr("gas boundary absolute pressure must be > 0 Pa");
        }

        const int idx = resolve_node(bc, ctx, tol);
        if (idx < 0) {
            return jerr("boundary reference " + py_repr(bc) + " did not resolve to a node",
                        "use {'node':'n0'} / {'at':[x,y,z]} / {'run':'r1','end':'start'}");
        }
        Node& nd = ctx.nodes[idx];
        auto prior = assigned.find(idx);
        if (prior != assigned.end() &&
            (fixed || prior->second == "fixed")) {
            return jerr("node " + nd.id +
                        " has conflicting or duplicate gas boundary conditions");
        }
        if (fixed) {
            assigned[idx] = "fixed";
            nd.fixed = true;
            nd.head = p_abs * p_abs;
            if (!std::isfinite(nd.head)) {
                return jerr("gas boundary pressure-squared conversion overflowed");
            }
            ++n_fixed;
        } else {
            assigned[idx] = "demand";
            if (std::string(key) == "mass_demand")
                nd.demand += bc[key].get<double>() / 3600.0;
            else
                nd.demand += bc[key].get<double>() * rho_std / 3600.0;
        }
    }
    if (n_fixed == 0) {
        return jerr("gas network under-constrained: no fixed-pressure node",
                    "give at least one boundary with 'pressure' (kPa gauge) or "
                    "'pressure_abs'");
    }
    return nullptr;
}

ojson assemble_gas_result(const NetCtx& ctx, const std::vector<double>& phi,
                          const std::vector<GasLinkState>& state, const ojson& fl,
                          const GasModelRef& gas, double rho_std, bool converged, int it,
                          double max_imbalance) {
    const auto& nodes = ctx.nodes;
    ojson node_out = ojson::array();
    for (const auto& nd : nodes) {
        const double p_abs = std::sqrt(std::max(phi[nd.idx], 0.0));
        ojson row = ojson::object();
        row["id"] = nd.id;
        row["xyz"] = ojson::array({nd.xyz[0], nd.xyz[1], nd.xyz[2]});
        row["fixed"] = nd.fixed;
        row["pressure_abs_kpa"] = pyround(p_abs / 1000.0, 3);
        row["pressure_kpa"] = pyround((p_abs - P_ATM) / 1000.0, 3);
        row["mass_demand_kgh"] = pyround(nd.demand * 3600.0, 5);
        node_out.push_back(std::move(row));
    }
    ojson link_out = ojson::array();
    ojson warnings = ctx.warnings;
    std::string choked;
    double p_top = 0.0;
    for (double v : phi) p_top = std::max(p_top, std::sqrt(std::max(v, 0.0)));
    if (!gas.name.empty()) {
        const ojson ok = fluid_properties(gas.name, gas.T, p_top);
        if (!ok.value("ok", false))
            warnings.push_back("at the highest line pressure: " +
                               ok.value("reason", std::string("no gas properties")));
    }
    for (size_t i = 0; i < ctx.links.size(); ++i) {
        const Link& lk = ctx.links[i];
        const GasLinkState& st = state[i];
        const double m = lk.flow;
        const double p_a = std::sqrt(std::max(phi[lk.a], 0.0));
        const double p_b = std::sqrt(std::max(phi[lk.b], 0.0));
        const double p_in = m >= 0 ? p_a : p_b;
        const double rt = st.Z * R_UNIVERSAL * gas.T / gas.M;
        const double v = m * rt / (lk.area * gas_mean_pressure(p_in, st.p_exit));
        const double Re = std::abs(m) * lk.d_m / (lk.area * lk.mu);
        ojson row = ojson::object();
        row["id"] = lk.id;
        row["from"] = nodes[lk.a].id;
        row["to"] = nodes[lk.b].id;
        row["length_mm"] = pyround(lk.length_m * 1000.0, 2);
        row["id_mm"] = pyround(lk.d_m * 1000.0, 3);
        row["mass_flow_kgh"] = pyround(m * 3600.0, 6);
        row["std_flow_nm3h"] = rho_std ? ojson(pyround(m / rho_std * 3600.0, 5)) : ojson(0.0);
        row["velocity_ms"] = pyround(v, 4);
        row["reynolds"] = pyround(Re, 1);
        row["friction_factor"] = pyround(lk.fd, 5);
        row["dp_kpa"] = pyround((p_a - p_b) / 1000.0, 4);
        const double dyn = 0.5 * v * std::abs(v);  // tee loss as a K on the mean velocity
        const double rho_mean = m != 0 ? std::abs(m / (lk.area * v)) : 0.0;
        const double k_tee = dyn != 0 ? lk.tee_dh / (2.0 * gas_mean_pressure(p_in, st.p_exit) *
                                                    rho_mean * dyn) : 0.0;
        row["k_total"] = pyround(lk.kfit + k_tee, 4);
        row["Z"] = pyround(st.Z, 4);
        // Isothermal flow chokes where the outlet velocity reaches sqrt(Z·R·T/M).
        const double mach = std::abs(m) * std::sqrt(rt) / (lk.area * st.p_exit);
        row["outlet_mach"] = pyround(mach, 4);
        row["choked"] = st.choked;
        if (lk.check != 0) row["check_valve"] = lk.closed ? "closed" : "open";
        if (ojson w = transition_warning(lk); !w.is_null()) warnings.push_back(std::move(w));
        if (st.choked) {
            choked += (choked.empty() ? "" : ", ") + lk.id;
            row["exit_pressure_abs_kpa"] = pyround(st.p_exit / 1000.0, 3);
            warnings.push_back(lk.id + ": choked: the flow is at its limit, the pressure at the "
                               "pipe's outlet stays at " + fmt_f(st.p_exit / 1000.0, 1) +
                               " kPa absolute, and lowering the downstream pressure adds no flow");
        }
        if (mach > 0.3)
            warnings.push_back(lk.id + ": outlet Mach " + fmt_f(mach, 2) +
                               " is above 0.3; the flow is taken as isothermal, and a short "
                               "insulated pipe can pass a few percent more or less");
        link_out.push_back(std::move(row));
    }
    ojson next_actions =
        converged
            ? ojson::array({"deliver node pressures + mass/standard flows"})
            : ojson::array(
                  {"verify every run endpoint meets another run or a fixed-pressure "
                   "boundary node"});
    ojson fluid_out = ojson::object();
    fluid_out["name"] = fl.value("name", std::string("custom"));
    fluid_out["phase"] = "gas";
    fluid_out["molar_mass"] = gas.M;
    fluid_out["T_K"] = pyround(gas.T, 3);
    fluid_out["mu"] = gas.mu;
    fluid_out["rho_std_kgm3"] = pyround(rho_std, 5);
    fluid_out["source"] = fl.value("source", ojson(nullptr));

    const bool asks = std::any_of(nodes.begin(), nodes.end(), [](const Node& nd) { return nd.demand != 0.0; });
    ojson out = ojson::object();
    out["ok"] = converged;
    if (!converged)
        out["reason"] = choked.empty() || !asks ? "gas piping solver did not converge"
                                       : "the demand is more than the network can pass: " +
                                             choked + " is choked at its largest possible flow";
    out["network_type"] = "gas";
    out["converged"] = converged;
    out["iterations"] = it;
    out["max_imbalance_kgh"] =
        std::isfinite(max_imbalance) ? ojson(pyround(max_imbalance * 3600.0, 9)) : ojson(nullptr);
    out["fluid"] = std::move(fluid_out);
    out["assumptions"] = ojson::array(
        {"steady and isothermal at the given temperature",
         gas.name.empty() ? "ideal gas (Z=1), constant viscosity"
                          : "real gas: Z from the Lee-Kesler equation at each pipe's mean pressure",
         "gas acceleration, height and choking included; fitting losses spread along the pipe", kLossSpread});
    out["nodes"] = std::move(node_out);
    out["links"] = std::move(link_out);
    out["warnings"] = std::move(warnings);
    out["hint"] = converged ? ojson(nullptr)
                  : !choked.empty()
                      ? ojson("raise the supply pressure, enlarge the choked pipe or cut the demand")
                      : ojson("gas solve did not converge in " + std::to_string(it) +
                              " iterations (max node imbalance " +
                              fmt_g(max_imbalance * 3600.0, 3) + " kg/h)");
    out["next_actions"] = next_actions;
    return out;
}

}  // namespace

ojson solve_gas(const ojson& doc, const ojson& boundary, const ojson& fluid,
                double tol_mm, int max_iter) {
    if (!std::isfinite(tol_mm) || tol_mm <= 0 || max_iter <= 0) {
        return jerr("tol_mm and max_iter must be finite and > 0");
    }
    const auto verrs = validate_piping(doc);
    if (!verrs.empty()) {
        ojson errs = ojson::array();
        for (const auto& e : verrs) errs.push_back(e);
        ojson out = jerr("piping document failed schema validation",
                         "run engine.piping.schema.validate(doc) and fix the errors");
        out["errors"] = std::move(errs);
        return out;
    }

    const ojson fl = resolve_solver_fluid(fluid);
    if (!fl.value("ok", true) && fl.contains("reason")) return fl;
    if (fl.value("phase", std::string()) != "gas" ||
        !py_truthy(fl.value("molar_mass", ojson(nullptr)))) {
        return jerr("gas network solve needs a named compressible fluid with a molar mass",
                    "pass fluid={'name':'natural_gas','T':288.15,'P':<line Pa>} "
                    "(also air/methane/nitrogen/carbon_dioxide)");
    }
    GasModelRef gas;
    gas.M = fl["molar_mass"].get<double>();
    gas.T = py_truthy(fl.value("T_K", ojson(nullptr))) ? fl["T_K"].get<double>() : STD_T;
    gas.mu = fl["mu"].get<double>();
    // Caller-supplied rho/mu stay the caller's; only a looked-up gas gets the built-in Z.
    if (fl.value("backend", std::string()) == "builtin") gas.name = fl["name"].get<std::string>();
    const double rho_std = STD_P * gas.M / (R_UNIVERSAL * STD_T);

    NetCtx ctx = build_network(doc, fl, tol_mm);
    if (!ctx.ok) return ctx.err;
    if (ojson err = apply_gas_boundary(ctx, boundary, tol_mm, rho_std); !err.is_null())
        return err;
    if (ojson err = validate_anchored_components(ctx, "pressure"); !err.is_null())
        return err;
    add_joint_bends(ctx);
    collect_tees(ctx);

    std::vector<Node>& nodes = ctx.nodes;
    std::vector<Link>& links = ctx.links;
    for (auto& lk : links) lk.flow = 1e-3;  // kg/s seed

    std::vector<int> free_idx;
    for (const auto& nd : nodes)
        if (!nd.fixed) free_idx.push_back(nd.idx);
    std::map<int, int> pos;
    for (int k = 0; k < static_cast<int>(free_idx.size()); ++k) pos[free_idx[k]] = k;
    const int nfree = static_cast<int>(free_idx.size());

    double phi0 = 0.0;
    int nfixed = 0;
    for (const auto& nd : nodes)
        if (nd.fixed) {
            phi0 += nd.head;
            ++nfixed;
        }
    phi0 /= nfixed;
    std::vector<double> phi(nodes.size());
    for (const auto& nd : nodes) phi[nd.idx] = nd.fixed ? nd.head : phi0;
    const double phi_floor = std::max(kPhiJacFloorFrac * phi0, 1.0);

    std::vector<GasLinkState> state(links.size());
    const auto flow_of = [&](size_t i, const std::vector<double>& p) {
        Link& lk = links[i];
        const double rise = (nodes[lk.b].xyz[2] - nodes[lk.a].xyz[2]) / 1000.0;
        state[i] = gas_link_flow(lk, p[lk.a], p[lk.b], rise, gas, phi_floor);
        return state[i].mdot;
    };
    // Tee losses, friction and fitting K at the present flows and pressures.
    const auto p_mean = [&](const Link& lk) {
            return std::sqrt(std::max(0.5 * (phi[lk.a] + phi[lk.b]), 1.0));
    };
    const auto density = [&](const Link& lk) {
        const double z = state[&lk - links.data()].Z;
        return p_mean(lk) * gas.M / (z * R_UNIVERSAL * gas.T);
    };
    const auto refresh_link = [&](Link& lk) {
        if (!gas.name.empty()) lk.mu = gas_state(gas.name, gas.T, p_mean(lk)).mu;
        lk.fd = gas_friction_factor(lk, std::max(std::abs(lk.flow), 1e-12));
        refresh_link_fittings(lk);
    };
    const auto refresh = [&] {
        for (auto& lk : links) refresh_link(lk);
    };
    const auto tolerance = [&] {
        double scale = 0.0;
        for (const auto& nd : nodes) scale = std::max(scale, std::abs(nd.demand));
        for (const auto& lk : links) scale = std::max(scale, std::abs(lk.flow));
        return std::max(1e-7 * scale, 1e-15);
    };

    auto residual = [&](const std::vector<double>& phiv, std::vector<double>& e) {
        std::fill(e.begin(), e.end(), 0.0);
        for (size_t i = 0; i < links.size(); ++i) {
            Link& lk = links[i];
            const double m = flow_of(i, phiv);
            lk.flow = m;
            auto ia = pos.find(lk.a), ib = pos.find(lk.b);
            if (ia != pos.end()) e[ia->second] -= m;
            if (ib != pos.end()) e[ib->second] += m;
        }
        for (const auto& nd : nodes) {
            auto it = pos.find(nd.idx);
            if (it != pos.end()) e[it->second] -= nd.demand;
        }
    };

    // Settle mass flows against Reynolds-dependent friction at the current potentials;
    // returns the max free-node imbalance (kg/s), or infinity if the flows never settled.
    auto settle = [&]() {
        bool settled = false;
        for (int i = 0; i < 200 && !settled; ++i) {
            double dmax = 0.0, qmax = 0.0;
            refresh();
            for (size_t k = 0; k < links.size(); ++k) {
                const double m = flow_of(k, phi);
                dmax = std::max(dmax, std::abs(m - links[k].flow));
                qmax = std::max(qmax, std::abs(m));
                links[k].flow = m;
            }
            settled = dmax <= 1e-9 * qmax;
        }
        if (!settled) return std::numeric_limits<double>::infinity();
        std::vector<double> e(nfree, 0.0);
        residual(phi, e);
        return max_abs(e);
    };

    bool converged = nfree == 0;
    int it = 0;
    if (nfree) {
        for (it = 1; it <= max_iter; ++it) {
            refresh();

            std::vector<std::vector<double>> J(nfree, std::vector<double>(nfree, 0.0));
            std::vector<double> e(nfree, 0.0);
            residual(phi, e);
            for (size_t i = 0; i < links.size(); ++i) {
                auto ia = pos.find(links[i].a), ib = pos.find(links[i].b);
                const double da = state[i].dma, db = state[i].dmb;
                if (ia != pos.end()) {
                    J[ia->second][ia->second] -= da;
                    if (ib != pos.end()) J[ia->second][ib->second] -= db;
                }
                if (ib != pos.end()) {
                    J[ib->second][ib->second] += db;
                    if (ia != pos.end()) J[ib->second][ia->second] += da;
                }
            }

            const double enorm = max_abs(e);
            if (enorm < tolerance()) {
                converged = settle() <= tolerance();  // with friction at the settled flow
                if (converged) break;
                continue;
            }
            std::vector<double> neg_e(e.begin(), e.end());
            for (double& v : neg_e) v = -v;
            std::vector<double> dphi;
            if (!lu_solve(J, neg_e, dphi)) {
                ojson out = jerr("singular gas system (disconnected network?)",
                                 "check that every node connects to a fixed-pressure node");
                out["iterations"] = it;
                return out;
            }

            const std::vector<double> base = phi;
            double factor = 1.0;
            std::vector<double> etmp(nfree, 0.0);
            for (int ls = 0; ls < 40; ++ls) {
                for (int idx : free_idx) {
                    const double cand = base[idx] + factor * dphi[pos[idx]];
                    phi[idx] = std::max(cand, 1.0);  // keep P² > 0 (physical)
                }
                residual(phi, etmp);
                if (max_abs(etmp) < enorm || factor < 1e-6) break;
                factor *= 0.5;
            }
        }
    }

    double max_imbalance = settle();
    int iterations_run = nfree ? std::min(it, max_iter) : 0;
    // Large flows through short pipes leave the pressure differences below what a double can
    // resolve, so the nodal pass stalls just above the tolerance; with the flows themselves
    // as unknowns that rounding does not matter.
    if (nfree && (!converged || !ctx.tees.empty())) {
        split_tees(ctx);
        const auto drop = [&](size_t i, double m, double phi_a, double phi_b) {
            Link& lk = links[i];
            if (lk.closed) return (phi_a - phi_b) - m * phi0 / (1e-9 * tolerance() * 1e7);
            const double keep = lk.flow, rise = (nodes[lk.b].xyz[2] - nodes[lk.a].xyz[2]) / 1000.0;
            lk.flow = m;
            refresh_link(lk);
            double out = 0.0;
            state[i] = gas_link_flow(lk, phi_a, phi_b, rise, gas, phi_floor, &out);
            lk.closed = false;  // moved only by settle_check_valves
            lk.flow = keep;
            return out;
        };
        const auto scale = [&](const Link& lk) {
            return 2.0 * p_mean(lk) * density(lk);  // Δ(P²) = 2·P·ρ·loss
        };
        converged = false;
        for (int pass = 0; pass < 20 && !converged; ++pass) {
            const int used = solve_or_march(
                ctx, phi, pos, drop,
                [&] { refresh_tees(ctx, density, scale); },
                max_iter);
            iterations_run += used;
            if (used == 0) break;
            converged = settle_check_valves(links, phi);
        }
        reference_tees(ctx, phi, scale);
        for (size_t i = 0; i < links.size(); ++i) {
            refresh_link(links[i]);
            if (!links[i].closed) drop(i, links[i].flow, phi[links[i].a], phi[links[i].b] + links[i].tee_dh);
        }
        max_imbalance = worst_imbalance(ctx);
    }
    for (double value : phi)
        converged = converged && std::isfinite(value) && value > 0;
    converged = converged && std::isfinite(max_imbalance) && max_imbalance <= tolerance();

    if (converged) tee_warnings(ctx, density, 0.0);
    return assemble_gas_result(ctx, phi, state, fl, gas, rho_std, converged, iterations_run,
                               max_imbalance);
}

// ── pump/system operating point + NPSH margin ─────────────────────────────────

namespace {

double system_head(const ojson& system, double q_m3h) {
    const double h0 = system.value("static_head_m", ojson(0.0)).is_number()
                          ? system["static_head_m"].get<double>()
                          : 0.0;
    const double k =
        system.value("k", ojson(0.0)).is_number() ? system["k"].get<double>() : 0.0;
    return h0 + k * q_m3h * q_m3h;
}

// Piecewise-linear interpolation of [[x,y],...] (sorted by x); NaN outside.
constexpr double kNoInterp = std::numeric_limits<double>::quiet_NaN();
double interp_curve(const ojson& pts, double x) {
    if (!pts.is_array() || pts.empty()) return kNoInterp;
    const auto x_at = [&](size_t i) { return pts[i][0].get<double>(); };
    const auto y_at = [&](size_t i) { return pts[i][1].get<double>(); };
    if (x < x_at(0) || x > x_at(pts.size() - 1)) return kNoInterp;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        const double x0 = x_at(i), y0 = y_at(i);
        const double x1 = x_at(i + 1), y1 = y_at(i + 1);
        if (x0 <= x && x <= x1 && x1 > x0) return y0 + (x - x0) * (y1 - y0) / (x1 - x0);
    }
    return y_at(pts.size() - 1);
}

// Fit static + k·Q² from a network solve at a reference demand. Returns
// (system, derived_meta) or (null, contract-shaped err).
std::pair<ojson, ojson> derive_system_curve(const ojson& doc, const ojson& boundary,
                                            const ojson& fluid,
                                            const ojson& q_ref_m3h) {
    const double q_ref =
        q_ref_m3h.is_null() ? 50.0
                            : (finite_number(q_ref_m3h)
                                   ? q_ref_m3h.get<double>()
                                   : std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(q_ref) || q_ref <= 0) {
        return {nullptr, jerr("q_ref_m3h must be finite and > 0")};
    }
    const ojson bcs = boundary_list(boundary);
    if (!bcs.is_array()) {
        return {nullptr, jerr("cannot derive a system curve",
                              "boundary must be a list")};
    }
    int demand_count = 0;
    int fixed_count = 0;
    ojson terminal_pressure_kpa = nullptr;
    ojson probe = ojson::array();
    for (const auto& bc : bcs) {
        ojson b = bc;
        if (bc.is_object() &&
            (bc.contains("demand") || bc.contains("demand_lps"))) {
            ++demand_count;
            b = ojson::object();
            for (auto it = bc.begin(); it != bc.end(); ++it)
                if (it.key() != "demand" && it.key() != "demand_lps")
                    b[it.key()] = it.value();
            b["demand"] = q_ref;
            if (bc.contains("terminal_pressure_kpa")) {
                if (!finite_number(bc["terminal_pressure_kpa"]) ||
                    bc["terminal_pressure_kpa"].get<double>() <=
                        -P_ATM / 1000.0) {
                    return {nullptr,
                            jerr("terminal_pressure_kpa must be finite and imply "
                                 "positive absolute pressure")};
                }
                terminal_pressure_kpa = bc["terminal_pressure_kpa"];
            }
        } else if (bc.is_object() &&
                   (bc.contains("pressure") || bc.contains("head"))) {
            ++fixed_count;
        }
        probe.push_back(b);
    }
    if (demand_count != 1 || fixed_count != 1) {
        return {nullptr,
                jerr("cannot derive a system curve",
                     "boundary needs exactly one fixed pressure/head node and exactly "
                     "one demand node, or pass system={'static_head_m','k'}")};
    }
    if (terminal_pressure_kpa.is_null()) {
        return {
            nullptr,
            jerr("cannot derive static system head without a terminal-pressure assumption",
                 "add terminal_pressure_kpa to the demand boundary (use 0 for an "
                 "atmospheric discharge), or pass system={'static_head_m','k'}")};
    }
    const ojson res = solve(doc, probe, fluid);
    if (!res.value("ok", false)) return {nullptr, res};

    double fixed_head = 0.0;
    double demand_head = 0.0;
    double z_demand = 0.0;
    bool found_fixed = false;
    bool found_demand = false;
    for (const auto& n : res["nodes"]) {
        if (n.value("fixed", false)) {
            fixed_head = n["head_m"].get<double>();
            found_fixed = true;
        }
        if (std::abs(n["demand_m3h"].get<double>() - q_ref) < 1e-3) {
            demand_head = n["head_m"].get<double>();
            z_demand = n["xyz"][2].get<double>() / 1000.0;
            found_demand = true;
        }
    }
    if (!found_fixed || !found_demand) {
        return {nullptr, jerr("cannot identify fixed and demand nodes in system-curve probe")};
    }
    // The solved source-to-demand total-head difference is the friction loss at
    // q_ref.  The zero-flow static requirement is instead the terminal total
    // head required by the caller minus the total head already available at the
    // source.  Keeping these terms separate gives a +10 m requirement for an
    // atmospheric outlet 10 m above an atmospheric source, and subtracts source
    // pressure assistance with the correct sign.
    const double total_loss_m = std::abs(fixed_head - demand_head);
    const double k = total_loss_m / (q_ref * q_ref);
    const double rho = res["fluid"]["rho"].get<double>();
    const double terminal_pressure = terminal_pressure_kpa.get<double>();
    const double terminal_total_head =
        z_demand + terminal_pressure * 1000.0 / (rho * kG);
    const double static_head = terminal_total_head - fixed_head;
    ojson system = ojson::object();
    system["static_head_m"] = static_head;
    system["k"] = k;
    ojson meta = ojson::object();
    meta["q_ref_m3h"] = q_ref;
    meta["total_loss_m"] = pyround(total_loss_m, 4);
    meta["static_head_m"] = pyround(static_head, 4);
    meta["source_total_head_m"] = pyround(fixed_head, 4);
    meta["destination_elevation_m"] = pyround(z_demand, 4);
    meta["terminal_pressure_kpa"] = terminal_pressure;
    meta["terminal_total_head_m"] = pyround(terminal_total_head, 4);
    meta["k"] = k;
    return {system, meta};
}

ojson npsh_margin(double q_m3h, const ojson& suction, const ojson& fluid,
                  const ojson& npshr_curve) {
    auto nulls = [] {
        ojson out = ojson::object();
        out["npsha_m"] = nullptr;
        out["npshr_m"] = nullptr;
        out["margin_m"] = nullptr;
        return out;
    };
    if (suction.is_null()) {
        ojson out = nulls();
        out["hint"] = "pass suction={'pressure_kpa','elevation_m','friction_m'} for NPSHa";
        return out;
    }
    if (!suction.is_object()) {
        ojson out = nulls();
        out["reason"] = "suction must be an object";
        return out;
    }
    const ojson fl = resolve_solver_fluid(fluid);
    if (!fl.value("ok", true) && fl.contains("reason")) {
        ojson out = nulls();
        out["reason"] = fl["reason"];
        return out;
    }
    const double rho = fl["rho"].get<double>();
    auto finite_suction = [&](const char* key, double def) {
        const ojson value = suction.value(key, ojson(def));
        return finite_number(value) ? value.get<double>()
                                    : std::numeric_limits<double>::quiet_NaN();
    };
    const double atm_kpa = finite_suction("atm_kpa", P_ATM / 1000.0);
    const double pressure_kpa = finite_suction("pressure_kpa", 0.0);
    const double z = finite_suction("elevation_m", 0.0);
    const double h_fric = finite_suction("friction_m", 0.0);
    if (!std::isfinite(atm_kpa) || atm_kpa <= 0 ||
        !std::isfinite(pressure_kpa) || !std::isfinite(z) ||
        !std::isfinite(h_fric) || h_fric < 0) {
        ojson out = nulls();
        out["reason"] =
            "suction pressures/elevation must be finite, atm_kpa > 0, and friction_m >= 0";
        return out;
    }
    const double p_atm = atm_kpa * 1000.0;
    const double p_suct_g = pressure_kpa * 1000.0;
    if (p_atm + p_suct_g <= 0) {
        ojson out = nulls();
        out["reason"] = "suction gauge pressure implies non-positive absolute pressure";
        return out;
    }
    double p_vap;
    ojson pvap_src;
    if (suction.contains("pvap_kpa")) {
        if (!finite_number(suction["pvap_kpa"]) ||
            suction["pvap_kpa"].get<double>() < 0) {
            ojson out = nulls();
            out["reason"] = "suction pvap_kpa must be finite and >= 0";
            return out;
        }
        p_vap = suction["pvap_kpa"].get<double>() * 1000.0;
        pvap_src = "caller-supplied";
    } else {
        if (fl.value("pvap", ojson(nullptr)).is_null()) {
            ojson out = nulls();
            out["hint"] =
                "no vapour pressure for this fluid — pass suction={'pvap_kpa':...}";
            return out;
        }
        p_vap = fl["pvap"].get<double>();
        pvap_src = fl.value("source", ojson(nullptr));
    }
    const double npsha =
        (p_atm + p_suct_g - p_vap) / (rho * kG) + z - h_fric;
    if (!std::isfinite(npsha)) {
        ojson out = nulls();
        out["reason"] = "NPSHa calculation produced a non-finite value";
        return out;
    }

    double npshr = kNoInterp;
    if (!npshr_curve.is_null()) {
        ojson curve = npshr_curve;
        if (!curve.is_object())
            curve = load_pump_curve_json(curve, 1.0, "flow", "npshr");
        if (!curve.value("ok", false)) {
            ojson out = nulls();
            out["reason"] = curve.value("reason", std::string("invalid NPSHr curve"));
            return out;
        }
        if (ojson err = validate_curve_object(curve, true); !err.is_null()) {
            ojson out = nulls();
            out["reason"] = err["reason"];
            return out;
        }
        npshr = interp_curve(curve["points"], q_m3h);
        if (std::isnan(npshr)) {
            ojson out = nulls();
            out["reason"] = "NPSHr curve does not cover the duty-point flow";
            return out;
        }
    }
    const bool have_r = !std::isnan(npshr);
    ojson out = ojson::object();
    out["ok"] = true;
    out["npsha_m"] = pyround(npsha, 4);
    out["npshr_m"] = have_r ? ojson(pyround(npshr, 4)) : ojson(nullptr);
    out["margin_m"] = have_r ? ojson(pyround(npsha - npshr, 4)) : ojson(nullptr);
    out["cavitation_risk"] = npsha <= 0 || (have_r && npsha <= npshr);
    out["rho_kgm3"] = rho;
    out["pvap_pa"] = pyround(p_vap, 3);
    out["pvap_source"] = pvap_src;
    if (!have_r) out["hint"] = "pass npshr_curve (flow,npshr CSV) to get the NPSH margin";
    return out;
}

}  // namespace

ojson operating_point(const ojson& pump_curve, const ojson& system_in, const ojson& doc,
                      const ojson& boundary, const ojson& fluid, const ojson& q_ref_m3h,
                      const ojson& npshr_curve, const ojson& suction, double speed_ratio,
                      const ojson& bep) {
    if (!std::isfinite(speed_ratio) || (speed_ratio <= 0 && speed_ratio != kCurveOwnSpeed))
        return jerr("speed_ratio must be finite and > 0");
    ojson pump = nullptr;
    if (pump_curve.is_object() && pump_curve.value("ok", false)) {
        if (ojson err = validate_curve_object(pump_curve); !err.is_null()) return err;
        // Without its own speed_ratio argument a loaded curve keeps the speed it was loaded at.
        pump = curve_at_speed(pump_curve, speed_ratio > 0 ? speed_ratio
                                                          : pump_curve.value("speed_ratio", 1.0));
    } else {
        pump = load_pump_curve_json(pump_curve, speed_ratio > 0 ? speed_ratio : 1.0, "flow", "head");
    }
    if (!pump.value("ok", false)) return pump;
    if (!bep.is_null()) {
        const ojson fl = resolve_solver_fluid(fluid);
        if (!fl.contains("rho")) return fl;
        if (ojson err = correct_for_viscosity(pump, bep, fl["mu"].get<double>() / fl["rho"].get<double>());
            !err.is_null())
            return err;
    }

    ojson system = system_in;
    ojson derived = nullptr;
    if (system.is_null()) {
        if (doc.is_null() || boundary.is_null()) {
            return jerr(
                "operating_point needs a 'system' curve or a doc+boundary to derive one",
                "pass system={'static_head_m':h0,'k':k} or doc=<piping doc>, "
                "boundary=[...]");
        }
        auto [sys, meta] = derive_system_curve(doc, boundary, fluid, q_ref_m3h);
        if (sys.is_null()) return meta;  // contract-shaped failure
        system = sys;
        derived = meta;
    }
    const bool fit_at_duty = !derived.is_null();
    if (!system.is_object()) return jerr("system curve must be an object");
    const ojson static_head_j = system.value("static_head_m", ojson(0.0));
    const ojson k_j = system.value("k", ojson(0.0));
    if (!finite_number(static_head_j) || !finite_number(k_j) ||
        k_j.get<double>() < 0) {
        return jerr("system static_head_m must be finite and k must be finite and >= 0");
    }

    // Intersect: g(Q) = H_pump(Q) − H_sys(Q). Bisect over the pump's flow range. A derived
    // curve is static + k·Q² through one solved flow, exact only there (friction is not a pure
    // square law), so it is derived again at the duty flow until the two agree.
    double q_star = 0.0;
    for (int pass = 0;; ++pass) {
    const ojson& pts = pump["points"];
    const double q_lo0 = pts[0][0].get<double>(), q_hi0 = pts[pts.size() - 1][0].get<double>();
    auto g = [&](double q) { return pump_head(pump, q / 3600.0) - system_head(system, q); };
    double q_lo = q_lo0, q_hi = q_hi0;
    const double g_lo = g(q_lo), g_hi = g(q_hi);
    if (!std::isfinite(g_lo) || !std::isfinite(g_hi))
        return jerr("pump/system curve evaluation produced a non-finite value");
    if (g_lo < 0) {
        ojson out = jerr(
            "no operating point: system head exceeds pump shutoff head at minimum curve flow",
            "the pump cannot meet the static lift — raise pump speed or lower static head");
        out["shutoff_head_m"] = pump["shutoff_head"];
        out["static_head_m"] = system.value("static_head_m", ojson(nullptr));
        return out;
    }
    if (g_hi > 0) {
        ojson out = jerr(
            "no operating point within the pump curve: pump head still exceeds system "
            "head at max curve flow",
            "extend the pump curve to higher flow, or the system is over-pumped");
        out["max_curve_flow_m3h"] = q_hi;
        return out;
    }
    for (int i = 0; i < 200; ++i) {
        const double q_mid = 0.5 * (q_lo + q_hi);
        if (g(q_mid) > 0)
            q_lo = q_mid;
        else
            q_hi = q_mid;
        if (q_hi - q_lo < 1e-9) break;
    }
    const double q_was = q_star;
    q_star = 0.5 * (q_lo + q_hi);
    if (!fit_at_duty || q_star <= 0 || pass >= 30 ||
        std::abs(q_star - q_was) <= 1e-6 * q_star) break;
    auto [sys, meta] = derive_system_curve(doc, boundary, fluid, ojson(q_star));
    if (sys.is_null()) return meta;
    system = sys;
    derived = meta;
    }
    const double h_star = system_head(system, q_star);

    ojson duty = ojson::object();
    duty["flow_m3h"] = pyround(q_star, 4);
    duty["head_m"] = pyround(h_star, 4);
    duty["flow_m3s"] = pyround(q_star / 3600.0, 8);
    ojson pump_out = ojson::object();
    pump_out["shutoff_head_m"] = pump["shutoff_head"];
    pump_out["max_flow_m3h"] = pump["max_flow"];
    pump_out["speed_ratio"] = pump.value("speed_ratio", speed_ratio);
    ojson sys_out = ojson::object();
    sys_out["static_head_m"] = system.value("static_head_m", 0.0);
    sys_out["k"] = system.value("k", 0.0);

    ojson out = ojson::object();
    out["ok"] = true;
    out["duty_point"] = std::move(duty);
    out["pump"] = std::move(pump_out);
    out["system_curve"] = std::move(sys_out);
    out["warnings"] = ojson::array();
    out["next_actions"] = ojson::array({"confirm the duty point sits near the pump BEP"});
    if (!derived.is_null()) out["system_curve"]["derived_from"] = derived;

    const double speed = pump.value("speed_ratio", 1.0);
    if (!npshr_curve.is_null() && std::abs(speed - 1.0) > 1e-9)
        out["warnings"].push_back("the pump curve is scaled to " + fmt_g(speed, 4) +
                                  " of its speed but npshr_curve is used as given: it must be the "
                                  "NPSHr at the running speed");
    if (pump.contains("viscosity_correction")) {
        ojson vc = pump["viscosity_correction"];
        for (const auto& w : vc["warnings"]) out["warnings"].push_back(w);
        vc.erase("warnings");
        out["pump"]["viscosity_correction"] = std::move(vc);
        if (!npshr_curve.is_null())
            out["warnings"].push_back("NPSHr is used as given; a viscous liquid needs more than water");
    } else if (const ojson fl = resolve_solver_fluid(fluid);
        fl.contains("rho") && fl["mu"].get<double>() / fl["rho"].get<double>() > kPumpWaterNu)
        out["warnings"].push_back("the fluid is thicker than 10 cSt: a pump curve measured on "
                                  "water overstates head and flow. Give the pump's best-"
                                  "efficiency point on water as bep to correct it, or use the "
                                  "maker's viscosity-corrected curve");
    const ojson npsh = npsh_margin(q_star, suction, fluid, npshr_curve);
    if (!suction.is_null() && npsh.contains("reason")) {
        ojson err = jerr("invalid suction/NPSH setup: " +
                         npsh["reason"].get<std::string>());
        err["npsh"] = npsh;
        return err;
    }
    out["npsh"] = npsh;
    if (npsh.value("cavitation_risk", false)) {
        out["warnings"].push_back(
            "NPSHa is non-positive or does not exceed NPSHr — cavitation risk at the duty point");
        ojson na = ojson::array(
            {"raise suction pressure / reduce suction losses / lower NPSHr — cavitation risk"});
        for (const auto& a : out["next_actions"]) na.push_back(a);
        out["next_actions"] = std::move(na);
    }
    return out;
}

}  // namespace chudware::piping

namespace chudware::piping {
ojson piping_fitting_k(const ojson& args) {
    auto fail = [](const std::string& reason, const std::string& hint) {
        return ojson{{"ok", false}, {"reason", reason}, {"hint", hint}};
    };
    try {
        if (!args.is_object() || !args.value("fitting", ojson(nullptr)).is_object())
            return fail("invalid_params", "pass a fitting object");
        const auto input = args["fitting"];
        if (input.contains("params") && !input["params"].is_object())
            return fail("invalid_params", "fitting params must be an object");
        const auto nps = args.value("nps", input.value("nps", ojson(2)));
        const auto schedule = args.value("schedule", std::string("40"));
        const auto spec = nearest_pipe(nps, schedule);
        if (!spec.value("ok", false)) return fail("invalid_params", "use a catalog NPS/schedule");
        auto ft = new_fitting("ft1", input.value("type", std::string()), nps, nullptr,
                              schedule, "Preview", input.value("params", ojson::object()));
        ft["nps2"] = input.value("nps2", ojson(nullptr));
        if (input.contains("run_id")) ft["run_id"] = input["run_id"];
        const auto errors = validate_fitting(ft);
        if (!errors.empty()) {
            const bool invalid_model = std::any_of(errors.begin(), errors.end(), [](const auto& e) {
                return e.find(".params.k_model") != std::string::npos;
            });
            return fail(invalid_model ? "invalid_k_model" : "invalid_params", errors.front());
        }
        const double d = spec["inner_dia"].get<double>() / 1000;
        if (ft["type"] == "orifice" && ft["params"].value("beta", ojson(nullptr)).is_null() &&
            ft["params"]["bore_mm"].get<double>() >= d * 1000)
            return fail("invalid_params", "orifice bore must be smaller than pipe ID");
        double Re = 1e5;
        if (args.contains("reynolds")) {
            if (!finite_number(args["reynolds"]) || args["reynolds"].get<double>() <= 0)
                return fail("invalid_params", "reynolds must be finite and positive");
            Re = args["reynolds"].get<double>();
        } else if (args.contains("velocity_ms")) {
            if (!finite_number(args["velocity_ms"]))
                return fail("invalid_params", "velocity_ms must be finite");
            const auto fl = resolve_solver_fluid(args.value("fluid", ojson(nullptr)));
            if (!fl.value("ok", true)) return fl;
            Re = std::max(std::abs(args["velocity_ms"].get<double>()) *
                          d * fl["rho"].get<double>() / fl["mu"].get<double>(), 1e-6);
        }
        const double fT = 1 / std::pow(-2 * std::log10(0.0000457 / (3.7*d)), 2);
        const bool tee = ft["type"] == "tee";
        int tee_path = kTeeAuto;
        if (args.contains("path")) {
            const auto path = args["path"];
            if (!tee || (path != "run" && path != "branch"))
                return fail("invalid_params", "path is \"run\" or \"branch\" and applies only to tees");
            tee_path = path == "branch" ? kTeeBranch : kTeeRun;
        }
        auto evaluate = [&](double re, int which) {
            return fitting_K(ft, d, darcy_friction(re, 0.0000457/d), re,
                             ft.value("run_id", std::string()), which);
        };
        const auto [K, method] = evaluate(Re, tee_path);
        ojson curve = ojson::array();
        for (int i = 0; i < 24; ++i) {
            const double re = std::pow(10.0, 3.0 + 4.0 * i / 23.0);
            curve.push_back({{"re", re}, {"K", evaluate(re, tee_path).first}});
        }
        ojson out = {{"ok", true}, {"K", K}, {"method", method}, {"fT", fT},
                     {"inner_dia_mm", d*1000}, {"reynolds", Re}, {"curve", std::move(curve)}};
        if (tee) {
            // Both tee loss paths, each on the velocity of the run that carries it.
            const auto [K_run, method_run] = evaluate(Re, kTeeRun);
            const auto [K_branch, method_branch] = evaluate(Re, kTeeBranch);
            const double run_d = d;
            const ojson bn = ft["params"].value("branch_nps", ojson(nullptr));
            double beta = 1.0;
            if (bn.is_number()) {
                const ojson b = nearest_pipe(bn, schedule);
                if (b.value("ok", false)) beta = b["inner_dia"].get<double>() / 1000 / run_d;
            }
            ojson split = ojson::array();
            for (const double y : {0.0, 0.1, 0.25, 0.5, 0.75, 0.9, 1.0})
                split.push_back({{"branch_share", y},
                                 {"dividing_run", pyround(tee_dividing_run(y, beta), 4)},
                                 {"dividing_branch", pyround(tee_dividing_branch(y, beta), 4)},
                                 {"combining_run", pyround(tee_combining_run(y), 4)},
                                 {"combining_branch", pyround(tee_combining_branch(y, beta), 4)}});
            out["by_flow_split"] = {
                {"note", "K on the velocity of the leg that carries all the flow (Crane TP-410 "
                         "2009); piping_solve uses these at the solved split, negative means the "
                         "stream gains pressure. K and paths are single-pipe estimates"},
                {"beta", beta},
                {"table", std::move(split)}};
            out["paths"] = {{"run", {{"K", K_run}, {"method", method_run}}},
                            {"branch", {{"K", K_branch}, {"method", method_branch}}}};
        }
        return out;
    } catch (const nlohmann::json::exception&) {
        return fail("invalid_params", "check fitting and numeric parameter types");
    }
}
}  // namespace chudware::piping
