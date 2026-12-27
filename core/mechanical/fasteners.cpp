// core/mechanical/fasteners.cpp — see fasteners.h.
#include "mechanical/fasteners.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>

namespace chudware {
namespace mechanical {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kIn = 25.4;
constexpr double kKsi = 6.894757293;
constexpr double kVonMisesShear = 0.577;

ThreadSize metric(const char* name, double d, double p, double af, double dw, double hole, double nut,
                  double wod, double wt, bool common = true) {
    return {name, false, d, p, af, dw, hole, nut, wod, wt, common};
}
ThreadSize inch(const char* name, double d, double tpi, double af, double hole, double nut, double wod,
                double wt, bool common = true) {
    // A hex cap screw's washer face is 0.95 of the across-flats width (ASME B18.2.1).
    return {name, true, d * kIn, kIn / tpi, af * kIn, 0.95 * af * kIn, hole * kIn, nut * kIn, wod * kIn,
            wt * kIn, common};
}

}  // namespace

const std::vector<ThreadSize>& thread_sizes() {
    // Metric: ISO 261 coarse, ISO 4014 heads, ISO 273 medium holes, ISO 4032 nuts, ISO 7089 washers.
    // Inch: ASME B1.1 UNC, B18.2.1 heads, B18.2.8 normal holes, B18.2.2 nuts, SAE washers.
    static const std::vector<ThreadSize> rows = {
        metric("M2", 2, 0.4, 4, 3.07, 2.4, 1.6, 5, 0.3, false),
        metric("M2.5", 2.5, 0.45, 5, 4.07, 2.9, 2, 6, 0.5, false),
        metric("M3", 3, 0.5, 5.5, 4.57, 3.4, 2.4, 7, 0.5),
        metric("M4", 4, 0.7, 7, 5.88, 4.5, 3.2, 9, 0.8),
        metric("M5", 5, 0.8, 8, 6.88, 5.5, 4.7, 10, 1),
        metric("M6", 6, 1, 10, 8.88, 6.6, 5.2, 12, 1.6),
        metric("M8", 8, 1.25, 13, 11.63, 9, 6.8, 16, 1.6),
        metric("M10", 10, 1.5, 16, 14.63, 11, 8.4, 20, 2),
        metric("M12", 12, 1.75, 18, 16.63, 13.5, 10.8, 24, 2.5),
        metric("M14", 14, 2, 21, 19.64, 15.5, 12.8, 28, 2.5, false),
        metric("M16", 16, 2, 24, 22.49, 17.5, 14.8, 30, 3),
        metric("M18", 18, 2.5, 27, 25.34, 20, 15.8, 34, 3, false),
        metric("M20", 20, 2.5, 30, 28.19, 22, 18, 37, 3),
        metric("M22", 22, 2.5, 34, 31.71, 24, 19.4, 39, 3, false),
        metric("M24", 24, 3, 36, 33.61, 26, 21.5, 44, 4),
        metric("M27", 27, 3, 41, 38, 30, 23.8, 50, 4, false),
        metric("M30", 30, 3.5, 46, 42.75, 33, 25.6, 56, 4),
        metric("M36", 36, 4, 55, 51.11, 39, 31, 66, 5),
        inch("#4-40", 0.112, 40, 0.25, 0.128, 0.098, 0.3125, 0.032, false),
        inch("#6-32", 0.138, 32, 0.3125, 0.154, 0.114, 0.375, 0.049),
        inch("#8-32", 0.164, 32, 0.34375, 0.180, 0.130, 0.4375, 0.049),
        inch("#10-24", 0.190, 24, 0.375, 0.206, 0.130, 0.5, 0.049),
        inch("1/4-20", 0.25, 20, 0.4375, 0.281, 0.21875, 0.625, 0.065),
        inch("5/16-18", 0.3125, 18, 0.5, 0.344, 0.265625, 0.6875, 0.065),
        inch("3/8-16", 0.375, 16, 0.5625, 0.406, 0.328125, 0.8125, 0.065),
        inch("7/16-14", 0.4375, 14, 0.625, 0.469, 0.375, 0.921875, 0.065, false),
        inch("1/2-13", 0.5, 13, 0.75, 0.562, 0.4375, 1.0625, 0.095),
        inch("9/16-12", 0.5625, 12, 0.8125, 0.625, 0.484375, 1.1875, 0.095, false),
        inch("5/8-11", 0.625, 11, 0.9375, 0.688, 0.546875, 1.3125, 0.095),
        inch("3/4-10", 0.75, 10, 1.125, 0.812, 0.640625, 1.5, 0.134),
        inch("7/8-9", 0.875, 9, 1.3125, 0.938, 0.75, 1.75, 0.134),
        inch("1-8", 1.0, 8, 1.5, 1.094, 0.859375, 2.0, 0.134),
    };
    return rows;
}

double ThreadSize::tensile_area() const {
    const double k = inch ? 0.9743 : 0.9382;
    return kPi / 4.0 * std::pow(d - k * pitch, 2);
}

double ThreadSize::shank_area() const { return kPi / 4.0 * d * d; }

double ThreadSize::thread_length(double length) const {
    if (inch) return 2.0 * d + (length <= 6.0 * kIn ? 0.25 : 0.5) * kIn;
    return 2.0 * d + (length <= 125.0 ? 6.0 : length <= 200.0 ? 12.0 : 25.0);
}

ThreadSize find_thread(const std::string& text) {
    std::string s;
    for (char c : text) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isspace(u) || c == '"') continue;
        s += static_cast<char>(std::toupper(u));
    }
    // "M10×1.25" typed with the multiplication sign.
    if (const auto x = s.find("\xC3\x97"); x != std::string::npos) s.replace(x, 2, "X");
    bool fine = false;
    for (const char* tail : {"UNRC", "UNRF", "UNC", "UNF", "COARSE", "FINE", "IN"}) {
        const std::string t = tail;
        if (s.size() > t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0) {
            fine = t == "UNF" || t == "UNRF" || t == "FINE";
            s.resize(s.size() - t.size());
            break;
        }
    }
    const char mark = s.empty() ? '\0' : s[0];
    const auto cut = s.find(mark == 'M' ? 'X' : '-', 1);
    const std::string head = s.substr(0, cut);
    std::string tail = cut == std::string::npos ? "" : s.substr(cut + 1);
    if (const auto more = tail.find_first_of("X-"); more != std::string::npos)
        tail.resize(more);  // "M10x1.5x40" and "M10x1.5-6g": length or tolerance after the pitch
    const ThreadSize* base = nullptr;
    for (const ThreadSize& row : thread_sizes()) {
        const std::string name = row.inch ? row.name.substr(0, row.name.rfind('-')) : row.name;
        if (name == head) base = &row;
    }
    if (!base) {
        std::string names;
        for (const auto& row : thread_sizes()) names += (names.empty() ? "" : ", ") + row.name;
        throw MechError("unknown bolt size '" + text + "'; use one of: " + names + ", or a fine thread such as M10x1.25");
    }
    ThreadSize out = *base;
    double pitch = 0.0;
    if (!tail.empty()) {
        const double n = parse_quantity(tail, "", "size");
        if (!(n > 0.0)) throw MechError("bolt size '" + text + "' has no usable pitch");
        pitch = out.inch ? kIn / n : n;
    } else if (fine) {
        static const std::vector<std::pair<const char*, double>> fines = {
            {"M8", 1.0}, {"M10", 1.25}, {"M12", 1.25}, {"M14", 1.5}, {"M16", 1.5}, {"M18", 1.5},
            {"M20", 1.5}, {"M22", 1.5}, {"M24", 2.0}, {"M27", 2.0}, {"M30", 2.0}, {"M36", 3.0},
            {"#4-40", kIn / 48}, {"#6-32", kIn / 40}, {"#8-32", kIn / 36}, {"#10-24", kIn / 32},
            {"1/4-20", kIn / 28}, {"5/16-18", kIn / 24}, {"3/8-16", kIn / 24}, {"7/16-14", kIn / 20},
            {"1/2-13", kIn / 20}, {"9/16-12", kIn / 18}, {"5/8-11", kIn / 18}, {"3/4-10", kIn / 16},
            {"7/8-9", kIn / 14}, {"1-8", kIn / 12}};
        for (const auto& f : fines)
            if (out.name == f.first) pitch = f.second;
        if (!(pitch > 0.0)) throw MechError("'" + text + "' has no standard fine thread; give the pitch");
    }
    if (pitch > 0.0 && std::abs(pitch - out.pitch) > 1e-6) {
        if (pitch > 1.05 * out.pitch || pitch < 0.25 * out.pitch)
            throw MechError("'" + text + "' is not a standard thread: the coarse pitch of " + out.name + " is " +
                            fmt(out.pitch) + " mm and the pitch given is " + fmt(pitch) + " mm");
        out.pitch = pitch;
        out.name = out.inch ? out.name.substr(0, out.name.rfind('-')) + "-" + fmt(kIn / pitch)
                            : out.name + "x" + fmt(pitch);
    }
    return out;
}

