// Controlled-impedance calculators implementation — see impedance.h.
// The same models as services/ecad/impedance.py, which gives their sources and measured
// error; services/ecad/test_impedance.py holds the two together. Geometry outside a
// model's domain is refused, never clamped.
// OCCT-free; pure math.

#include "ecad/impedance.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "ecad/ops.h"  // OpError

namespace chudware::ecad {

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEta0 = 376.730313668;  // impedance of free space, ohm

// Speed of light (mm/s); one-way vacuum delay in ps/mm. Match impedance.py exactly.
constexpr double kCmmPerS = 299792458000.0;
const double kPsPerMmVacuum = 1.0e12 / kCmmPerS;  // ~3.3356 ps/mm

[[noreturn]] void invalid_geometry(const std::string& where, const std::string& reason) {
    throw OpError("invalid_op", where + ": " + reason, {});
}

double getf(const json& v, double dflt = 0.0) {
    return v.is_number() ? v.get<double>() : dflt;
}

bool finite_positive(double v) {
    return std::isfinite(v) && v > 0.0;
}

double delay_ps_per_mm(double eeff) {
    if (!finite_positive(eeff))
        invalid_geometry("delay_ps_per_mm", "effective permittivity must be finite and > 0");
    return kPsPerMmVacuum * std::sqrt(eeff);
}

struct Line {
    double z0;
    double eeff;
};

json line_json(const char* where, Line line, const char* model) {
    if (!finite_positive(line.z0) || !finite_positive(line.eeff))
        invalid_geometry(where, "geometry produced a non-finite impedance");
    return json{{"z0", line.z0},
                {"eeff", line.eeff},
                {"delay_ps_per_mm", delay_ps_per_mm(line.eeff)},
                {"model", model}};
}

// The line with `wall` (capacitance per length over eps0) added between it and its
// return, in air: the facing side walls of thick copper.
Line with_wall(Line line, double wall) {
    double c = std::sqrt(line.eeff) * kEta0 / line.z0 + wall;
    double c_air = kEta0 / (line.z0 * std::sqrt(line.eeff)) + wall;
    return {kEta0 / std::sqrt(c * c_air), c / c_air};
}

// Hammerstad-Jensen impedance of a zero-thickness strip u = w/h over a plane, in air.
double hj_air(double u) {
    double f = 6.0 + (2.0 * kPi - 6.0) * std::exp(-std::pow(30.666 / u, 0.7528));
    return kEta0 / (2.0 * kPi) * std::log(f / u + std::sqrt(1.0 + 4.0 / (u * u)));
}

double hj_eeff(double u, double er) {
    double u4 = std::pow(u, 4);
    double a = 1.0 + std::log((u4 + std::pow(u / 52.0, 2)) / (u4 + 0.432)) / 49.0 +
               std::log(1.0 + std::pow(u / 18.1, 3)) / 18.7;
    double b = 0.564 * std::pow((er - 0.9) / (er + 3.0), 0.053);
    return (er + 1.0) / 2.0 + (er - 1.0) / 2.0 * std::pow(1.0 + 10.0 / u, -a * b);
}

Line microstrip_line(double w, double h, double t, double er) {
    double u = w / h;
    double du_air = 0.0;
    double du = 0.0;
    if (t > 0.0) {
        double coth = 1.0 / std::tanh(std::sqrt(6.517 * u));
        du_air = t / h / kPi * std::log(1.0 + 4.0 * std::exp(1.0) * h / (t * coth * coth));
        du = 0.5 * (1.0 + 1.0 / std::cosh(std::sqrt(er - 1.0))) * du_air;
    }
    double z_sub = hj_air(u + du);
    double eeff = hj_eeff(u + du, er);
    return {z_sub / std::sqrt(eeff), eeff * std::pow(hj_air(u + du_air) / z_sub, 2)};
}

// Wheeler: strip centred between planes b apart, in air.
double wheeler_air(double w, double b, double t) {
    double x = t / b;
    double widen = 0.0;
    if (x > 0.0) {
        double m = 2.0 / (1.0 + 2.0 * x / (3.0 * (1.0 - x)));
        widen = x / (kPi * (1.0 - x)) *
                (1.0 - 0.5 * std::log(std::pow(x / (2.0 - x), 2) +
                                      std::pow(0.0796 * x / (w / b + 1.1 * x), m)));
    }
    double q = 1.0 / (w / (b - t) + widen);
    double p = 8.0 / kPi * q;
    return 30.0 * std::log(1.0 + 4.0 / kPi * q * (p + std::sqrt(p * p + 6.27)));
}

// Stripline h1 of dielectric from one plane and h2 from the other.
Line offset_stripline(double w, double h1, double er1, double h2, double er2, double t) {
    double c1 = 0.5 / wheeler_air(w, 2.0 * h1 + t, t);
    double c2 = 0.5 / wheeler_air(w, 2.0 * h2 + t, t);
    double c = er1 * c1 + er2 * c2;
    double c_air = c1 + c2;
    return {1.0 / std::sqrt(c * c_air), c / c_air};
}

// Arithmetic-geometric mean of 1 and b; K(k) = pi / (2 agm(1, k')).
double agm(double b) {
    double a = 1.0;
    for (int i = 0; i < 100 && std::abs(a - b) > 1e-15 * a; ++i) {
        double an = 0.5 * (a + b);
        b = std::sqrt(a * b);
        a = an;
    }
    return a;
}

// K(k)/K(k') for k = tanh(x), without losing k' as k nears 1.
double tanh_ratio(double x) { return agm(std::tanh(x)) / agm(1.0 / std::cosh(x)); }

// The same for k = tanh(x)/tanh(y), x < y.
double tanh_ratio(double x, double y) {
    double tx = std::tanh(x);
    double ty = std::tanh(y);
    double kp = std::sqrt(std::sinh(y - x) / (std::cosh(x) * std::cosh(y)) * (tx + ty)) / ty;
    return agm(tx / ty) / agm(kp);
}

// Side walls of the copper, as a multiple of their parallel-plate capacitance, for CPWG.
constexpr double kCpwgWall = 1.3;

// Kirschning-Jansen static odd mode of two strips, from the single line.
Line odd_microstrip(double w, double s, double h, double er, Line one) {
    double u = w / h;
    double g = s / h;
    double e = one.eeff;
    double g10 = std::pow(g, 10);
    double q1 = 0.8695 * std::pow(u, 0.194);
    double q2 = 1.0 + 0.7519 * g + 0.189 * std::pow(g, 2.31);
    double q3 = 0.1975 + std::pow(16.6 + std::pow(8.4 / g, 6), -0.387) +
                std::log(g10 / (1.0 + std::pow(g / 3.4, 10))) / 241.0;
    double q4 = 2.0 * q1 / q2 /
                (std::exp(-g) * std::pow(u, q3) + (2.0 - std::exp(-g)) * std::pow(u, -q3));
    double q5 = 1.794 + 1.14 * std::log(1.0 + 0.638 / (g + 0.517 * std::pow(g, 2.43)));
    double q6 = 0.2305 + std::log(g10 / (1.0 + std::pow(g / 5.8, 10))) / 281.3 +
                std::log(1.0 + 0.598 * std::pow(g, 1.154)) / 5.1;
    double q7 = (10.0 + 190.0 * g * g) / (1.0 + 82.3 * std::pow(g, 3));
    double q8 = std::exp(-6.5 - 0.95 * std::log(g) - std::pow(g / 0.15, 5));
    double q9 = std::log(q7) * (q8 + 1.0 / 16.5);
    double q10 = (q2 * q4 - q5 * std::exp(std::log(u) * q6 * std::pow(u, -q9))) / q2;
    double ao = 0.7287 * (e - 0.5 * (er + 1.0)) * (1.0 - std::exp(-0.179 * u));
    double bo = 0.747 * er / (0.15 + er);
    double co = bo - (bo - 0.207) * std::exp(-0.414 * u);
    double d_o = 0.593 + 0.694 * std::exp(-0.562 * u);
    double eo = (0.5 * (er + 1.0) + ao - e) * std::exp(-co * std::pow(g, d_o)) + e;
    return {one.z0 * std::sqrt(e / eo) / (1.0 - one.z0 / kEta0 * std::sqrt(e) * q10), eo};
}

// Cohn's odd mode of two centred strips, in air. Exact for t = 0.
double odd_stripline_air(double w, double s, double b, double t) {
    auto fringe = [](double x) {
        double edge = x > 0.0 ? x * std::log(1.0 / ((1.0 - x) * (1.0 - x)) - 1.0) : 0.0;
        return (2.0 * std::log(1.0 / (1.0 - x) + 1.0) - edge) / kPi;
    };
    double x = kPi * w / (2.0 * b);
    double y = kPi * (w + s) / (2.0 * b);
    double alone = kEta0 / 4.0 / tanh_ratio(x);
    double pair = kEta0 / 4.0 / tanh_ratio(x, y);
    return 1.0 / (1.0 / pair + 1.0 / wheeler_air(w, b, t) - 1.0 / alone -
                  2.0 / kEta0 * (fringe(t / b) - fringe(0.0)) + 2.0 * t / (kEta0 * s));
}

double copper_thickness(const json& layer, double dflt = 0.035) {
    if (!layer.contains("thickness") || layer["thickness"].is_null()) return dflt;
    if (!layer["thickness"].is_number())
        invalid_geometry("track_impedance", "copper thickness must be numeric millimetres");
    double v = layer["thickness"].get<double>();
    if (!finite_positive(v))
        invalid_geometry("track_impedance", "copper thickness must be finite and > 0 mm");
    return v;
}

double one_track_length_mm(const json& tr) {
    if (!tr.is_object()) invalid_geometry("track_impedance", "track entry must be an object");
    if (tr.value("kind", std::string("segment")) == "arc") {
        double r = getf(tr.contains("radius") ? tr["radius"] : json());
        double a0 = getf(tr.contains("a0") ? tr["a0"] : json());
        double a1 = getf(tr.contains("a1") ? tr["a1"] : json());
        if (!finite_positive(r) || !std::isfinite(a0) || !std::isfinite(a1))
            invalid_geometry("track_impedance", "arc radius must be > 0 mm and angles finite");
        double length = std::abs(a1 - a0) * kPi / 180.0 * r;
        if (!finite_positive(length))
            invalid_geometry("track_impedance", "arc must span a non-zero angle");
        return length;
    }
    auto point = [&](const char* key) -> std::pair<double, double> {
        if (!tr.contains(key) || !tr[key].is_array() || tr[key].size() < 2 ||
            !tr[key][0].is_number() || !tr[key][1].is_number())
            invalid_geometry("track_impedance", std::string(key) + " must be a numeric [x, y] point");
        double x = tr[key][0].get<double>();
        double y = tr[key][1].get<double>();
        if (!std::isfinite(x) || !std::isfinite(y))
            invalid_geometry("track_impedance", std::string(key) + " coordinates must be finite");
        return {x, y};
    };
    auto p1 = point("p1");
    auto p2 = point("p2");
    double length = std::hypot(p2.first - p1.first, p2.second - p1.second);
    if (!finite_positive(length))
        invalid_geometry("track_impedance", "track segment must have non-zero length");
    return length;
}

double track_length_mm(const json& board, const json& net, const json& layer) {
    double total = 0.0;
    if (!board.contains("tracks") || !board["tracks"].is_array()) return total;
    for (const auto& tr : board["tracks"]) {
        if (!tr.is_object()) invalid_geometry("track_impedance", "track list contains a non-object");
        if (!net.is_null()) {
            json trnet = tr.contains("net") ? tr["net"] : json(nullptr);
            if (trnet != net) continue;
        }
        if (!layer.is_null()) {
            json trlayer = tr.contains("layer") ? tr["layer"] : json(nullptr);
            if (trlayer != layer) continue;
        }
        total += one_track_length_mm(tr);
    }
    return total;
}

// Classify a copper layer and pull controlled-impedance geometry from the stackup.
// Returns {kind, h, t, er, ref_planes, reference_layers}, and for a stripline the
// (height, er) of the dielectric on each side of it.
json stackup_geometry(const json& board, const std::string& layer) {
    if (!board.contains("stackup") || !board["stackup"].is_object() ||
        !board["stackup"].contains("layers") || !board["stackup"]["layers"].is_array() ||
        board["stackup"]["layers"].empty())
        invalid_geometry("track_impedance",
                         "board stackup.layers is required for controlled-impedance analysis");
    const json& layers = board["stackup"]["layers"];

    std::vector<size_t> copper_idx;
    for (size_t i = 0; i < layers.size(); ++i) {
        if (!layers[i].is_object())
            invalid_geometry("track_impedance", "stackup layer entries must be objects");
        if (layers[i].value("type", std::string()) == "copper") copper_idx.push_back(i);
    }
    if (copper_idx.size() < 2)
        invalid_geometry("track_impedance",
                         "stackup needs at least two copper layers to provide a reference plane");

    long pos = -1;
    for (size_t i = 0; i < layers.size(); ++i) {
        if (layers[i].value("id", std::string()) == layer &&
            layers[i].value("type", std::string()) == "copper") {
            pos = static_cast<long>(i);
            break;
        }
    }
    if (pos < 0)
        invalid_geometry("track_impedance",
                         "track layer '" + layer + "' is not a copper layer in stackup.layers");

    double t = copper_thickness(layers[static_cast<size_t>(pos)]);
    bool is_outer = static_cast<size_t>(pos) == copper_idx.front() ||
                    static_cast<size_t>(pos) == copper_idx.back();

    auto dielectric = [&](long i) -> const json& {
        if (i < 0 || i >= static_cast<long>(layers.size()) ||
            layers[static_cast<size_t>(i)].value("type", std::string()) == "copper")
            invalid_geometry("track_impedance",
                             "signal copper must be separated from each reference copper by dielectric");
        return layers[static_cast<size_t>(i)];
    };
    auto dielectric_values = [&](const json& d) -> std::pair<double, double> {
        if (!d.contains("thickness") || !d["thickness"].is_number())
            invalid_geometry("track_impedance", "dielectric thickness must be numeric millimetres");
        double h = d["thickness"].get<double>();
        double er = d.contains("er") && d["er"].is_number() ? d["er"].get<double>()
                                                            : std::numeric_limits<double>::quiet_NaN();
        if (!finite_positive(h))
            invalid_geometry("track_impedance", "dielectric thickness must be finite and > 0 mm");
        if (!std::isfinite(er) || er < 1.0)
            invalid_geometry("track_impedance", "dielectric er must be finite and >= 1");
        return {h, er};
    };
    auto copper_id = [&](long i) -> std::string {
        if (i < 0 || i >= static_cast<long>(layers.size()) ||
            layers[static_cast<size_t>(i)].value("type", std::string()) != "copper")
            invalid_geometry("track_impedance",
                             "no adjacent copper reference plane beyond the dielectric");
        std::string id = layers[static_cast<size_t>(i)].value("id", std::string());
        if (id.empty()) invalid_geometry("track_impedance", "reference copper layer needs an id");
        return id;
    };

    if (is_outer) {
        long dir = static_cast<size_t>(pos) == copper_idx.front() ? 1 : -1;
        auto [h, er] = dielectric_values(dielectric(pos + dir));
        std::string reference = copper_id(pos + 2 * dir);
        return json{{"kind", "microstrip"}, {"h", h}, {"t", t}, {"er", er},
                    {"ref_planes", 1}, {"reference_layers", json::array({reference})}};
    }

    auto [h_above, er_above] = dielectric_values(dielectric(pos - 1));
    auto [h_below, er_below] = dielectric_values(dielectric(pos + 1));
    std::string ref_above = copper_id(pos - 2);
    std::string ref_below = copper_id(pos + 2);
    double h = h_above + h_below;
    double er = (er_above * h_above + er_below * h_below) / h;
    return json{{"kind", "stripline"}, {"h", h}, {"t", t}, {"er", er},
                {"ref_planes", 2},
                {"reference_layers", json::array({ref_above, ref_below})},
                {"sides", json::array({json::array({h_above, er_above}),
                                       json::array({h_below, er_below})})}};
}

}  // namespace

