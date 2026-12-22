// MNA circuit simulator implementation — see spice.h.
//
// DC operating point (Newton with gmin- + source-stepping fallback), transient
// (trapezoidal / backward-Euler companion models, inner Newton for nonlinear devices),
// and AC sweep. The node-index construction, branch-row allocation, per-device stamps,
// the time-stepping loop (BE bootstrap, source breakpoints), Newton damping/limiting, and
// probe evaluation mirror engine/sim/circuit.py + engine/sim/devices.py. The dense
// FullPivLU solve rejects rank-deficient or inaccurate systems instead of reporting false
// success for the small systems these circuits produce. Nonlinear devices ported: Diode
// (D), BJT (Q, Ebers-Moll), MOSFET (M, level-1 with constant Cgs/Cgd/Cds),
// voltage-controlled Switch (S). Mutual inductance (K) and
// behavioral (B) are implemented here; deck parsing and subckt expansion live in
// sim/netlist.cpp.


#include "sim/spice.h"

#include "sim/numpy_rng.h"
#include "sim/sim_cache.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <complex>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <Eigen/Dense>

namespace chudware::sim {

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;
// Physical constants (devices.py).
constexpr double kBoltz = 1.380649e-23;       // Boltzmann (J/K)
constexpr double kQ = 1.602176634e-19;        // electron charge (C)
constexpr double kTnomC = 27.0;               // nominal param temperature (deg C)
constexpr double kEgSi = 1.11;                // silicon bandgap (eV)

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper((unsigned char)c));
    return s;
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower((unsigned char)c));
    return s;
}
std::string normalize_node_alias(std::string name) {
    std::string bare = lower(std::move(name));
    if (!bare.empty() && bare[0] == '+') bare.erase(0, 1);
    for (const std::string tag : {std::string("net_"), std::string("n$")}) {
        size_t pos = 0;
        while ((pos = bare.find(tag, pos)) != std::string::npos)
            bare.erase(pos, tag.size());
    }
    return bare;
}


bool is_ground(const std::string& n) {
    // Case-insensitive ground aliases, mirroring circuit.py::_Sim.resolve_node
    // (mega-23): 0/gnd/ground/vss/vssa/agnd/dgnd.
    const std::string low = lower(n);
    return low == "0" || low == "gnd" || low == "ground" || low == "vss" ||
           low == "vssa" || low == "agnd" || low == "dgnd";
}

// Case/format-tolerant node lookup, mirroring circuit.py::_Sim.resolve_node
// (mega-23 AC5: accept v(3v3)/V(3V3)/+3V3 aliases against schematic nets).
// Returns the index of `name` in `index`, or `missing` when truly unknown.
inline int resolve_node_tolerant(const std::map<std::string, int>& index,
                                 const std::string& name, int missing) {
    auto it = index.find(name);
    if (it != index.end()) return it->second;
    if (is_ground(name)) return -1;
    const std::string bare = normalize_node_alias(name);
    for (const std::string& cand : {bare, upper(bare)}) {
        it = index.find(cand);
        if (it != index.end()) return it->second;
    }
    for (const auto& [k, v] : index) {
        const std::string kl = lower(k);
        if (kl == lower(name) || kl == bare ||
            (!kl.empty() && kl[0] == '+' && kl.substr(1) == bare))
            return v;
    }
    return missing;
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    return s;
}
double as_num(const json& v, double dflt = 0.0) { return v.is_number() ? v.get<double>() : dflt; }
double dev_value(const json& d, double dflt = 0.0) {
    return (d.contains("value") && d["value"].is_number()) ? d["value"].get<double>() : dflt;
}
std::string device_model_name(const json& d) {
    return d.contains("model") && d["model"].is_string()
               ? d["model"].get<std::string>() : std::string();
}
const json& params_of(const json& d) {
    static const json empty = json::object();
    return (d.contains("params") && d["params"].is_object()) ? d["params"] : empty;
}

// Thermal voltage kT/q at the given temperature in Celsius (devices.py::_vt).
double vt_of(double temp_c) { return kBoltz * (temp_c + 273.15) / kQ; }

// Read a model/device param: device params (exact key) override the .model card
// (key/UPPER/lower) — devices.py::Device._mp.
double mp(const json& d, const json& models, const char* key, double dflt) {
    const json& dp = params_of(d);
    if (dp.contains(key) && dp[key].is_number()) return dp[key].get<double>();
    std::string mname = device_model_name(d);
    if (!mname.empty() && models.contains(mname) && models[mname].is_object()) {
        const json& m = models[mname];
        for (const std::string& k : {std::string(key), upper(key), lower(key)})
            if (m.contains(k) && m[k].is_number()) return m[k].get<double>();
    }
    return dflt;
}

// Read a string model/device param: model card wins, then device params, then default
// (matches the BJT/MOSFET `type` lookup order in devices.py).
std::string model_str(const json& d, const json& models, const char* key, const std::string& dflt) {
    std::string mname = device_model_name(d);
    if (!mname.empty() && models.contains(mname) && models[mname].is_object()) {
        const json& m = models[mname];
        if (m.contains(key) && m[key].is_string()) return m[key].get<std::string>();
    }
    const json& dp = params_of(d);
    if (dp.contains(key) && dp[key].is_string()) return dp[key].get<std::string>();
    return dflt;
}

// Evaluate an independent source's value at time t (DC / PULSE / SIN / PWL) —
// devices.py::source_value.
double source_value_t(const json& d, double t) {
    const json& p = params_of(d);
    double base = dev_value(d, 0.0);
    if (p.contains("dc")) base = as_num(p["dc"], base);
    if (!p.contains("waveform") || !p["waveform"].is_object()) return base;
    const json& wf = p["waveform"];
    std::string kind = upper(wf.value("type", std::string("DC")));
    auto W = [&](const char* k, double dv) { return as_num(wf.value(k, json(dv)), dv); };
    if (kind == "DC") return W("v", base);
    if (kind == "PULSE") {
        double v1 = W("v1", 0), v2 = W("v2", 0), td = W("td", 0), tr = W("tr", 0),
               tf = W("tf", 0), pw = W("pw", 0), per = W("per", 0);
        if (t < td) return v1;
        double tt = t - td;
        if (per > 0.0) tt = std::fmod(tt, per);
        if (tr > 0.0 && tt < tr) return v1 + (v2 - v1) * (tt / tr);
        tt -= tr;
        if (tt < pw) return v2;
        tt -= pw;
        if (tf > 0.0 && tt < tf) return v2 + (v1 - v2) * (tt / tf);
        return v1;
    }
    if (kind == "SIN") {
        double vo = W("vo", 0), va = W("va", 0), td = W("td", 0), theta = W("theta", 0);
        double freq = wf.contains("f") ? W("f", 0) : W("freq", 0);
        if (t < td) return vo;
        double tt = t - td;
        return vo + va * std::exp(-tt * theta) * std::sin(2.0 * kPi * freq * tt);
    }
    if (kind == "PWL" && wf.contains("points") && wf["points"].is_array()) {
        std::vector<double> ts, vs;
        const json& pts = wf["points"];
        if (!pts.empty() && pts[0].is_array()) {
            for (const auto& pr : pts) { ts.push_back(pr[0].get<double>()); vs.push_back(pr[1].get<double>()); }
        } else {
            for (std::size_t i = 0; i + 1 < pts.size(); i += 2) {
                ts.push_back(pts[i].get<double>());
                vs.push_back(pts[i + 1].get<double>());
            }
        }
        if (ts.empty()) return base;
        if (t <= ts.front()) return vs.front();
        if (t >= ts.back()) return vs.back();
        for (std::size_t i = 0; i + 1 < ts.size(); ++i)
            if (ts[i] <= t && t <= ts[i + 1]) {
                double f = ts[i + 1] > ts[i] ? (t - ts[i]) / (ts[i + 1] - ts[i]) : 0.0;
                return vs[i] + (vs[i + 1] - vs[i]) * f;
            }
        return vs.back();
    }
    return base;
}

// Waveform edge times to add as transient breakpoints — devices.py::source_breakpoints.
void source_breakpoints(const json& d, double tstop, std::set<double>& out) {
    const json& p = params_of(d);
    if (!p.contains("waveform") || !p["waveform"].is_object()) return;
    const json& wf = p["waveform"];
    std::string kind = upper(wf.value("type", std::string("DC")));
    auto W = [&](const char* k, double dv) { return as_num(wf.value(k, json(dv)), dv); };
    if (kind == "PULSE") {
        double td = W("td", 0), tr = W("tr", 0), tf = W("tf", 0), pw = W("pw", 0), per = W("per", 0);
        if (per > 0.0) {
            int n = 0;
            while (td + n * per <= tstop && n < 100000) {
                for (double e : {0.0, tr, tr + pw, tr + pw + tf}) {
                    double bp = td + n * per + e;
                    if (bp >= 0.0 && bp <= tstop) out.insert(bp);
                }
                ++n;
            }
        } else {
            for (double e : {td, td + tr, td + tr + pw, td + tr + pw + tf})
                if (e >= 0.0 && e <= tstop) out.insert(e);
        }
    } else if (kind == "PWL" && wf.contains("points") && wf["points"].is_array()) {
        const json& pts = wf["points"];
        if (!pts.empty() && pts[0].is_array()) {
            for (const auto& pr : pts) {
                double b = pr[0].get<double>();
                if (b >= 0.0 && b <= tstop) out.insert(b);
            }
        } else {
            for (std::size_t i = 0; i < pts.size(); i += 2) {
                double b = pts[i].get<double>();
                if (b >= 0.0 && b <= tstop) out.insert(b);
            }
        }
    }
}

// Complex AC excitation (magnitude/phase) of an independent source — devices.py::_ac_phasor.
std::complex<double> ac_phasor(const json& d) {
    const json& p = params_of(d);
    auto from = [](const json& a) {
        double mag = as_num(a.value("mag", json(1.0)), 1.0);
        double ph = as_num(a.value("phase", json(0.0)), 0.0) * kPi / 180.0;
        return std::polar(mag, ph);
    };
    if (p.contains("ac") && p["ac"].is_object()) return from(p["ac"]);
    if (p.contains("waveform") && p["waveform"].is_object() && p["waveform"].contains("ac") &&
        p["waveform"]["ac"].is_object())
        return from(p["waveform"]["ac"]);
    return {0.0, 0.0};
}

// AC/noise frequency sweep grid (dec/oct/lin) — circuit.py::_freq_grid.
template <bool Cancellable>
std::vector<double> freq_grid(const json& an, const SimCancelToken& cancel_token,
                              bool& was_cancelled) {
    std::string sweep = an.value("sweep", std::string("dec"));
    int points = (int)as_num(an.value("points", json(10)), 10);
    double fstart = as_num(an.value("fstart", json(1.0)), 1.0);
    double fstop = as_num(an.value("fstop", json(1e6)), 1e6);
    if (fstart <= 0.0) fstart = 1.0;
    std::vector<double> out;
    auto logspace = [&](double a, double b, int n) {
        for (int i = 0; i < n; ++i) {
            if constexpr (Cancellable) {
                if ((i & 1023) == 0 &&
                    cancel_token->load(std::memory_order_relaxed)) {
                    was_cancelled = true;
                    break;
                }
            }
            double t = n > 1 ? (double)i / (n - 1) : 0.0;
            out.push_back(std::pow(10.0, a + (b - a) * t));
        }
    };
    if (sweep == "dec") {
        double ndec = std::log10(fstop) - std::log10(fstart);
        int nf = std::max(2, (int)std::lround(points * ndec) + 1);
        logspace(std::log10(fstart), std::log10(fstop), nf);
    } else if (sweep == "oct") {
        double noct = std::log2(fstop) - std::log2(fstart);
        int nf = std::max(2, (int)std::lround(points * noct) + 1);
        logspace(std::log10(fstart), std::log10(fstop), nf);
    } else {
        int n = std::max(2, points);
        for (int i = 0; i < n; ++i) {
            if constexpr (Cancellable) {
                if ((i & 1023) == 0 &&
                    cancel_token->load(std::memory_order_relaxed)) {
                    was_cancelled = true;
                    break;
                }
            }
            out.push_back(fstart + (fstop - fstart) * (double)i / (n - 1));
        }
    }
    return out;
}

double resistance(const json& d) {
    const double r = dev_value(d, 0.0);
    return std::abs(r) < 1e-12 ? 1e-9 : r;
}

// Per-reactive-device transient history (uncoupled C / L; diode junction cap; mutual L).
struct TranState {
    double v = 0.0;       // previous terminal voltage
    double i = 0.0;       // previous branch/companion current
    double ldidt = 0.0;   // L*di/dt (inductor self term)
    double icap = 0.0;    // current into the device's first stored charge
    std::vector<double> q, qi;  // each stored charge of the device, and its current
    double cap_g = 0.0, cap_i = 0.0;  // the first one's companion in the solved matrix
    double i_at_step = 0.0;                  // current snapshot at stamp time (mutual coupling)
    std::map<std::string, double> mdidt;     // M*di_other/dt per coupled neighbour
};

// Transmission-line (T) Branin history: per-port list of (t, v_port, i_port) samples, seeded with
// the t=0 quiescent point. Mirrors TLine.update_state's per-port `st["a"]/st["b"]` lists.
struct TLineHist {
    std::vector<std::array<double, 3>> a{{{0.0, 0.0, 0.0}}};  // (t, v, i) into port A
    std::vector<std::array<double, 3>> b{{{0.0, 0.0, 0.0}}};  // (t, v, i) into port B
};

// Incident wave from a port at the (fractional) delayed time — TLine._incident.
// Branin: the wave launched at the far port at t-TD is v_far + Z0*i_far; linearly interpolate the
// stored (t,v,i) samples. Before t=0 (or before the first sample) the line is quiescent -> 0.
inline double tline_incident(const std::vector<std::array<double, 3>>& samples, double z0,
                             double t_delayed) {
    if (samples.empty() || t_delayed <= samples.front()[0]) return 0.0;
    if (t_delayed >= samples.back()[0]) {
        const auto& s = samples.back();
        return s[1] + z0 * s[2];
    }
    std::size_t lo = 0, hi = samples.size() - 1;
    while (hi - lo > 1) {
        std::size_t mid = (lo + hi) / 2;
        if (samples[mid][0] <= t_delayed) lo = mid; else hi = mid;
    }
    double t0 = samples[lo][0], v0 = samples[lo][1], i0 = samples[lo][2];
    double t1 = samples[hi][0], v1 = samples[hi][1], i1 = samples[hi][2];
    double frac = (t1 > t0) ? (t_delayed - t0) / (t1 - t0) : 0.0;
    double v = v0 + (v1 - v0) * frac;
    double i = i0 + (i1 - i0) * frac;
    return v + z0 * i;
}

// Resolve a T device's (z0, td). Mirrors TLine._z0_td: z0 from z0/Z0 (default 50, clamped >0);
// td from device-param td/TD if present, else nl/freq ({z0,freq,nl}, default nl=0.25), else 0.
inline std::pair<double, double> tline_z0_td(const json& d, const json& models) {
    double z0 = mp(d, models, "z0", mp(d, models, "Z0", 50.0));
    if (z0 <= 0.0) z0 = 50.0;
    const json& dp = params_of(d);
    if (dp.contains("td") && dp["td"].is_number()) return {z0, std::max(dp["td"].get<double>(), 0.0)};
    if (dp.contains("TD") && dp["TD"].is_number()) return {z0, std::max(dp["TD"].get<double>(), 0.0)};
    double freq = mp(d, models, "freq", mp(d, models, "f", 0.0));
    double nl = mp(d, models, "nl", mp(d, models, "NL", 0.25));
    if (freq > 0.0) return {z0, nl / freq};
    return {z0, 0.0};
}

// Shared circuit setup: node index, branch rows, device list.
struct Setup {
    std::map<std::string, int> node_index;
    int n_nodes = 0;
    int dim = 0;
    std::map<std::string, int> branch_of;
    const json& devices;
    const json& models;
    double gmin = 1e-12;
    double temp_c = 27.0;
    // Newton options.
    double reltol = 1e-3;
    double vntol = 1e-6;
    int maxiter = 100;

    int n(const std::string& name) const {
        return resolve_node_tolerant(node_index, name, -1);
    }
    int nodeRow(const std::string& name) const {  // -2 = unknown node
        return resolve_node_tolerant(node_index, name, -2);
    }
};

struct Mna {
    int dim;
    std::vector<std::vector<double>> A;
    std::vector<double> z;
    explicit Mna(int n) : dim(n), A(n, std::vector<double>(n, 0.0)), z(n, 0.0) {}
    void reset() {
        for (auto& row : A) std::fill(row.begin(), row.end(), 0.0);
        std::fill(z.begin(), z.end(), 0.0);
    }
    void G(int i, int j, double v) { if (i >= 0 && j >= 0 && v != 0.0) A[i][j] += v; }
    void I(int i, double v) { if (i >= 0) z[i] += v; }
};

// Solve A x = z densely. Full pivoting detects rank loss; the residual check
// prevents a finite-looking answer from a singular/ill-conditioned system.
bool solve_dense(const Mna& mna, std::vector<double>& x) {
    if (mna.dim == 0) { x.clear(); return true; }
    Eigen::MatrixXd Am(mna.dim, mna.dim);
    Eigen::VectorXd zv(mna.dim);
    for (int i = 0; i < mna.dim; ++i) {
        zv(i) = mna.z[i];
        for (int j = 0; j < mna.dim; ++j) Am(i, j) = mna.A[i][j];
    }
    if (!Am.allFinite() || !zv.allFinite()) return false;
    Eigen::FullPivLU<Eigen::MatrixXd> lu(Am);
    if (!lu.isInvertible()) return false;
    const Eigen::VectorXd xv = lu.solve(zv);
    if (!xv.allFinite()) return false;
    const double residual = (Am * xv - zv).lpNorm<Eigen::Infinity>();
    const double scale = std::max(1.0, zv.lpNorm<Eigen::Infinity>());
    if (!std::isfinite(residual) || residual > 1e-9 * scale) return false;
    x.assign(mna.dim, 0.0);
    for (int i = 0; i < mna.dim; ++i) x[i] = xv(i);
    return true;
}

bool solve_dense_complex(const Eigen::MatrixXcd& matrix, const Eigen::VectorXcd& rhs,
                         Eigen::VectorXcd& solution) {
    if (matrix.rows() == 0) {
        solution.resize(0);
        return true;
    }
    if (matrix.rows() != matrix.cols() || rhs.size() != matrix.rows() ||
        !matrix.allFinite() || !rhs.allFinite())
        return false;
    Eigen::FullPivLU<Eigen::MatrixXcd> lu(matrix);
    if (!lu.isInvertible()) return false;
    solution = lu.solve(rhs);
    if (!solution.allFinite()) return false;
    const double residual = (matrix * solution - rhs).lpNorm<Eigen::Infinity>();
    const double scale = std::max(1.0, rhs.lpNorm<Eigen::Infinity>());
    return std::isfinite(residual) && residual <= 1e-9 * scale;
}

double src_scale_of(const std::map<std::string, double>& sc, const std::string& name) {
    auto it = sc.find(name);
    return it == sc.end() ? 1.0 : it->second;
}

// Resolve an F/H/B control reference to its MNA branch row. The Python MnaSystem keys branch
// rows as "{name}#0"; the host/parser may instead pass the bare source name. Accept both forms
// so the C++ core is a superset of the oracle's lookup (the oracle requires the "#0" form).
int find_branch(const Setup& s, const std::string& ctrl) {
    auto it = s.branch_of.find(ctrl);
    if (it != s.branch_of.end()) return it->second;
    if (ctrl.size() > 2 && ctrl.substr(ctrl.size() - 2) == "#0") {
        it = s.branch_of.find(ctrl.substr(0, ctrl.size() - 2));
        if (it != s.branch_of.end()) return it->second;
    }
    return -1;
}

inline double xat(const std::vector<double>& x, int i) {
    return (i < 0 || i >= (int)x.size()) ? 0.0 : x[i];
}

// True if a device kind needs Newton iteration (nonlinear DC/transient).
bool kind_is_nonlinear(const std::string& kind) {
    return kind == "D" || kind == "Q" || kind == "M" || kind == "S";
}


// Stamp the static linear devices common to DC and transient (R, V, I, E, G); the
// reactive devices (C, L) are stamped by the caller (DC-open/short vs companion).
void stamp_linear(const Setup& s, Mna& mna, const json& d, double t,
                  const std::map<std::string, double>& src_scale,
                  const std::map<std::string, double>& src_override) {
    const std::string kind = d.value("kind", std::string());
    const std::string name = d.value("name", std::string());
    const json& nodes = d.contains("nodes") ? d["nodes"] : json::array();
    auto N = [&](int k) { return (k < (int)nodes.size()) ? s.n(nodes[k].get<std::string>()) : -1; };
    // Forced DC value for a swept independent source (.dc) — ignores the waveform.
    auto src_val = [&](double tt) -> double {
        auto ov = src_override.find(name);
        return ov != src_override.end() ? ov->second : source_value_t(d, tt);
    };
    if (kind == "R") {
        double g = 1.0 / resistance(d);
        int a = N(0), b = N(1);
        mna.G(a, a, g); mna.G(b, b, g); mna.G(a, b, -g); mna.G(b, a, -g);
    } else if (kind == "V") {
        int a = N(0), b = N(1), br = s.branch_of.at(name);
        mna.G(a, br, 1.0); mna.G(b, br, -1.0); mna.G(br, a, 1.0); mna.G(br, b, -1.0);
        mna.I(br, src_val(t) * src_scale_of(src_scale, name));
    } else if (kind == "I") {
        int a = N(0), b = N(1);
        double i = src_val(t) * src_scale_of(src_scale, name);
        mna.I(a, -i); mna.I(b, i);
    } else if (kind == "E") {
        int op = N(0), on = N(1), cp = N(2), cn = N(3), br = s.branch_of.at(name);
        double gain = (d.contains("value") && d["value"].is_number())
                          ? d["value"].get<double>()
                          : mp(d, s.models, "gain", 1.0);
        mna.G(op, br, 1.0); mna.G(on, br, -1.0);
        mna.G(br, op, 1.0); mna.G(br, on, -1.0);
        mna.G(br, cp, -gain); mna.G(br, cn, gain);
    } else if (kind == "G") {
        int op = N(0), on = N(1), cp = N(2), cn = N(3);
        double gm = (d.contains("value") && d["value"].is_number())
                        ? d["value"].get<double>()
                        : mp(d, s.models, "gain", 1.0);
        mna.G(op, cp, gm); mna.G(op, cn, -gm); mna.G(on, cp, -gm); mna.G(on, cn, gm);
    } else if (kind == "F") {  // CCCS: mirror the control V-source branch current * gain
        int op = N(0), on = N(1);
        std::string ctrl = params_of(d).value(
            "control", params_of(d).value("ctrl", device_model_name(d)));
        double gain = (d.contains("value") && d["value"].is_number()) ? d["value"].get<double>()
                                                                       : mp(d, s.models, "gain", 1.0);
        int cbr = find_branch(s, ctrl);
        if (cbr >= 0) { mna.G(op, cbr, gain); mna.G(on, cbr, -gain); }
    } else if (kind == "H") {  // CCVS: V(op,on) = r * I(control)
        int op = N(0), on = N(1), br = s.branch_of.at(name);
        std::string ctrl = params_of(d).value(
            "control", params_of(d).value("ctrl", device_model_name(d)));
        double r = (d.contains("value") && d["value"].is_number()) ? d["value"].get<double>()
                                                                    : mp(d, s.models, "gain", 1.0);
        mna.G(op, br, 1.0); mna.G(on, br, -1.0);
        mna.G(br, op, 1.0); mna.G(br, on, -1.0);
        int cbr = find_branch(s, ctrl);
        if (cbr >= 0) mna.G(br, cbr, -r);
    } else if (kind == "OPAMP") {  // ideal (virtual short) or finite-gain VCVS
        int ip = N(0), inn = N(1), out = N(2);
        int ref = nodes.size() > 3 ? N(3) : -1;
        int br = s.branch_of.at(name);
        mna.G(out, br, 1.0);
        if (ref >= 0) mna.G(ref, br, -1.0);
        bool ideal = mp(d, s.models, "gbw", 0.0) <= 0.0 && mp(d, s.models, "gain", 0.0) <= 0.0;
        if (ideal) {
            mna.G(br, ip, 1.0); mna.G(br, inn, -1.0);
        } else {
            double A = mp(d, s.models, "gain", 1e6);
            mna.G(br, out, 1.0);
            if (ref >= 0) mna.G(br, ref, -1.0);
            mna.G(br, ip, -A); mna.G(br, inn, A);
        }
    }
}