BoltGrade find_grade(const std::string& id, double d) {
    // ISO 898-1 Table 3, ISO 3506-1 (0.2 % proof), SAE J429; endurance from Shigley Table 8-17
    // where it lists the grade, otherwise 0.155 of the tensile strength, the ratio of its rows.
    BoltGrade g;
    g.id = id;
    const auto set = [&](const char* label, double proof, double yield, double ult, double se, double cost) {
        g.label = label;
        g.proof = proof;
        g.yield = yield;
        g.ultimate = ult;
        g.endurance_estimated = !(se > 0.0);
        g.endurance = g.endurance_estimated ? 0.155 * ult : se;
        g.cost = cost;
    };
    if (id == "4.6") set("Class 4.6 (low strength)", 225, 240, 400, 0, 0.9);
    else if (id == "5.8") set("Class 5.8", 380, 420, 520, 0, 0.95);
    else if (id == "8.8") {
        if (d <= 16.0) set("Class 8.8 (standard high strength)", 580, 640, 800, 0, 1.0);
        else set("Class 8.8 (standard high strength)", 600, 660, 830, 129, 1.0);
    }
    else if (id == "10.9") set("Class 10.9 (very strong)", 830, 940, 1040, 162, 1.3);
    else if (id == "12.9") set("Class 12.9 (socket head, strongest)", 970, 1100, 1220, 190, 1.7);
    else if (id == "A2-70" || id == "A4-80") {
        const bool a4 = id == "A4-80";
        // No proof load is standardised for screws; 0.9 of the 0.2 % proof stress is used.
        set(a4 ? "Stainless A4-80 (marine)" : "Stainless A2-70", a4 ? 540 : 405, a4 ? 600 : 450,
            a4 ? 800 : 700, 0, a4 ? 2.2 : 1.6);
        g.E = 193000.0;
        g.stainless = true;
    } else if (id == "SAE2") {
        g.inch = true;
        if (d <= 0.7501 * kIn) set("SAE Grade 2 (low strength)", 55 * kKsi, 57 * kKsi, 74 * kKsi, 0, 0.9);
        else set("SAE Grade 2 (low strength)", 33 * kKsi, 36 * kKsi, 60 * kKsi, 0, 0.9);
    } else if (id == "SAE5") {
        g.inch = true;
        set("SAE Grade 5 (standard high strength)", 85 * kKsi, 92 * kKsi, 120 * kKsi, 18.6 * kKsi, 1.0);
    } else if (id == "SAE8") {
        g.inch = true;
        set("SAE Grade 8 (very strong)", 120 * kKsi, 130 * kKsi, 150 * kKsi, 23.2 * kKsi, 1.3);
    } else {
        throw MechError("unknown bolt grade '" + id + "'");
    }
    return g;
}

std::string bolt_for_hole(double clearance, double tapped) {
    static const std::vector<double> common = {3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 30, 36};
    std::string best;
    double off = 0.06;  // of the diameter: how far a tapped hole may be from its drill size
    // A bolt needs some room in a plain hole; above a thread, a hole drawn at the bolt's size counts.
    const double room = tapped > 0.0 ? 1.005 : 0.99;
    for (const ThreadSize& t : thread_sizes()) {
        if (t.inch || std::find(common.begin(), common.end(), t.d) == common.end() || t.d > room * clearance) continue;
        if (!(tapped > 0.0)) {
            if (clearance < 1.35 * t.d) best = t.name;  // sizes ascend: the largest that fits
            continue;
        }
        const double miss = std::min(std::abs(tapped - (t.d - t.pitch)), std::abs(tapped - t.d)) / t.d;
        if (miss <= off) {  // a tie goes to the drill size: 5.0 is an M6 drill before an M5 thread
            off = miss;
            best = t.name;
        }
    }
    return best;
}

double standard_bolt_length(double need, bool in_inches) {
    if (in_inches) {
        const double n = need / kIn;
        const double step = n <= 1.5 ? 0.125 : n <= 5.0 ? 0.25 : 0.5;
        return std::max(0.25, std::ceil(n / step - 1e-6) * step) * kIn;
    }
    for (double l : {5, 6, 8, 10, 12, 16, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 80, 90, 100, 110, 120,
                     130, 140, 150, 160, 180, 200, 220, 240, 260, 280, 300})
        if (l >= need - 1e-6) return l;
    return std::ceil(need / 20.0) * 20.0;
}

double member_stiffness(const std::vector<JointLayer>& layers, double d, double bearing_d) {
    double grip = 0.0;
    for (const auto& l : layers) grip += l.t;
    if (!(grip > 0.0) || !(bearing_d > d)) throw MechError("the clamped parts need a thickness, and a head wider than the bolt");
    const double tan2 = 2.0 * std::tan(kPi / 6.0);  // cone diameter grows 1.155 per unit depth
    double compliance = 0.0, z = 0.0;
    const auto cone = [&](double from, double to, double E) {  // depths from the nearer end
        const double D = bearing_d + tan2 * from, t = to - from;
        if (!(t > 0.0)) return;
        const double top = (tan2 * t + D - d) * (D + d), bottom = (tan2 * t + D + d) * (D - d);
        compliance += std::log(top / bottom) / (0.5 * tan2 * kPi * E * d);
    };
    for (const auto& l : layers) {
        const double a = z, b = z + l.t, mid = grip / 2.0;
        cone(std::min(a, mid), std::min(b, mid), l.E);
        cone(grip - std::max(b, mid), grip - std::max(a, mid), l.E);
        z = b;
    }
    return 1.0 / compliance;
}

double bolt_stiffness(const ThreadSize& s, double E, double grip, double unthreaded) {
    const double ld = std::clamp(unthreaded, 0.0, grip), lt = grip - ld;
    const double Ad = s.shank_area(), At = s.tensile_area();
    return Ad * At * E / (Ad * lt + At * ld);
}

// Stress swing (amplitude) a rolled, heat-treated bolt thread survives indefinitely, whatever its grade
// and preload: 150/d + 45 MPa for half the bolts (VDI 2230), taken at 0.85 of that for their scatter.
double thread_endurance(double d) { return 0.85 * (150.0 / d + 45.0); }

// The third power is VDI 2230's. Below the endurance limit the fifth, 2 k - 1, after Haibach.
double thread_life(double endurance, double swing) {
    return kThreadKnee * std::pow(endurance / swing, swing > endurance ? 3 : 5);
}

double strip_engagement(double d, double force, double tapped_yield) {
    return force / (0.5 * kPi * d * kVonMisesShear * tapped_yield);
}

namespace {

// ---- one joint, one load case -------------------------------------------------------------

struct Joint {
    ThreadSize s;
    BoltGrade g;
    CalcMaterial top, bottom;
    double t1 = 0.0, t2 = 0.0;
    bool tapped = false, washers = true, repeated = false;
    double K = 0.2, scatter = 0.35;
    double preload = 0.0;  // 0 = preload_fraction of proof load
    double preload_fraction = 0.75;
    int count = 1;
    double tension = 0.0, shear = 0.0;  // on the whole group, N
    double tilt = 0.0, twist = 0.0;     // N*mm
    std::vector<std::array<double, 2>> at;
    double mu = 0.15, safety = 1.5, delta_t = 0.0, edge = 0.0;