json microstrip_z0(double w, double h, double t, double er) {
    if (!finite_positive(w) || !finite_positive(h) || !std::isfinite(t) || t < 0.0 ||
        !std::isfinite(er) || er < 1.0)
        invalid_geometry("microstrip_z0",
                         "w,h must be finite and > 0 mm, t finite and >= 0 mm, er finite and >= 1");
    return line_json("microstrip_z0", microstrip_line(w, h, t, er), "microstrip-hammerstad-jensen");
}

json stripline_z0(double w, double h, double t, double er) {
    if (!finite_positive(w) || !finite_positive(h) || !std::isfinite(t) || t < 0.0 ||
        !std::isfinite(er) || er < 1.0)
        invalid_geometry("stripline_z0",
                         "w,h must be finite and > 0 mm, t finite and >= 0 mm, er finite and >= 1");
    if (t >= h)
        invalid_geometry("stripline_z0", "the copper must be thinner than the plane spacing");
    return line_json("stripline_z0", {wheeler_air(w, h, t) / std::sqrt(er), er}, "stripline-wheeler");
}

json coplanar_z0(double w, double s, double h, double t, double er) {
    if (!finite_positive(w) || !finite_positive(s) || !finite_positive(h) ||
        !std::isfinite(t) || t < 0.0 || !std::isfinite(er) || er < 1.0)
        invalid_geometry("coplanar_z0",
                         "w,s,h must be finite and > 0 mm, t finite and >= 0 mm, er finite and >= 1");
    double a = w / 2.0;
    double b = w / 2.0 + s;
    double r1 = agm(a / b) / agm(std::sqrt(s * (w + s)) / b);
    double r3 = tanh_ratio(kPi * a / (2.0 * h), kPi * b / (2.0 * h));
    double eeff = (r1 + er * r3) / (r1 + r3);
    Line line = with_wall({kEta0 / 2.0 / std::sqrt(eeff) / (r1 + r3), eeff}, kCpwgWall * 2.0 * t / s);
    // Grounds beside the trace can only add capacitance to the plain microstrip.
    Line bare = microstrip_line(w, h, t, er);
    return line_json("coplanar_z0", bare.z0 < line.z0 ? bare : line, "cpwg-conformal");
}