// ---- nonlinear device DC stamps (devices.py) -------------------------------------------

// Saturation current at the device temperature (SPICE IS temperature law) — Diode._is_temp.
double saturation_scale(double temp_c, double xti, double eg) {
    const double tk = temp_c + 273.15, tnom = kTnomC + 273.15;
    const double scale = std::pow(tk / tnom, xti) *
                         std::exp(-eg * kQ / kBoltz * (1.0 / tk - 1.0 / tnom));
    return std::isfinite(scale) ? scale : 1.0;
}

double diode_is_temp(const json& d, const json& models, double temp_c) {
    const double IS0 = mp(d, models, "IS", 1e-14), N = mp(d, models, "N", 1.0);
    return IS0 * saturation_scale(temp_c, mp(d, models, "XTI", 3.0) / N,
                                  mp(d, models, "EG", kEgSi) / N);
}

// Junction exponential, continued as a straight line above 100 A so that a Newton overshoot
// neither overflows nor changes the law at any current a circuit can carry.
void junction(double v, double IS, double nvt, double& i, double& g) {
    const double limit = nvt * std::log(100.0 / IS + 1.0);
    const double ev = std::exp(std::max(std::min(v, limit) / nvt, -80.0));
    g = IS / nvt * ev;
    i = IS * (ev - 1.0) + (v > limit ? g * (v - limit) : 0.0);
}

struct DiodeLaw {
    double IS, nvt, RS;
    double knee;  // the breakdown exponential is centred here, so I(-BV) = -IBV
    DiodeLaw(const Setup& s, const json& d)
        : IS(diode_is_temp(d, s.models, s.temp_c)),
          nvt(mp(d, s.models, "N", 1.0) * vt_of(s.temp_c)), RS(mp(d, s.models, "RS", 0.0)),
          knee(1e30) {
        const double BV = mp(d, s.models, "BV", 1e30);
        if (BV < 1e29)
            knee = BV - nvt * std::log1p(std::max(mp(d, s.models, "IBV", 1e-3) / IS, BV / nvt));
    }
    void operator()(double vd, double gmin, double& Id, double& gd) const {
        junction(vd, IS, nvt, Id, gd);
        if (vd < 0.0 && -vd > knee) {
            double ib, gb;
            junction(-vd - knee, IS, nvt, ib, gb);
            Id -= ib;
            gd += gb;
        }
        gd = std::max(gd, gmin);
    }
};

// Keep the terminal companion used in the accepted solve. Re-evaluating
// the exponential after convergence can give a different branch current from
// the one in the solved matrix, especially with loose voltage tolerances.
struct DiodeStamp {
    double vd;
    double g;
    double ieq;
    bool limited;
    double cap = 0.0;  // small-signal junction capacitance, set by the AC analysis
};
using DiodeStamps = std::map<std::string, DiodeStamp>;

bool diodes_settled(const DiodeStamps& diodes) {
    return std::none_of(diodes.begin(), diodes.end(),
                        [](const auto& entry) { return entry.second.limited; });
}

// Diode internal junction voltage given the terminal voltage (RS series fold).
double diode_vd(const DiodeLaw& law, double vterm, double gmin) {
    if (law.RS <= 0.0) return vterm;
    // The terminal voltage bounds both vd and the series drop. Starting Newton on the far
    // side of the root avoids a large first overshoot, forward or in breakdown.
    double vd = vterm;
    if (vterm > 0.0)
        vd = std::min(vterm, law.nvt * std::log1p(vterm / (law.RS * law.IS)));
    else if (-vterm > law.knee)
        vd = std::max(vterm, -law.knee - law.nvt * std::log1p((-vterm - law.knee) /
                                                              (law.RS * law.IS)));
    for (int k = 0; k < 50; ++k) {
        double Id, gd;
        law(vd, gmin, Id, gd);
        const double step = (vd + law.RS * Id - vterm) / (1.0 + law.RS * gd);
        vd -= step;
        if (std::abs(step) < 1e-12) break;
    }
    return vd;
}

void stamp_diode_dc(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x,
                    DiodeStamps& diodes) {
    const DiodeLaw law(s, d);
    const double RS = law.RS;
    const json& nodes = d["nodes"];
    int a = s.n(nodes[0].get<std::string>()), b = s.n(nodes[1].get<std::string>());
    const auto name = d.value("name", std::string());
    double vd = diode_vd(law, xat(x, a) - xat(x, b), s.gmin);
    bool limited = false;
    // Limit the *step*, never the final diode law. Clamping the operating
    // point itself to a function of vcrit flattens the forward curve.
    if (RS <= 0.0) {
        const double vt = law.nvt;
        const double vcrit = vt * std::log(vt / (std::sqrt(2.0) * law.IS));
        const auto previous = diodes.find(name);
        const double base = std::max(vcrit, previous == diodes.end() ? 0.0 : previous->second.vd);
        if (vd > base + 2.0 * vt) {
            vd = base + vt * std::log1p((vd - base) / vt);
            limited = true;
        }
    }
    double Id, gd;
    law(vd, s.gmin, Id, gd);
    double geff = RS > 0 ? gd / (1.0 + RS * gd) : gd;
    double ieq = Id - gd * vd;
    double ieq_eff = RS > 0 ? ieq / (1.0 + RS * gd) : ieq;
    diodes[name] = {vd, geff, ieq_eff, limited};
    mna.G(a, a, geff); mna.G(b, b, geff);
    mna.G(a, b, -geff); mna.G(b, a, -geff);
    mna.I(a, -ieq_eff); mna.I(b, ieq_eff);
}

// Bipolar transistor, the SPICE Gummel-Poon equations: Early effect (VAF, VAR), high-level
// injection (IKF, IKR) and base leakage (ISE, ISC). Currents flow into the terminals and are
// written for an NPN; `sign` mirrors them for a PNP.
struct BjtPoint {
    int c, b, e;
    double sign, vbe, vbc, qb, dqb_e, dqb_c;
    double ibe, gbe, ibc, gbc;       // transport diodes
    double ic, ic_e, ic_c;           // collector current, d/dvbe, d/dvbc
    double ib, ib_e, ib_c;
};

BjtPoint bjt_point(const Setup& s, const json& d, const std::vector<double>& x) {
    auto param = [&](const char* key, double dflt) { return mp(d, s.models, key, dflt); };
    auto inverse = [&](const char* key) {  // 0 or absent means "infinite", as in SPICE
        const double v = param(key, 0.0);
        return v > 0.0 && v < 1e29 ? 1.0 / v : 0.0;
    };
    BjtPoint p{};
    const json& nodes = d["nodes"];
    p.c = s.n(nodes[0].get<std::string>());
    p.b = s.n(nodes[1].get<std::string>());
    p.e = s.n(nodes[2].get<std::string>());
    p.sign = lower(model_str(d, s.models, "type", "npn")) == "npn" ? 1.0 : -1.0;
    p.vbe = p.sign * (xat(x, p.b) - xat(x, p.e));
    p.vbc = p.sign * (xat(x, p.b) - xat(x, p.c));
    const double vt = vt_of(s.temp_c);
    const double XTI = param("XTI", 3.0), EG = param("EG", kEgSi);
    const double beta = std::pow((s.temp_c + 273.15) / (kTnomC + 273.15), param("XTB", 0.0));
    const double IS = param("IS", 1e-16) * saturation_scale(s.temp_c, XTI, EG);
    const double BF = param("BF", 100.0) * beta, BR = param("BR", 1.0) * beta;
    junction(p.vbe, IS, param("NF", 1.0) * vt, p.ibe, p.gbe);
    junction(p.vbc, IS, param("NR", 1.0) * vt, p.ibc, p.gbc);
    double ile = 0.0, gle = 0.0, ilc = 0.0, glc = 0.0;
    auto leakage = [&](const char* key, double n, double v, double& i, double& g) {
        const double is = param(key, 0.0) / beta * saturation_scale(s.temp_c, XTI / n, EG / n);
        if (is > 0.0) junction(v, is, n * vt, i, g);
    };
    leakage("ISE", param("NE", 1.5), p.vbe, ile, gle);
    leakage("ISC", param("NC", 2.0), p.vbc, ilc, glc);
    const double early_f = inverse("VAF"), early_r = inverse("VAR");
    const double knee_f = inverse("IKF"), knee_r = inverse("IKR");
    const double q1 = 1.0 / std::max(1.0 - early_f * p.vbc - early_r * p.vbe, 1e-3);
    const double root = std::sqrt(std::max(1.0 + 4.0 * (knee_f * p.ibe + knee_r * p.ibc), 1e-6));
    p.qb = 0.5 * q1 * (1.0 + root);
    p.dqb_e = q1 * (p.qb * early_r + knee_f * p.gbe / root);
    p.dqb_c = q1 * (p.qb * early_f + knee_r * p.gbc / root);
    const double transport = (p.ibe - p.ibc) / p.qb;
    p.ic = transport - p.ibc / BR - ilc;
    p.ic_e = (p.gbe - transport * p.dqb_e) / p.qb;
    p.ic_c = (-p.gbc - transport * p.dqb_c) / p.qb - p.gbc / BR - glc;
    p.ib = p.ibe / BF + ile + p.ibc / BR + ilc;
    p.ib_e = p.gbe / BF + gle + s.gmin;
    p.ib_c = p.gbc / BR + glc + s.gmin;
    return p;
}

void stamp_bjt_dc(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x) {
    const BjtPoint p = bjt_point(s, d, x);
    auto terminal = [&](int row, double i, double di_e, double di_c) {
        mna.G(row, p.b, di_e + di_c);
        mna.G(row, p.e, -di_e);
        mna.G(row, p.c, -di_c);
        mna.I(row, -p.sign * (i - di_e * p.vbe - di_c * p.vbc));
    };
    terminal(p.c, p.ic, p.ic_e, p.ic_c);
    terminal(p.b, p.ib, p.ib_e, p.ib_c);
    terminal(p.e, -p.ic - p.ib, -p.ic_e - p.ib_e, -p.ic_c - p.ib_c);
}

// MOSFET level-1 bias + conductances (devices.py::Mosfet._bias / _stamp_conductances).
void mosfet_bias(const Setup& s, const json& d, const std::vector<double>& x,
                 int& dn, int& g, int& sn, double& sign, double& id_, double& gm, double& gds,
                 double& vgs, double& vds) {
    double KP = mp(d, s.models, "KP", 2e-5);
    double LAMBDA = mp(d, s.models, "LAMBDA", 0.0);
    double W = mp(d, s.models, "W", 1e-4);
    double L = mp(d, s.models, "L", 1e-4);
    std::string typ = lower(model_str(d, s.models, "type", "nmos"));
    double beta = KP * W / L;
    const json& nodes = d["nodes"];
    dn = s.n(nodes[0].get<std::string>());
    g = s.n(nodes[1].get<std::string>());
    sn = s.n(nodes[2].get<std::string>());
    sign = (typ == "nmos" || typ == "n") ? 1.0 : -1.0;
    vgs = sign * (xat(x, g) - xat(x, sn));
    vds = sign * (xat(x, dn) - xat(x, sn));
    // A model card gives the threshold with the device's own sign (PMOS: VTO=-0.8).
    const double vth = mp(d, s.models, "VTO", sign) * sign;
    auto channel = [&](double vg, double v, double& i, double& di_g, double& di_v) {
        const double over = vg - vth, slope = 1.0 + LAMBDA * v;
        i = di_g = di_v = 0.0;
        if (over <= 0.0) return;
        const double u = std::min(v, over);  // saturates at v = over
        const double square = beta * (over * u - 0.5 * u * u);
        i = square * slope;
        di_g = beta * u * slope;
        di_v = beta * (over - u) * slope + square * LAMBDA;
    };
    if (vds >= 0.0) {
        channel(vgs, vds, id_, gm, gds);
    } else {  // drain and source change places
        double i, di_g, di_v;
        channel(vgs - vds, -vds, i, di_g, di_v);
        id_ = -i;
        gm = -di_g;
        gds = di_g + di_v;
    }
    // Body diode: bulk is tied to the source, so it conducts when the drain is pulled past it.
    double i_body, g_body;
    junction(-vds, mp(d, s.models, "IS", 1e-14), vt_of(s.temp_c), i_body, g_body);
    id_ -= i_body;
    gds += g_body + s.gmin;
}

// Constant Cgs/Cgd/Cds (farads) — devices.py::Mosfet._caps. Absolute CGx overrides CGSO*W.
void mosfet_caps(const Setup& s, const json& d, double& cgs, double& cgd, double& cds) {
    double W = mp(d, s.models, "W", 1e-4);
    cgs = mp(d, s.models, "CGS", 0.0);
    cgd = mp(d, s.models, "CGD", 0.0);
    cds = mp(d, s.models, "CDS", 0.0);
    if (cgs <= 0.0) cgs = mp(d, s.models, "CGSO", 0.0) * W;
    if (cgd <= 0.0) cgd = mp(d, s.models, "CGDO", 0.0) * W;
    if (cgs < 0.0) cgs = 0.0;
    if (cgd < 0.0) cgd = 0.0;
    if (cds < 0.0) cds = 0.0;
}

void stamp_mosfet_dc(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x) {
    int dn, g, sn;
    double sign, id_, gm, gds, vgs, vds;
    mosfet_bias(s, d, x, dn, g, sn, sign, id_, gm, gds, vgs, vds);
    // gds across D-S + controlled drain current gm*Vgs (drain->source).
    mna.G(dn, dn, gds); mna.G(dn, sn, -gds);
    mna.G(sn, dn, -gds); mna.G(sn, sn, gds);
    mna.G(dn, g, gm); mna.G(dn, sn, -gm);
    mna.G(sn, g, -gm); mna.G(sn, sn, gm);
    double ieq = id_ - gm * vgs - gds * vds;
    mna.I(dn, -sign * ieq); mna.I(sn, sign * ieq);
}

// Voltage-controlled switch — devices.py::Switch (SPICE VSWITCH linear-R interpolation).
// nodes = [n1, n2, ctrl+, ctrl-]; params ron/roff + vt/vh or von/voff.
double switch_g_of(const Setup& s, const json& d, double vc) {
    double ron = mp(d, s.models, "ron", mp(d, s.models, "RON", 1.0));
    if (ron < 1e-12) ron = 1e-12;
    double roff = mp(d, s.models, "roff", mp(d, s.models, "ROFF", 1e12));
    if (roff < ron) roff = ron;
    const json& dp = params_of(d);
    std::string mname = device_model_name(d);
    const json* model = nullptr;
    if (!mname.empty() && s.models.contains(mname) && s.models[mname].is_object())
        model = &s.models[mname];
    auto has_key = [&](const char* k) -> bool {
        if (dp.contains(k)) return true;
        return model && model->contains(k);
    };
    double von, voff;
    if (has_key("von") || has_key("VON") || has_key("voff") || has_key("VOFF")) {
        von = mp(d, s.models, "von", mp(d, s.models, "VON", 1.0));
        voff = mp(d, s.models, "voff", mp(d, s.models, "VOFF", 0.0));
    } else {
        double vt = mp(d, s.models, "vt", mp(d, s.models, "VT", 0.0));
        double vh = std::abs(mp(d, s.models, "vh", mp(d, s.models, "VH", 0.0)));
        if (vh <= 0.0) vh = 5e-4;  // 1 mV smooth edge
        von = vt + vh;
        voff = vt - vh;
    }
    double r;
    if (von == voff) {
        r = (vc >= von) ? ron : roff;
    } else if (von > voff) {
        if (vc >= von) r = ron;
        else if (vc <= voff) r = roff;
        else r = roff + (ron - roff) * (vc - voff) / (von - voff);
    } else {
        if (vc <= von) r = ron;
        else if (vc >= voff) r = roff;
        else r = roff + (ron - roff) * (voff - vc) / (voff - von);
    }
    if (r < 1e-12) r = 1e-12;
    return 1.0 / r;
}

void stamp_switch_dc(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x) {
    const json& nodes = d["nodes"];
    if (nodes.size() < 4) return;  // malformed — leave open
    int a = s.n(nodes[0].get<std::string>());
    int b = s.n(nodes[1].get<std::string>());
    int cp = s.n(nodes[2].get<std::string>());
    int cn = s.n(nodes[3].get<std::string>());
    double vc = xat(x, cp) - xat(x, cn);
    double g = switch_g_of(s, d, vc);
    mna.G(a, a, g); mna.G(b, b, g); mna.G(a, b, -g); mna.G(b, a, -g);
}

// ---- stored charge ----------------------------------------------------------------------
// One charge q on node a, balanced on node b, and how it changes with up to two voltages.
struct ChargeBranch {
    int a = -1, b = -1;
    double q = 0.0;
    struct { int p = -1, n = -1; double c = 0.0; } slope[2];
};

// SPICE depletion charge: the square-root-like law below FC*VJ, its tangent line above.
void depletion_charge(double v, double CJ, double VJ, double M, double FC, double& q, double& c) {
    const double knee = FC * VJ;
    const double u = std::min(v, knee);
    c = CJ * std::pow(1.0 - u / VJ, -M);
    q = CJ * VJ / (1.0 - M) * (1.0 - std::pow(1.0 - u / VJ, 1.0 - M));
    if (v > knee) {
        const double growth = c * M / (VJ - knee), over = v - knee;
        q += c * over + 0.5 * growth * over * over;
        c += growth * over;
    }
}

std::vector<ChargeBranch> stored_charges(const Setup& s, const json& d,
                                         const std::vector<double>& x) {
    std::vector<ChargeBranch> out;
    const std::string kind = d.value("kind", std::string());
    auto param = [&](const char* key, double dflt) { return mp(d, s.models, key, dflt); };
    auto add = [&](int a, int b, double q, double c) {
        ChargeBranch branch;
        branch.a = a;
        branch.b = b;
        branch.q = q;
        branch.slope[0] = {a, b, c};
        out.push_back(branch);
    };
    if (kind == "D") {
        const double CJO = param("CJO", 0.0), TT = param("TT", 0.0);
        if (CJO <= 0.0 && TT <= 0.0) return out;
        const DiodeLaw law(s, d);
        const int a = s.n(d["nodes"][0].get<std::string>()), b = s.n(d["nodes"][1].get<std::string>());
        const double vd = diode_vd(law, xat(x, a) - xat(x, b), s.gmin);
        double q, c, i, g;
        depletion_charge(vd, CJO, param("VJ", 1.0), param("M", 0.5), param("FC", 0.5), q, c);
        law(vd, 0.0, i, g);
        add(a, b, q + TT * i, (c + TT * g) / (1.0 + law.RS * g));
    } else if (kind == "Q") {
        const double CJE = param("CJE", 0.0), CJC = param("CJC", 0.0);
        const double TF = param("TF", 0.0), TR = param("TR", 0.0), FC = param("FC", 0.5);
        if (CJE <= 0.0 && CJC <= 0.0 && TF <= 0.0 && TR <= 0.0) return out;
        const BjtPoint p = bjt_point(s, d, x);
        double q, c;
        depletion_charge(p.vbe, CJE, param("VJE", 0.75), param("MJE", 0.33), FC, q, c);
        add(p.b, p.e, p.sign * (q + TF * p.ibe / p.qb),
            c + TF * (p.gbe - p.ibe / p.qb * p.dqb_e) / p.qb);
        out.back().slope[1] = {p.b, p.c, -TF * p.ibe * p.dqb_c / (p.qb * p.qb)};
        depletion_charge(p.vbc, CJC, param("VJC", 0.75), param("MJC", 0.33), FC, q, c);
        add(p.b, p.c, p.sign * (q + TR * p.ibc), c + TR * p.gbc);
    } else if (kind == "M") {
        double cgs, cgd, cds;
        mosfet_caps(s, d, cgs, cgd, cds);
        const int dn = s.n(d["nodes"][0].get<std::string>()), g = s.n(d["nodes"][1].get<std::string>()),
                  sn = s.n(d["nodes"][2].get<std::string>());
        const struct { int a, b; double c; } caps[] = {{g, sn, cgs}, {g, dn, cgd}, {dn, sn, cds}};
        for (const auto& cap : caps)
            if (cap.c > 0.0) add(cap.a, cap.b, cap.c * (xat(x, cap.a) - xat(x, cap.b)), cap.c);
    }
    return out;
}

// Model parameters the device equations use. Anything else on a card is reported, because a
// silently dropped parameter is a wrong answer that looks right.
const std::set<std::string>& used_model_params(const std::string& kind) {
    static const std::map<std::string, std::set<std::string>> used = {
        {"D", {"IS", "N", "RS", "BV", "IBV", "CJO", "VJ", "M", "FC", "TT", "XTI", "EG"}},
        {"Q", {"IS", "BF", "BR", "NF", "NR", "VAF", "VAR", "IKF", "IKR", "ISE", "NE", "ISC", "NC",
               "CJE", "VJE", "MJE", "CJC", "VJC", "MJC", "FC", "TF", "TR", "XTI", "EG", "XTB"}},
        {"M", {"LEVEL", "VTO", "KP", "LAMBDA", "W", "L", "CGS", "CGD", "CDS", "CGSO", "CGDO", "IS"}}};
    static const std::set<std::string> none;
    const auto it = used.find(kind);
    return it == used.end() ? none : it->second;
}

