// See steel.h. Equation numbers are those of ANSI/AISC 360-16.

#include "structural/steel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

namespace chudware::structural {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kE = 200000.0;
constexpr double kG = 77200.0;
constexpr double kPhi = 0.90;

// Critical stress for the governing axis, or 0 when a length or the section is not known.
// `torsional` is the elastic twisting stress of the section, if it can govern.
double column_stress(const SteelStrength& s, const SteelLengths& l, double fy,
                     double torsional = std::numeric_limits<double>::infinity()) {
    if (std::min({l.column_major, l.column_minor, s.i_major_mm4, s.i_minor_mm4}) <= 0.0) return 0.0;
    const double fe = std::min(
        torsional, kPi * kPi * kE / s.area_mm2 *
                       std::min(s.i_major_mm4 / (l.column_major * l.column_major),
                                s.i_minor_mm4 / (l.column_minor * l.column_minor)));  // E3-4
    return fy / fe <= 2.25 ? std::pow(0.658, fy / fe) * fy           // E3-2
                           : 0.877 * fe;                             // E3-3
}

// Width lost by a slender wall (E7-2, E7-3); limit is lambda_r of Table B4.1a.
double lost_width(double width, double thickness, double limit, double c1, double c2, double fy,
                  double fcr) {
    const double slenderness = width / thickness;
    if (slenderness <= limit * std::sqrt(fy / fcr)) return 0.0;
    const double elastic = std::pow(c2 * limit / slenderness, 2) * fy;  // E7-5
    const double root = std::sqrt(elastic / fcr);
    return width * (1.0 - std::min(1.0, (1.0 - c1 * root) * root));
}

double lerp(double at_p, double at_r, double x, double p, double r) {
    return at_p - (at_p - at_r) * (x - p) / (r - p);
}

void rolled_i(const nlohmann::json& s, double fy, const SteelLengths& lengths,
              SteelStrength& out) {
    const double d = s.at("d"), bf = s.at("bf"), tf = s.at("tf"), tw = s.at("tw");
    const double zx = s.at("Zx"), zy = s.at("Zy"), sx = s.at("Sx"), sy = s.at("Sy");
    const double j = s.at("J"), cw = s.at("Cw");
    const double root = std::sqrt(kE / fy);
    const double flange = bf / (2.0 * tf);
    // Clear web height without the fillets, so slightly too tall: the safe side.
    const double h = d - 2.0 * tf;

    // E4-2; matters only when a column's braces do not also stop it twisting.
    const double twist = lengths.beam > 0.0
        ? (kPi * kPi * kE * cw / (lengths.beam * lengths.beam) + kG * j) /
              (out.i_major_mm4 + out.i_minor_mm4)
        : std::numeric_limits<double>::infinity();
    if (const double fcr = column_stress(out, lengths, fy, twist)) {
        const double effective =
            out.area_mm2 - 4.0 * tf * lost_width(bf / 2.0, tf, 0.56 * root, 0.22, 1.49, fy, fcr) -
            tw * lost_width(h, tw, 1.49 * root, 0.18, 1.31, fy, fcr);
        out.compression_n = kPhi * fcr * effective;  // E7-1; E3-1 when nothing is lost
    }

    const double p = 0.38 * root, r = 1.0 * root;  // Table B4.1b, cases 10 and 13
    if (h / tw <= 3.76 * root && flange <= r) {
        const double mp = fy * zx;
        double mn = mp;                                                      // F2-1
        if (flange > p) mn = lerp(mp, 0.7 * fy * sx, flange, p, r);          // F3-1
        const double ry = std::sqrt(out.i_minor_mm4 / out.area_mm2);
        const double ho = d - tf;
        const double rts = std::sqrt(std::sqrt(out.i_minor_mm4 * cw) / sx);  // F2-7
        const double ratio = j / (sx * ho);
        const double lp = 1.76 * ry * root;                                  // F2-5
        const double fl = 0.7 * fy / kE;
        const double lr = 1.95 * rts / fl *
                          std::sqrt(ratio + std::sqrt(ratio * ratio + 6.76 * fl * fl));  // F2-6
        if (lengths.beam > lr) {
            const double slender = lengths.beam / rts;
            mn = std::min(mn, sx * kPi * kPi * kE / (slender * slender) *
                                  std::sqrt(1.0 + 0.078 * ratio * slender * slender));  // F2-3, F2-4
        } else if (lengths.beam > lp) {
            mn = std::min(mn, lerp(mp, 0.7 * fy * sx, lengths.beam, lp, lr));             // F2-2
        }
        if (lengths.beam > 0.0) out.bending_major_nmm = kPhi * mn;
        const double mpy = fy * std::min(zy, 1.6 * sy);                      // F6-1
        out.bending_minor_nmm =
            kPhi * (flange > p ? lerp(mpy, 0.7 * fy * sy, flange, p, r) : mpy);  // F6-2
    }

    const double phi = h / tw <= 2.24 * root ? 1.00 : 0.90;                  // G2.1(a), G1(a)
    const double limit = 1.10 * std::sqrt(5.34) * root;                      // G2-3
    const double cv1 = phi == 1.00 || h / tw <= limit ? 1.0 : limit * tw / h;  // G2-4
    out.shear_major_n = phi * 0.6 * fy * d * tw * cv1;                       // G2-1
    if (flange <= 1.10 * std::sqrt(1.2) * root) {                            // G2.2 with kv = 1.2
        out.shear_minor_n = kPhi * 0.6 * fy * 2.0 * bf * tf;                 // G6-1, both flanges
    }
}

// Bending of a rectangular hollow section about the axis across `depth` (F7).
std::optional<double> box_bending(double depth, double width, double t, double fy, double s,
                                  double z, double i, double root) {
    const double b = width - 3.0 * t, h = depth - 3.0 * t;  // B4.1b(d), corner radius not known
    if (h / t > 2.42 * root) return std::nullopt;           // Table B4.1b case 19
    if (b / t <= 1.12 * root) return kPhi * fy * z;         // F7-1, case 17
    if (b / t <= 1.40 * root) {
        return kPhi * std::min(fy * z, fy * z - (fy * z - fy * s) * (3.57 * b / t / root - 4.0));  // F7-2
    }
    const double be = std::min(b, 1.92 * t * root * (1.0 - 0.38 * t / b * root));  // F7-4
    // The lost width is taken off both flanges, so the axis stays in the middle.
    const double reduced = i - 2.0 * ((b - be) * t * std::pow((depth - t) / 2.0, 2) +
                                      (b - be) * t * t * t / 12.0);
    return kPhi * fy * reduced / (depth / 2.0);  // F7-3
}

double box_shear(double depth, double t, double fy, double root) {
    const double h = depth - 3.0 * t;
    const double k = std::sqrt(5.0) * root;
    double cv = 1.0;                                            // G2-9
    if (h / t > 1.37 * k) cv = 1.51 * k * k / std::pow(h / t, 2);  // G2-11
    else if (h / t > 1.10 * k) cv = 1.10 * k * t / h;           // G2-10
    return kPhi * 0.6 * fy * 2.0 * h * t * cv;                  // G4-1
}

void box(const nlohmann::json& s, double fy, const SteelLengths& lengths,
         SteelStrength& out) {
    const double d = s.at("d"), b = s.at("bf"), t = 0.93 * s.at("tw").get<double>();
    const double root = std::sqrt(kE / fy);
    // Sharp-cornered box less the corners, outside radius 2t and inside radius t.
    const double corner = (4.0 - kPi) * (4.0 - 1.0) * t * t;
    const double di = d - 2.0 * t, bi = b - 2.0 * t;
    auto inertia = [&](double depth, double width, double inner_d, double inner_b) {
        return (width * std::pow(depth, 3) - inner_b * std::pow(inner_d, 3)) / 12.0 -
               corner * depth * depth / 4.0;
    };
    auto plastic = [&](double depth, double width, double inner_d, double inner_b) {
        return (width * depth * depth - inner_b * inner_d * inner_d) / 4.0 - corner * depth / 2.0;
    };
    out.area_mm2 = b * d - bi * di - corner;
    out.i_major_mm4 = inertia(d, b, di, bi);
    out.i_minor_mm4 = inertia(b, d, bi, di);
    const double sx = 2.0 * out.i_major_mm4 / d, sy = 2.0 * out.i_minor_mm4 / b;
    out.yield_major_nmm = kPhi * fy * sx;
    out.yield_minor_nmm = kPhi * fy * sy;
    if (const double fcr = column_stress(out, lengths, fy)) {
        double effective = out.area_mm2;
        for (double side : {d, b}) {
            effective -= 2.0 * t * lost_width(side - 3.0 * t, t, 1.40 * root, 0.20, 1.38, fy, fcr);
        }
        out.compression_n = kPhi * fcr * effective;
    }
    const double zx = plastic(d, b, di, bi), zy = plastic(b, d, bi, di);
    // Bent about its stronger axis a deep box can also twist (F7.4). Past Lp that is
    // not covered here; a square box, or one bent about its weaker axis, cannot.
    auto twists = [&](double i, double other_i, double z) {
        if (i <= other_i * (1.0 + 1e-9)) return false;
        const double dm = d - t, bm = b - t;
        const double j = 2.0 * t * dm * dm * bm * bm / (dm + bm);
        const double lp = 0.13 * kE * std::sqrt(other_i / out.area_mm2) *
                          std::sqrt(j * out.area_mm2) / (fy * z);  // F7-12
        return lengths.beam <= 0.0 || lengths.beam > lp;
    };
    if (!twists(out.i_major_mm4, out.i_minor_mm4, zx)) {
        out.bending_major_nmm = box_bending(d, b, t, fy, sx, zx, out.i_major_mm4, root);
    }
    if (!twists(out.i_minor_mm4, out.i_major_mm4, zy)) {
        out.bending_minor_nmm = box_bending(b, d, t, fy, sy, zy, out.i_minor_mm4, root);
    }
    out.shear_major_n = box_shear(d, t, fy, root);
    out.shear_minor_n = box_shear(b, t, fy, root);
}

void tube(const nlohmann::json& s, double fy, const SteelLengths& lengths,
          SteelStrength& out) {
    const double d = s.at("d"), t = 0.93 * s.at("tw").get<double>();
    const double di = d - 2.0 * t, slender = d / t;
    out.area_mm2 = kPi * (d * d - di * di) / 4.0;
    out.i_major_mm4 = out.i_minor_mm4 = kPi * (std::pow(d, 4) - std::pow(di, 4)) / 64.0;
    out.yield_major_nmm = out.yield_minor_nmm = kPhi * fy * 2.0 * out.i_major_mm4 / d;
    const double fcr = column_stress(out, lengths, fy);
    if (fcr > 0.0 && slender <= 0.11 * kE / fy) {  // Table B4.1a case 9
        out.compression_n = kPhi * fcr * out.area_mm2;
    }
    if (slender <= 0.07 * kE / fy) {  // Table B4.1b case 20
        const double z = (d * d * d - di * di * di) / 6.0;
        out.bending_major_nmm = out.bending_minor_nmm = kPhi * fy * z;  // F8-1
    }
    if (lengths.shear > 0.0) {
        const double tau = std::min(
            0.6 * fy, std::max(1.60 * kE / (std::sqrt(lengths.shear / d) * std::pow(slender, 1.25)),  // G5-2a
                               0.78 * kE / std::pow(slender, 1.5)));                                 // G5-2b
        out.shear_major_n = out.shear_minor_n = kPhi * tau * out.area_mm2 / 2.0;                      // G5-1
    }
}

}  // namespace