    // Results.
    double At = 0, proof_load = 0, Fi = 0, torque = 0, grip = 0, length = 0, engagement = 0, need_engagement = 0;
    double kb = 0, km = 0, C = 0, embed = 0, thermal = 0, Fmin = 0, Fmax = 0, P = 0, V = 0, bolt_max = 0;
    double hole_bearing_d = 0, tighten_vm = 0;
};

void bolt_shares(Joint& j) {
    const double n = j.count;
    j.P = j.tension / n;
    j.V = j.shear / n;
    if (j.tilt == 0.0 && j.twist == 0.0) return;
    if (static_cast<int>(j.at.size()) != j.count || j.count < 2)
        throw MechError("a tilting or twisting moment needs a bolt pattern: give the bolt circle diameter, or the "
                        "spacing in x and y");
    double cx = 0, cy = 0, polar = 0, reach = 0;
    for (const auto& p : j.at) { cx += p[0] / n; cy += p[1] / n; }
    for (const auto& p : j.at) {
        const double r2 = std::pow(p[0] - cx, 2) + std::pow(p[1] - cy, 2);
        polar += r2;
        reach = std::max(reach, std::sqrt(r2));
    }
    if (j.tilt != 0.0) {
        // The direction of the moment is not asked for, so the worst one is used.
        double worst = 0.0;
        for (int a = 0; a < 180; ++a) {
            const double c = std::cos(a * kPi / 180.0), s = std::sin(a * kPi / 180.0);
            double sum = 0.0, far = 0.0;
            for (const auto& p : j.at) {
                const double y = (p[0] - cx) * c + (p[1] - cy) * s;
                sum += y * y;
                far = std::max(far, y);
            }
            if (sum <= 1e-9 * polar) throw MechError("bolts in one line cannot resist a tilting moment; use at least three, not in line");
            worst = std::max(worst, std::abs(j.tilt) * far / sum);
        }
        j.P += worst;
    }
    j.V += std::abs(j.twist) * reach / polar;  // aligned with the direct shear: the worst bolt
}

void solve(Joint& j) {
    const ThreadSize& s = j.s;
    j.At = s.tensile_area();
    j.proof_load = j.At * j.g.proof;
    if (!(j.preload > 0.0)) j.preload = j.preload_fraction * j.proof_load;
    j.Fi = j.preload;
    j.torque = j.K * j.Fi * s.d;

    const double washer = j.washers ? s.washer_t : 0.0;
    std::vector<JointLayer> layers;
    if (washer > 0.0) layers.push_back({washer, 205000.0});
    layers.push_back({j.t1, j.top.E});
    const double above = washer + j.t1;
    if (j.tapped) {
        // The bolt is held on average half a diameter down the tapped hole (Shigley Table 8-7).
        const double into = 0.5 * std::min(j.t2, s.d);
        layers.push_back({into, j.bottom.E});
        j.grip = above + into;
        // Enough thread that the bolt breaks first, and never under one diameter.
        j.need_engagement = std::max(s.d, 1.1 * strip_engagement(s.d, j.proof_load, j.bottom.yield));
        j.length = standard_bolt_length(above + j.need_engagement, s.inch);
        j.engagement = std::min(j.length - above, j.t2);
    } else {
        layers.push_back({j.t2, j.bottom.E});
        if (washer > 0.0) layers.push_back({washer, 205000.0});
        j.grip = above + j.t2 + washer;
        j.length = standard_bolt_length(j.grip + s.nut_height + 2.0 * s.pitch, s.inch);
    }
    j.kb = bolt_stiffness(s, j.g.E, j.grip, j.length - s.thread_length(j.length));
    j.km = member_stiffness(layers, s.d, s.bearing_d);
    j.C = j.kb / (j.kb + j.km);
    const double joint_compliance = 1.0 / j.kb + 1.0 / j.km;
    // Seating of the fresh surfaces, VDI 2230 Table 5: 3 um threads, 3 um per head or nut, 2 um interface.
    j.embed = (j.tapped ? 8e-3 : 11e-3) / joint_compliance;
    if (j.delta_t != 0.0) {
        const double bolt_alpha = j.g.stainless ? 17.0e-6 : 11.7e-6;
        const double lower = j.grip - above - (j.tapped ? 0.0 : washer);
        j.thermal = j.delta_t * (j.top.alpha * j.t1 + j.bottom.alpha * lower - bolt_alpha * (j.t1 + lower)) /
                    joint_compliance;
    }
    j.Fmin = std::max(0.0, j.Fi * (1.0 - j.scatter) - j.embed + std::min(0.0, j.thermal));
    j.Fmax = j.Fi * (1.0 + j.scatter) + std::max(0.0, j.thermal);
    bolt_shares(j);
    j.bolt_max = j.Fi + std::max(0.0, j.thermal) + j.C * j.P;

    // Friction in the threads twists the bolt while it is tightened. The thread share follows from K:
    // T = F (0.159 p + mu (0.577 d2 + Dkm / 2)).
    const double d2 = s.pitch_d(), dkm = 0.5 * (s.bearing_d + s.clearance);
    const double mu_g = std::max(0.0, (j.K * s.d - 0.159155 * s.pitch) / (0.57735 * d2 + 0.5 * dkm));
    const double twist = j.Fi * (0.159155 * s.pitch + 0.57735 * mu_g * d2);
    const double ds = std::sqrt(4.0 * j.At / kPi);
    const double tau = 16.0 * twist / (kPi * std::pow(ds, 3)), sigma = j.Fi / j.At;
    j.tighten_vm = std::sqrt(sigma * sigma + 3.0 * tau * tau);
    // A washer spreads the head load (VDI 2230: Dw + 1.6 hs).
    j.hole_bearing_d = j.washers ? std::min(s.washer_od, s.bearing_d + 1.6 * s.washer_t) : s.bearing_d;
}

void add_checks(const Joint& j, CalcReport& r) {
    const ThreadSize& s = j.s;
    const double sf = j.safety;
    r.check("tightening", "Bolt while tightening", j.tighten_vm, j.g.yield, "MPa", 1.0,
            "Pull plus twist in the bolt at the moment the wrench stops, against its yield strength.",
            "Lower the torque, or use a stronger grade.");
    if (j.P > 0.0) {
        r.check("overload", "Bolt under the working load", j.P, std::max(0.0, j.proof_load - j.Fi - std::max(0.0, j.thermal)) / j.C, "N", sf,
                "How far the pull on each bolt could grow before the bolt reaches its proof load.",
                "Use a larger or stronger bolt, or more bolts.");
        // The whole pull is taken off the clamp. The bolt relieves it by C P only when the load enters right
        // under the head and nut; nearer the joint face it relieves less.
        r.check("separation", "Parts stay clamped", j.P, j.Fmin, "N", sf,
                "The clamp left in the least-tight bolt against the pull trying to open the joint. An open joint "
                "leaks, rattles and breaks bolts by fatigue.",
                "Raise the preload (torque), use larger or more bolts, or a more accurate tightening method.");
        if (j.repeated) {
            // Goodman with the preload held constant (Shigley Eq. 8-38); load cycles between 0 and P.
            // Stronger grades gain nothing in the thread, so the size limit holds as well.
            const double sa = j.C * j.P / (2.0 * j.At), si = (j.Fi + std::max(0.0, j.thermal)) / j.At;
            const double strength = std::min(thread_endurance(s.d),
                j.g.endurance * std::max(0.0, j.g.ultimate - si) / (j.g.ultimate + j.g.endurance));
            r.check("fatigue", "Bolt fatigue", sa, strength, "MPa", sf,
                    "The stress swing each load cycle puts in the bolt against what it survives indefinitely.",
                    "Raise the preload, clamp a longer grip, or use more bolts so each one sees less swing.");
        }
    }
    if (j.V > 0.0) {
        const double grip_force = std::max(0.0, j.Fmin - j.P);
        // Without repeated load a joint that slips still holds: the bolts then bear on the holes.
        r.check("slip", "Friction stops sliding", j.V, j.mu * grip_force, "N", sf,
                "A good joint carries sideways load by friction between the clamped parts, not by the bolt shank.",
                "Raise the preload, add bolts, roughen or clean the faces, or add dowel pins for the sideways load.",
                !j.repeated);
        const double tau = j.V / j.At, sigma = j.P / j.At;
        r.check("bolt_shear", "Bolt shear if it slips", std::sqrt(sigma * sigma + 3.0 * tau * tau), j.g.proof, "MPa",
                sf, "If the parts do slide, the bolt itself must carry the sideways load through its threads.",
                "Use larger, stronger or more bolts.");
        r.check("hole_bearing", "Hole crushing if it slips", j.V / (s.d * std::min(j.t1, j.t2)),
                std::min(j.top.yield, j.bottom.yield), "MPa", sf, "The bolt pressing on the side of its hole.",
                "Use a thicker part, a stronger material or more bolts.");
        if (j.edge > 0.0)
            r.check("tear_out", "Tear-out to the edge", j.V / (2.0 * j.edge * std::min(j.t1, j.t2)),
                    kVonMisesShear * std::min(j.top.yield, j.bottom.yield), "MPa", sf,
                    "The strip of material between the hole and the edge shearing out.",
                    "Move the holes further from the edge; 2 bolt diameters is a good minimum.");
    }
    const double area = kPi / 4.0 * (std::pow(j.hole_bearing_d, 2) - std::pow(s.clearance, 2));
    const double crush = j.tapped ? j.top.ultimate : std::min(j.top.ultimate, j.bottom.ultimate);
    r.check("head_pressure", "Crushing under the head", j.bolt_max / area, crush, "MPa", 1.0,
            "Pressure of the bolt head or washer on the part. Too much and it sinks in and the bolt goes loose.",
            "Add washers, a flange-head bolt, or lower the preload.");
    if (j.tapped)
        r.check("strip", "Thread stripping", j.bolt_max,
                0.5 * kPi * s.d * j.engagement * kVonMisesShear * std::min(j.bottom.yield, j.g.yield), "N", 1.0,
                "Pulling the threads out of the tapped part, or off the bolt when that is the softer one.",
                "Tap deeper, use a threaded insert, or go through with a nut.");
}

std::vector<std::array<double, 2>> make_pattern(const std::string& kind, int n, double circle, double sx, double sy) {
    std::vector<std::array<double, 2>> at;
    if (kind == "circle" && circle > 0.0) {
        for (int i = 0; i < n; ++i)
            at.push_back({0.5 * circle * std::cos(2 * kPi * i / n), 0.5 * circle * std::sin(2 * kPi * i / n)});
    } else if (kind == "rectangle" && sx > 0.0 && sy > 0.0 && n >= 4 && n % 2 == 0) {
        // Corners first, the rest spread along the two long sides.
        const int side = n / 2;
        const double lon = std::max(sx, sy), sho = std::min(sx, sy);
        for (int i = 0; i < side; ++i)
            for (double y : {-0.5, 0.5}) {
                const double a = lon * (static_cast<double>(i) / (side - 1) - 0.5), b = sho * y;
                at.push_back(sx >= sy ? std::array<double, 2>{a, b} : std::array<double, 2>{b, a});
            }
    }
    return at;
}

double closest_spacing(const std::vector<std::array<double, 2>>& at) {
    double least = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < at.size(); ++i)
        for (std::size_t k = i + 1; k < at.size(); ++k)
            least = std::min(least, std::hypot(at[i][0] - at[k][0], at[i][1] - at[k][1]));
    return least;
}