void stamp_nonlinear_dc(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x,
                        DiodeStamps& diodes) {
    const std::string kind = d.value("kind", std::string());
    if (kind == "D") stamp_diode_dc(s, mna, d, x, diodes);
    else if (kind == "Q") stamp_bjt_dc(s, mna, d, x);
    else if (kind == "M") stamp_mosfet_dc(s, mna, d, x);
    else if (kind == "S") stamp_switch_dc(s, mna, d, x);
}


// ---- behavioral source expression evaluator (B) — devices.py::_SafeExpr ----------------
// A safe recursive-descent evaluator for the whitelisted grammar: numeric literals, parens,
// unary +/-, binary + - * / ** (^ aliased to **), the math functions sin/cos/tan/exp/log/ln/
// sqrt/abs/tanh/min/max/pow (radians, SPICE convention), the tokens time/t/pi/e, and the probe
// calls V(node), V(a,b), I(name). Precedence + associativity match CPython's grammar
// (** right-assoc and binds tighter than unary minus on its left). Dependencies are recorded so
// the Behavioral device can build its finite-difference Jacobian over exactly the rows it reads.

struct BEnv {
    std::function<double(const std::string&)> v_node;
    std::function<double(const std::string&, const std::string&)> v_pair;
    std::function<double(const std::string&)> i_src;
    double time = 0.0;
};

struct SafeExpr {
    bool ok = false;
    std::string err;
    std::vector<std::string> v_nodes;
    std::vector<std::pair<std::string, std::string>> v_pairs;
    std::vector<std::string> i_srcs;
    bool uses_time = false;
    std::function<double(const BEnv&)> fn;

    // -- tokenizer --
    struct Tok { int kind; std::string text; double num; };  // kind: 0 num, 1 ident, 2 op, 3 end
    std::vector<Tok> toks;
    std::size_t ti = 0;

    explicit SafeExpr(const std::string& expr) {
        if (!tokenize(expr)) return;
        fn = parseExpr();
        if (!err.empty()) { fn = nullptr; return; }
        if (toks[ti].kind != 3) { err = "trailing tokens"; fn = nullptr; return; }
        ok = true;
    }

    bool tokenize(const std::string& e) {
        std::size_t i = 0;
        while (i < e.size()) {
            char c = e[i];
            if (std::isspace((unsigned char)c)) { ++i; continue; }
            if (std::isdigit((unsigned char)c) || c == '.') {
                std::size_t j = i;
                while (j < e.size() && (std::isdigit((unsigned char)e[j]) || e[j] == '.')) ++j;
                if (j < e.size() && (e[j] == 'e' || e[j] == 'E')) {
                    ++j;
                    if (j < e.size() && (e[j] == '+' || e[j] == '-')) ++j;
                    while (j < e.size() && std::isdigit((unsigned char)e[j])) ++j;
                }
                toks.push_back({0, "", std::stod(e.substr(i, j - i))});
                i = j;
            } else if (std::isalpha((unsigned char)c) || c == '_') {
                std::size_t j = i;
                while (j < e.size() && (std::isalnum((unsigned char)e[j]) || e[j] == '_')) ++j;
                toks.push_back({1, e.substr(i, j - i), 0.0});
                i = j;
            } else if (c == '*' && i + 1 < e.size() && e[i + 1] == '*') {
                toks.push_back({2, "**", 0.0}); i += 2;
            } else if (c == '^') {
                toks.push_back({2, "**", 0.0}); ++i;
            } else if (std::string("+-*/(),").find(c) != std::string::npos) {
                toks.push_back({2, std::string(1, c), 0.0}); ++i;
            } else {
                err = std::string("bad char '") + c + "'";
                return false;
            }
        }
        toks.push_back({3, "", 0.0});
        return true;
    }

    const Tok& cur() { return toks[ti]; }
    bool isOp(const char* o) { return cur().kind == 2 && cur().text == o; }

    using F = std::function<double(const BEnv&)>;

    F parseExpr() { return parseAddSub(); }

    F parseAddSub() {
        F left = parseMulDiv();
        while (!err.empty() ? false : (isOp("+") || isOp("-"))) {
            std::string op = cur().text; ++ti;
            F right = parseMulDiv();
            if (op == "+") left = [l = left, r = right](const BEnv& e) { return l(e) + r(e); };
            else left = [l = left, r = right](const BEnv& e) { return l(e) - r(e); };
        }
        return left;
    }
    F parseMulDiv() {
        F left = parseFactor();
        while (err.empty() && (isOp("*") || isOp("/"))) {
            std::string op = cur().text; ++ti;
            F right = parseFactor();
            if (op == "*") left = [l = left, r = right](const BEnv& e) { return l(e) * r(e); };
            else left = [l = left, r = right](const BEnv& e) {
                double a = l(e), b = r(e);
                if (b == 0.0) return a != 0.0 ? a / 1e-30 : 0.0;  // ZeroDivision guard (devices.py)
                return a / b;
            };
        }
        return left;
    }
    F parseFactor() {
        if (isOp("+")) { ++ti; return parseFactor(); }
        if (isOp("-")) { ++ti; F o = parseFactor(); return [o](const BEnv& e) { return -o(e); }; }
        return parsePower();
    }
    F parsePower() {
        F base = parsePrimary();
        if (isOp("**")) {
            ++ti;
            F exp = parseFactor();  // right operand allows unary -> right-assoc
            return [base, exp](const BEnv& e) { return std::pow(base(e), exp(e)); };
        }
        return base;
    }
    F parsePrimary() {
        const Tok& t = cur();
        if (t.kind == 0) { double v = t.num; ++ti; return [v](const BEnv&) { return v; }; }
        if (isOp("(")) {
            ++ti;
            F inner = parseExpr();
            if (!isOp(")")) { if (err.empty()) err = "expected ')'"; return nullptr; }
            ++ti;
            return inner;
        }
        if (t.kind == 1) {
            std::string name = t.text; ++ti;
            if (isOp("(")) return parseCall(name);
            if (name == "time" || name == "t") { uses_time = true; return [](const BEnv& e) { return e.time; }; }
            if (name == "pi") return [](const BEnv&) { return kPi; };
            if (name == "e") return [](const BEnv&) { return std::exp(1.0); };
            err = "unknown name '" + name + "'";
            return nullptr;
        }
        err = "unexpected token";
        return nullptr;
    }
    // Parse the argument of a probe: a bare ident or a numeric node label.
    std::string probeArg() {
        const Tok& t = cur();
        if (t.kind == 1) { std::string n = t.text; ++ti; return n; }
        if (t.kind == 0) {
            double v = t.num; ++ti;
            if (v == std::floor(v)) return std::to_string((long long)v);
            std::string s = std::to_string(v); return s;
        }
        err = "bad probe argument";
        return "";
    }
    F parseCall(const std::string& name) {
        ++ti;  // consume '('
        if (name == "V") {
            std::string a = probeArg();
            if (isOp(",")) {
                ++ti;
                std::string b = probeArg();
                if (!isOp(")")) { if (err.empty()) err = "expected ')'"; return nullptr; }
                ++ti;
                v_pairs.push_back({a, b});
                return [a, b](const BEnv& e) { return e.v_pair(a, b); };
            }
            if (!isOp(")")) { if (err.empty()) err = "expected ')'"; return nullptr; }
            ++ti;
            v_nodes.push_back(a);
            return [a](const BEnv& e) { return e.v_node(a); };
        }
        if (name == "I") {
            std::string a = probeArg();
            if (!isOp(")")) { if (err.empty()) err = "expected ')'"; return nullptr; }
            ++ti;
            i_srcs.push_back(a);
            return [a](const BEnv& e) { return e.i_src(a); };
        }
        // math functions
        std::vector<F> args;
        if (!isOp(")")) {
            args.push_back(parseExpr());
            while (isOp(",")) { ++ti; args.push_back(parseExpr()); }
        }
        if (!isOp(")")) { if (err.empty()) err = "expected ')'"; return nullptr; }
        ++ti;
        auto one = [&](double (*f)(double)) -> F {
            if (args.size() != 1) { err = name + " takes 1 arg"; return nullptr; }
            F a = args[0]; return [a, f](const BEnv& e) { return f(a(e)); };
        };
        if (name == "sin") return one([](double v) { return std::sin(v); });
        if (name == "cos") return one([](double v) { return std::cos(v); });
        if (name == "tan") return one([](double v) { return std::tan(v); });
        if (name == "exp") return one([](double v) { return std::exp(v); });
        if (name == "log" || name == "ln") return one([](double v) { return std::log(v); });
        if (name == "sqrt") return one([](double v) { return std::sqrt(v); });
        if (name == "abs") return one([](double v) { return std::fabs(v); });
        if (name == "tanh") return one([](double v) { return std::tanh(v); });
        if (name == "min" || name == "max" || name == "pow") {
            if (args.size() != 2) { err = name + " takes 2 args"; return nullptr; }
            F a = args[0], b = args[1];
            if (name == "min") return [a, b](const BEnv& e) { return std::min(a(e), b(e)); };
            if (name == "max") return [a, b](const BEnv& e) { return std::max(a(e), b(e)); };
            return [a, b](const BEnv& e) { return std::pow(a(e), b(e)); };
        }
        err = "unknown function '" + name + "'";
        return nullptr;
    }
};

std::string b_src_type(const json& d) {
    std::string bt = upper(params_of(d).value("btype", std::string("V")));
    return bt == "I" ? "I" : "V";
}

double eval_b(const SafeExpr& sx, const Setup& s, const std::vector<double>& x, double t) {
    BEnv env;
    env.v_node = [&](const std::string& nm) { return xat(x, s.n(nm)); };
    env.v_pair = [&](const std::string& a, const std::string& b) { return xat(x, s.n(a)) - xat(x, s.n(b)); };
    env.i_src = [&](const std::string& sn) {
        auto it = s.branch_of.find(sn);
        return it != s.branch_of.end() ? xat(x, it->second) : 0.0;
    };
    env.time = t;
    return sx.fn(env);
}

// Controlling matrix rows the B expression reads (node rows + branch rows), de-duplicated,
// ground dropped — devices.py::Behavioral._ctrl_rows.
std::vector<int> b_ctrl_rows(const SafeExpr& sx, const Setup& s) {
    std::vector<int> rows;
    std::set<int> seen;
    auto add = [&](int r) { if (r >= 0 && !seen.count(r)) { seen.insert(r); rows.push_back(r); } };
    for (const auto& nm : sx.v_nodes) add(s.n(nm));
    for (const auto& pr : sx.v_pairs) { add(s.n(pr.first)); add(s.n(pr.second)); }
    for (const auto& sn : sx.i_srcs) {
        auto it = s.branch_of.find(sn);
        if (it != s.branch_of.end()) add(it->second);
    }
    return rows;
}

// Newton companion of a behavioral V=/I= source (DC + transient) — Behavioral._stamp_companion.
void stamp_behavioral(const Setup& s, Mna& mna, const json& d, const std::vector<double>& x,
                      double t, const SafeExpr& sx, const std::string& src_type) {
    const json& nodes = d["nodes"];
    int op = s.n(nodes[0].get<std::string>()), on = s.n(nodes[1].get<std::string>());
    std::vector<int> rows = b_ctrl_rows(sx, s);
    double f0 = eval_b(sx, s, x, t);
    std::map<int, double> partials;
    std::vector<double> xv = x;
    for (int r : rows) {
        double x0 = xv[r];
        double h = 1e-6 * std::abs(x0) + 1e-9;
        xv[r] = x0 + h; double fp = eval_b(sx, s, xv, t);
        xv[r] = x0 - h; double fm = eval_b(sx, s, xv, t);
        xv[r] = x0;
        partials[r] = (fp - fm) / (2.0 * h);
    }
    double offset = f0;
    for (const auto& kv : partials) offset -= kv.second * xat(x, kv.first);
    if (src_type == "V") {
        int br = s.branch_of.at(d.value("name", std::string()));
        mna.G(op, br, 1.0); mna.G(on, br, -1.0);
        mna.G(br, op, 1.0); mna.G(br, on, -1.0);
        for (const auto& kv : partials) mna.G(br, kv.first, -kv.second);
        mna.I(br, offset);
    } else {  // I = f(x)
        for (const auto& kv : partials) { mna.G(op, kv.first, kv.second); mna.G(on, kv.first, -kv.second); }
        mna.I(op, -offset); mna.I(on, offset);
    }
}

// Probe evaluation (V(node)/V(a,b)/I(name)) — circuit.py::_eval_probe.
json eval_probe(const Setup& s, const std::vector<double>& x, const std::string& probe,
                const DiodeStamps* diodes,
                const std::map<std::string, TranState>* transient = nullptr) {
    auto val = [&](int i) -> double { return (i < 0 || i >= (int)x.size()) ? 0.0 : x[i]; };
    std::string p = trim(probe);
    std::string up = upper(p);
    if (up.rfind("V(", 0) == 0 && !p.empty() && p.back() == ')') {
        std::string inner = p.substr(2, p.size() - 3);
        auto comma = inner.find(',');
        if (comma == std::string::npos) {
            int i = s.nodeRow(inner);
            return i == -2 ? json(nullptr) : json(val(i));
        }
        return json(val(s.nodeRow(trim(inner.substr(0, comma)))) -
                    val(s.nodeRow(trim(inner.substr(comma + 1)))));
    }
    if (up.rfind("I(", 0) == 0 && !p.empty() && p.back() == ')') {
        std::string name = trim(p.substr(2, p.size() - 3));
        auto bit = s.branch_of.find(name);
        if (bit != s.branch_of.end()) return json(val(bit->second));
        for (const json& d : s.devices) {
            if (d.value("name", std::string()) != name) continue;
            const auto kind = d.value("kind", std::string());
            if (kind != "R" && kind != "D") break;
            const int a = s.n(d["nodes"][0].get<std::string>());
            const int b = s.n(d["nodes"][1].get<std::string>());
            if (kind == "R") {
                return json((val(a) - val(b)) / resistance(d));
            }
            // Only UIC at t=0 has no solved matrix. All node voltages
            // and junction-capacitor currents start at zero in that case.
            if (!diodes) return json(0.0);
            const auto stamp = diodes->find(name);
            if (stamp == diodes->end()) return nullptr;
            const auto& eq = stamp->second;
            double current = eq.g * (val(a) - val(b)) + eq.ieq;
            // Positive from anode to cathode. The accepted step has already
            // advanced the junction-capacitance companion. DC has no such term.
            if (transient) {
                const auto it = transient->find(name);
                if (it != transient->end()) current += it->second.icap;
            }
            return json(current);
        }
        return json(nullptr);
    }
    int i = s.nodeRow(p);
    return i == -2 ? json(nullptr) : json(val(i));
}

bool json_numbers_finite(const json& value, const std::string& path, std::string& error) {
    if (value.is_number()) {
        const double v = value.get<double>();
        if (!std::isfinite(v)) {
            error = path + " must be finite";
            return false;
        }
        return true;
    }
    if (value.is_array()) {
        for (std::size_t i = 0; i < value.size(); ++i)
            if (!json_numbers_finite(value[i], path + "[" + std::to_string(i) + "]", error))
                return false;
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it)
            if (!json_numbers_finite(it.value(), path + "." + it.key(), error)) return false;
    }
    return true;
}

int required_node_count(const std::string& kind) {
    if (kind == "R" || kind == "C" || kind == "L" || kind == "V" || kind == "I" ||
        kind == "D" || kind == "F" || kind == "H" || kind == "B")
        return 2;
    if (kind == "Q" || kind == "OPAMP") return 3;
    if (kind == "E" || kind == "G" || kind == "S" || kind == "T") return 4;
    if (kind == "M") return 3;
    if (kind == "K") return 0;
    return -1;
}

bool analysis_number(const json& analysis, const char* key, double dflt, double& out) {
    const json value = analysis.value(key, json(dflt));
    if (!value.is_number()) return false;
    out = value.get<double>();
    return std::isfinite(out);
}

bool scrub_nonfinite_json(json& value) {
    bool changed = false;
    if (value.is_number_float() && !std::isfinite(value.get<double>())) {
        value = nullptr;
        return true;
    }
    if (value.is_array()) {
        for (json& child : value) changed = scrub_nonfinite_json(child) || changed;
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it)
            changed = scrub_nonfinite_json(it.value()) || changed;
    }
    return changed;
}