json diff_pair_z0(double w, double s, double h, double t, double er, const std::string& kind_in) {
    if (!finite_positive(s))
        invalid_geometry("diff_pair_z0", "edge gap s must be finite and > 0 mm");
    std::string kind = kind_in;
    std::transform(kind.begin(), kind.end(), kind.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    Line one;
    Line odd;
    const char* model;
    if (kind == "stripline" || kind == "strip") {
        json base = stripline_z0(w, h, t, er);
        one = {base["z0"].get<double>(), er};
        odd = {odd_stripline_air(w, s, h, t) / std::sqrt(er), er};
        model = "diffpair-cohn";
    } else if (kind == "microstrip") {
        json base = microstrip_z0(w, h, t, er);
        one = {base["z0"].get<double>(), base["eeff"].get<double>()};
        odd = with_wall(odd_microstrip(w, s, h, er, one), 2.0 * t / s);
        model = "diffpair-kirschning-jansen";
    } else {
        invalid_geometry("diff_pair_z0", "kind must be 'microstrip' or 'stripline'");
    }
    if (!finite_positive(odd.z0))
        invalid_geometry("diff_pair_z0", "geometry produced a non-finite impedance");
    odd.z0 = std::min(odd.z0, one.z0);  // the neighbour can only add capacitance
    json line = line_json("diff_pair_z0", odd, model);
    return json{{"z0_se", one.z0},
                {"z0_diff", 2.0 * odd.z0},
                {"z0_odd", odd.z0},
                {"eeff", odd.eeff},
                {"delay_ps_per_mm", line["delay_ps_per_mm"]},
                {"kind", kind},
                {"model", model}};
}

json track_impedance(const json& board, const json& track_or_net) {
    json tracks = (board.contains("tracks") && board["tracks"].is_array()) ? board["tracks"]
                                                                           : json::array();
    json track(nullptr);
    json net(nullptr);
    bool selected_by_net = false;

    if (track_or_net.is_object()) {
        track = track_or_net;
        net = track.contains("net") ? track["net"] : json(nullptr);
    } else if (track_or_net.is_string()) {
        std::string selector = track_or_net.get<std::string>();
        if (selector.empty()) invalid_geometry("track_impedance", "track/net selector is empty");
        for (const auto& tr : tracks) {
            if (!tr.is_object()) invalid_geometry("track_impedance", "track list contains a non-object");
            if (tr.contains("id") && tr["id"] == track_or_net) {
                track = tr;
                net = tr.contains("net") ? tr["net"] : json(nullptr);
                break;
            }
        }
        if (track.is_null()) {
            net = track_or_net;
            selected_by_net = true;
            std::string selected_layer;
            for (const auto& tr : tracks) {
                if (!tr.is_object())
                    invalid_geometry("track_impedance", "track list contains a non-object");
                json trnet = tr.contains("net") ? tr["net"] : json(nullptr);
                if (trnet != net) continue;
                if (!tr.contains("layer") || !tr["layer"].is_string())
                    invalid_geometry("track_impedance", "selected track has no string copper layer");
                std::string candidate_layer = tr["layer"].get<std::string>();
                if (!selected_layer.empty() && candidate_layer != selected_layer)
                    invalid_geometry("track_impedance",
                                     "net spans multiple layers; pass a track id for one layer");
                selected_layer = candidate_layer;
                if (track.is_null()) track = tr;
            }
        }
    } else {
        invalid_geometry("track_impedance", "selector must be a track object, track id, or net name");
    }
    if (track.is_null())
        invalid_geometry("track_impedance", "no track found for " + track_or_net.dump());
    if (!track.is_object()) invalid_geometry("track_impedance", "selected track is not an object");
    if (!track.contains("width") || !track["width"].is_number())
        invalid_geometry("track_impedance", "track width must be numeric millimetres");
    double width = track["width"].get<double>();
    if (!finite_positive(width))
        invalid_geometry("track_impedance", "track width must be finite and > 0 mm");
    if (!track.contains("layer") || !track["layer"].is_string() ||
        track["layer"].get<std::string>().empty())
        invalid_geometry("track_impedance", "track layer must be a non-empty string");
    std::string layer = track["layer"].get<std::string>();
    json geo = stackup_geometry(board, layer);
    double h = geo["h"].get<double>();
    double t = geo["t"].get<double>();
    double er = geo["er"].get<double>();

    json z;
    if (geo["kind"] == "stripline") {
        const json& side = geo["sides"];
        z = line_json("track_impedance",
                      offset_stripline(width, side[0][0], side[0][1], side[1][0], side[1][1], t),
                      "stripline-wheeler");
    } else {
        z = microstrip_z0(width, h, t, er);
    }
    double length_mm = net.is_null() ? one_track_length_mm(track)
                                     : track_length_mm(board, net, json(layer));
    if (!finite_positive(length_mm))
        invalid_geometry("track_impedance", "selected route has no finite non-zero length");
    double delay_ps = z["delay_ps_per_mm"].get<double>() * length_mm;
    return json{{"z0", z["z0"]},
                {"eeff", z["eeff"]},
                {"delay_ps_per_mm", z["delay_ps_per_mm"]},
                {"kind", geo["kind"]},
                {"model", z["model"]},
                {"width", width},
                {"h", h},
                {"er", er},
                {"t", t},
                {"layer", layer},
                {"net", net},
                {"length_mm", length_mm},
                {"delay_ps", delay_ps},
                {"reference_layers", geo["reference_layers"]},
                {"reference_plane_assumption", "nearest copper layer(s) are continuous reference planes"},
                {"selected_by_net", selected_by_net}};
}

}  // namespace chudware::ecad