// ---- inputs shared by the joint calculators ------------------------------------------------

using Choices = std::vector<std::pair<std::string, std::string>>;
const Choices kLubrication = {
    {"dry_plated", "Dry, zinc plated (typical new bolt)"}, {"dry_black", "Dry, plain black"},
    {"oiled", "Oiled"}, {"cadmium", "Cadmium plated"}, {"anti_seize", "Anti-seize or moly grease"}};
const Choices kTightening = {
    {"torque_wrench", "Torque wrench"}, {"by_feel", "By feel or impact gun"},
    {"turn_of_nut", "Angle (turn of nut)"}, {"tensioner", "Stretch or hydraulic tensioner"}};
const Choices kGrades = {
    {"8.8", "Metric 8.8 (standard)"}, {"10.9", "Metric 10.9"}, {"12.9", "Metric 12.9"}, {"4.6", "Metric 4.6 (weak)"},
    {"5.8", "Metric 5.8"}, {"A2-70", "Stainless A2-70"}, {"A4-80", "Stainless A4-80"},
    {"SAE5", "SAE Grade 5 (standard inch)"}, {"SAE8", "SAE Grade 8"}, {"SAE2", "SAE Grade 2 (weak)"}};

double nut_factor(const std::string& lubrication) {  // Shigley Table 8-15
    if (lubrication == "dry_black") return 0.30;
    if (lubrication == "oiled") return 0.18;
    if (lubrication == "cadmium") return 0.16;
    if (lubrication == "anti_seize") return 0.12;
    return 0.20;
}

double preload_scatter(const std::string& method, const std::string& lubrication) {  // Bickford; NASA-STD-5020
    if (method == "by_feel") return 0.35;
    if (method == "turn_of_nut") return 0.15;
    if (method == "tensioner") return 0.10;
    return lubrication == "oiled" || lubrication == "anti_seize" ? 0.25 : 0.30;
}

Choices size_choices() {
    Choices c;
    for (const auto& s : thread_sizes()) c.push_back({s.name, s.name});
    return c;
}

CalcField size_field(const char* help) {
    CalcField f{"size", "Bolt size", "text", "", "M8", help, false, size_choices(), false};
    return f;
}

std::vector<CalcField> load_fields() {
    return {
        number_field("tension_n", "Total pull on the joint", "force", 0.0,
                     "Force trying to pull the parts apart along the bolts, for the whole joint. Weight: 1 kg is about 10 N."),
        number_field("shear_n", "Total sideways load", "force", 0.0,
                     "Force trying to slide one part over the other, for the whole joint."),
        number_field("tilt_nm", "Tilting moment", "torque", 0.0,
                     "Moment trying to pry the part off one side, such as a load on a bracket arm: force times distance. Needs a pattern."),
        number_field("twist_nm", "Twisting moment", "torque", 0.0,
                     "Moment trying to spin the part about the pattern centre. Needs a pattern."),
        number_field("pressure_mpa", "Pressure under a cover", "stress", 0.0,
                     "Fluid pressure pushing a cover off. Adds to the pull. 1 bar = 0.1 MPa.", false, true),
        number_field("seal_diameter_mm", "Seal or gasket diameter", "length", json(),
                     "Diameter the pressure acts on.", false, true),
        choice_field("load_type", "Load changes over time?", "steady",
                     {{"steady", "Steady, or changes rarely"}, {"repeated", "Repeats many times (vibration, cycles)"}},
                     "Repeated load can break a bolt by fatigue well below its strength."),
    };
}

std::vector<CalcField> joint_fields() {
    return {
        material_field("top_material", "Part under the bolt head", "steel_a36", "The part the bolt passes through."),
        number_field("top_thickness_mm", "Its thickness", "length", 10.0, "Thickness the bolt clamps in the first part.", true),
        choice_field("fastening", "Other side is", "nut",
                     {{"nut", "Clear hole with a nut"}, {"tapped", "Threaded (tapped) hole"}},
                     "Whether the bolt ends in a nut or screws into the second part."),
        material_field("bottom_material", "Second part", "steel_a36", "The part on the nut side, or the tapped part."),
        number_field("bottom_thickness_mm", "Its thickness", "length", 10.0,
                     "Thickness of the second part; for a tapped hole, the depth available for thread.", true),
        bool_field("washers", "Washers", true, "Flat washers under the head and the nut. They spread the load."),
        choice_field("pattern", "Bolt pattern", "none",
                     {{"none", "Not set"}, {"circle", "Bolt circle"}, {"rectangle", "Rectangle"}},
                     "Where the bolts sit. Needed for tilting or twisting moments."),
        number_field("circle_diameter_mm", "Bolt circle diameter", "length", json(), "Circle through the bolt centres."),
        number_field("spacing_x_mm", "Pattern width (x)", "length", json(), "Distance between the outer bolts in x."),
        number_field("spacing_y_mm", "Pattern height (y)", "length", json(), "Distance between the outer bolts in y."),
        choice_field("lubrication", "Thread condition", "dry_plated", kLubrication,
                     "Friction eats about 90 % of the torque, so this changes the torque a lot."),
        choice_field("tightening", "Tightened with", "torque_wrench", kTightening,
                     "Decides how far the real clamp force may be from the target."),
        choice_field("service", "Joint is", "reusable",
                     {{"reusable", "Taken apart sometimes (75 % of proof)"}, {"permanent", "Permanent (90 % of proof)"}},
                     "Sets the target preload (Shigley Eq. 8-31)."),
        number_field("friction", "Friction between the parts", "ratio", 0.15,
                     "0.15 for bare machined metal, 0.10 if oily, 0.3 or more for blasted steel.", false, true),
        number_field("edge_distance_mm", "Hole centre to part edge", "length", json(),
                     "In the direction of the sideways load. Leave empty to skip the tear-out check.", false, true),
        number_field("temperature_change_c", "Temperature change in service", "temp_delta", 0.0,
                     "From assembly to service. Different metals grow differently and change the clamp.", false, true),
        safety_field(1.5),
    };
}