std::string validate_spice_inputs(const json& circuit, const json& study) {
    if (!circuit.is_object()) return "circuit must be an object";
    if (!study.is_object()) return "study must be an object";
    if (!circuit.contains("devices") || !circuit["devices"].is_array() ||
        circuit["devices"].empty())
        return "circuit.devices must be a non-empty array";
    if (!study.contains("analyses") || !study["analyses"].is_array() ||
        study["analyses"].empty())
        return "study.analyses must be a non-empty array";
    if (study.contains("probes")) {
        if (!study["probes"].is_array()) return "study.probes must be an array";
        for (const json& probe : study["probes"])
            if (!probe.is_string() || trim(probe.get<std::string>()).empty())
                return "every study probe must be a non-empty string";
    }
    std::string finite_error;
    if (!json_numbers_finite(circuit, "circuit", finite_error) ||
        !json_numbers_finite(study, "study", finite_error))
        return finite_error;
    auto valid_seed = [](const json& owner) {
        if (!owner.contains("seed")) return true;
        const json& seed = owner["seed"];
        if (seed.is_number_unsigned()) return true;
        return seed.is_number_integer() && seed.get<std::int64_t>() >= 0;
    };
    if (!valid_seed(study))
        return "study.seed must be a non-negative integer";
    if (circuit.contains("nodes")) {
        if (!circuit["nodes"].is_array()) return "circuit.nodes must be an array";
        for (const json& node : circuit["nodes"])
            if (!node.is_string() || trim(node.get<std::string>()).empty())
                return "every circuit node must be a non-empty string";
    }
    if (study.contains("options")) {
        if (!study["options"].is_object()) return "study.options must be an object";
        const json& options = study["options"];
        if (!valid_seed(options))
            return "study.options.seed must be a non-negative integer";
        auto positive_option = [&](const char* key, double dflt) -> bool {
            const json value = options.value(key, json(dflt));
            return value.is_number() && std::isfinite(value.get<double>()) &&
                   value.get<double>() > 0.0;
        };
        if (!positive_option("reltol", 1e-3) || !positive_option("vntol", 1e-6))
            return "reltol and vntol must be finite and greater than zero";
        const json gmin = options.value("gmin", json(1e-12));
        if (!gmin.is_number() || !std::isfinite(gmin.get<double>()) || gmin.get<double>() < 0.0)
            return "gmin must be finite and non-negative";
        const json maxiter = options.value("maxiter", json(100));
        if (!maxiter.is_number_integer() || maxiter.get<long long>() < 1 ||
            maxiter.get<long long>() > 100000)
            return "maxiter must be an integer in [1, 100000]";
        if (options.contains("temp") &&
            (!options["temp"].is_number() || options["temp"].get<double>() <= -273.15))
            return "temperature must exceed absolute zero";
    }

    std::set<std::string> device_names;
    std::set<std::string> branch_names;
    std::set<std::string> inductor_names;
    if (circuit.contains("models") && !circuit["models"].is_object())
        return "circuit.models must be an object";
    static const json empty_models = json::object();
    const json& validation_models =
        circuit.contains("models") ? circuit["models"] : empty_models;
    for (auto it = validation_models.begin(); it != validation_models.end(); ++it) {
        if (!it.value().is_object()) return "model '" + it.key() + "' must be an object";
        if (it.value().contains("type") && !it.value()["type"].is_string())
            return "model '" + it.key() + "' type must be a string";
        for (auto param = it.value().begin(); param != it.value().end(); ++param)
            if (param.key() != "type" && !param.value().is_number())
                return "model '" + it.key() + "' parameter '" + param.key() +
                       "' must be numeric";
    }
    if (circuit.contains("params") && !circuit["params"].is_object())
        return "circuit.params must be an object";
    if (circuit.contains("params") && circuit["params"].contains("TEMP") &&
        (!circuit["params"]["TEMP"].is_number() ||
         circuit["params"]["TEMP"].get<double>() <= -273.15))
        return "circuit TEMP must be numeric and exceed absolute zero";
    bool has_ac_excitation = false;
    bool has_source_or_initial_excitation = false;
    bool has_resistor = false;
    for (std::size_t i = 0; i < circuit["devices"].size(); ++i) {
        const json& d = circuit["devices"][i];
        const std::string where = "circuit.devices[" + std::to_string(i) + "]";
        if (!d.is_object()) return where + " must be an object";
        if (!d.contains("kind") || !d["kind"].is_string()) return where + ".kind must be a string";
        if (!d.contains("name") || !d["name"].is_string() ||
            trim(d["name"].get<std::string>()).empty())
            return where + ".name must be a non-empty string";
        const std::string kind = upper(d["kind"].get<std::string>());
        const std::string name = d["name"].get<std::string>();
        const int need = required_node_count(kind);
        if (need < 0) return name + ": unsupported device kind '" + kind + "'";
        if (d["kind"].get<std::string>() != kind)
            return name + ": device kind must use canonical uppercase spelling";
        if (d.contains("params") && !d["params"].is_object())
            return name + ": params must be an object";
        if (d.contains("model") && !d["model"].is_null() && !d["model"].is_string())
            return name + ": model must be a string or null";
        if (!device_names.insert(name).second) return "duplicate device name '" + name + "'";
        if (!d.contains("nodes") || !d["nodes"].is_array() ||
            d["nodes"].size() < static_cast<std::size_t>(need))
            return name + ": device kind " + kind + " needs at least " + std::to_string(need) +
                   " nodes";
        for (const json& node : d["nodes"])
            if (!node.is_string() || trim(node.get<std::string>()).empty() ||
                node.get<std::string>() == "?")
                return name + ": every node must be a resolved non-empty string";
        if (kind == "R" || kind == "C" || kind == "L") {
            if (!d.contains("value") || !d["value"].is_number())
                return name + ": " + kind + " needs a numeric value";
            const double value = d["value"].get<double>();
            if (value <= 0.0) return name + ": " + kind + " value must be greater than zero";
            if (kind == "R") has_resistor = true;
            const json& p = params_of(d);
            if ((kind == "C" || kind == "L") && p.contains("ic")) {
                if (!p["ic"].is_number()) return name + ": initial condition must be numeric";
                if (p["ic"].get<double>() != 0.0) has_source_or_initial_excitation = true;
            }
        }
        if (kind == "E" || kind == "G" || kind == "F" || kind == "H") {
            const json& p = params_of(d);
            const bool have_gain = (d.contains("value") && d["value"].is_number()) ||
                                   (p.contains("gain") && p["gain"].is_number());
            if (!have_gain) return name + ": " + kind + " needs a numeric gain";
        }
        if (kind == "V" || kind == "L" || kind == "E" || kind == "H" ||
            kind == "OPAMP" || (kind == "B" && b_src_type(d) == "V"))
            branch_names.insert(name);
        if (kind == "L") inductor_names.insert(name);
        if (kind == "V" || kind == "I") {
            const json& p = params_of(d);
            double bias = dev_value(d, 0.0);
            if (p.contains("dc")) {
                if (!p["dc"].is_number()) return name + ": DC excitation must be numeric";
                bias = p["dc"].get<double>();
            }
            if (bias != 0.0) has_source_or_initial_excitation = true;
            if (p.contains("ac")) {
                if (!p["ac"].is_object())
                    return name + ": AC excitation must be an object";
                if (!p["ac"].contains("mag") || !p["ac"]["mag"].is_number() ||
                    (p["ac"].contains("phase") && !p["ac"]["phase"].is_number()))
                    return name + ": AC excitation needs numeric mag and phase";
                if (p["ac"]["mag"].get<double>() != 0.0) has_ac_excitation = true;
            }
            if (p.contains("waveform")) {
                if (!p["waveform"].is_object()) return name + ": waveform must be an object";
                const json& wf = p["waveform"];
                if (!wf.contains("type") || !wf["type"].is_string())
                    return name + ": waveform type must be a string";
                const std::string type = upper(wf["type"].get<std::string>());
                if (type != "DC" && type != "PULSE" && type != "SIN" && type != "PWL")
                    return name + ": unsupported waveform type '" + type + "'";
                for (const char* key : {"v1", "v2", "td", "tr", "tf", "pw", "per",
                                        "vo", "va", "f", "theta"}) {
                    if (wf.contains(key) && !wf[key].is_number())
                        return name + ": waveform parameter '" + key + "' must be numeric";
                }
                for (const char* key : {"v1", "v2", "vo", "va"})
                    if (wf.contains(key) && wf[key].get<double>() != 0.0)
                        has_source_or_initial_excitation = true;
                if (type == "PULSE") {
                    for (const char* key : {"td", "tr", "tf", "pw", "per"})
                        if (wf.contains(key) && wf[key].get<double>() < 0.0)
                            return name + ": PULSE timing parameters must be non-negative";
                }
                if (type == "SIN") {
                    if (wf.contains("td") && wf["td"].get<double>() < 0.0)
                        return name + ": SIN delay must be non-negative";
                    if (wf.contains("va") && wf["va"].get<double>() != 0.0 &&
                        (!wf.contains("f") || wf["f"].get<double>() <= 0.0))
                        return name + ": non-zero SIN excitation needs a positive frequency";
                }
                if (wf.contains("ac")) {
                    if (!wf["ac"].is_object() || !wf["ac"].contains("mag") ||
                        !wf["ac"]["mag"].is_number() ||
                        (wf["ac"].contains("phase") && !wf["ac"]["phase"].is_number()))
                        return name + ": waveform AC excitation needs numeric mag and phase";
                    if (wf["ac"]["mag"].get<double>() != 0.0) has_ac_excitation = true;
                }
                if (type == "PWL") {
                    if (!wf.contains("points") || !wf["points"].is_array() ||
                        wf["points"].size() < 2)
                        return name + ": PWL needs at least two points";
                    double previous = -std::numeric_limits<double>::infinity();
                    for (const json& point : wf["points"]) {
                        if (!point.is_array() || point.size() != 2 || !point[0].is_number() ||
                            !point[1].is_number())
                            return name + ": every PWL point must be [time, value]";
                        const double time = point[0].get<double>();
                        if (time < 0.0 || time <= previous)
                            return name + ": PWL times must be non-negative and strictly increasing";
                        previous = time;
                        if (point[1].get<double>() != 0.0)
                            has_source_or_initial_excitation = true;
                    }
                }
            }
        }
        const json& p = params_of(d);
        if (p.contains("type") && !p["type"].is_string())
            return name + ": device type parameter must be a string";
        auto param_is_numeric = [&](const char* key) {
            if (p.contains(key) && !p[key].is_number()) return false;
            if (d.contains("model") && d["model"].is_string() &&
                validation_models.contains(d["model"].get<std::string>())) {
                const json& model = validation_models[d["model"].get<std::string>()];
                if (model.contains(key) && !model[key].is_number()) return false;
            }
            return true;
        };
        if (kind == "D") {
            for (const char* key : {"IS", "N", "RS", "BV", "CJO"})
                if (!param_is_numeric(key)) return name + ": diode parameters must be numeric";
            if (mp(d, validation_models, "IS", 1e-14) <= 0.0 ||
                mp(d, validation_models, "N", 1.0) <= 0.0 ||
                mp(d, validation_models, "RS", 0.0) < 0.0 ||
                mp(d, validation_models, "CJO", 0.0) < 0.0)
                return name + ": diode parameters are physically degenerate";
        } else if (kind == "Q") {
            for (const char* key : {"IS", "BF", "BR", "CJE", "CJC"})
                if (!param_is_numeric(key)) return name + ": BJT parameters must be numeric";
            if (mp(d, validation_models, "IS", 1e-15) <= 0.0 ||
                mp(d, validation_models, "BF", 100.0) <= 0.0 ||
                mp(d, validation_models, "BR", 1.0) <= 0.0 ||
                mp(d, validation_models, "CJE", 0.0) < 0.0 ||
                mp(d, validation_models, "CJC", 0.0) < 0.0)
                return name + ": BJT parameters are physically degenerate";
        } else if (kind == "M") {
            for (const char* key : {"KP", "W", "L", "CGS", "CGD", "CDS"})
                if (!param_is_numeric(key)) return name + ": MOS parameters must be numeric";
            if (mp(d, validation_models, "KP", 1e-3) < 0.0 ||
                mp(d, validation_models, "W", 1e-4) <= 0.0 ||
                mp(d, validation_models, "L", 1e-4) <= 0.0 ||
                mp(d, validation_models, "CGS", 0.0) < 0.0 ||
                mp(d, validation_models, "CGD", 0.0) < 0.0 ||
                mp(d, validation_models, "CDS", 0.0) < 0.0)
                return name + ": MOS parameters are physically degenerate";
            if (d["nodes"].size() > 3) {
                const std::string source = d["nodes"][2].get<std::string>();
                const std::string bulk = d["nodes"][3].get<std::string>();
                if (!((is_ground(source) && is_ground(bulk)) ||
                      lower(trim(source)) == lower(trim(bulk))))
                    return name + ": separate MOS bulk nodes are not supported; tie bulk to source";
            }
        } else if (kind == "S") {
            for (const char* key : {"ron", "roff", "vt", "vh"})
                if (!param_is_numeric(key)) return name + ": switch parameters must be numeric";
            if (mp(d, validation_models, "ron", 1.0) <= 0.0 ||
                mp(d, validation_models, "roff", 1e12) <= 0.0)
                return name + ": switch ron and roff must be positive";
        } else if (kind == "T") {
            for (const char* key : {"z0", "td"})
                if (!param_is_numeric(key)) return name + ": transmission-line parameters must be numeric";
            if (mp(d, validation_models, "z0", 50.0) <= 0.0 ||
                mp(d, validation_models, "td", 1e-9) <= 0.0)
                return name + ": transmission-line z0 and td must be positive";
        } else if (kind == "B") {
            if (!p.contains("expr") || !p["expr"].is_string() ||
                trim(p["expr"].get<std::string>()).empty())
                return name + ": behavioral source needs a non-empty expression";
            if (p.contains("btype") && (!p["btype"].is_string() ||
                (upper(p["btype"].get<std::string>()) != "V" &&
                 upper(p["btype"].get<std::string>()) != "I")))
                return name + ": behavioral source type must be V or I";
            has_source_or_initial_excitation = true;
        }
    }
    for (const json& d : circuit["devices"]) {
        const std::string kind = upper(d["kind"].get<std::string>());
        const std::string name = d["name"].get<std::string>();
        const json& p = params_of(d);
        if (kind == "F" || kind == "H") {
            const std::string control =
                p.value("control", p.value("ctrl", device_model_name(d)));
            if (control.empty() || !branch_names.count(control))
                return name + ": control source '" + control + "' has no MNA branch";
        } else if (kind == "K") {
            if (!p.contains("inductors") || !p["inductors"].is_array() ||
                p["inductors"].size() != 2 || !p["inductors"][0].is_string() ||
                !p["inductors"][1].is_string())
                return name + ": K coupling needs exactly two inductor names";
            const std::string first = p["inductors"][0].get<std::string>();
            const std::string second = p["inductors"][1].get<std::string>();
            if (first == second || !inductor_names.count(first) || !inductor_names.count(second))
                return name + ": K coupling references invalid inductors";
            const double coupling = dev_value(d, as_num(p.value("k", json(1.0)), 1.0));
            if (std::abs(coupling) > 1.0) return name + ": coupling coefficient must be in [-1, 1]";
        }
    }

    std::set<std::string> known_nodes;
    known_nodes.insert("0");
    for (const json& d : circuit["devices"])
        for (const json& node : d["nodes"]) known_nodes.insert(lower(node.get<std::string>()));
    if (circuit.contains("nodes"))
        for (const json& node : circuit["nodes"]) known_nodes.insert(lower(node.get<std::string>()));
    auto node_known = [&](const std::string& node) {
        const std::string key = normalize_node_alias(trim(node));
        if (is_ground(key) || known_nodes.count(key) != 0) return true;
        return std::any_of(known_nodes.begin(), known_nodes.end(),
                           [&](const std::string& candidate) {
                               return normalize_node_alias(candidate) == key;
                           });
    };
    auto voltage_probe_known = [&](const std::string& probe) {
        const std::string p = trim(probe);
        const std::string up = upper(p);
        if (up.rfind("V(", 0) == 0 && p.size() >= 4 && p.back() == ')') {
            const std::string inner = p.substr(2, p.size() - 3);
            const std::size_t comma = inner.find(',');
            return comma == std::string::npos
                       ? node_known(inner)
                       : node_known(inner.substr(0, comma)) && node_known(inner.substr(comma + 1));
        }
        return node_known(p);
    };
    if (study.contains("probes")) {
        for (const json& probe_json : study["probes"]) {
            const std::string probe = trim(probe_json.get<std::string>());
            const std::string up = upper(probe);
            if (up.rfind("V(", 0) == 0 && probe.back() == ')') {
                const std::string inner = probe.substr(2, probe.size() - 3);
                const std::size_t comma = inner.find(',');
                if (comma == std::string::npos) {
                    if (!node_known(inner)) return "probe '" + probe + "' references an unknown node";
                } else if (!node_known(inner.substr(0, comma)) ||
                           !node_known(inner.substr(comma + 1))) {
                    return "probe '" + probe + "' references an unknown node";
                }
            } else if (up.rfind("I(", 0) == 0 && probe.back() == ')') {
                const std::string name = trim(probe.substr(2, probe.size() - 3));
                bool supported = branch_names.count(name) != 0;
                for (const json& d : circuit["devices"]) {
                    if (d["name"] != name) continue;
                    const auto kind = upper(d["kind"].get<std::string>());
                    supported = supported || kind == "R" || kind == "D";
                    break;
                }
                if (!supported) return "probe '" + probe + "' has no measurable branch current";
            } else if (!node_known(probe)) {
                return "probe '" + probe + "' is not a known node or V(...)/I(...) probe";
            }
        }
    }

    auto validate_step = [&](const json& spec) -> std::string {
        if (!spec.is_object()) return "step specification must be an object";
        if (!spec.contains("param") || !spec["param"].is_string() ||
            trim(spec["param"].get<std::string>()).empty())
            return "step analysis needs a non-empty param";
        const std::string param = spec["param"].get<std::string>();
        bool exists = device_names.count(param) != 0;
        if (circuit.contains("params") && circuit["params"].is_object())
            for (const std::string& key : {param, upper(param), lower(param)})
                exists = exists || circuit["params"].contains(key);
        if (!exists) return "step parameter '" + param + "' does not name a device or circuit param";
        if (spec.contains("values")) {
            if (!spec["values"].is_array() || spec["values"].empty())
                return "step values must be a non-empty array";
            for (const json& value : spec["values"])
                if (!value.is_number() || !std::isfinite(value.get<double>()))
                    return "step values must all be finite numbers";
            if (spec["values"].size() > 1'000'001) return "step sweep exceeds 1000001 points";
            return "";
        }
        double start, stop, step;
        if (!analysis_number(spec, "start", 0.0, start) ||
            !analysis_number(spec, "stop", 0.0, stop) ||
            !analysis_number(spec, "step", 0.0, step) ||
            (start != stop && (step == 0.0 || (stop - start) * step < 0.0)))
            return "step sweep needs finite start/stop and a non-zero step toward stop";
        return "";
    };
    if (study.contains("step")) {
        const std::string error = validate_step(study["step"]);
        if (!error.empty()) return error;
    }

    bool requests_ac = false;
    bool requests_source_excitation = false;
    bool has_sweep_excitation = false;
    for (const json& analysis : study["analyses"]) {
        if (!analysis.is_object()) return "every analysis must be an object";
        if (!analysis.contains("type") || !analysis["type"].is_string())
            return "every analysis needs a string type";
        const std::string type = lower(analysis["type"].get<std::string>());
        if (type.empty()) return "every analysis needs a type";
        if (type == "dc") {
            if (!analysis.contains("source") || !analysis["source"].is_string())
                return "dc analysis needs a string source";
            const std::string source = analysis["source"].get<std::string>();
            bool source_found = false;
            for (const json& d : circuit["devices"]) {
                const std::string kind = upper(d["kind"].get<std::string>());
                if (d["name"].get<std::string>() == source && (kind == "V" || kind == "I"))
                    source_found = true;
            }
            if (!source_found) return "dc source '" + source + "' is not an independent V/I source";
            double start = 0.0, stop = 0.0, step = 0.0;
            if (!analysis_number(analysis, "start", 0.0, start) ||
                !analysis_number(analysis, "stop", 0.0, stop) ||
                !analysis_number(analysis, "step", (stop - start) / 50.0, step) ||
                (start != stop && (step == 0.0 || (stop - start) * step < 0.0)))
                return "dc sweep needs finite start/stop and a non-zero step toward stop";
            if (start != stop) {
                const double count = std::floor(std::abs((stop - start) / step)) + 1.0;
                if (count > 1'000'001.0) return "dc sweep exceeds 1000001 points";
            }
            has_sweep_excitation = has_sweep_excitation || start != 0.0 || stop != 0.0;
            requests_source_excitation = true;
        } else if (type == "tran") {
            double tstep, tstop;
            if (!analysis_number(analysis, "tstep", 1e-6, tstep) ||
                !analysis_number(analysis, "tstop", 1e-3, tstop) ||
                tstep <= 0.0 || tstop <= 0.0)
                return "transient tstep and tstop must be finite and greater than zero";
            if (tstop / tstep > 1'000'000.0) return "transient exceeds 1000000 nominal steps";
            double tstart = 0.0;
            if (!analysis_number(analysis, "tstart", 0.0, tstart) ||
                tstart < 0.0 || tstart >= tstop)
                return "transient tstart must be finite, non-negative, and less than tstop";
            if (analysis.contains("uic") && !analysis["uic"].is_boolean())
                return "transient uic must be a boolean";
            requests_source_excitation = true;
        } else if (type == "ac" || type == "noise") {
            double start, stop, points;
            if (analysis.contains("sweep") && !analysis["sweep"].is_string())
                return type + " sweep must be a string";
            const std::string sweep = lower(analysis.value("sweep", std::string("dec")));
            if (sweep != "dec" && sweep != "oct" && sweep != "lin")
                return type + " sweep must be dec, oct, or lin";
            if (!analysis_number(analysis, "fstart", 1.0, start) ||
                !analysis_number(analysis, "fstop", 1e6, stop) ||
                !analysis_number(analysis, "points", 10.0, points) ||
                start <= 0.0 || stop <= start || points < 1.0 || std::floor(points) != points)
                return type + " sweep needs positive increasing frequencies and integer points";
            const double span = sweep == "dec"
                                    ? std::log10(stop) - std::log10(start)
                                    : (sweep == "oct"
                                           ? std::log2(stop) - std::log2(start)
                                           : 1.0);
            const double sample_count = sweep == "lin" ? points : points * span + 1.0;
            if (!std::isfinite(sample_count) || sample_count > 1'000'000.0)
                return type + " sweep exceeds 1000000 frequency samples";
            requests_ac = requests_ac || type == "ac";
            if (type == "noise") {
                if (!has_resistor) return "noise analysis needs at least one resistor";
                if (analysis.contains("output") && !analysis["output"].is_string())
                    return "noise output must be a string voltage probe";
                const std::string output =
                    analysis.contains("output") && analysis["output"].is_string()
                        ? analysis["output"].get<std::string>() : "V(OUT)";
                if (!voltage_probe_known(output))
                    return "noise output '" + output + "' references an unknown node";
            }
        } else if (type == "step") {
            const std::string error = validate_step(analysis);
            if (!error.empty()) return error;
            if (study["analyses"].size() == 1)
                return "step analysis needs another analysis to run at each value";
        } else if (type == "tf") {
            if (!analysis.contains("source") || !analysis["source"].is_string())
                return "tf analysis needs a string source";
            const std::string source = analysis["source"].get<std::string>();
            bool source_found = false;
            for (const json& d : circuit["devices"]) {
                const std::string kind = d["kind"].get<std::string>();
                source_found = source_found ||
                               (d["name"].get<std::string>() == source &&
                                (kind == "V" || kind == "I"));
            }
            if (!source_found) return "tf source '" + source + "' is not an independent V/I source";
            if (analysis.contains("output") && !analysis["output"].is_string())
                return "tf output must be a string voltage probe";
            const std::string output =
                analysis.contains("output") && analysis["output"].is_string()
                    ? analysis["output"].get<std::string>() : "V(OUT)";
            if (!voltage_probe_known(output))
                return "tf output '" + output + "' references an unknown node";
        } else if (type == "four") {
            double f0 = 0.0;
            if (!analysis_number(analysis, "f0", 0.0, f0) || f0 <= 0.0)
                return "four analysis needs a finite f0 greater than zero";
            double nharm = 9.0, periods = 1.0;
            if (!analysis_number(analysis, "nharm", 9.0, nharm) ||
                nharm < 1.0 || nharm > 64.0 || std::floor(nharm) != nharm)
                return "four nharm must be an integer in [1, 64]";
            if (analysis.contains("periods") &&
                (!analysis_number(analysis, "periods", 1.0, periods) ||
                 periods < 1.0 || periods > 1'000'000.0 || std::floor(periods) != periods))
                return "four periods must be a positive integer";
            if (analysis.contains("probe") &&
                (!analysis["probe"].is_string() ||
                 !voltage_probe_known(analysis["probe"].get<std::string>())))
                return "four analysis probe must reference a known voltage";
            requests_source_excitation = true;
        } else if (type == "mc") {
            double runs = 0.0;
            if (!analysis_number(analysis, "runs", 100.0, runs) ||
                runs < 1.0 || runs > 100000.0 || std::floor(runs) != runs)
                return "mc runs must be an integer in [1, 100000]";
            if (!valid_seed(analysis))
                return "mc seed must be a non-negative integer";
            if (analysis.contains("probe") &&
                (!analysis["probe"].is_string() ||
                 trim(analysis["probe"].get<std::string>()).empty()))
                return "mc probe must be a non-empty string";
            if (analysis.contains("tol")) {
                const json& tol = analysis["tol"];
                if (tol.is_number()) {
                    if (tol.get<double>() < 0.0) return "mc tolerance must be non-negative";
                } else if (tol.is_object()) {
                    for (auto it = tol.begin(); it != tol.end(); ++it)
                        if (!it.value().is_number() || it.value().get<double>() < 0.0)
                            return "mc tolerances must be non-negative numbers";
                } else {
                    return "mc tolerance must be a number or object";
                }
            }
            if (analysis.contains("analysis") && !analysis["analysis"].is_object())
                return "mc inner analysis must be an object";
            const json inner = analysis.contains("analysis")
                                   ? analysis["analysis"] : json{{"type", "op"}};
            const std::string inner_type =
                inner.contains("type") && inner["type"].is_string()
                    ? lower(inner["type"].get<std::string>()) : std::string();
            if (inner_type == "mc" || inner_type == "temp" || inner_type == "step")
                return "mc inner analysis cannot be mc, temp, or step";
            json nested_probes =
                study.contains("probes") ? study["probes"] : json::array();
            if (analysis.contains("probe") && analysis["probe"].is_string()) {
                bool found = false;
                for (const json& probe : nested_probes)
                    found = found || probe == analysis["probe"];
                if (!found) nested_probes.push_back(analysis["probe"]);
            }
            json nested_study = {
                {"analyses", json::array({inner})},
                {"probes", nested_probes},
            };
            if (study.contains("options")) nested_study["options"] = study["options"];
            const std::string nested_error = validate_spice_inputs(circuit, nested_study);
            if (!nested_error.empty()) return "mc inner analysis: " + nested_error;
        } else if (type == "temp") {
            if (analysis.contains("values")) {
                if (!analysis["values"].is_array() || analysis["values"].empty())
                    return "temp values must be a non-empty array";
                if (analysis["values"].size() > 1'000'001)
                    return "temp sweep exceeds 1000001 points";
                for (const json& value : analysis["values"])
                    if (!value.is_number() || value.get<double>() <= -273.15)
                        return "every temperature must exceed absolute zero";
            } else {
                double start = 27.0, stop = 27.0, step = 0.0;
                if (!analysis_number(analysis, "start", 27.0, start) ||
                    !analysis_number(analysis, "stop", 27.0, stop) ||
                    !analysis_number(analysis, "step", 0.0, step) ||
                    start <= -273.15 || stop <= -273.15 ||
                    (start != stop && (step == 0.0 || (stop - start) * step < 0.0)))
                    return "temp sweep needs valid temperatures and a step toward stop";
                if (start != stop) {
                    const double count = std::floor(std::abs((stop - start) / step)) + 1.0;
                    if (count > 1'000'001.0) return "temp sweep exceeds 1000001 points";
                }
            }
            if (analysis.contains("analysis") && !analysis["analysis"].is_object())
                return "temp inner analysis must be an object";
            const json inner = analysis.contains("analysis")
                                   ? analysis["analysis"] : json{{"type", "op"}};
            const std::string inner_type =
                inner.contains("type") && inner["type"].is_string()
                    ? lower(inner["type"].get<std::string>()) : std::string();
            if (inner_type == "mc" || inner_type == "temp" || inner_type == "step")
                return "temp inner analysis cannot be mc, temp, or step";
            json nested_study = {
                {"analyses", json::array({inner})},
                {"probes", study.contains("probes") ? study["probes"] : json::array()},
            };
            if (study.contains("options")) nested_study["options"] = study["options"];
            const std::string nested_error = validate_spice_inputs(circuit, nested_study);
            if (!nested_error.empty()) return "temp inner analysis: " + nested_error;
        } else if (type != "op") {
            return "unsupported analysis type '" + type + "'";
        } else {
            requests_source_excitation = true;
        }
    }
    if (requests_ac && !has_ac_excitation)
        return "ac analysis needs a non-zero AC magnitude on an independent source";
    if (requests_source_excitation && !has_source_or_initial_excitation &&
        !has_sweep_excitation && !(requests_ac && has_ac_excitation))
        return "analysis needs a non-zero independent source or reactive initial condition";
    return "";
}

}  // namespace

