// See wood.h. Clause numbers are those of the 2018 NDS.

#include "structural/wood.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace chudware::structural {
namespace {

constexpr double kPsi = 0.006894757293168;  // MPa

struct Grade { double fb, ft, fv, fc, e, e_min; };  // psi
struct Species { const char* prefix; const char* graded; Grade dimension, beam, post; };

// Table 4A No. 2, then Table 4D No. 2 Beams and Stringers, Posts and Timbers.
const Species kSpecies[] = {
    {"df", "df_no2",
     {900, 575, 180, 1350, 1.6e6, 0.58e6},
     {875, 425, 170, 600, 1.3e6, 0.47e6},
     {750, 475, 170, 700, 1.3e6, 0.47e6}},
    {"spf", "spf_no2",
     {875, 450, 135, 1150, 1.4e6, 0.51e6},
     {600, 300, 125, 425, 1.0e6, 0.37e6},
     {500, 325, 125, 500, 1.0e6, 0.37e6}},
    {"cedar", "cedar_no2",  // Western Cedars
     {700, 425, 155, 650, 1.0e6, 0.37e6},
     {625, 325, 140, 475, 0.8e6, 0.29e6},
     {550, 350, 140, 550, 0.8e6, 0.29e6}},
};

struct SizeFactor { double depth_mm, fb_thin, fb_4in, ft, fc; };
// Table 4A size factors by dressed depth (89 mm is a 4 in nominal piece).
const SizeFactor kSizeFactors[] = {
    {89, 1.5, 1.5, 1.5, 1.15}, {114, 1.4, 1.4, 1.4, 1.1}, {140, 1.3, 1.3, 1.3, 1.1},
    {184, 1.2, 1.3, 1.2, 1.05}, {235, 1.1, 1.2, 1.1, 1.0}, {286, 1.0, 1.1, 1.0, 1.0},
};

std::string key_of(const std::string& material) {
    std::string out;
    for (char c : material) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

const Species& species_of(const std::string& material) {
    const std::string key = key_of(material);
    for (const Species& s : kSpecies) {
        if (key.rfind(s.prefix, 0) == 0) return s;
    }
    return kSpecies[0];
}

double stability(double ratio, double c) {  // 3.3-6 and 3.7-1 have the same form
    const double a = (1.0 + ratio) / (2.0 * c);
    return a - std::sqrt(a * a - ratio / c);
}

}  // namespace

bool is_wood_material(const std::string& material) {
    const std::string key = key_of(material);
    for (const char* prefix : {"cedar", "df", "spf", "douglas", "fir", "lumber", "wood"}) {
        if (key.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

bool wood_grade_known(const std::string& material) {
    const std::string key = key_of(material);
    for (const Species& s : kSpecies) {
        if (key == s.graded) return true;
    }
    return false;
}

WoodValues wood_values(const std::string& material, double side_a, double side_b) {
    const Species& species = species_of(material);
    const double b = std::min(side_a, side_b), d = std::max(side_a, side_b);
    const bool dimension = b <= 90.0;  // up to 4 in nominal; anything thicker is a timber
    const Grade& g = dimension ? species.dimension
                               : d - b > 51.0 ? species.beam : species.post;
    double cf_b = 1.0, cf_t = 1.0, cf_c = 1.0;
    if (dimension) {
        const bool four = b > 65.0;
        cf_b = four ? 1.0 : 0.9;  // 14 in and wider
        cf_t = cf_c = 0.9;
        for (const SizeFactor& row : kSizeFactors) {
            if (d <= row.depth_mm + 1.0) {
                cf_b = four ? row.fb_4in : row.fb_thin;
                cf_t = row.ft;
                cf_c = row.fc;
                break;
            }
        }
    } else if (d > 304.8) {
        cf_b = std::pow(304.8 / d, 1.0 / 9.0);
    }
    return {g.fb * cf_b * kPsi, g.ft * cf_t * kPsi, g.fv * kPsi, g.fc * cf_c * kPsi,
            g.e * kPsi, g.e_min * kPsi};
}

double wood_beam_effective_length(double lu, double d) {
    if (lu < 7.0 * d) return 2.06 * lu;
    return lu <= 14.3 * d ? 1.63 * lu + 3.0 * d : 1.84 * lu;
}

WoodRatios wood_check(const WoodValues& v, double b, double d, double column_depth,
                      double column_breadth, double beam_effective_length, double cd, const WoodLoad& load) {
    WoodRatios r;
    const double area = b * d;
    const double fb1 = load.moment_edge_nmm / (b * d * d / 6.0);
    const double fb2 = load.moment_flat_nmm / (d * b * b / 6.0);
    const double fc = load.compression_n / area;
    const double fb_star = v.fb * cd;

    double fbe = std::numeric_limits<double>::infinity();
    if (d > b) {  // 3.3.3.1: no lateral support needed otherwise
        const double rb2 = beam_effective_length * d / (b * b);  // 3.3-5
        fbe = 1.20 * v.e_min / rb2;
        r.cl = stability(fbe / fb_star, 0.95);
        if (fb1 > 0.0) r.slenderness = std::sqrt(rb2) / 50.0;  // 3.3.3.7
    }
    const double bend1 = fb1 / (fb_star * r.cl), bend2 = fb2 / fb_star;
    r.bending = bend1 + bend2;
    r.shear = 1.5 * load.shear_n / area / (v.fv * cd);  // 3.4-2
    r.tension = load.tension_n / area / (v.ft * cd);
    r.combined = std::max(r.bending, r.tension + (fb1 + fb2) / fb_star);  // 3.9-1
    if (fc > 0.0) {
        const double fc_star = v.fc * cd;
        const double ratio1 = column_depth / d, ratio2 = column_breadth / b;  // le/d per axis
        const double fce1 = 0.822 * v.e_min / (ratio1 * ratio1);
        const double fce2 = 0.822 * v.e_min / (ratio2 * ratio2);
        r.cp = stability(std::min(fce1, fce2) / fc_star, 0.8);  // 3.7-1, sawn lumber
        r.compression = fc / (fc_star * r.cp);
        r.slenderness = std::max({r.slenderness, ratio1 / 50.0, ratio2 / 50.0});  // 3.7.1.4
        const double room1 = 1.0 - fc / fce1;
        const double room2 = 1.0 - fc / fce2 - std::pow(fb1 / fbe, 2);
        r.combined = std::max({r.combined, r.compression, 1.0 - room1, 1.0 - room2});  // 3.9-4
        if (room1 > 0.0 && room2 > 0.0) {
            r.combined = std::max(r.combined, r.compression * r.compression + bend1 / room1 +
                                                  bend2 / room2);  // 3.9-3
        }
    }
    return r;
}

}  // namespace chudware::structural