std::vector<CalcField> joined(std::vector<CalcField> a, const std::vector<CalcField>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

Joint read_joint(const CalcInputs& in) {
    Joint j;
    j.top = in.material("top_material");
    j.bottom = in.material("bottom_material");
    j.t1 = in.num("top_thickness_mm");
    j.t2 = in.num("bottom_thickness_mm");
    if (!(j.t1 > 0.0) || !(j.t2 > 0.0)) throw MechError("both parts need a thickness above zero");
    j.tapped = in.text("fastening") == "tapped";
    j.washers = in.flag("washers");
    j.K = nut_factor(in.text("lubrication"));
    j.scatter = preload_scatter(in.text("tightening"), in.text("lubrication"));
    j.preload_fraction = in.text("service") == "permanent" ? 0.90 : 0.75;
    j.tension = in.num("tension_n");
    j.shear = in.num("shear_n");
    j.tilt = in.num("tilt_nm") * 1000.0;
    j.twist = in.num("twist_nm") * 1000.0;
    if (j.tension < 0.0 || j.shear < 0.0) throw MechError("loads are sizes: give them as positive numbers");
    const double pressure = in.num("pressure_mpa");
    if (pressure < 0.0) throw MechError("pressure_mpa must not be negative");
    if (pressure > 0.0) {
        if (!in.has("seal_diameter_mm") || !(in.num("seal_diameter_mm") > 0.0))
            throw MechError("pressure needs seal_diameter_mm, the diameter it acts on");
        j.tension += pressure * kPi / 4.0 * std::pow(in.num("seal_diameter_mm"), 2);
    }
    j.repeated = in.text("load_type") == "repeated";
    j.mu = in.num("friction");
    if (!(j.mu > 0.0) || j.mu > 1.0) throw MechError("friction must be between 0 and 1");
    j.edge = in.num("edge_distance_mm", 0.0);
    j.delta_t = in.num("temperature_change_c");
    j.safety = in.num("safety_factor");
    return j;
}

void set_pattern(Joint& j, const CalcInputs& in) {
    const std::string kind = in.text("pattern");
    if (kind == "circle" && !(in.num("circle_diameter_mm", 0.0) > 0.0))
        throw MechError("a bolt circle needs circle_diameter_mm");
    if (kind == "rectangle" && (!(in.num("spacing_x_mm", 0.0) > 0.0) || !(in.num("spacing_y_mm", 0.0) > 0.0)))
        throw MechError("a rectangle needs spacing_x_mm and spacing_y_mm");
    j.at = make_pattern(kind, j.count, in.num("circle_diameter_mm", 0.0), in.num("spacing_x_mm", 0.0),
                        in.num("spacing_y_mm", 0.0));
    if (kind == "rectangle" && j.at.empty()) throw MechError("a rectangular pattern needs an even number of bolts, at least 4");
}

double ftlb(double nmm) { return nmm / 1000.0 / 1.3558179483; }

std::string torque_text(double nmm) {
    return fmt(nmm / 1000.0, 3) + " N·m (" + fmt(ftlb(nmm), 3) + " ft-lbf)";
}

// "1 3/4 in"; standard inch lengths are whole eighths.
std::string inch_text(double mm) {
    const int eighths = static_cast<int>(std::lround(mm / kIn * 8.0)), whole = eighths / 8, part = eighths % 8;
    static const char* names[] = {"", "1/8", "1/4", "3/8", "1/2", "5/8", "3/4", "7/8"};
    return (whole ? std::to_string(whole) + (part ? " " : "") : "") + names[part] + " in";
}

std::string bolt_text(const Joint& j) {
    return j.s.inch ? j.s.name + " x " + inch_text(j.length) + ", " + j.g.id
                    : j.s.name + (j.s.name.find('x') == std::string::npos ? "" : " ") + " x " + fmt(j.length) +
                          " mm, " + (j.g.stainless ? "" : "class ") + j.g.id;
}

void joint_steps(const Joint& j, CalcReport& r) {
    const ThreadSize& s = j.s;
    const char* src = "Shigley";
    r.step("Stress area of the thread", s.inch ? "At = π/4 (d - 0.9743 p)²" : "At = π/4 (d - 0.9382 p)²",
           "π/4 (" + fmt(s.d) + " - " + (s.inch ? "0.9743" : "0.9382") + " x " + fmt(s.pitch) + ")²", j.At, "mm²",
           s.inch ? "ASME B1.1" : "ISO 898-1");
    r.step("Proof load, the most the bolt takes without stretching for good", "Fp = At Sp",
           fmt(j.At) + " x " + fmt(j.g.proof), j.proof_load, "N", s.inch ? "SAE J429" : "ISO 898-1 / ISO 3506-1");
    r.step("Preload, the clamp force to aim for", "Fi = " + fmt(j.Fi / j.proof_load, 3) + " Fp",
           fmt(j.Fi / j.proof_load, 3) + " x " + fmt(j.proof_load), j.Fi, "N", "Shigley Eq. 8-31");
    r.step("Tightening torque", "T = K Fi d", fmt(j.K) + " x " + fmt(j.Fi) + " x " + fmt(s.d) + " / 1000",
           j.torque / 1000.0, "N·m", "Shigley Eq. 8-27, Table 8-15");
    r.step("Bolt stress while tightening", "σ' = √(σ² + 3τ²)", "Fi/At = " + fmt(j.Fi / j.At) + " MPa plus thread twist",
           j.tighten_vm, "MPa", "VDI 2230");
    r.step("Bolt stiffness", "kb = Ad At E / (Ad lt + At ld)", "grip " + fmt(j.grip) + " mm", j.kb / 1000.0, "kN/mm",
           "Shigley Eq. 8-17");
    r.step("Clamped-part stiffness", "1/km = Σ ln[...] / (0.5774 π E d)", "30° pressure cones", j.km / 1000.0,
           "kN/mm", "Shigley Eq. 8-20");
    r.step("Share of an outside pull the bolt feels", "C = kb / (kb + km)",
           fmt(j.kb / 1000.0) + " / (" + fmt(j.kb / 1000.0) + " + " + fmt(j.km / 1000.0) + ")", j.C, "", "Shigley Eq. 8-23");
    r.step("Least preload after seating" + std::string(j.thermal < 0.0 ? " and temperature" : ""),
           "Fmin = Fi (1 - scatter) - Fseat", fmt(j.Fi) + " x (1 - " + fmt(j.scatter) + ") - " + fmt(j.embed) +
           (j.thermal < 0.0 ? " - " + fmt(-j.thermal) : ""), j.Fmin, "N", "VDI 2230 Table 5; NASA-STD-5020");
    if (j.P > 0.0)
        r.step("Pull on the worst bolt", j.tilt != 0.0 ? "P = F/n + M y / Σy²" : "P = F / n",
               fmt(j.tension) + " / " + std::to_string(j.count) + (j.tilt != 0.0 ? " + tilt" : ""), j.P, "N", src);
    if (j.V > 0.0)
        r.step("Sideways load on the worst bolt", j.twist != 0.0 ? "V = F/n + T r / Σr²" : "V = F / n",
               fmt(j.shear) + " / " + std::to_string(j.count) + (j.twist != 0.0 ? " + twist" : ""), j.V, "N",
               "Shigley Eq. 8-56, 8-57");
    if (j.P > 0.0)
        r.step("Force in the bolt in service", j.thermal > 0.0 ? "Fb = Fi + Ft + C P" : "Fb = Fi + C P",
               fmt(j.Fi) + (j.thermal > 0.0 ? " + " + fmt(j.thermal) : "") + " + " + fmt(j.C) + " x " + fmt(j.P), j.bolt_max, "N", "Shigley Eq. 8-24");
}

void joint_answer(const Joint& j, CalcReport& r) {
    const ThreadSize& s = j.s;
    r.result("torque_nm", "Tightening torque", j.torque / 1000.0, "N·m", "torque",
             "On the threads as described; " + fmt(ftlb(j.torque), 3) + " ft-lbf");
    r.result("preload_n", "Preload per bolt", j.Fi, "N", "force",
             "Expect " + fmt(j.Fmin, 3) + " to " + fmt(j.Fmax, 3) + " N in practice");
    r.result("preload_percent_proof", "Preload, share of proof load", 100.0 * j.Fi / j.proof_load, "%", "");
    r.result("bolt_stress_mpa", "Bolt stress in service", j.bolt_max / j.At, "MPa", "stress");
    r.result("bolt_length_mm", "Bolt length to buy", j.length, "mm", "length",
             s.inch ? inch_text(j.length) : "Standard length");
    r.result("clearance_hole_mm", "Clearance hole", s.clearance, "mm", "length", "Normal fit");
    if (j.tapped) {
        r.result("tap_drill_mm", "Tap drill", s.tap_drill(), "mm", "length");
        r.result("thread_engagement_mm", "Thread engagement", j.engagement, "mm", "length",
                 "Needs at least " + fmt(j.need_engagement, 3) + " mm");
    }
    r.result("load_share", "Bolt's share of outside pull", j.C, "", "");
    // One study.bolts entry (sim/fea_bolts.h), complete but for the two seat points.
    r.data["fea_bolt"] = {{"size", s.name}, {"grade", j.g.id}, {"preload_n", j.Fi},
                          {"washers", j.washers}, {"tapped", j.tapped}};
    if (j.tapped) r.data["fea_bolt"]["engagement_mm"] = j.engagement;
    r.data["drawing"] = {{"d_mm", s.d}, {"head_mm", s.across_flats}, {"nut_height_mm", s.nut_height},
                         {"washer_od_mm", j.washers ? s.washer_od : 0.0}, {"washer_t_mm", j.washers ? s.washer_t : 0.0},
                         {"hole_mm", s.clearance}, {"top_mm", j.t1}, {"bottom_mm", j.t2}, {"tapped", j.tapped},
                         {"length_mm", j.length}, {"engagement_mm", j.engagement}, {"count", j.count},
                         {"pattern", j.at}};
    const std::string head = std::to_string(j.count) + " x ";
    json shop = json::array({head + "hex bolt " + bolt_text(j)});
    if (!j.tapped) shop.push_back(head + "hex nut " + s.name + (s.inch ? "" : ", same class as the bolt"));
    if (j.washers) shop.push_back(std::to_string(j.count * (j.tapped ? 1 : 2)) + " x flat washer for " + s.name);
    r.data["shopping_list"] = shop;
}

void joint_notes(const Joint& j, CalcReport& r) {
    if (j.P > 0.0)
        r.assume("Prying is not included: a thin or flexible part bends and levers on the bolts, which can raise their pull "
                 "well above the " + fmt(j.P, 3) + " N used here. Check flexible flanges and brackets with contact FEA.");
    if (j.tension > 0.0 || j.tilt != 0.0)
        r.assume("The parts touch metal to metal. A soft gasket changes the load share and the clamp it needs, and is not covered.");
    r.assume("Friction factor K = " + fmt(j.K) + " for the thread condition chosen; the real preload may be " +
             fmt(100 * j.scatter) + " % either way.");
    r.assume("Threads lie in the sliding plane, the weaker case for shear.");
    if (j.repeated) r.assume("Fatigue covers a pull that repeats, for threads rolled before heat treatment. A repeated sideways load is only safe while friction holds it.");
    if (j.repeated && j.g.endurance_estimated)
        r.assume("The fatigue strength of this grade is estimated at 0.155 of its tensile strength, the ratio of Shigley Table 8-17.");
    if (j.Fmax / j.At > j.g.yield)
        r.warn("The tightest bolts could reach yield with this tightening method. Use a torque wrench on oiled threads, or aim lower.");
    if (j.tapped && j.engagement < j.need_engagement * 0.999)
        r.warn("The tapped part is too shallow: " + fmt(j.t2) + " mm available, " + fmt(j.need_engagement, 3) +
               " mm wanted. Use a nut, a threaded insert or a thicker part.");
    if (j.tapped && j.length - (j.washers ? j.s.washer_t : 0.0) - j.t1 > j.t2)
        r.warn("The bolt is longer than the tapped part is deep. It would bottom out in a blind hole; tap through or cut it.");
    for (const CalcMaterial* m : {&j.top, &j.bottom})
        if (m->E < 20000.0) {
            r.warn(m->name + " creeps: a bolt clamped on plastic loses its preload in days. Use a metal sleeve or "
                   "insert so the bolt clamps metal, and do not rely on friction or on the torque above.");
            break;
        }
    if (j.delta_t != 0.0) {
        if (j.top.alpha == 0.0 || j.bottom.alpha == 0.0)
            r.warn("No thermal expansion is known for one of the parts, so the temperature effect is incomplete.");
        else r.assume("Temperature changes the preload by about " + fmt(j.thermal, 3) + " N.");
    }
    const double gap = closest_spacing(j.at);
    if (std::isfinite(gap)) {
        r.result("bolt_spacing_mm", "Bolt spacing", gap, "mm", "length", "3 to 6 diameters keeps the clamp even");
        if (gap < 2.5 * j.s.d) r.warn("The bolts are closer than 2.5 diameters; a wrench will not fit and the holes weaken each other.");
        else if (gap > 10.0 * j.s.d && j.tension > 0.0)
            r.warn("The bolts are more than 10 diameters apart; the clamp between them will be uneven. Fine for a bracket, not for a seal.");
    }
    if (j.g.stainless) r.advise("Stainless threads gall: use anti-seize and turn slowly, and choose the anti-seize torque here.");
    if (j.repeated) r.advise("For vibration use a thread locker, prevailing-torque nuts or wedge washers. Split lock washers do not help.");
    if (j.count > 2) r.advise("Tighten in a star pattern in three passes: about 30 %, 70 %, then full torque.");
    if (j.K >= 0.2) r.advise("Oil or anti-seize lowers the torque needed. Recalculate if you lubricate; do not keep the dry torque.");
    r.advise("Keep hole centres at least 1.5 diameters, better 2, from any edge (" + fmt(2.0 * j.s.d) + " mm here).");
}

// Every bolt in tension, N, for a summary line.
std::string worst_line(const CalcReport& r) {
    const json* g = r.governing();
    if (!g) return "";
    return "Tightest margin: " + (*g)["name"].get<std::string>() + ", safety factor " +
           fmt((*g)["safety_factor"].get<double>(), 3) + " (wants " + fmt((*g)["required"].get<double>(), 3) + ").";
}

std::string failing_fix(const CalcReport& r) {
    const json* g = r.governing();
    return g ? (*g)["fix"].get<std::string>() : std::string();
}

json run_joint(const CalcInputs& in) {
    Joint j = read_joint(in);
    j.s = find_thread(in.text("size"));
    j.g = find_grade(in.text("grade"), j.s.d);
    j.count = in.integer("count");
    if (j.count < 1 || j.count > 200) throw MechError("count must be 1 to 200");
    if (in.has("torque_nm") && in.has("preload_n")) throw MechError("give torque_nm or preload_n, not both");
    if (in.has("torque_nm")) j.preload = in.num("torque_nm") * 1000.0 / (j.K * j.s.d);
    if (in.has("preload_n")) j.preload = in.num("preload_n");
    if ((in.has("torque_nm") || in.has("preload_n")) && !(j.preload > 0.0))
        throw MechError("the torque or preload must be above zero");
    set_pattern(j, in);
    solve(j);
    CalcReport r;
    joint_answer(j, r);
    add_checks(j, r);
    joint_steps(j, r);
    joint_notes(j, r);
    if (j.s.inch != j.g.inch && !j.g.stainless)
        r.warn("Inch sizes come in SAE grades and metric sizes in classes such as 8.8; check that this bolt exists.");
    const std::string v = r.verdict();
    std::string line = v == "pass" ? "This joint holds. " : v == "marginal" ? "This joint holds, but with less margin than you asked for. "
                                                                          : "This joint is not strong enough. ";
    if (v != "fail") line += "Tighten each " + j.s.name + " " + j.g.id + " to " + torque_text(j.torque) + ". ";
    line += worst_line(r);
    if (v != "pass") line += " " + failing_fix(r);
    return r.finish("bolted_joint", in, line);
}

json run_select(const CalcInputs& in) {
    const Joint base = read_joint(in);
    if (!(base.tension > 0.0) && !(base.shear > 0.0) && base.tilt == 0.0 && base.twist == 0.0)
        throw MechError("give at least one load: tension_n, shear_n, tilt_nm, twist_nm or pressure_mpa");
    const std::string series = in.text("series"), kind = in.text("pattern"), only = in.text("grade");
    std::vector<int> counts;
    if (in.has("count")) counts = {in.integer("count")};
    else if (kind == "rectangle") counts = {4, 6, 8, 10, 12};
    else if (base.tilt != 0.0) counts = {3, 4, 6, 8, 10, 12, 16};
    else counts = {2, 3, 4, 6, 8, 10, 12, 16};
    if (counts[0] < 1 || counts[0] > 200) throw MechError("count must be 1 to 200");
    std::vector<std::string> grades = {only};
    if (only == "any") {
        if (series == "inch") grades = {"SAE5", "SAE8"};
        else if (series == "stainless") grades = {"A2-70", "A4-80"};
        else grades = {"8.8", "10.9", "12.9"};
    }
    const bool in_inches = only == "any" ? series == "inch" : find_grade(only, 10.0).inch;
    const double largest = in.num("max_size_mm", 1e9);

    struct Option {
        Joint j;
        json worst;
        double score = 0.0;
        std::string verdict;
    };
    std::vector<Option> found;
    Option nearest;  // least short of what was asked, when nothing passes
    double nearest_margin = -1.0;
    for (int n : counts)
        for (const std::string& grade : grades)
            for (const ThreadSize& s : thread_sizes()) {
                if (s.inch != in_inches || !s.common || s.d > largest) continue;
                Joint j = base;
                j.s = s;
                j.g = find_grade(grade, s.d);
                j.count = n;
                set_pattern(j, in);
                if (closest_spacing(j.at) < 3.0 * s.d) break;  // larger bolts only get tighter
                solve(j);
                if (j.tapped && j.engagement < j.need_engagement * 0.999) continue;
                CalcReport r;
                add_checks(j, r);
                const json* g = r.governing();
                const double margin = g ? (*g)["safety_factor"].get<double>() / (*g)["required"].get<double>() : 0.0;
                Option o{j, g ? *g : json(), 0.0, r.verdict()};
                // Metal bought and holes made: a rough cost that prefers few, ordinary bolts.
                o.score = n * (j.g.cost * s.d * s.d + 60.0);
                if (margin > nearest_margin) {
                    nearest_margin = margin;
                    nearest = o;
                }
                if (o.verdict != "pass") continue;
                found.push_back(std::move(o));
                break;  // the smallest size that passes for this count and grade
            }
    if (found.empty()) {
        if (nearest_margin < 0.0)
            throw MechError("no standard bolt fits: the pattern is too small for this many bolts at 3 diameters apart, "
                            "or the tapped part is too thin. Enlarge the pattern, use fewer bolts, or use nuts");
        throw MechError("no bolt in this series passes. The closest is " + std::to_string(nearest.j.count) + " x " +
                        nearest.j.s.name + " " + nearest.j.g.id + ", limited by " +
                        nearest.worst["name"].get<std::string>() + " (safety factor " +
                        fmt(nearest.worst["safety_factor"].get<double>(), 3) + ", wants " +
                        fmt(nearest.worst["required"].get<double>(), 3) + "). " +
                        nearest.worst["fix"].get<std::string>());
    }
    std::stable_sort(found.begin(), found.end(), [](const Option& a, const Option& b) { return a.score < b.score; });

    Joint j = found.front().j;
    CalcReport r;
    r.result_text("recommended", "Use", std::to_string(j.count) + " x " + j.s.name + " " + j.g.id);
    joint_answer(j, r);
    add_checks(j, r);
    joint_steps(j, r);
    joint_notes(j, r);
    json options = json::array();
    for (std::size_t i = 0; i < found.size() && i < 8; ++i) {
        const Joint& o = found[i].j;
        options.push_back({{"count", o.count}, {"size", o.s.name}, {"grade", o.g.id}, {"length_mm", o.length},
                           {"torque_nm", o.torque / 1000.0}, {"preload_n", o.Fi},
                           {"limited_by", found[i].worst["name"]},
                           {"safety_factor", found[i].worst["safety_factor"]}});
    }
    r.data["options"] = options;
    r.assume("Options are ranked by a rough cost: bolt metal, grade, and one hole per bolt.");
    if (j.count == 2 && kind == "none")
        r.advise("Two bolts carry the load, but a part on two bolts can still rock. Use three or four where it must stay flat.");
    return r.finish("bolt_select", in,
                    "Use " + std::to_string(j.count) + " x " + bolt_text(j) + ", tightened to " +
                        torque_text(j.torque) + ". " + worst_line(r));
}

json run_torque(const CalcInputs& in) {
    const ThreadSize s = find_thread(in.text("size"));
    const BoltGrade g = find_grade(in.text("grade"), s.d);
    if (in.has("torque_nm") && in.has("preload_n")) throw MechError("give torque_nm or preload_n, not both");
    Joint j;
    j.s = s;
    j.g = g;
    j.K = in.has("nut_factor") ? in.num("nut_factor") : nut_factor(in.text("lubrication"));
    if (!(j.K > 0.03) || j.K > 0.6) throw MechError("nut_factor must be between 0.03 and 0.6");
    j.scatter = preload_scatter(in.text("tightening"), in.text("lubrication"));
    j.preload_fraction = in.text("service") == "permanent" ? 0.90 : 0.75;
    if (in.has("torque_nm")) j.preload = in.num("torque_nm") * 1000.0 / (j.K * s.d);
    if (in.has("preload_n")) j.preload = in.num("preload_n");
    if ((in.has("torque_nm") || in.has("preload_n")) && !(j.preload > 0.0))
        throw MechError("the torque or preload must be above zero");
    j.top = j.bottom = calc_material("steel_a36");
    j.t1 = j.t2 = s.d;
    solve(j);
    CalcReport r;
    r.result("torque_nm", "Tightening torque", j.torque / 1000.0, "N·m", "torque", fmt(ftlb(j.torque), 3) + " ft-lbf");
    r.result("preload_n", "Clamp force (preload)", j.Fi, "N", "force",
             "Between " + fmt(j.Fi * (1 - j.scatter), 3) + " and " + fmt(j.Fi * (1 + j.scatter), 3) + " N with this method");
    r.result("preload_percent_proof", "Share of proof load", 100.0 * j.Fi / j.proof_load, "%", "");
    r.result("bolt_stress_mpa", "Bolt tension stress", j.Fi / j.At, "MPa", "stress");
    r.result("stress_area_mm2", "Stress area", j.At, "mm²", "");
    r.result("max_torque_nm", "An average bolt yields at", j.torque / 1000.0 * j.g.yield / j.tighten_vm, "N·m", "torque",
             "Not a target: friction varies, so some bolts yield up to " + fmt(100 * j.scatter) + " % earlier");
    r.check("tightening", "Bolt while tightening", j.tighten_vm, g.yield, "MPa", 1.0,
            "Pull plus twist in the bolt at the moment the wrench stops, against its yield strength.",
            "Lower the torque or use a stronger grade.");
    r.check("proof", "Clamp force against proof load", j.Fi, j.proof_load, "N", 1.05,
            "Past the proof load the bolt stretches for good.", "Lower the torque or use a stronger grade.");
    joint_steps(j, r);
    // The stiffness steps describe a made-up joint here; this calculator is about the bolt alone.
    json kept = json::array();
    for (std::size_t i = 0; i < 5; ++i) kept.push_back(r.steps[i]);
    r.steps = kept;
    r.assume("Nut factor K = " + fmt(j.K) + ". It is the largest uncertainty: test it with a sample joint when it matters.");
    if (j.Fi < 0.5 * j.proof_load) r.warn("This is a low preload. Loose bolts work loose and fatigue; 75 % of proof load is normal.");
    r.advise("Torque set for dry threads over-tightens oiled ones by up to 60 %. Choose the thread condition you will really have.");
    return r.finish("bolt_torque", in,
                    "Tighten " + s.name + " " + g.id + " to " + torque_text(j.torque) + " for about " +
                        fmt(j.Fi / 1000.0, 3) + " kN of clamp force.");
}

json run_tapped(const CalcInputs& in) {
    const ThreadSize s = find_thread(in.text("size"));
    const BoltGrade g = find_grade(in.text("grade"), s.d);
    const CalcMaterial m = in.material("material");
    const double proof = s.tensile_area() * g.proof;
    const double soft = std::min(m.yield, g.yield);  // the bolt's own thread strips when it is the softer one
    const double equal = strip_engagement(s.d, proof, soft);
    const double want = std::max(s.d, 1.1 * equal);
    const double have = in.num("engagement_mm", want);
    if (!(have > 0.0)) throw MechError("engagement_mm must be above zero");
    CalcReport r;
    r.result("engagement_mm", "Thread engagement to use", want, "mm", "length", fmt(want / s.d, 3) + " bolt diameters");
    r.result("tap_drill_mm", "Tap drill", s.tap_drill(), "mm", "length");
    r.result("drill_depth_mm", "Drill depth, blind hole", want + 4.0 * s.pitch, "mm", "length", "Thread plus four pitches for the tap's lead");
    r.result("strip_force_n", "Force that strips the thread", 0.5 * kPi * s.d * have * kVonMisesShear * soft, "N", "force",
             "At " + fmt(have, 3) + " mm engagement");
    r.step("Proof load of the bolt", "Fp = At Sp", fmt(s.tensile_area()) + " x " + fmt(g.proof), proof, "N", "ISO 898-1 / SAE J429");
    r.step("Engagement where the bolt breaks before the thread strips", "Le = Fp / (0.5 π d x 0.577 Sy)",
           fmt(proof) + " / (0.5 π x " + fmt(s.d) + " x 0.577 x " + fmt(soft) + ")", equal, "mm", "Shigley 8-5");
    r.check("strip", "Thread stripping", proof, 0.5 * kPi * s.d * have * kVonMisesShear * soft, "N", 1.1,
            "A bolt that breaks can be replaced; a stripped part is scrap. So the thread should outlast the bolt.",
            "Tap deeper, use a threaded insert, or a coarser thread.");
    r.assume("The first threads carry most of the load; a uniform shear stress over half the thread cylinder allows for that.");
    if (want > 2.5 * s.d) r.advise("More than 2.5 diameters of thread is hard to tap and adds little. Use a steel threaded insert.");
    if (m.E < 20000.0) r.warn("Threads tapped in plastic wear and creep. Use a brass heat-set insert or a nut.");
    return r.finish("tapped_hole", in,
                    "Tap " + s.name + " at least " + fmt(want, 3) + " mm deep in " + m.name + " (drill " +
                        fmt(s.tap_drill()) + " mm).");
}

json run_pin(const CalcInputs& in) {
    const double F = in.num("force_n"), d = in.num("pin_diameter_mm"), t = in.num("lug_thickness_mm"),
                 w = in.num("lug_width_mm"), a = in.num("edge_distance_mm"), side = in.num("fork_thickness_mm"),
                 gap = in.num("gap_mm"), sf = in.num("safety_factor");
    for (double v : {F, d, t, w, a, side}) if (!(v > 0.0)) throw MechError("force and sizes must be above zero");
    if (gap < 0.0) throw MechError("gap_mm must not be negative");
    if (w <= d) throw MechError("the lug must be wider than the pin");
    const CalcMaterial pin = in.material("pin_material"), lug = in.material("lug_material");
    CalcReport r;
    const double A = kPi * d * d / 4.0, tau = F / (2.0 * A);
    const double M = F / 2.0 * (side / 2.0 + gap + t / 4.0), bend = 32.0 * M / (kPi * d * d * d);
    r.step("Pin shear, two planes", "τ = F / (2 A)", fmt(F) + " / (2 x " + fmt(A) + ")", tau, "MPa", "Shigley 8-11");
    r.step("Pin bending", "σ = 32 M / (π d³), M = F/2 (b/2 + g + t/4)", "M = " + fmt(M) + " N·mm", bend, "MPa",
           "Load spread evenly along each bearing length");
    r.step("Bearing pressure in the lug", "σb = F / (d t)", fmt(F) + " / (" + fmt(d) + " x " + fmt(t) + ")", F / (d * t), "MPa", "Shigley 8-11");
    r.step("Tension across the hole", "σ = F / ((w - d) t)", fmt(F) + " / ((" + fmt(w) + " - " + fmt(d) + ") x " + fmt(t) + ")",
           F / ((w - d) * t), "MPa", "Shigley 8-11");
    r.step("Tear-out", "τ = F / (2 a t)", fmt(F) + " / (2 x " + fmt(a) + " x " + fmt(t) + ")", F / (2 * a * t), "MPa", "Shigley 8-11");
    r.check("pin_shear", "Pin shear", tau, kVonMisesShear * pin.yield, "MPa", sf, "The pin being cut in two places.", "Use a thicker or stronger pin.");
    r.check("pin_bending", "Pin bending", bend, pin.yield, "MPa", sf, "The pin bowing between the fork arms.", "Close the gap, or use a thicker pin.");
    r.check("bearing", "Lug hole crushing", F / (d * t), lug.yield, "MPa", sf, "The hole stretching into an oval.", "Use a thicker lug, a larger pin or a bushing.");
    r.check("fork_bearing", "Fork hole crushing", F / (2 * d * side), lug.yield, "MPa", sf, "Each fork arm carries half the load.", "Use thicker fork arms.");
    r.check("net_tension", "Lug breaking across the hole", F / ((w - d) * t), lug.yield, "MPa", sf, "The metal left beside the hole.", "Make the lug wider or thicker.");
    r.check("tear_out", "Pin tearing out the end", F / (2 * a * t), kVonMisesShear * lug.yield, "MPa", sf, "The metal between the hole and the end of the lug.", "Move the hole further from the end.");
    const json& worst = *r.governing();
    r.result("max_force_n", "Load it can carry", F * worst["safety_factor"].get<double>() / sf, "N", "force", "At the safety factor asked");
    r.result("pin_shear_mpa", "Pin shear stress", tau, "MPa", "stress");
    r.result("pin_bending_mpa", "Pin bending stress", bend, "MPa", "stress");
    r.assume("Steady load. For a load that repeats, check fatigue at the hole edge, where stress is about 3 times higher.");
    const std::string v = r.verdict();
    return r.finish("pin_joint", in, std::string(v == "pass" ? "This pin joint holds. " : v == "marginal" ? "It holds, with less margin than asked. " : "This pin joint is too weak. ") +
                    worst_line(r) + (v == "pass" ? "" : " " + failing_fix(r)));
}

}  // namespace