SteelStrength steel_strength(const nlohmann::json& section, double fy,
                             const SteelLengths& lengths) {
    if (!section.contains("A") || !section.contains("Sx")) {
        throw std::invalid_argument("section is missing A or Sx capacity properties");
    }
    SteelStrength out;
    out.area_mm2 = section["A"].get<double>();
    out.i_major_mm4 = section.value("Ix", 0.0);
    out.i_minor_mm4 = section.value("Iy", 0.0);
    const double sx = section["Sx"].get<double>();
    out.yield_major_nmm = kPhi * fy * sx;
    out.yield_minor_nmm = kPhi * fy * section.value("Sy", sx);
    for (double v : {out.area_mm2, out.yield_major_nmm, out.yield_minor_nmm, fy}) {
        if (!std::isfinite(v) || v <= 0.0) {
            throw std::invalid_argument("section properties must be finite and positive");
        }
    }
    const std::string shape = section.value("shape", std::string());
    if (shape == "I") {
        rolled_i(section, fy, lengths, out);
    } else if (shape == "box") {
        box(section, fy, lengths, out);
    } else if (shape == "tube") {
        tube(section, fy, lengths, out);
    }
    out.yield_n = kPhi * fy * out.area_mm2;
    out.column_bound_n = kPhi * column_stress(out, lengths, fy) * out.area_mm2;
    if ((shape == "rect" || shape == "round") && out.column_bound_n > 0.0) {
        out.compression_n = out.column_bound_n;
    }
    return out;
}

}  // namespace chudware::structural