template <bool Cancellable>
json spice_simulate_impl(const json& circuit, const json& study,
                         const SimCancelToken& cancel_token) {
    auto cancelled_without_result = [] {
        return json{{"ok", false},
                    {"cancelled", true},
                    {"error", "simulation cancelled"},
                    {"message", "SPICE simulation cancelled"},
                    {"log", json::array({"simulation cancelled"})},
                    {"convergence", json::object()},
                    {"cache_hit", false},
                    {"cache_reason", "cancelled"},
                    {"input_hash", nullptr}};
    };
    if constexpr (Cancellable) {
        if (cancel_token->load(std::memory_order_relaxed))
            return cancelled_without_result();
    }
    std::string setup_error;
    try {
        setup_error = validate_spice_inputs(circuit, study);
    } catch (const std::exception& exc) {
        setup_error = std::string("invalid input: ") + exc.what();
    }
    if (!setup_error.empty()) {
        return json{{"log", json::array({"setup: " + setup_error})},
                    {"convergence", json{{"setup", false}}},
                    {"error", setup_error},
                    {"cache_hit", false},
                    {"cache_reason", "invalid_input"},
                    {"input_hash", nullptr}};
    }
    // Salt the cache key whenever numerical semantics change. This prevents a
    // sidecar produced by an older solver from being returned as fresh success.
    json cache_study = study;
    cache_study["_solver_revision"] = 5;
    const std::string input_hash = chudware::sim::cache::hash_spice(circuit, cache_study);
    if constexpr (Cancellable) {
        if (cancel_token->load(std::memory_order_relaxed)) {
            json out = cancelled_without_result();
            out["input_hash"] = input_hash;
            return out;
        }
    }
    {
        auto hit = chudware::sim::cache::lookup(chudware::sim::cache::Kind::Spice, input_hash);
        if (hit.hit) {
            json out = hit.result;
            out["cache_hit"] = true;
            out["cache_reason"] = "hit";
            out["input_hash"] = input_hash;
            if constexpr (Cancellable) {
                if (cancel_token->load(std::memory_order_relaxed)) {
                    json cancelled = cancelled_without_result();
                    cancelled["input_hash"] = input_hash;
                    return cancelled;
                }
            }
            return out;
        }
    }
    auto finish = [&](json result) -> json {
        // Never publish NaN/Inf as a successful numeric field. Analysis-specific
        // failure paths use null; this is the last-resort guard for arithmetic overflow.
        if (scrub_nonfinite_json(result)) {
            result["convergence"]["finite"] = false;
            result["log"].push_back("result: non-finite values replaced with null");
        }
        // Strip transient cache tags before storing so stored payload is clean.
        result.erase("cache_hit");
        result.erase("cache_reason");
        result.erase("input_hash");
        chudware::sim::cache::store(chudware::sim::cache::Kind::Spice, input_hash, result);
        result["cache_hit"] = false;
        result["cache_reason"] = "miss";
        result["input_hash"] = input_hash;
        return result;
    };
    json result = {{"log", json::array()}, {"convergence", json::object()}};
    auto log = [&](const std::string& m) { result["log"].push_back(m); };
    bool was_cancelled = false;
    auto cancellation_requested = [&]() noexcept {
        if constexpr (Cancellable) {
            if (cancel_token->load(std::memory_order_relaxed)) {
                was_cancelled = true;
                return true;
            }
        }
        return false;
    };
    auto cancelled_result = [&]() -> json {
        result["ok"] = false;
        result["cancelled"] = true;
        result["error"] = "simulation cancelled";
        result["message"] = "SPICE simulation cancelled";
        result["log"].push_back("simulation cancelled; partial results retained");
        result["cache_hit"] = false;
        result["cache_reason"] = "cancelled";
        result["input_hash"] = input_hash;
        return std::move(result);
    };

    static const json empty_arr = json::array();
    static const json empty_obj = json::object();
    const json& devices = circuit.contains("devices") && circuit["devices"].is_array()
                              ? circuit["devices"] : empty_arr;
    const json& models = circuit.contains("models") && circuit["models"].is_object()
                             ? circuit["models"] : empty_obj;
    const json& options = study.contains("options") && study["options"].is_object()
                              ? study["options"] : empty_obj;
    const double gmin = as_num(options.value("gmin", json(1e-12)), 1e-12);

    // node index (ground -> -1; others -> 0..n-1 in first-seen order).
    std::vector<std::string> raw;
    auto add_raw = [&](const std::string& nm) {
        if (std::find(raw.begin(), raw.end(), nm) == raw.end()) raw.push_back(nm);
    };
    if (circuit.contains("nodes") && circuit["nodes"].is_array())
        for (const auto& nm : circuit["nodes"]) add_raw(nm.get<std::string>());
    for (const json& d : devices)
        if (d.contains("nodes") && d["nodes"].is_array())
            for (const auto& nm : d["nodes"]) add_raw(nm.get<std::string>());
    if (std::find(raw.begin(), raw.end(), "0") == raw.end()) raw.insert(raw.begin(), "0");

    for (const json& d : devices) {
        const std::set<std::string>& used = used_model_params(d.value("kind", std::string()));
        if (used.empty()) continue;
        const std::string card = device_model_name(d);
        for (const json* params : {&params_of(d), models.contains(card) ? &models[card] : &empty_obj})
            for (const auto& [key, value] : params->items())
                if (value.is_number() && upper(key) != "IC" &&
                    (!used.count(upper(key)) ||
                     (upper(key) == "LEVEL" && value.get<double>() != 1.0)))
                    result["ignored_params"].push_back(d.value("name", std::string()) + "." + key);
    }
    if (result.contains("ignored_params"))
        log("model parameters this solver does not use: " + result["ignored_params"].dump() +
            " (the ngspice backend does)");

    Setup s{{}, 0, 0, {}, devices, models, gmin};
    int idx = 0;
    for (const std::string& nm : raw) s.node_index[nm] = is_ground(nm) ? -1 : idx++;
    for (const char* a : {"0", "gnd", "GND"}) s.node_index.emplace(a, -1);
    s.n_nodes = idx;
    int dim = idx;
    for (const json& d : devices) {
        std::string kind = d.value("kind", std::string());
        if (kind == "V" || kind == "L" || kind == "E" || kind == "H" || kind == "OPAMP")
            s.branch_of[d.value("name", std::string())] = dim++;
        else if (kind == "B" && b_src_type(d) == "V")  // behavioral voltage source owns a branch
            s.branch_of[d.value("name", std::string())] = dim++;
        else if (kind == "T") {  // lossless line owns TWO branch currents (one per port)
            const std::string nm = d.value("name", std::string());
            s.branch_of[nm] = dim++;          // port-A branch row  (branch_rows[0])
            s.branch_of[nm + "#1"] = dim++;    // port-B branch row  (branch_rows[1])
        }
    }
    s.dim = dim;

    // Temperature: options.temp overrides circuit params.TEMP/temp (devices.py::_Sim).
    {
        const json& cparams = circuit.contains("params") && circuit["params"].is_object()
                                  ? circuit["params"] : empty_obj;
        double t = 27.0;
        if (cparams.contains("temp") && cparams["temp"].is_number()) t = cparams["temp"].get<double>();
        if (cparams.contains("TEMP") && cparams["TEMP"].is_number()) t = cparams["TEMP"].get<double>();
        if (options.contains("temp") && options["temp"].is_number()) t = options["temp"].get<double>();
        s.temp_c = t;
    }
    s.reltol = as_num(options.value("reltol", json(1e-3)), 1e-3);
    s.vntol = as_num(options.value("vntol", json(1e-6)), 1e-6);
    s.maxiter = (int)as_num(options.value("maxiter", json(100)), 100);

    // Behavioral (B) expression parse cache (parsed once per device, like devices.py). A B with a
    // malformed expression is treated as unbuildable (error surfaced via the DC stamp path).
    std::map<std::string, std::shared_ptr<SafeExpr>> b_expr;
    std::string b_build_err;
    for (const json& d : devices) {
        if (d.value("kind", std::string()) != "B") continue;
        std::string name = d.value("name", std::string());
        std::string expr = params_of(d).value("expr", std::string());
        if (expr.empty()) { b_build_err = name + ": behavioral source needs V=/I= expression"; continue; }
        auto sx = std::make_shared<SafeExpr>(expr);
        if (!sx->ok) { b_build_err = name + ": " + sx->err; continue; }
        b_expr[name] = sx;
    }

    bool has_nonlinear = false;
    for (const json& d : devices) {
        std::string kind = d.value("kind", std::string());
        if (kind_is_nonlinear(kind) || kind == "B") has_nonlinear = true;
    }

    // Mutual-inductance couplings from K cards (devices.py::KCoupling.link). Each K names two
    // inductors + a coefficient k; M = k*sqrt(L1*L2) registered on BOTH inductors so each
    // inductor's branch equation gains the M*di_other/dt cross term.
    std::map<std::string, double> inductor_L;
    for (const json& d : devices)
        if (d.value("kind", std::string()) == "L")
            inductor_L[d.value("name", std::string())] = dev_value(d, 0.0);
    std::map<std::string, std::vector<std::pair<std::string, double>>> couplings;
    for (const json& d : devices) {
        if (d.value("kind", std::string()) != "K") continue;
        const json& p = params_of(d);
        if (!p.contains("inductors") || !p["inductors"].is_array() || p["inductors"].size() < 2)
            continue;
        std::string n1 = p["inductors"][0].get<std::string>();
        std::string n2 = p["inductors"][1].get<std::string>();
        auto i1 = inductor_L.find(n1), i2 = inductor_L.find(n2);
        if (i1 == inductor_L.end() || i2 == inductor_L.end() || n1 == n2) continue;
        double k = dev_value(d, std::numeric_limits<double>::quiet_NaN());
        if (std::isnan(k)) k = as_num(p.value("k", p.value("K", json(1.0))), 1.0);
        k = std::max(-1.0, std::min(1.0, k));
        double m = k * std::sqrt(std::max(i1->second, 0.0) * std::max(i2->second, 0.0));
        // Avoid double-registering the same neighbour (duplicate K cards) — last write wins.
        auto upsert = [&](const std::string& a, const std::string& b, double mm) {
            auto& vec = couplings[a];
            for (auto& pr : vec)
                if (pr.first == b) { pr.second = mm; return; }
            vec.push_back({b, mm});
        };
        upsert(n1, n2, m);
        upsert(n2, n1, m);
    }
    auto couplings_of = [&](const std::string& name)
        -> const std::vector<std::pair<std::string, double>>& {
        static const std::vector<std::pair<std::string, double>> empty;
        auto it = couplings.find(name);
        return it == couplings.end() ? empty : it->second;
    };

    // Per-diode Newton state and branch-current companions.
    DiodeStamps diodes;

    auto N_of = [&](const json& d, int k) {
        const json& nodes = d["nodes"];
        return (k < (int)nodes.size()) ? s.n(nodes[k].get<std::string>()) : -1;
    };

    // Stamp the full DC system about working point x (gmin floor + linear + nonlinear).
    // `gmin_floor` is the node-to-ground conductance for this solve (ramped by gmin stepping);
    // the devices keep their own option-gmin floors. Returns an error string for an unported
    // device kind, "" on success.
    auto stamp_all_dc = [&](Mna& mna, const std::vector<double>& x,
                            const std::map<std::string, double>& src_scale,
                            const std::map<std::string, double>& src_override,
                            double gmin_floor) -> std::string {
        mna.reset();
        if (gmin_floor > 0)
            for (int i = 0; i < s.n_nodes; ++i) mna.G(i, i, gmin_floor);
        for (const json& d : devices) {
            if (cancellation_requested()) return "simulation cancelled";
            std::string kind = d.value("kind", std::string());
            if (kind == "C") continue;  // open at DC
            if (kind == "K") continue;  // relational coupling — stamps nothing itself
            if (kind == "T") {          // lossless line: ideal DC pass-through — TLine.stamp_dc
                std::string name = d.value("name", std::string());
                int ap = N_of(d, 0), an = N_of(d, 1), bp = N_of(d, 2), bn = N_of(d, 3);
                int bra = s.branch_of.at(name), brb = s.branch_of.at(name + "#1");
                mna.G(ap, bra, 1.0); mna.G(an, bra, -1.0);
                mna.G(bp, brb, 1.0); mna.G(bn, brb, -1.0);
                // Row a: V(a) - V(b) = 0
                mna.G(bra, ap, 1.0); mna.G(bra, an, -1.0);
                mna.G(bra, bp, -1.0); mna.G(bra, bn, 1.0);
                // Row b: i_a + i_b = 0
                mna.G(brb, bra, 1.0); mna.G(brb, brb, 1.0);
                continue;
            }
            if (kind == "L") {          // ideal short
                int a = N_of(d, 0), b = N_of(d, 1), br = s.branch_of.at(d.value("name", std::string()));
                mna.G(a, br, 1.0); mna.G(b, br, -1.0); mna.G(br, a, 1.0); mna.G(br, b, -1.0);
            } else if (kind == "R" || kind == "V" || kind == "I" || kind == "E" || kind == "G" ||
                       kind == "F" || kind == "H" || kind == "OPAMP") {
                stamp_linear(s, mna, d, 0.0, src_scale, src_override);
            } else if (kind_is_nonlinear(kind)) {
                stamp_nonlinear_dc(s, mna, d, x, diodes);
            } else if (kind == "B") {
                std::string name = d.value("name", std::string());
                auto it = b_expr.find(name);
                if (it == b_expr.end()) return b_build_err.empty() ? (name + ": behavioral build failed") : b_build_err;
                stamp_behavioral(s, mna, d, x, 0.0, *it->second, b_src_type(d));
            } else {
                return "device kind '" + kind + "' not yet ported to the C++ DC core";
            }
        }
        return "";
    };

    // Damped Newton DC solve at a given gmin floor + source scale (circuit.py::_newton_dc).
    auto newton_dc = [&](Mna& mna, const std::vector<double>& x0,
                         double gmin_floor, const std::map<std::string, double>& src_scale,
                         const std::map<std::string, double>& src_override,
                         std::vector<double>& out, std::string& err) -> bool {
        std::vector<double> x = x0;
        for (int it = 1; it <= s.maxiter; ++it) {
            if (cancellation_requested()) {
                err = "simulation cancelled";
                out = x;
                return false;
            }
            err = stamp_all_dc(mna, x, src_scale, src_override, gmin_floor);
            if (!err.empty()) return false;
            std::vector<double> xnew;
            if (!solve_dense(mna, xnew)) { err = "matrix singular"; return false; }
            if (!has_nonlinear) { out = xnew; err.clear(); return true; }
            // Damping: limit per-iteration node-voltage swing.
            double maxabs = 0.0;
            for (int i = 0; i < (int)xnew.size(); ++i) maxabs = std::max(maxabs, std::abs(xnew[i] - x[i]));
            if (maxabs > 1.0 && it < s.maxiter) {
                double scale = std::max(1.0 / maxabs, 0.1);
                for (int i = 0; i < (int)xnew.size(); ++i) xnew[i] = x[i] + (xnew[i] - x[i]) * scale;
            }
            // Convergence: vntol + reltol on each node voltage.
            bool conv = true;
            for (int i = 0; i < (int)xnew.size(); ++i) {
                double dv = std::abs(xnew[i] - x[i]);
                double tol = s.vntol + s.reltol * std::max(std::abs(xnew[i]), std::abs(x[i]));
                if (dv > tol) { conv = false; break; }
            }
            if (conv && diodes_settled(diodes)) { out = xnew; err.clear(); return true; }
            x = xnew;
        }
        out = x;
        err = "newton did not converge";
        return false;
    };

    // DC operating point with gmin- then source-stepping fallback (circuit.py::solve_dc_op).
    // `x_guess` warm-starts the direct attempt (sweep continuation); `src_override` forces DC
    // values on swept sources (.dc). Empty args reproduce the plain operating-point solve.
    auto solve_dc_op_full = [&](std::vector<double>& out, const std::vector<double>& x_guess,
                                const std::map<std::string, double>& src_override) -> bool {
        Mna mna(dim);
        std::vector<double> x0 = (int)x_guess.size() == dim ? x_guess : std::vector<double>(dim, 0.0);
        std::map<std::string, double> base_scale;

        // 1. Direct attempt.
        std::string err;
        if (newton_dc(mna, x0, gmin, base_scale, src_override, out, err) && err.empty()) {
            log("op: converged");
            return true;
        }
        if (was_cancelled) return false;
        if (!has_nonlinear) { log("op: linear solve failed — " + err); return false; }

        // 2. gmin stepping: ramp the node-to-ground floor from 1e-2 down to the option gmin,
        // warm-starting each level from the previous solution (circuit.py::solve_dc_op).
        log("op: direct Newton failed (" + err + "); trying gmin stepping");
        double gstep = 1e-2;
        std::vector<double> x = x0;
        bool gok = false;
        while (gstep >= gmin / 10.0) {
            if (cancellation_requested()) return false;
            std::vector<double> xs;
            std::string e;
            if (newton_dc(mna, x, gstep, base_scale, src_override, xs, e) && e.empty()) {
                x = xs;
                if (gstep <= gmin) { gok = true; break; }
                gstep /= 10.0;
            } else {
                gstep *= 1.5;
                if (gstep > 1.0) break;
            }
            if (was_cancelled) return false;
        }
        if (gok) {
            std::vector<double> xs;
            std::string e;
            if (newton_dc(mna, x, gmin, base_scale, src_override, xs, e) && e.empty()) {
                log("op: gmin stepping converged");
                out = xs;
                return true;
            }
            if (was_cancelled) return false;
        }

        // 3. Source stepping.
        log("op: gmin stepping failed; trying source stepping");
        std::vector<std::string> src_names;
        for (const json& d : devices) {
            std::string kind = d.value("kind", std::string());
            if (kind == "V" || kind == "I") src_names.push_back(d.value("name", std::string()));
        }
        std::vector<double> steps = {0.0, 0.1, 0.25, 0.5, 0.75, 0.9, 1.0};
        std::vector<double> xss(dim, 0.0);
        bool all_ok = true;
        for (double alpha : steps) {
            if (cancellation_requested()) return false;
            std::map<std::string, double> scale;
            for (const std::string& nm : src_names) scale[nm] = alpha;
            std::vector<double> xs;
            std::string e;
            if (!newton_dc(mna, xss, gmin, scale, src_override, xs, e) || !e.empty()) { all_ok = false; break; }
            if (was_cancelled) return false;
            xss = xs;
        }
        if (all_ok) { log("op: source stepping converged"); out = xss; return true; }
        log("op: all DC convergence strategies failed");
        return false;
    };
    static const std::map<std::string, double> kNoOverride;
    auto solve_dc_op = [&](std::vector<double>& out) -> bool {
        return solve_dc_op_full(out, {}, kNoOverride);
    };

    using cd = std::complex<double>;
    // Reusable complex-MNA stamp (mirrors devices.py::stamp_ac). Builds A (and, when
    // `null_sources` is false, the independent-source RHS z) about DC working point `x_op` at
    // `omega`. Shared by the `ac`, `tf`, and `noise` analyses. With `null_sources=true` the matrix
    // alone is built (every independent V/I source nulled — a shorted V, an opened I), which is the
    // network .tf/.noise inject test currents into.
    auto stamp_ac_complex = [&](Eigen::MatrixXcd& A, Eigen::VectorXcd& z, double omega,
                                const std::vector<double>& x_op, bool null_sources) {
        A.setZero();
        z.setZero();
        auto G = [&](int i, int j, cd v) { if (i >= 0 && j >= 0) A(i, j) += v; };
        auto Iz = [&](int i, cd v) { if (i >= 0) z(i) += v; };
        auto N = [&](const json& d, int k) {
            const json& nodes = d["nodes"];
            return (k < (int)nodes.size()) ? s.n(nodes[k].get<std::string>()) : -1;
        };
        // No gmin floor: the Python AC/tf/noise stamping path (devices.py::stamp_ac) does not add
        // a node-to-ground gmin conductance — only the DC/transient real-MNA paths do. Matching
        // that here keeps the linear .tf/.ac results bit-tight to the oracle.
        for (const json& d : devices) {
            if (cancellation_requested()) return;
            std::string kind = d.value("kind", std::string());
            std::string name = d.value("name", std::string());
            int a0 = N(d, 0), b0 = N(d, 1);
            if (kind == "R") {
                cd g(1.0 / resistance(d), 0.0);
                G(a0, a0, g); G(b0, b0, g); G(a0, b0, -g); G(b0, a0, -g);
            } else if (kind == "C") {
                cd y(0.0, omega * dev_value(d, 0.0));
                G(a0, a0, y); G(b0, b0, y); G(a0, b0, -y); G(b0, a0, -y);
            } else if (kind == "L") {
                int br = s.branch_of.at(name);
                G(a0, br, 1.0); G(b0, br, -1.0); G(br, a0, 1.0); G(br, b0, -1.0);
                G(br, br, cd(0.0, -omega * dev_value(d, 0.0)));  // -jwL
                for (const auto& cp : couplings_of(name))  // -jwM I_other
                    G(br, s.branch_of.at(cp.first), cd(0.0, -omega * cp.second));
            } else if (kind == "V") {
                int br = s.branch_of.at(name);
                G(a0, br, 1.0); G(b0, br, -1.0); G(br, a0, 1.0); G(br, b0, -1.0);
                if (!null_sources) Iz(br, ac_phasor(d));
            } else if (kind == "I") {
                if (!null_sources) { cd ph = ac_phasor(d); Iz(a0, -ph); Iz(b0, ph); }
            } else if (kind == "E") {
                int op = N(d, 0), on = N(d, 1), cp = N(d, 2), cn = N(d, 3), br = s.branch_of.at(name);
                cd gain((d.contains("value") && d["value"].is_number())
                            ? d["value"].get<double>() : mp(d, s.models, "gain", 1.0), 0.0);
                G(op, br, 1.0); G(on, br, -1.0); G(br, op, 1.0); G(br, on, -1.0);
                G(br, cp, -gain); G(br, cn, gain);
            } else if (kind == "G") {
                int op = N(d, 0), on = N(d, 1), cp = N(d, 2), cn = N(d, 3);
                cd gm((d.contains("value") && d["value"].is_number())
                          ? d["value"].get<double>() : mp(d, s.models, "gain", 1.0), 0.0);
                G(op, cp, gm); G(op, cn, -gm); G(on, cp, -gm); G(on, cn, gm);
            } else if (kind == "F") {
                std::string ctrl = params_of(d).value(
                    "control", params_of(d).value("ctrl", device_model_name(d)));
                double gain = (d.contains("value") && d["value"].is_number())
                                  ? d["value"].get<double>() : mp(d, s.models, "gain", 1.0);
                int cbr = find_branch(s, ctrl);
                if (cbr >= 0) { G(a0, cbr, cd(gain, 0.0)); G(b0, cbr, cd(-gain, 0.0)); }
            } else if (kind == "H") {
                int br = s.branch_of.at(name);
                std::string ctrl = params_of(d).value(
                    "control", params_of(d).value("ctrl", device_model_name(d)));
                double r = (d.contains("value") && d["value"].is_number())
                               ? d["value"].get<double>() : mp(d, s.models, "gain", 1.0);
                G(a0, br, 1.0); G(b0, br, -1.0); G(br, a0, 1.0); G(br, b0, -1.0);
                int cbr = find_branch(s, ctrl);
                if (cbr >= 0) G(br, cbr, cd(-r, 0.0));
            } else if (kind == "OPAMP") {
                int ip = N(d, 0), inn = N(d, 1), out = N(d, 2);
                int ref = d["nodes"].size() > 3 ? N(d, 3) : -1;
                int br = s.branch_of.at(name);
                G(out, br, 1.0);
                if (ref >= 0) G(ref, br, -1.0);
                double gbw = mp(d, s.models, "gbw", 0.0), gain = mp(d, s.models, "gain", 0.0);
                if (gbw <= 0.0 && gain <= 0.0) {  // ideal nulling
                    G(br, ip, 1.0); G(br, inn, -1.0);
                } else {
                    double A0 = gain > 0 ? gain : (gbw > 0 ? gbw : 1e6);
                    cd Aw(A0, 0.0);
                    if (gbw > 0 && A0 > 0) {
                        double wp = 2.0 * kPi * gbw / A0;
                        Aw = cd(A0, 0.0) / (cd(1.0, 0.0) + cd(0.0, omega / wp));
                    }
                    G(br, out, 1.0);
                    if (ref >= 0) G(br, ref, -1.0);
                    G(br, ip, -Aw); G(br, inn, Aw);
                }
            } else if (kind == "T") {
                // Exact lossless two-port — TLine.stamp_ac. The AC model is a pure node-admittance
                // two-port; the DC/transient port-current branch rows are unused, so tie them off
                // with a 1.0 diagonal (avoid singular zero rows in the complex MNA).
                int ap = a0, an = b0, bp = N(d, 2), bn = N(d, 3);
                int bra = s.branch_of.at(name), brb = s.branch_of.at(name + "#1");
                G(bra, bra, cd(1.0, 0.0)); G(brb, brb, cd(1.0, 0.0));
                auto [z0, td] = tline_z0_td(d, s.models);
                cd gl(0.0, omega * td);  // gamma*l = j*omega*td (lossless)
                if (std::abs(gl) < 1e-15) gl = cd(1e-15, 0.0);
                cd y11 = cd(1.0, 0.0) / (cd(z0, 0.0) * std::tanh(gl));   // coth(gl)/Z0
                cd y12 = cd(-1.0, 0.0) / (cd(z0, 0.0) * std::sinh(gl));  // -csch(gl)/Z0
                G(ap, ap, y11); G(an, an, y11); G(ap, an, -y11); G(an, ap, -y11);
                G(bp, bp, y11); G(bn, bn, y11); G(bp, bn, -y11); G(bn, bp, -y11);
                G(ap, bp, y12); G(bp, ap, y12); G(an, bn, y12); G(bn, an, y12);
                G(ap, bn, -y12); G(bn, ap, -y12); G(an, bp, -y12); G(bp, an, -y12);
            } else if (kind == "B") {
                // Small-signal: keep the FD-Jacobian coupling about x_op, drop the DC offset.
                auto it = b_expr.find(name);
                if (it != b_expr.end()) {
                    const SafeExpr& sx = *it->second;
                    std::vector<int> rows = b_ctrl_rows(sx, s);
                    std::vector<double> xv = x_op;
                    std::map<int, double> partials;
                    for (int r : rows) {
                        double x0 = xv[r], h = 1e-6 * std::abs(x0) + 1e-9;
                        xv[r] = x0 + h; double fp = eval_b(sx, s, xv, 0.0);
                        xv[r] = x0 - h; double fm = eval_b(sx, s, xv, 0.0);
                        xv[r] = x0;
                        partials[r] = (fp - fm) / (2.0 * h);
                    }
                    if (b_src_type(d) == "V") {
                        int br = s.branch_of.at(name);
                        G(a0, br, 1.0); G(b0, br, -1.0); G(br, a0, 1.0); G(br, b0, -1.0);
                        for (const auto& kv : partials) G(br, kv.first, cd(-kv.second, 0.0));
                    } else {
                        for (const auto& kv : partials) {
                            G(a0, kv.first, cd(kv.second, 0.0));
                            G(b0, kv.first, cd(-kv.second, 0.0));
                        }
                    }
                }
            } else if (kind == "D" || kind == "Q") {
                // Small-signal conductance is the DC Jacobian at the converged
                // bias point. The RHS companion offset is intentionally omitted.
                Mna jac(dim);
                if (kind == "D") {
                    stamp_diode_dc(s, jac, d, x_op, diodes);
                } else {
                    stamp_bjt_dc(s, jac, d, x_op);
                }
                for (int row = 0; row < dim; ++row)
                    for (int col = 0; col < dim; ++col)
                        if (jac.A[row][col] != 0.0)
                            G(row, col, cd(jac.A[row][col], 0.0));
                for (const ChargeBranch& q : stored_charges(s, d, x_op)) {
                    if (kind == "D") diodes[name].cap = q.slope[0].c;
                    for (const auto& k : q.slope) {
                        const cd y(0.0, omega * k.c);
                        G(q.a, k.p, y); G(q.a, k.n, -y); G(q.b, k.p, -y); G(q.b, k.n, y);
                    }
                }
            } else if (kind == "M") {
                // Level-1 small-signal gm/gds + constant Cgs/Cgd/Cds (devices.py::Mosfet.stamp_ac).
                int dn, g, sn;
                double sign, id_, gm, gds, vgs, vds;
                mosfet_bias(s, d, x_op, dn, g, sn, sign, id_, gm, gds, vgs, vds);
                G(dn, dn, cd(gds, 0.0)); G(dn, sn, cd(-gds, 0.0));
                G(sn, dn, cd(-gds, 0.0)); G(sn, sn, cd(gds, 0.0));
                G(dn, g, cd(gm, 0.0)); G(dn, sn, cd(-gm, 0.0));
                G(sn, g, cd(-gm, 0.0)); G(sn, sn, cd(gm, 0.0));
                double cgs = 0.0, cgd = 0.0, cds = 0.0;
                mosfet_caps(s, d, cgs, cgd, cds);
                auto stamp_c = [&](int a, int b, double c) {
                    if (c <= 0.0) return;
                    cd y(0.0, omega * c);
                    G(a, a, y); G(b, b, y); G(a, b, -y); G(b, a, -y);
                };
                stamp_c(g, sn, cgs);
                stamp_c(g, dn, cgd);
                stamp_c(dn, sn, cds);
            } else if (kind == "S") {
                // Voltage-controlled switch linearized at DC op (devices.py::Switch.stamp_ac).
                if (d["nodes"].size() >= 4) {
                    int a = N(d, 0), b = N(d, 1), cp = N(d, 2), cn = N(d, 3);
                    double vc = xat(x_op, cp) - xat(x_op, cn);
                    double gsw = switch_g_of(s, d, vc);
                    cd gg(gsw, 0.0);
                    G(a, a, gg); G(b, b, gg); G(a, b, -gg); G(b, a, -gg);
                }
            }

        }
    };

    // Evaluate a probe on a complex solution vector (V(node)/V(a,b)/I(name)). Returns {value, got}.
    auto eval_probe_complex = [&](const std::vector<cd>& xc, const std::string& probe,
                                  double omega, bool& got) -> cd {
        auto cval = [&](int i) -> cd { return (i < 0 || i >= (int)xc.size()) ? cd(0, 0) : xc[i]; };
        std::string p = trim(probe);
        std::string up = upper(p);
        got = false;
        if (up.rfind("V(", 0) == 0 && !p.empty() && p.back() == ')') {
            std::string inner = p.substr(2, p.size() - 3);
            auto comma = inner.find(',');
            if (comma == std::string::npos) {
                int i = s.nodeRow(inner);
                if (i != -2) { got = true; return cval(i); }
                return cd(0, 0);
            }
            got = true;
            return cval(s.nodeRow(trim(inner.substr(0, comma)))) -
                   cval(s.nodeRow(trim(inner.substr(comma + 1))));
        }
        if (up.rfind("I(", 0) == 0 && !p.empty() && p.back() == ')') {
            const auto name = trim(p.substr(2, p.size() - 3));
            auto bit = s.branch_of.find(name);
            if (bit != s.branch_of.end()) { got = true; return cval(bit->second); }
            for (const json& d : s.devices) {
                if (d.value("name", std::string()) != name) continue;
                const auto kind = d.value("kind", std::string());
                cd y;
                if (kind == "D") {
                    const auto stamp = diodes.find(name);
                    if (stamp == diodes.end()) break;
                    y = cd(stamp->second.g, omega * stamp->second.cap);
                } else if (kind == "R") {
                    y = 1.0 / resistance(d);
                } else break;
                got = true;
                return y * (cval(N_of(d, 0)) - cval(N_of(d, 1)));
            }
            return cd(0, 0);
        }
        int i = s.nodeRow(p);
        if (i != -2) { got = true; return cval(i); }
        return cd(0, 0);
    };

    const json& analyses = study.contains("analyses") && study["analyses"].is_array()
                               ? study["analyses"] : empty_arr;
    const json& probes = study.contains("probes") && study["probes"].is_array()
                             ? study["probes"] : empty_arr;

    // ---- .step / mc / temp: re-run the inner analyses on a modified circuit, once per value.
    // These mirror circuit.py::simulate's top-level routing: a `step` spec wraps the remaining
    // analyses; `mc`/`temp` entries are additive. Each re-invokes spice_simulate on a modified
    // circuit JSON (matching the oracle's deep-copy-and-resimulate semantics exactly).
    // Resolve the swept values from a step spec (circuit.py::_step_values).
    auto step_values = [&](const json& spec) -> std::vector<double> {
        std::vector<double> out;
        if (spec.contains("values") && spec["values"].is_array()) {
            std::size_t i = 0;
            for (const auto& v : spec["values"]) {
                if ((i++ & 1023u) == 0u && cancellation_requested()) break;
                out.push_back(v.get<double>());
            }
            return out;
        }
        double start = as_num(spec.value("start", json(0.0)), 0.0);
        double stop = as_num(spec.value("stop", json(0.0)), 0.0);
        double step = as_num(spec.value("step", json(0.0)), 0.0);
        out.push_back(start);
        if (start == stop) return out;
        for (double value = start + step;
             (step > 0.0 ? value <= stop : value >= stop) && out.size() <= 1'000'000;
             value = start + step * static_cast<double>(out.size())) {
            if ((out.size() & 1023u) == 0u && cancellation_requested()) break;
            out.push_back(value);
        }
        return out;
    };
    // Apply a stepped parameter to a circuit JSON in place (circuit.py::_apply_step_param).
    auto apply_step_param = [](json& circ, const std::string& param, double value) {
        bool hit = false;
        if (circ.contains("devices") && circ["devices"].is_array())
            for (json& d : circ["devices"])
                if (d.value("name", std::string()) == param) { d["value"] = value; hit = true; }
        if (hit) return;
        json& params = circ["params"];
        if (!params.is_object()) params = json::object();
        for (const std::string& key : {param, upper(param), lower(param)})
            if (params.contains(key)) { params[key] = value; return; }
        params[param] = value;
    };

    // Detect a step spec (top-level study["step"] OR an analysis entry {"type":"step"}).
    json step_spec = nullptr;
    json inner_analyses = analyses;
    if (study.contains("step") && study["step"].is_object()) {
        step_spec = study["step"];
    } else {
        json filtered = json::array();
        for (const json& a : analyses) {
            if (step_spec.is_null() &&
                lower(a.value("type", std::string())) == "step") step_spec = a;
            else if (lower(a.value("type", std::string())) != "step") filtered.push_back(a);
        }
        if (!step_spec.is_null()) inner_analyses = filtered;
    }

    if (!step_spec.is_null()) {
        std::string param = step_spec.value("param", std::string());
        std::vector<double> values = step_values(step_spec);
        json runs = json::array();
        bool all_ok = true;
        log("step: sweeping '" + param + "' over " + std::to_string(values.size()) + " values");
        for (double v : values) {
            if (cancellation_requested()) break;
            json c = circuit;
            apply_step_param(c, param, v);
            json sub_study = {{"analyses", inner_analyses}, {"probes", probes}};
            if (study.contains("options")) sub_study["options"] = study["options"];
            json sub = spice_simulate_impl<Cancellable>(c, sub_study, cancel_token);
            json run = {{"value", v}, {"convergence", sub.value("convergence", json::object())},
                        {"log", sub.value("log", json::array())}};
            for (const char* k : {"op", "dc", "tran", "ac", "tf", "four", "noise"})
                if (sub.contains(k)) run[k] = sub[k];
            for (auto& kv : run["convergence"].items())
                if (!kv.value().get<bool>()) all_ok = false;
            runs.push_back(run);
            if (cancellation_requested()) break;
        }
        result["step"] = {{"param", param}, {"values", values}, {"runs", runs}};
        result["convergence"]["step"] = !was_cancelled && all_ok;
        if (was_cancelled) return cancelled_result();
        return finish(std::move(result));
    }

    // mc / temp additive entries.
    json mc_spec = nullptr, temp_spec = nullptr;
    for (const json& a : inner_analyses) {
        std::string t = lower(a.value("type", std::string()));
        if (mc_spec.is_null() && t == "mc") mc_spec = a;
        if (temp_spec.is_null() && t == "temp") temp_spec = a;
    }

    if (!temp_spec.is_null()) {
        // Temperature sweep (analysis_ext.py::run_temp_sweep): rebuild + re-run per TEMP value.
        std::vector<double> temps;
        if (temp_spec.contains("values") && temp_spec["values"].is_array()) {
            std::size_t i = 0;
            for (const auto& v : temp_spec["values"]) {
                if ((i++ & 1023u) == 0u && cancellation_requested()) break;
                temps.push_back(v.get<double>());
            }
        } else {
            double start = as_num(temp_spec.value("start", json(27.0)), 27.0);
            double stop = as_num(temp_spec.value("stop", json(27.0)), 27.0);
            double step = as_num(temp_spec.value("step", json(0.0)), 0.0);
            temps = {start};
            if (start != stop) {
                for (double value = start + step;
                     (step > 0.0 ? value <= stop : value >= stop) &&
                     temps.size() <= 1'000'000;
                     value = start + step * static_cast<double>(temps.size())) {
                    if ((temps.size() & 1023u) == 0u && cancellation_requested()) break;
                    temps.push_back(value);
                }
            }
        }
        json inner = temp_spec.contains("analysis") && temp_spec["analysis"].is_object()
                         ? temp_spec["analysis"] : json{{"type", "op"}};
        json points = json::array();
        bool temp_ok = !temps.empty();
        std::vector<double> completed_temps;
        for (double tc : temps) {
            if (cancellation_requested()) break;
            json c = circuit;
            if (!c["params"].is_object()) c["params"] = json::object();
            c["params"]["TEMP"] = tc;
            json opt = study.contains("options") && study["options"].is_object()
                           ? study["options"] : json::object();
            opt["temp"] = tc;
            json sub_study = {{"analyses", json::array({inner})}, {"probes", probes},
                             {"options", opt}};
            json res = spice_simulate_impl<Cancellable>(c, sub_study, cancel_token);
            json entry = {{"temp", tc}};
            for (const char* k : {"op", "dc", "tran", "ac", "convergence"})
                if (res.contains(k)) entry[k] = res[k];
            const json convergence_map =
                res.value("convergence", json::object());
            for (const auto& convergence : convergence_map.items())
                if (!convergence.value().is_boolean() || !convergence.value().get<bool>())
                    temp_ok = false;
            points.push_back(entry);
            completed_temps.push_back(tc);
            if (cancellation_requested()) break;
        }
        log("temp: swept " + std::to_string(completed_temps.size()) + " points");
        result["temp"] = {{"values", completed_temps}, {"points", points}};
        result["convergence"]["temp"] = !was_cancelled && temp_ok;
        if (was_cancelled) return cancelled_result();
        // Run any remaining (non-temp) analyses on the nominal circuit too.
        json rest = json::array();
        for (const json& a : inner_analyses)
            if (lower(a.value("type", std::string())) != "temp") rest.push_back(a);
        if (!rest.empty()) {
            json sub_study = {{"analyses", rest}, {"probes", probes}};
            if (study.contains("options")) sub_study["options"] = study["options"];
            json sub =
                spice_simulate_impl<Cancellable>(circuit, sub_study, cancel_token);
            for (const char* k : {"op", "dc", "tran", "ac", "tf", "four", "noise"})
                if (sub.contains(k)) result[k] = sub[k];
            const json convergence_map =
                sub.value("convergence", json::object());
            for (const auto& kv : convergence_map.items())
                result["convergence"][kv.key()] = kv.value();
            if (cancellation_requested()) return cancelled_result();
        }
        return finish(std::move(result));
    }

    if (!mc_spec.is_null()) {
        // Monte-Carlo tolerance (analysis_ext.py::run_monte_carlo). Each run deep-copies the
        // circuit, perturbs every eligible device value by value*(1 + tol_kind * z) with one
        // numpy standard_normal() draw per eligible device per run (device-order draw stream),
        // runs the inner analysis, and collects the probe scalar. The numpy RNG is replicated
        // bit-exactly (core/sim/numpy_rng.{h,cpp}) so the draws — hence the whole study —
        // match default_rng(seed).
        const json& an = mc_spec;
        int runs = (int)as_num(an.value("runs", json(100)), 100);
        runs = std::max(1, std::min(runs, 100000));
        json inner = an.contains("analysis") && an["analysis"].is_object()
                         ? an["analysis"] : json{{"type", "op"}};
        std::string probe;
        if (an.contains("probe") && an["probe"].is_string()) probe = an["probe"].get<std::string>();
        else if (!probes.empty() && probes[0].is_string()) probe = probes[0].get<std::string>();

        // tol: float -> {R,C,L: that float}; dict -> per-kind float; else the default tol.
        std::map<std::string, double> tol;
        const json& tol_spec = an.contains("tol") ? an["tol"] : json(nullptr);
        if (tol_spec.is_number()) {
            double t = tol_spec.get<double>();
            tol = {{"R", t}, {"C", t}, {"L", t}};
        } else if (tol_spec.is_object()) {
            for (auto& kv : tol_spec.items()) tol[kv.key()] = as_num(kv.value(), 0.0);
        } else {
            tol = {{"R", 0.01}, {"C", 0.05}, {"L", 0.05}, {"V", 0.0}, {"I", 0.0}};
        }

        auto read_seed = [](const json& value) -> std::uint64_t {
            return value.is_number_unsigned()
                       ? value.get<std::uint64_t>()
                       : static_cast<std::uint64_t>(value.get<std::int64_t>());
        };
        std::uint64_t seed_default = 12345;
        if (options.contains("seed")) seed_default = read_seed(options["seed"]);
        if (study.contains("seed")) seed_default = read_seed(study["seed"]);
        const std::uint64_t seed =
            an.contains("seed") ? read_seed(an["seed"]) : seed_default;

        if (probe.empty()) {
            log("mc: no probe specified and none default");
            result["mc"] = {{"values", json::array()}, {"mean", nullptr},
                            {"std", nullptr}, {"min", nullptr},
                            {"max", nullptr}, {"runs", 0}};
            result["convergence"]["mc"] = false;
            return finish(std::move(result));
        }

        // Extract the key scalar for `probe` from a single inner result, priority
        // op -> tran final -> ac peak -> dc final (analysis_ext.py::_scalar_from_result).
        // Payloads may contain partial diagnostics (notably tran's t=0 sample), so a
        // finite value is usable only when that analysis' authoritative flag is true.
        auto scalar_from_result = [&](const json& res) -> std::pair<double, bool> {
            auto converged = [&](const char* analysis) {
                if (!res.contains("convergence") || !res["convergence"].is_object())
                    return false;
                const json& state = res["convergence"];
                return state.contains(analysis) && state[analysis].is_boolean() &&
                       state[analysis].get<bool>();
            };
            if (converged("op") && res.contains("op") && res["op"].is_object() &&
                res["op"].contains(probe)) {
                const json& v = res["op"][probe];
                if (v.is_number()) { double d = v.get<double>();
                    if (std::isfinite(d)) return {d, true}; }
            }
            if (converged("tran") && res.contains("tran") && res["tran"].is_object()) {
                const json& tr = res["tran"].value("traces", json::object());
                if (tr.contains(probe) && tr[probe].is_array() && !tr[probe].empty()) {
                    const json& v = tr[probe].back();
                    if (v.is_number()) { double d = v.get<double>();
                        if (std::isfinite(d)) return {d, true}; }
                }
            }
            if (converged("ac") && res.contains("ac") && res["ac"].is_object()) {
                const json& mag = res["ac"].value("mag", json::object());
                if (mag.contains(probe) && mag[probe].is_array() && !mag[probe].empty()) {
                    double best = -std::numeric_limits<double>::infinity();
                    bool any = false;
                    for (const json& m : mag[probe])
                        if (m.is_number()) { double d = m.get<double>();
                            if (std::isfinite(d)) { best = std::max(best, d); any = true; } }
                    if (any) return {best, true};
                }
            }
            if (converged("dc") && res.contains("dc") && res["dc"].is_object()) {
                const json& tr = res["dc"].value("traces", json::object());
                if (tr.contains(probe) && tr[probe].is_array() && !tr[probe].empty()) {
                    double last = 0.0; bool any = false;
                    for (const json& v : tr[probe])
                        if (v.is_number()) { double d = v.get<double>();
                            if (std::isfinite(d)) { last = d; any = true; } }
                    if (any) return {last, true};
                }
            }
            return {0.0, false};
        };

        NumpyGenerator rng(seed);
        std::vector<double> values;
        int n_ok = 0;
        int attempted_runs = 0;
        int failure_diagnostics = 0;
        constexpr int kMaxFailureDiagnostics = 8;
        json inner_probes = json::array({probe});
        for (int run = 0; run < runs; ++run) {
            if (cancellation_requested()) break;
            ++attempted_runs;
            json c = circuit;
            if (c.contains("devices") && c["devices"].is_array()) {
                for (json& d : c["devices"]) {
                    std::string kind = d.value("kind", std::string());
                    auto it = tol.find(kind);
                    double t = (it == tol.end()) ? 0.0 : it->second;
                    if (t == 0.0) continue;            // tol[kind] falsy -> skip (no draw)
                    if (!d.contains("value")) continue;
                    const json& vj = d["value"];
                    if (vj.is_null()) continue;        // v is None -> skip (no draw)
                    double fv;
                    if (vj.is_number()) fv = vj.get<double>();
                    else if (vj.is_string()) {
                        try { fv = std::stod(vj.get<std::string>()); }
                        catch (...) { continue; }       // non-numeric -> skip (no draw)
                    } else continue;
                    double z = rng.standard_normal();
                    d["value"] = fv * (1.0 + t * z);
                }
            }
            json sub_study = {{"analyses", json::array({inner})}, {"probes", inner_probes}};
            if (study.contains("options")) sub_study["options"] = study["options"];
            json res = spice_simulate_impl<Cancellable>(c, sub_study, cancel_token);
            if (cancellation_requested()) break;
            auto [sc, got] = scalar_from_result(res);
            if (got && std::isfinite(sc)) {
                values.push_back(sc);
                ++n_ok;
            } else if (failure_diagnostics < kMaxFailureDiagnostics) {
                std::string detail = "inner analysis did not converge or produced no finite scalar";
                const json& sub_log = res.value("log", json::array());
                if (sub_log.is_array() && !sub_log.empty() && sub_log.back().is_string())
                    detail += ": " + sub_log.back().get<std::string>();
                log("mc: run " + std::to_string(run + 1) + " rejected: " + detail);
                ++failure_diagnostics;
            }
        }
        if (attempted_runs - n_ok > failure_diagnostics)
            log("mc: " + std::to_string(attempted_runs - n_ok - failure_diagnostics) +
                " additional failed-run diagnostics omitted");

        if (values.empty()) {
            log("mc: " + std::to_string(attempted_runs) +
                " attempted runs produced no converged finite samples for " + probe);
            result["mc"] = {{"values", json::array()}, {"mean", nullptr},
                            {"std", nullptr}, {"min", nullptr},
                            {"max", nullptr}, {"runs", 0}, {"requested_runs", runs},
                            {"attempted_runs", attempted_runs},
                            {"failed_runs", attempted_runs},
                            {"probe", probe}, {"seed", seed}};
            result["convergence"]["mc"] = false;
        } else {
            // numpy mean / std(ddof=1) / min / max.
            double sum = 0.0, vmin = values[0], vmax = values[0];
            std::size_t summary_i = 0;
            for (double v : values) {
                if ((summary_i++ & 1023u) == 0u && cancellation_requested()) break;
                sum += v;
                vmin = std::min(vmin, v);
                vmax = std::max(vmax, v);
            }
            double mean = sum / (double)values.size();
            double stddev = 0.0;
            if (values.size() > 1) {
                double ss = 0.0;
                summary_i = 0;
                for (double v : values) {
                    if ((summary_i++ & 1023u) == 0u && cancellation_requested()) break;
                    double d = v - mean;
                    ss += d * d;
                }
                stddev = std::sqrt(ss / (double)(values.size() - 1));  // ddof=1
            }
            json tol_out = json::object();
            for (auto& kv : tol) tol_out[kv.first] = kv.second;
            result["mc"] = {{"probe", probe}, {"seed", seed}, {"runs", n_ok},
                            {"requested_runs", runs}, {"attempted_runs", attempted_runs},
                            {"failed_runs", attempted_runs - n_ok}, {"values", values},
                            {"mean", mean}, {"std", stddev},
                            {"min", vmin}, {"max", vmax}, {"tol", tol_out}};
            result["convergence"]["mc"] = !was_cancelled && n_ok == runs;
        }
        if (was_cancelled) return cancelled_result();

        // Run any remaining (non-mc) analyses on the nominal circuit too.
        json rest = json::array();
        for (const json& a : inner_analyses)
            if (lower(a.value("type", std::string())) != "mc") rest.push_back(a);
        if (!rest.empty()) {
            json sub_study = {{"analyses", rest}, {"probes", probes}};
            if (study.contains("options")) sub_study["options"] = study["options"];
            json sub =
                spice_simulate_impl<Cancellable>(circuit, sub_study, cancel_token);
            for (const char* k : {"op", "dc", "tran", "ac", "tf", "four", "noise"})
                if (sub.contains(k)) result[k] = sub[k];
            const json convergence_map =
                sub.value("convergence", json::object());
            for (const auto& kv : convergence_map.items())
                result["convergence"][kv.key()] = kv.value();
            if (cancellation_requested()) return cancelled_result();
        }
        return finish(std::move(result));
    }

    for (const json& a : inner_analyses) {
        if (cancellation_requested()) return cancelled_result();
        std::string atype = lower(a.value("type", std::string()));
        if (atype == "step" || atype == "mc" || atype == "temp") continue;
        if (atype == "op") {
            std::vector<double> x;
            bool ok = solve_dc_op(x);
            if (was_cancelled) {
                result["convergence"]["op"] = false;
                return cancelled_result();
            }
            if (!ok && dim == 0) { ok = true; x.assign(dim, 0.0); }
            result["convergence"]["op"] = ok;
            if (ok) {
                if (x.empty()) x.assign(dim, 0.0);
                json op = json::object();
                for (const json& pr : probes) op[pr.get<std::string>()] = eval_probe(s, x, pr.get<std::string>(), &diodes);
                result["op"] = op;
            } else {
                json op = json::object();
                for (const json& pr : probes) op[pr.get<std::string>()] = nullptr;
                result["op"] = op;
            }
        } else if (atype == "dc") {
            // ---- DC sweep: step an independent V/I source, re-solving with continuation ----
            std::string src = a.value("source", std::string());
            double start = as_num(a.value("start", json(0.0)), 0.0);
            double stop = as_num(a.value("stop", json(0.0)), 0.0);
            double dflt_step = (stop - start) / 50.0;
            double step = as_num(a.value("step", json(dflt_step)), dflt_step);
            std::vector<double> xs{start};
            if (start != stop) {
                for (double value = start + step;
                     (step > 0.0 ? value <= stop : value >= stop) &&
                     xs.size() <= 1'000'000;
                     value = start + step * static_cast<double>(xs.size())) {
                    if (cancellation_requested()) break;
                    xs.push_back(value);
                }
            }
            bool found = false;
            for (const json& d : devices) {
                std::string k = d.value("kind", std::string());
                if (d.value("name", std::string()) == src && (k == "V" || k == "I")) found = true;
            }
            std::map<std::string, json> traces;
            for (const json& pr : probes) traces[pr.get<std::string>()] = json::array();
            bool converged = found;
            if (!found) log("dc: source '" + src + "' not found (V/I sweep only)");
            std::vector<double> guess;
            std::size_t completed_points = 0;
            if (found) {
                for (double xv : xs) {
                    if (cancellation_requested()) break;
                    std::map<std::string, double> ov{{src, xv}};
                    std::vector<double> x;
                    if (!solve_dc_op_full(x, guess, ov)) {
                        converged = false;
                        if (was_cancelled) break;
                        for (const json& pr : probes)
                            traces[pr.get<std::string>()].push_back(nullptr);
                        ++completed_points;
                        continue;
                    }
                    guess = x;
                    for (const json& pr : probes) {
                        json v = eval_probe(s, x, pr.get<std::string>(), &diodes);
                        traces[pr.get<std::string>()].push_back(
                            v.is_number() ? v : json(nullptr));
                    }
                    ++completed_points;
                }
            }
            if (was_cancelled) {
                converged = false;
                xs.resize(completed_points);
            }
            json dcj = {{"sweep", src}, {"x", xs}, {"traces", json::object()}};
            for (const json& pr : probes) dcj["traces"][pr.get<std::string>()] = traces[pr.get<std::string>()];
            result["dc"] = dcj;
            result["convergence"]["dc"] = converged;
            if (was_cancelled) return cancelled_result();
        } else if (atype == "tran") {
            // ---- transient (trapezoidal + BE bootstrap), inner Newton for nonlinear ----
            double tstep = as_num(a.value("tstep", json(1e-6)), 1e-6);
            double tstop = as_num(a.value("tstop", json(1e-3)), 1e-3);
            double tstart = as_num(a.value("tstart", json(0.0)), 0.0);
            bool uic = a.value("uic", false);

            std::map<std::string, TranState> st;
            std::map<std::string, TLineHist> tline_st;  // per-T Branin port history
            std::vector<double> x(dim, 0.0);
            if (uic) {
                for (const json& d : devices) {
                    if (cancellation_requested()) break;
                    const json& p = params_of(d);
                    if (!p.contains("ic")) continue;
                    double ic = as_num(p["ic"], 0.0);
                    std::string kind = d.value("kind", std::string());
                    if (kind == "C") st[d.value("name", std::string())].v = ic;
                    if (kind == "L") st[d.value("name", std::string())].i = ic;
                }
            } else {
                if (!solve_dc_op(x)) {
                    if (was_cancelled) {
                        result["convergence"]["tran"] = false;
                        return cancelled_result();
                    }
                    if (dim != 0) {
                        log("tran: initial DC op failed");
                        result["convergence"]["tran"] = false;
                        continue;
                    }
                    x.assign(dim, 0.0);
                }
                if (x.empty()) x.assign(dim, 0.0);
            }

            std::set<double> bpset;
            if (tstart > 0.0) bpset.insert(tstart);
            for (const json& d : devices) {
                if (cancellation_requested()) break;
                std::string kind = d.value("kind", std::string());
                if (kind == "V" || kind == "I") source_breakpoints(d, tstop, bpset);
            }
            if (was_cancelled) {
                result["convergence"]["tran"] = false;
                return cancelled_result();
            }
            std::vector<double> breakpoints;
            for (double b : bpset)
                if (b > 0.0 && b <= tstop) breakpoints.push_back(b);

            // Stamp one transient step into mna about working point x.
            auto stamp_tran = [&](Mna& mna, const std::vector<double>& xw, double dt, bool trap,
                                  double t) {
                mna.reset();
                if (gmin > 0)
                    for (int i = 0; i < s.n_nodes; ++i) mna.G(i, i, gmin);
                std::map<std::string, double> no_scale;
                for (const json& d : devices) {
                    if (cancellation_requested()) return;
                    std::string kind = d.value("kind", std::string());
                    std::string name = d.value("name", std::string());
                    if (kind == "C") {
                        int a0 = N_of(d, 0), b0 = N_of(d, 1);
                        double c = dev_value(d, 0.0);
                        const TranState& h = st[name];
                        double geq = trap ? 2.0 * c / dt : c / dt;
                        double ieq = trap ? geq * h.v + h.i : geq * h.v;
                        mna.G(a0, a0, geq); mna.G(b0, b0, geq); mna.G(a0, b0, -geq); mna.G(b0, a0, -geq);
                        mna.I(a0, ieq); mna.I(b0, -ieq);
                    } else if (kind == "L") {
                        int a0 = N_of(d, 0), b0 = N_of(d, 1), br = s.branch_of.at(name);
                        double L = dev_value(d, 0.0);
                        TranState& h = st[name];
                        double i_prev = h.i, ldidt_prev = h.ldidt;
                        h.i_at_step = i_prev;  // stable snapshot for a neighbour's update_state
                        mna.G(a0, br, 1.0); mna.G(b0, br, -1.0);
                        double req = trap ? 2.0 * L / dt : L / dt;
                        double veq = trap ? -(req * i_prev + ldidt_prev) : -req * i_prev;
                        mna.G(br, a0, 1.0); mna.G(br, b0, -1.0); mna.G(br, br, -req);
                        // Mutual terms: each coupled neighbour adds M*di_other/dt.
                        for (const auto& cp : couplings_of(name)) {
                            int obr = s.branch_of.at(cp.first);
                            double m = cp.second;
                            double i_other_prev = st[cp.first].i;
                            double mdidt_prev = h.mdidt.count(cp.first) ? h.mdidt.at(cp.first) : 0.0;
                            double reqm = trap ? 2.0 * m / dt : m / dt;
                            veq -= trap ? (reqm * i_other_prev + mdidt_prev) : reqm * i_other_prev;
                            mna.G(br, obr, -reqm);
                        }
                        mna.I(br, veq);
                    } else if (kind == "T") {
                        // Lossless line — Branin method of characteristics (TLine.stamp_tran).
                        int ap = N_of(d, 0), an = N_of(d, 1), bp = N_of(d, 2), bn = N_of(d, 3);
                        int bra = s.branch_of.at(name), brb = s.branch_of.at(name + "#1");
                        auto [z0, td] = tline_z0_td(d, s.models);
                        if (td <= 0.0) {
                            // Degenerate zero-delay line -> DC pass-through wire.
                            mna.G(ap, bra, 1.0); mna.G(an, bra, -1.0);
                            mna.G(bp, brb, 1.0); mna.G(bn, brb, -1.0);
                            mna.G(bra, ap, 1.0); mna.G(bra, an, -1.0);
                            mna.G(bra, bp, -1.0); mna.G(bra, bn, 1.0);
                            mna.G(brb, bra, 1.0); mna.G(brb, brb, 1.0);
                        } else {
                            const TLineHist& th = tline_st[name];
                            // Incident at each port now = wave that left the OTHER port at t-td.
                            double ea = tline_incident(th.b, z0, t - td);  // from B into A
                            double eb = tline_incident(th.a, z0, t - td);  // from A into B
                            mna.G(ap, bra, 1.0); mna.G(an, bra, -1.0);
                            mna.G(bp, brb, 1.0); mna.G(bn, brb, -1.0);
                            mna.G(bra, ap, 1.0); mna.G(bra, an, -1.0);
                            mna.G(bra, bra, -z0); mna.I(bra, ea);
                            mna.G(brb, bp, 1.0); mna.G(brb, bn, -1.0);
                            mna.G(brb, brb, -z0); mna.I(brb, eb);
                        }
                    } else if (kind_is_nonlinear(kind)) {
                        stamp_nonlinear_dc(s, mna, d, xw, diodes);
                        const std::vector<ChargeBranch> charges = stored_charges(s, d, xw);
                        TranState& h = st[name];
                        h.q.resize(charges.size(), 0.0);
                        h.qi.resize(charges.size(), 0.0);
                        const double rate = trap ? 2.0 / dt : 1.0 / dt;
                        for (std::size_t k = 0; k < charges.size(); ++k) {
                            const ChargeBranch& q = charges[k];
                            double rest = rate * (q.q - h.q[k]) - (trap ? h.qi[k] : 0.0);
                            for (const auto& v : q.slope) {
                                const double g = rate * v.c;
                                rest -= g * (xat(xw, v.p) - xat(xw, v.n));
                                mna.G(q.a, v.p, g); mna.G(q.a, v.n, -g);
                                mna.G(q.b, v.p, -g); mna.G(q.b, v.n, g);
                            }
                            mna.I(q.a, -rest); mna.I(q.b, rest);
                            if (k == 0) h.cap_g = rate * q.slope[0].c, h.cap_i = rest;
                        }
                    } else if (kind == "B") {
                        auto it = b_expr.find(name);
                        if (it != b_expr.end())
                            stamp_behavioral(s, mna, d, xw, t, *it->second, b_src_type(d));
                    } else {
                        stamp_linear(s, mna, d, t, no_scale, no_scale);  // R/V/I/E/G at time t
                    }
                }
            };
            // Advance reactive history after a converged step. `t_now` is hist["_t"] (0.0 for the
            // non-uic op-point seed, tnew for a committed step) — used by the T-line history.
            auto update_state = [&](const std::vector<double>& xn, double dt, bool trap,
                                    double t_now) {
                for (const json& d : devices) {
                    if (cancellation_requested()) return;
                    std::string kind = d.value("kind", std::string());
                    std::string name = d.value("name", std::string());
                    if (kind == "C") {
                        double c = dev_value(d, 0.0);
                        TranState& h = st[name];
                        double v = xat(xn, N_of(d, 0)) - xat(xn, N_of(d, 1));
                        double i_new = trap ? 2.0 * c / dt * (v - h.v) - h.i : c / dt * (v - h.v);
                        h.v = v; h.i = i_new;
                    } else if (kind == "L") {
                        double L = dev_value(d, 0.0);
                        TranState& h = st[name];
                        int br = s.branch_of.at(name);
                        double v = xat(xn, N_of(d, 0)) - xat(xn, N_of(d, 1));
                        double i = xat(xn, br);
                        double ldidt_new = trap ? 2.0 * L / dt * (i - h.i) - h.ldidt : L / dt * (i - h.i);
                        // Advance each mutual flux-derivative voltage M*di_other/dt likewise. The
                        // neighbour's previous current uses its stamp-time snapshot (order-stable).
                        for (const auto& cp : couplings_of(name)) {
                            double m = cp.second;
                            const TranState& oh = st[cp.first];
                            double i_other = xat(xn, s.branch_of.at(cp.first));
                            double i_other_prev = oh.i_at_step;  // snapshot taken at stamp time
                            double mdidt_prev = h.mdidt.count(cp.first) ? h.mdidt.at(cp.first) : 0.0;
                            h.mdidt[cp.first] = trap ? 2.0 * m / dt * (i_other - i_other_prev) - mdidt_prev
                                                     : m / dt * (i_other - i_other_prev);
                        }
                        h.i = i; h.v = v; h.ldidt = ldidt_new;
                    } else if (kind_is_nonlinear(kind)) {
                        const std::vector<ChargeBranch> charges = stored_charges(s, d, xn);
                        TranState& h = st[name];
                        // The first call only records the operating point: no current yet.
                        const bool seed = h.q.size() != charges.size();
                        h.q.resize(charges.size(), 0.0);
                        h.qi.resize(charges.size(), 0.0);
                        for (std::size_t k = 0; k < charges.size(); ++k) {
                            h.qi[k] = seed ? 0.0
                                           : (trap ? 2.0 : 1.0) / dt * (charges[k].q - h.q[k]) -
                                                 (trap ? h.qi[k] : 0.0);
                            h.q[k] = charges[k].q;
                        }
                        h.icap = seed || charges.empty()
                                     ? 0.0
                                     : h.cap_g * (xat(xn, N_of(d, 0)) - xat(xn, N_of(d, 1))) + h.cap_i;
                    } else if (kind == "T") {
                        // Append the port (t,v,i) samples; overwrite the t=0 seed on first real
                        // sample (t_now>0) — TLine.update_state.
                        TLineHist& th = tline_st[name];
                        int bra = s.branch_of.at(name), brb = s.branch_of.at(name + "#1");
                        double va = xat(xn, N_of(d, 0)) - xat(xn, N_of(d, 1));
                        double vb = xat(xn, N_of(d, 2)) - xat(xn, N_of(d, 3));
                        double ia = xat(xn, bra), ib = xat(xn, brb);
                        auto push = [&](std::vector<std::array<double, 3>>& lst, double v, double i) {
                            if (lst.size() == 1 && lst[0][0] == 0.0 && t_now > 0.0)
                                lst[0] = {t_now, v, i};
                            else
                                lst.push_back({t_now, v, i});
                        };
                        push(th.a, va, ia);
                        push(th.b, vb, ib);
                    }
                }
            };

            // Inner Newton for one transient step (circuit.py::_newton_tran — no damping).
            auto newton_tran = [&](Mna& mna, const std::vector<double>& x0, double dt, bool trap,
                                   double t, std::vector<double>& out) -> bool {
                std::vector<double> xx = x0;
                for (int it = 1; it <= s.maxiter; ++it) {
                    if (cancellation_requested()) {
                        out = xx;
                        return false;
                    }
                    stamp_tran(mna, xx, dt, trap, t);
                    if (was_cancelled) {
                        out = xx;
                        return false;
                    }
                    std::vector<double> xnew;
                    if (!solve_dense(mna, xnew)) return false;
                    if (!has_nonlinear) { out = xnew; return true; }
                    bool conv = true;
                    for (int i = 0; i < (int)xnew.size(); ++i) {
                        double dv = std::abs(xnew[i] - xx[i]);
                        double tol = s.vntol + s.reltol * std::max(std::abs(xnew[i]), std::abs(xx[i]));
                        if (dv > tol) { conv = false; break; }
                    }
                    if (conv && diodes_settled(diodes)) { out = xnew; return true; }
                    xx = xnew;
                }
                out = xx;
                return false;
            };

            // Non-uic: seed reactive history from the op point (hist["_t"] is still 0.0 here).
            if (!uic) update_state(x, tstep, true, 0.0);

            std::vector<double> times;
            std::map<std::string, std::vector<double>> traces;
            for (const json& pr : probes)
                traces[pr.get<std::string>()] = {};
            if (tstart <= 0.0) {
                times.push_back(0.0);
                for (const json& pr : probes) {
                    std::string p = pr.get<std::string>();
                    json v0 = eval_probe(s, x, p, uic ? nullptr : &diodes);
                    traces[p].push_back(v0.is_number() ? v0.get<double>() : 0.0);
                }
            }

            Mna mna(dim);
            double t = 0.0, step = tstep;
            bool converged = true, first = true;
            std::size_t next_bp = 0;
            long max_steps = static_cast<long>(tstop / tstep * 4) + 1000;
            long n_steps = 0;
            while (t < tstop - 1e-15 && n_steps < max_steps) {
                if (cancellation_requested()) {
                    converged = false;
                    break;
                }
                ++n_steps;
                double dt = step;
                bool trap = !first;  // BE bootstrap on the first step
                if (next_bp < breakpoints.size()) {
                    double bp = breakpoints[next_bp];
                    if (t < bp && bp <= t + dt + 1e-18) {
                        dt = bp - t;
                        if (dt < 1e-18) { ++next_bp; continue; }
                    }
                }
                double tnew = std::min(t + dt, tstop);
                dt = tnew - t;
                std::vector<double> xn;
                if (!newton_tran(mna, x, dt, trap, tnew, xn)) {
                    if (was_cancelled) {
                        converged = false;
                        break;
                    }
                    log("tran: non-convergence at t=" + std::to_string(tnew));
                    converged = false;
                    break;
                }
                update_state(xn, dt, trap, tnew);
                if (was_cancelled) {
                    converged = false;
                    break;
                }
                x = xn;
                t = tnew;
                if (t + 1e-18 >= tstart) {
                    times.push_back(t);
                    for (const json& pr : probes) {
                        std::string p = pr.get<std::string>();
                        json v = eval_probe(s, x, p, &diodes, &st);
                        traces[p].push_back(v.is_number() ? v.get<double>() : 0.0);
                    }
                }
                first = false;
                if (next_bp < breakpoints.size() && std::abs(t - breakpoints[next_bp]) < 1e-18) {
                    ++next_bp;
                    first = true;  // re-bootstrap BE after a source breakpoint
                }
            }
            if (converged && t < tstop - 1e-15) {
                log("tran: maximum step count reached before tstop");
                converged = false;
            }
            json tr = {{"x_t", times}, {"traces", json::object()}};
            for (const json& pr : probes) tr["traces"][pr.get<std::string>()] = traces[pr.get<std::string>()];
            result["tran"] = tr;
            result["convergence"]["tran"] = converged;
            if (was_cancelled) return cancelled_result();
        } else if (atype == "ac") {
            // ---- AC sweep: complex MNA (G + jwC) per frequency, linearized about DC op ----
            std::vector<double> x_op(dim, 0.0);
            bool ac_ok = true;
            if (has_nonlinear && !solve_dc_op(x_op)) {
                if (was_cancelled) {
                    result["convergence"]["ac"] = false;
                    return cancelled_result();
                }
                x_op.assign(dim, 0.0);
                ac_ok = false;
                log("ac: DC op for linearization failed");
            }
            std::vector<double> freqs =
                freq_grid<Cancellable>(a, cancel_token, was_cancelled);
            std::map<std::string, json> mag, phase;
            for (const json& pr : probes) {
                mag[pr.get<std::string>()] = json::array();
                phase[pr.get<std::string>()] = json::array();
            }
            Eigen::MatrixXcd A(dim, dim);
            Eigen::VectorXcd z(dim);
            std::size_t completed_freqs = 0;
            for (double f : freqs) {
                if (cancellation_requested()) {
                    ac_ok = false;
                    break;
                }
                double omega = 2.0 * kPi * f;
                stamp_ac_complex(A, z, omega, x_op, /*null_sources=*/false);
                if (was_cancelled) {
                    ac_ok = false;
                    break;
                }
                Eigen::VectorXcd xv;
                const bool finite_solution = ac_ok && solve_dense_complex(A, z, xv);
                if (!finite_solution) ac_ok = false;
                std::vector<cd> xc(dim);
                for (int i = 0; i < dim; ++i)
                    xc[i] = finite_solution ? xv(i) : cd(0, 0);
                for (const json& pr : probes) {
                    bool got = false;
                    cd v = eval_probe_complex(xc, pr.get<std::string>(), omega, got);
                    if (got && finite_solution) {
                        mag[pr.get<std::string>()].push_back(std::abs(v));
                        phase[pr.get<std::string>()].push_back(std::atan2(v.imag(), v.real()) * 180.0 / kPi);
                    } else {
                        mag[pr.get<std::string>()].push_back(nullptr);
                        phase[pr.get<std::string>()].push_back(nullptr);
                    }
                }
                ++completed_freqs;
            }
            if (was_cancelled) freqs.resize(completed_freqs);
            json acj = {{"x_f", freqs}, {"mag", json::object()}, {"phase_deg", json::object()}};
            for (const json& pr : probes) {
                acj["mag"][pr.get<std::string>()] = mag[pr.get<std::string>()];
                acj["phase_deg"][pr.get<std::string>()] = phase[pr.get<std::string>()];
            }
            result["ac"] = acj;
            result["convergence"]["ac"] = ac_ok;
            if (was_cancelled) return cancelled_result();
        } else if (atype == "tf") {
            // ---- small-signal transfer function (.tf): gain, rin, rout (circuit.py::run_tf) ----
            std::string output = a.contains("output") && a["output"].is_string()
                                     ? a["output"].get<std::string>() : "V(OUT)";
            std::string source = a.value("source", std::string());
            auto failed_tf = [&]() {
                result["tf"] = {{"gain", nullptr}, {"rin", nullptr},
                                {"rout", nullptr}, {"output", output}, {"source", source}};
            };

            bool tf_ok = true;
            std::vector<double> x_op(dim, 0.0);
            if (has_nonlinear && !solve_dc_op(x_op)) {
                if (was_cancelled) {
                    failed_tf();
                    result["convergence"]["tf"] = false;
                    return cancelled_result();
                }
                x_op.assign(dim, 0.0);
                tf_ok = false;
                log("tf: DC op for linearization failed");
            }

            // Resolve the output node pair (V(node) or V(a,b)). Only voltage outputs are valid.
            int oi = -1, oj = -1;
            {
                std::string p = trim(output), up = upper(p);
                if (up.rfind("I(", 0) == 0) {  // only voltage outputs are meaningful for .tf
                    log("tf: output '" + output + "' must be a voltage probe V(node) or V(a,b)");
                    failed_tf();
                    result["convergence"]["tf"] = false;
                    continue;
                }
                if (up.rfind("V(", 0) == 0 && p.back() == ')') {
                    std::string inner = p.substr(2, p.size() - 3);
                    auto comma = inner.find(',');
                    if (comma == std::string::npos) {
                        oi = s.nodeRow(trim(inner));
                    } else {
                        oi = s.nodeRow(trim(inner.substr(0, comma)));
                        oj = s.nodeRow(trim(inner.substr(comma + 1)));
                    }
                } else {
                    oi = s.nodeRow(p);
                }
                if (oi == -2 || oj == -2) {
                    log("tf: output '" + output + "' references an unknown node");
                    failed_tf();
                    result["convergence"]["tf"] = false;
                    continue;
                }
            }

            // Locate the source device (must be an independent V or I).
            const json* src_dev = nullptr;
            for (const json& d : devices)
                if (d.value("name", std::string()) == source) { src_dev = &d; break; }
            std::string src_kind = src_dev ? src_dev->value("kind", std::string()) : "";
            if (!src_dev || (src_kind != "V" && src_kind != "I")) {
                log("tf: source '" + source + "' must name an independent V or I source");
                failed_tf();
                result["convergence"]["tf"] = false;
                continue;
            }
            int sa = s.n((*src_dev)["nodes"][0].get<std::string>());
            int sb = s.n((*src_dev)["nodes"][1].get<std::string>());

            Eigen::MatrixXcd A(dim, dim);
            Eigen::VectorXcd z(dim);
            auto read_pair = [&](const std::vector<cd>& xc, int i, int j) -> cd {
                auto cval = [&](int k) -> cd { return (k < 0 || k >= (int)xc.size()) ? cd(0, 0) : xc[k]; };
                return cval(i) - cval(j);
            };
            double gain = 0.0, rin = 0.0, rout = 0.0;

            // --- gain + rin: unit drive of the chosen source, all others nulled ---
            stamp_ac_complex(A, z, 0.0, x_op, /*null_sources=*/true);
            if (was_cancelled) {
                failed_tf();
                result["convergence"]["tf"] = false;
                return cancelled_result();
            }
            if (src_kind == "V") {
                z(s.branch_of.at(source)) += cd(1.0, 0.0);  // unit voltage on its branch RHS
            } else {  // I: inject 1 A into the from-node, out of the to-node
                if (sa >= 0) z(sa) += cd(1.0, 0.0);
                if (sb >= 0) z(sb) += cd(-1.0, 0.0);
            }
            {
                Eigen::VectorXcd xv;
                if (!solve_dense_complex(A, z, xv)) {
                    tf_ok = false;
                    log("tf: gain solve singular");
                }
                else {
                    std::vector<cd> xc(dim);
                    for (int i = 0; i < dim; ++i) xc[i] = xv(i);
                    cd out_v = read_pair(xc, oi, oj);
                    gain = (out_v / cd(1.0, 0.0)).real();
                    if (src_kind == "V") {
                        cd i_src = (s.branch_of.at(source) < dim) ? xc[s.branch_of.at(source)] : cd(0, 0);
                        cd i_delivered = -i_src;
                        rin = std::abs(i_delivered) > 0 ? (cd(1.0, 0.0) / i_delivered).real()
                                                        : std::numeric_limits<double>::infinity();
                    } else {
                        cd v_src = read_pair(xc, sa, sb);
                        rin = v_src.real();
                    }
                }
            }

            // --- rout: all independent sources nulled, 1 A test current across the output nodes ---
            stamp_ac_complex(A, z, 0.0, x_op, /*null_sources=*/true);
            if (was_cancelled) {
                failed_tf();
                result["convergence"]["tf"] = false;
                return cancelled_result();
            }
            if (oi >= 0) z(oi) += cd(1.0, 0.0);
            if (oj >= 0) z(oj) += cd(-1.0, 0.0);
            {
                Eigen::VectorXcd xv;
                if (!solve_dense_complex(A, z, xv)) {
                    tf_ok = false;
                    log("tf: rout solve singular");
                }
                else {
                    std::vector<cd> xc(dim);
                    for (int i = 0; i < dim; ++i) xc[i] = xv(i);
                    rout = read_pair(xc, oi, oj).real();
                }
            }

            if (!std::isfinite(gain) || !std::isfinite(rout)) tf_ok = false;
            if (tf_ok) {
                const bool rin_open_circuit = !std::isfinite(rin);
                if (rin_open_circuit) {
                    rin = 1e30;  // compatibility sentinel, explicitly diagnosed below
                    log("tf: input resistance is unbounded (open circuit)");
                }
                result["tf"] = {{"gain", gain}, {"rin", rin}, {"rout", rout},
                                {"rin_open_circuit", rin_open_circuit},
                                {"output", output}, {"source", source}};
            } else {
                failed_tf();
            }
            result["convergence"]["tf"] = tf_ok;
        } else if (atype == "noise") {
            // ---- resistor-thermal output noise (analysis_ext.py::run_noise) ----
            std::string output = a.contains("output") && a["output"].is_string()
                                     ? a["output"].get<std::string>() : "V(OUT)";
            std::vector<double> freqs =
                freq_grid<Cancellable>(a, cancel_token, was_cancelled);
            double tkelvin = s.temp_c + 273.15;
            double four_kt = 4.0 * kBoltz * tkelvin;

            // Resistors + their tempco-free resistance (devices use _r(); here R has no tempco
            // unless tc1/tc2 are present — match the device value path).
            struct ResNode { std::string name; int a, b; double r; };
            std::vector<ResNode> resnodes;
            for (const json& d : devices) {
                if (cancellation_requested()) break;
                if (d.value("kind", std::string()) == "R") {
                    int a0 = s.n(d["nodes"][0].get<std::string>());
                    int b0 = s.n(d["nodes"][1].get<std::string>());
                    double r = dev_value(d, 0.0);
                    if (std::abs(r) < 1e-12) r = 1e-9;
                    resnodes.push_back({d.value("name", std::string()), a0, b0, r});
                }
            }
            if (was_cancelled) {
                result["convergence"]["noise"] = false;
                return cancelled_result();
            }

            if (resnodes.empty()) {
                json zeros = json::array();
                for (std::size_t i = 0; i < freqs.size(); ++i) {
                    if (cancellation_requested()) break;
                    zeros.push_back(0.0);
                }
                if (was_cancelled) freqs.resize(zeros.size());
                result["noise"] = {{"x_f", freqs}, {"output", output},
                                   {"onoise_spectrum", zeros}, {"total_noise_rms", 0.0},
                                   {"per_resistor", json::object()}};
                result["convergence"]["noise"] = true;
                log("noise: no resistors -> no thermal-noise sources modeled");
                if (was_cancelled) {
                    result["convergence"]["noise"] = false;
                    return cancelled_result();
                }
                continue;
            }

            std::vector<double> x_op(dim, 0.0);
            bool noise_ok = true;
            if (has_nonlinear && !solve_dc_op(x_op)) {
                if (was_cancelled) {
                    result["convergence"]["noise"] = false;
                    return cancelled_result();
                }
                x_op.assign(dim, 0.0);
                noise_ok = false;
                log("noise: DC op for linearization failed");
            }

            std::vector<double> onoise_psd(freqs.size(), 0.0);
            std::map<std::string, std::vector<double>> per_spec;
            for (const auto& rn : resnodes) per_spec[rn.name] = std::vector<double>(freqs.size(), 0.0);
            // noise_ok may already be false when nonlinear bias failed.
            Eigen::MatrixXcd A(dim, dim);
            Eigen::VectorXcd z(dim);
            std::size_t completed_noise_freqs = 0;
            for (std::size_t fi = 0; fi < freqs.size(); ++fi) {
                if (cancellation_requested()) {
                    noise_ok = false;
                    break;
                }
                double omega = 2.0 * kPi * freqs[fi];
                for (const auto& rn : resnodes) {
                    if (cancellation_requested()) {
                        noise_ok = false;
                        break;
                    }
                    if (rn.r <= 0.0) continue;
                    // Noise transfer functions are computed with every independent
                    // source nulled, then a unit test current is injected across R_k.
                    stamp_ac_complex(A, z, omega, x_op, /*null_sources=*/true);
                    if (was_cancelled) {
                        noise_ok = false;
                        break;
                    }
                    if (rn.a >= 0) z(rn.a) += cd(1.0, 0.0);
                    if (rn.b >= 0) z(rn.b) += cd(-1.0, 0.0);
                    Eigen::VectorXcd xv;
                    if (!solve_dense_complex(A, z, xv)) {
                        noise_ok = false;
                        continue;
                    }
                    std::vector<cd> xc(dim);
                    for (int i = 0; i < dim; ++i) xc[i] = xv(i);
                    bool got = false;
                    cd ztrans = eval_probe_complex(xc, output, omega, got);
                    if (!got) continue;
                    double contrib = std::norm(ztrans) * (four_kt / rn.r);  // |Z|^2 * 4kT/R
                    per_spec[rn.name][fi] = contrib;
                    onoise_psd[fi] += contrib;
                }
                if (was_cancelled) break;
                ++completed_noise_freqs;
            }
            if (was_cancelled) {
                freqs.resize(completed_noise_freqs);
                onoise_psd.resize(completed_noise_freqs);
                for (auto& [name, spectrum] : per_spec)
                    spectrum.resize(completed_noise_freqs);
                result["noise"] = {{"x_f", freqs},
                                   {"output", output},
                                   {"onoise_psd", onoise_psd},
                                   {"onoise_spectrum", json::array()},
                                   {"total_noise_rms", nullptr},
                                   {"per_resistor", json::object()},
                                   {"temp_c", s.temp_c}};
                result["convergence"]["noise"] = false;
                return cancelled_result();
            }

            // Integrated RMS over the band: sqrt(trapezoid integral of PSD over f).
            auto trapz = [&](const std::vector<double>& y) -> double {
                double acc = 0.0;
                for (std::size_t i = 0; i + 1 < freqs.size(); ++i) {
                    if ((i & 1023u) == 0u && cancellation_requested()) break;
                    acc += 0.5 * (y[i] + y[i + 1]) * (freqs[i + 1] - freqs[i]);
                }
                return acc;
            };
            double total_var = freqs.size() >= 2 ? trapz(onoise_psd) : 0.0;
            if (was_cancelled) {
                result["noise"] = {{"x_f", freqs}, {"output", output},
                                   {"onoise_psd", onoise_psd},
                                   {"onoise_spectrum", json::array()},
                                   {"total_noise_rms", nullptr},
                                   {"per_resistor", json::object()},
                                   {"temp_c", s.temp_c}};
                result["convergence"]["noise"] = false;
                return cancelled_result();
            }
            double total_rms = std::sqrt(std::max(total_var, 0.0));
            json per_res = json::object();
            for (const auto& rn : resnodes) {
                if (cancellation_requested()) break;
                double var = freqs.size() >= 2 ? trapz(per_spec[rn.name]) : 0.0;
                per_res[rn.name] = std::sqrt(std::max(var, 0.0));
            }
            std::vector<double> onoise_density(freqs.size());
            for (std::size_t i = 0; i < freqs.size(); ++i) {
                if ((i & 1023u) == 0u && cancellation_requested()) break;
                onoise_density[i] = std::sqrt(std::max(onoise_psd[i], 0.0));
            }

            result["noise"] = {{"x_f", freqs}, {"output", output},
                               {"onoise_spectrum", onoise_density}, {"onoise_psd", onoise_psd},
                               {"total_noise_rms", total_rms}, {"per_resistor", per_res},
                               {"temp_c", s.temp_c}};
            result["convergence"]["noise"] = noise_ok;
            if (was_cancelled) {
                result["convergence"]["noise"] = false;
                return cancelled_result();
            }
        } else if (atype == "four") {
            // ---- Fourier / THD on a transient trace (analysis_ext.py::run_fourier) ----
            // Use a preceding tran result if present; else run a tran from this spec's own
            // tstep/tstop (recursively, matching circuit.py::_run_analyses).
            json tran_res;
            bool tran_converged = false;
            std::string tran_failure_detail;
            auto has_converged_tran = [](const json& source) {
                if (!source.contains("convergence") || !source["convergence"].is_object())
                    return false;
                const json& convergence = source["convergence"];
                return convergence.contains("tran") && convergence["tran"].is_boolean() &&
                       convergence["tran"].get<bool>();
            };
            if (result.contains("tran")) {
                tran_res = result["tran"];
                tran_converged = has_converged_tran(result);
            } else {
                std::string fprobe = a.value("probe", std::string());
                json tprobes = probes;
                if (!fprobe.empty()) {
                    bool present = false;
                    for (const auto& p : tprobes) if (p.get<std::string>() == fprobe) present = true;
                    if (!present) { json np = json::array({fprobe}); for (const auto& p : tprobes) np.push_back(p); tprobes = np; }
                }
                json tan = a; tan["type"] = "tran";
                json sub_study = {{"analyses", json::array({tan})}, {"probes", tprobes}};
                if (study.contains("options")) sub_study["options"] = study["options"];
                json sub =
                    spice_simulate_impl<Cancellable>(circuit, sub_study, cancel_token);
                tran_res = sub.value("tran", json::object());
                tran_converged = has_converged_tran(sub);
                if (!tran_converged) {
                    const json& sub_log = sub.value("log", json::array());
                    if (sub_log.is_array() && !sub_log.empty() && sub_log.back().is_string())
                        tran_failure_detail = ": " + sub_log.back().get<std::string>();
                }
                result["tran"] = tran_res;
                result["convergence"]["tran"] = tran_converged;
                if (cancellation_requested()) {
                    result["convergence"]["four"] = false;
                    return cancelled_result();
                }
            }

            // -- run_fourier --
            bool four_ok = false;
            do {
                if (!tran_converged) {
                    if (tran_res.is_object() && !tran_res.empty())
                        log("four: transient prerequisite did not converge; partial trace retained and Fourier skipped" +
                            tran_failure_detail);
                    else
                        log("four: no converged transient prerequisite available; Fourier skipped" +
                            tran_failure_detail);
                    break;
                }
                if (!tran_res.is_object() || tran_res.empty()) { log("four: no transient result to analyze"); break; }
                double f0 = as_num(a.value("f0", json(0.0)), 0.0);
                if (f0 <= 0.0) { log("four: f0 must be > 0"); break; }
                std::string probe = a.value("probe", std::string());
                const json& traces = tran_res.value("traces", json::object());
                if (probe.empty()) { if (!traces.empty()) probe = traces.begin().key(); }
                if (probe.empty() || !traces.contains(probe)) { log("four: probe not in transient traces"); break; }
                int nharm = (int)as_num(a.value("nharm", json(9)), 9);
                nharm = std::max(1, std::min(nharm, 64));

                std::vector<double> t, y;
                std::size_t copied = 0;
                for (const auto& v : tran_res.value("x_t", json::array())) {
                    if ((copied++ & 1023u) == 0u && cancellation_requested()) break;
                    t.push_back(v.get<double>());
                }
                copied = 0;
                for (const auto& v : traces[probe]) {
                    if ((copied++ & 1023u) == 0u && cancellation_requested()) break;
                    y.push_back(v.get<double>());
                }
                if (was_cancelled) break;
                if (t.size() < 4 || y.size() != t.size()) { log("four: transient trace too short for Fourier"); break; }

                double period = 1.0 / f0;
                double tspan = t.back() - t.front();
                if (tspan < period) { log("four: trace span shorter than one period"); break; }
                int max_periods = (int)(tspan / period);
                int periods = (int)as_num(a.value("periods", json(max_periods)), max_periods);
                periods = std::max(1, std::min(periods, max_periods));
                double t_end = t.back();
                double t_start = t_end - periods * period;

                int samples_per_period = 1, target = 4 * (nharm + 1);
                while (samples_per_period < target) samples_per_period *= 2;
                int nfft = samples_per_period * periods;
                if (cancellation_requested()) break;

                // Uniform grid over exactly `periods` periods (exclude duplicate endpoint), then
                // linear interpolation (numpy.interp) onto it.
                std::vector<double> yg(nfft);
                for (int k = 0; k < nfft; ++k) {
                    if ((k & 1023) == 0 && cancellation_requested()) break;
                    double tk = t_start + (t_end - t_start) * (double)k / (double)nfft;
                    // np.interp: clamp outside, linear inside.
                    double val;
                    if (tk <= t.front()) val = y.front();
                    else if (tk >= t.back()) val = y.back();
                    else {
                        std::size_t lo = 0, hi = t.size() - 1;
                        while (hi - lo > 1) { std::size_t mid = (lo + hi) / 2; if (t[mid] <= tk) lo = mid; else hi = mid; }
                        double f = t[hi] > t[lo] ? (tk - t[lo]) / (t[hi] - t[lo]) : 0.0;
                        val = y[lo] + (y[hi] - y[lo]) * f;
                    }
                    yg[k] = val;
                }
                if (was_cancelled) break;

                // Direct DFT (rfft): bins 0..nfft/2. mags = |spec| * 2/nfft (DC halved).
                int nbins = nfft / 2 + 1;
                std::vector<double> mags(nbins), phases(nbins);
                double scale = 2.0 / nfft;
                for (int kk = 0; kk < nbins; ++kk) {
                    if (cancellation_requested()) break;
                    cd acc(0, 0);
                    double w = -2.0 * kPi * kk / nfft;
                    for (int nn = 0; nn < nfft; ++nn) {
                        if ((nn & 1023) == 0 && cancellation_requested()) break;
                        acc += yg[nn] * std::polar(1.0, w * nn);
                    }
                    if (was_cancelled) break;
                    mags[kk] = std::abs(acc) * scale;
                    phases[kk] = std::atan2(acc.imag(), acc.real()) * 180.0 / kPi;
                }
                if (was_cancelled) break;
                if (!mags.empty()) mags[0] *= 0.5;

                double dc = mags.empty() ? 0.0 : mags[0];
                json harmonics = json::array();
                std::vector<double> h_amps;
                for (int nn = 1; nn <= nharm; ++nn) {
                    int bin_idx = nn * periods;
                    if (bin_idx >= (int)mags.size()) break;
                    harmonics.push_back(json::array({nn, mags[bin_idx], phases[bin_idx]}));
                    h_amps.push_back(mags[bin_idx]);
                }
                if (h_amps.empty()) { log("four: no harmonics resolvable from trace"); break; }
                double h1 = h_amps[0], rest = 0.0;
                for (std::size_t i = 1; i < h_amps.size(); ++i) rest += h_amps[i] * h_amps[i];
                rest = std::sqrt(rest);
                double thd_pct = h1 > 1e-30 ? rest / h1 * 100.0 : 0.0;

                result["four"] = {{"probe", probe}, {"f0", f0}, {"dc", dc},
                                  {"harmonics", harmonics}, {"thd_pct", thd_pct}};
                four_ok = true;
            } while (false);
            result["convergence"]["four"] = four_ok;
            if (was_cancelled) return cancelled_result();
        } else {
            result["convergence"][atype] = false;
            log(atype + ": analysis not yet ported to the C++ core");
        }
    }
    if (cancellation_requested()) return cancelled_result();
    return finish(std::move(result));
}

json spice_simulate(const json& circuit, const json& study,
                    const SimCancelToken& cancel_token) {
    if (cancel_token)
        return spice_simulate_impl<true>(circuit, study, cancel_token);
    return spice_simulate_impl<false>(circuit, study, {});
}

}  // namespace chudware::sim