std::vector<CalcDef> fastener_calcs() {
    const CalcField grade = choice_field("grade", "Bolt grade", "8.8", kGrades, "Marked on the bolt head. 8.8 and SAE Grade 5 are the usual choices.");
    std::vector<CalcField> joint = {
        size_field("Such as M8, M10x1.25 (fine) or 3/8-16."), grade,
        integer_field("count", "Number of bolts", 4, "How many bolts share the load.")};
    joint = joined(joined(joint, load_fields()), joint_fields());
    joint.push_back(number_field("torque_nm", "Torque used instead", "torque", json(), "To check a torque you already have. Empty: the recommended preload.", false, true));
    joint.push_back(number_field("preload_n", "Preload used instead", "force", json(), "To check a preload you already have.", false, true));

    std::vector<CalcField> select = joined(load_fields(), joint_fields());
    select.push_back(choice_field("series", "Bolt family", "metric", {{"metric", "Metric"}, {"inch", "Inch (SAE)"}, {"stainless", "Metric stainless"}}, "Which bolts you can buy."));
    Choices any = {{"any", "Any (pick for me)"}};
    any.insert(any.end(), kGrades.begin(), kGrades.end());
    select.push_back(choice_field("grade", "Bolt grade", "any", any, "Leave on Any unless you must use one grade.", true));
    select.push_back(integer_field("count", "Number of bolts", json(), "Leave empty to have it chosen.", false, true));
    select.push_back(number_field("max_size_mm", "Largest bolt allowed", "length", json(), "Bolt diameter limit, if space is tight.", false, true));

    return {
        {"bolt_select", "Pick bolts for a load", "Bolts", "Which bolts to buy, how many, how long, and the torque.",
         "You know the load and the parts, but not the bolt.", select, run_select},
        {"bolted_joint", "Check a bolted joint", "Bolts", "Every way a bolted joint can fail, with the torque to use.",
         "You have a bolt in mind and want to know if it holds.", joint, run_joint},
        {"bolt_torque", "Torque and preload", "Bolts", "Torque for a clamp force, or the clamp force a torque gives.",
         "You only need a torque spec.",
         {size_field("Such as M8, M10x1.25 (fine) or 3/8-16."), grade,
          choice_field("lubrication", "Thread condition", "dry_plated", kLubrication, "Friction eats about 90 % of the torque, so this changes the torque a lot."),
          choice_field("tightening", "Tightened with", "torque_wrench", kTightening, "Decides how far the real clamp force may be from the target."),
          choice_field("service", "Joint is", "reusable", {{"reusable", "Taken apart sometimes (75 % of proof)"}, {"permanent", "Permanent (90 % of proof)"}}, "Sets the target preload."),
          number_field("torque_nm", "I already have a torque", "torque", json(), "Gives the clamp force it produces."),
          number_field("preload_n", "I need this clamp force", "force", json(), "Gives the torque for it."),
          number_field("nut_factor", "Nut factor K", "ratio", json(), "Measured or from the bolt maker; replaces the thread condition.", false, true)},
         run_torque},
        {"tapped_hole", "Tapped hole depth", "Bolts", "How deep to tap so the bolt breaks before the thread strips.",
         "A bolt screws into a part, especially aluminum or plastic.",
         {size_field("Such as M6 or 1/4-20."), grade, material_field("material", "Tapped part", "aluminum_6061_t6", "Material the thread is cut in."),
          number_field("engagement_mm", "Thread depth you have", "length", json(), "Empty: use the recommended depth.")},
         run_tapped},
        {"pin_joint", "Pin and clevis joint", "Joints", "Pin shear and bending, and every way the lug can fail.",
         "Two parts pivot on a pin, as in a clevis, hinge or rod end.",
         {number_field("force_n", "Pull on the joint", "force", json(), "Load carried through the pin.", true),
          number_field("pin_diameter_mm", "Pin diameter", "length", 10.0, "Diameter of the pin."),
          material_field("pin_material", "Pin material", "steel_1045", "Usually harder than the lug."),
          material_field("lug_material", "Lug and fork material", "steel_a36", "Material of the parts the pin passes through."),
          number_field("lug_thickness_mm", "Middle lug thickness", "length", 10.0, "Thickness of the single, centre part."),
          number_field("fork_thickness_mm", "Each fork arm thickness", "length", 6.0, "Thickness of one outer arm."),
          number_field("gap_mm", "Gap between them", "length", 0.5, "Clearance on each side of the lug. Gaps bend the pin."),
          number_field("lug_width_mm", "Lug width at the hole", "length", 25.0, "Across the hole, square to the pull."),
          number_field("edge_distance_mm", "Hole centre to end", "length", 15.0, "In the direction of the pull."),
          safety_field(2.0)},
         run_pin},
    };
}

}  // namespace mechanical
}  // namespace chudware
