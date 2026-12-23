// Structural document model — see model.h. Direct port of
// engine_oracle/structural/{elements,analysis(materials+sections),load_cases}.py.

#include "structural/model.h"
#include "structural/sections.h"
#include "structural/wood.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <regex>
#include <stdexcept>
#include <set>

namespace chudware::structural {

const char* kSchema = "aicad.structure/1";

namespace {

const std::array<double, 16> kIdentity4x4 = {
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
};

const char* kElementTypes[] = {"beam", "column", "post", "joist", "stud_wall", "footing"};
const char* kDofs[] = {"ux", "uy", "uz", "rx", "ry", "rz"};

std::string lower(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string upper(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

std::string strip(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\n\r");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\n\r");
    return s.substr(b, e - b + 1);
}

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

int dof_index(const std::string& name) {
    const std::string key = lower(strip(name));
    for (int i = 0; i < 6; ++i) {
        if (key == kDofs[i]) return i;
    }
    throw std::invalid_argument("unknown structural DOF '" + name +
                                "' (expected ux, uy, uz, rx, ry, or rz)");
}

template <size_t N>
void parse_dof_set(const nlohmann::json& value, std::array<bool, N>& out, size_t offset,
                   const std::string& field) {
    if (!value.is_array()) {
        throw std::invalid_argument(field + " must be an array of DOF names or six booleans");
    }
    if (value.size() == 6 && std::all_of(value.begin(), value.end(),
                                         [](const auto& v) { return v.is_boolean(); })) {
        for (size_t i = 0; i < 6; ++i) out[offset + i] = value[i].get<bool>();
        return;
    }
    for (const auto& value_dof : value) {
        if (!value_dof.is_string()) {
            throw std::invalid_argument(field + " DOF names must be strings");
        }
        out[offset + static_cast<size_t>(dof_index(value_dof.get<std::string>()))] = true;
    }
}

void validate_transform(const std::array<double, 16>& m, const std::string& id) {
    for (double v : m) {
        if (!std::isfinite(v)) {
            throw std::invalid_argument("element '" + id + "' transform contains a non-finite value");
        }
    }
    constexpr double tol = 1e-7;
    if (std::abs(m[12]) > tol || std::abs(m[13]) > tol || std::abs(m[14]) > tol ||
        std::abs(m[15] - 1.0) > tol) {
        throw std::invalid_argument("element '" + id + "' transform must be an affine 4x4 matrix");
    }
    const std::array<std::array<double, 3>, 3> cols = {{
        {{m[0], m[4], m[8]}}, {{m[1], m[5], m[9]}}, {{m[2], m[6], m[10]}},
    }};
    for (int i = 0; i < 3; ++i) {
        double norm2 = 0.0;
        for (int k = 0; k < 3; ++k) norm2 += cols[i][k] * cols[i][k];
        if (std::abs(norm2 - 1.0) > tol) {
            throw std::invalid_argument("element '" + id +
                                        "' transform rotation must not scale member length");
        }
        for (int j = i + 1; j < 3; ++j) {
            double dot = 0.0;
            for (int k = 0; k < 3; ++k) dot += cols[i][k] * cols[j][k];
            if (std::abs(dot) > tol) {
                throw std::invalid_argument("element '" + id +
                                            "' transform rotation axes must be orthogonal");
            }
        }
    }
    const double det =
        m[0] * (m[5] * m[10] - m[6] * m[9]) -
        m[1] * (m[4] * m[10] - m[6] * m[8]) +
        m[2] * (m[4] * m[9] - m[5] * m[8]);
    if (std::abs(std::abs(det) - 1.0) > tol) {
        throw std::invalid_argument("element '" + id +
                                    "' transform rotation must be orthonormal");
    }
}

}  // namespace

bool is_structure(const nlohmann::json& doc) {
    return doc.is_object() && doc.value("schema", "") == kSchema;
}

StructureDoc structure_doc_from_dict(const nlohmann::json& d) {
    if (!is_structure(d)) {
        throw std::invalid_argument("not an aicad.structure document (schema=" +
                                    d.value("schema", nlohmann::json(nullptr)).dump() + ")");
    }
    StructureDoc doc;
    doc.name = d.value("name", "Structure1");
    doc.units = d.value("units", "mm");
    if (doc.units != "mm") {
        throw std::invalid_argument("aicad.structure/1 units must be canonical 'mm', got '" +
                                    doc.units + "'");
    }
    if (d.contains("load_cases")) {
        if (!d["load_cases"].is_array()) {
            throw std::invalid_argument("load_cases must be an array");
        }
        for (const auto& lc : d["load_cases"]) {
            if (!lc.is_object()) throw std::invalid_argument("each load case must be an object");
            doc.load_cases.push_back(lc);
        }
    }
    if (!d.contains("elements") || !d["elements"].is_array() || d["elements"].empty()) {
        throw std::invalid_argument("elements must be a non-empty array");
    }

    std::set<std::string> element_ids;
    for (const nlohmann::json& e : d["elements"]) {
        if (!e.is_object()) throw std::invalid_argument("each structural element must be an object");
        const std::string et = e.value("element_type", "");
        bool known = false;
        for (const char* t : kElementTypes) known = known || et == t;
        if (!known) throw std::invalid_argument("unknown element_type '" + et + "'");

        StructuralElement el;
        el.element_type = et;
        el.id = strip(e.value("id", ""));
        el.section_name = strip(e.value("section_name", ""));
        el.material = strip(e.value("material", ""));
        el.length_mm = e.value("length_mm", 0.0);
        if (el.id.empty()) throw std::invalid_argument("structural element id must not be empty");
        if (!element_ids.insert(el.id).second) {
            throw std::invalid_argument("duplicate structural element id '" + el.id + "'");
        }
        if (el.section_name.empty()) {
            throw std::invalid_argument("element '" + el.id + "' section_name must not be empty");
        }
        if (el.material.empty()) {
            throw std::invalid_argument("element '" + el.id + "' material must not be empty");
        }
        if (!std::isfinite(el.length_mm) || el.length_mm <= 0.0) {
            throw std::invalid_argument("element '" + el.id +
                                        "' length_mm must be finite and greater than zero");
        }

        el.transform = kIdentity4x4;
        if (e.contains("transform")) {
            if (!e["transform"].is_array() || e["transform"].size() != 16) {
                throw std::invalid_argument("element '" + el.id +
                                            "' transform must contain exactly 16 numbers");
            }
            for (int i = 0; i < 16; ++i) {
                if (!e["transform"][i].is_number()) {
                    throw std::invalid_argument("element '" + el.id +
                                                "' transform entries must be numeric");
                }
                el.transform[i] = e["transform"][i].get<double>();
            }
        }
        validate_transform(el.transform, el.id);

        if (e.contains("releases")) {
            if (!e["releases"].is_object()) {
                throw std::invalid_argument("element '" + el.id + "' releases must be an object");
            }
            const auto& releases = e["releases"];
            for (const auto& [key, value] : releases.items()) {
                (void)value;
                if (key != "i" && key != "j") {
                    throw std::invalid_argument("element '" + el.id +
                                                "' releases has unknown end '" + key + "'");
                }
            }
            if (releases.contains("i")) {
                parse_dof_set(releases["i"], el.end_releases, 0,
                              "element '" + el.id + "' releases.i");
            }
            if (releases.contains("j")) {
                parse_dof_set(releases["j"], el.end_releases, 6,
                              "element '" + el.id + "' releases.j");
            }
            if (std::none_of(el.end_releases.begin(), el.end_releases.end(),
                             [](bool value) { return value; })) {
                throw std::invalid_argument("element '" + el.id + "' releases no DOFs");
            }
        }
        if (e.contains("unbraced_length_mm")) {
            if (!e["unbraced_length_mm"].is_number() ||
                !(e["unbraced_length_mm"].get<double>() > 0.0)) {
                throw std::invalid_argument("element '" + el.id +
                                            "' unbraced_length_mm must be a number above zero");
            }
            el.unbraced_length_mm = e["unbraced_length_mm"].get<double>();
        }
        doc.elements.push_back(std::move(el));
    }
    for (const nlohmann::json& lc : doc.load_cases) {
        // A key that is not understood would otherwise change the load without a word.
        static const std::set<std::string> known = {"id", "kind", "label", "gravity", "factor",
                                                    "distributed", "point", "self_weight",
                                                    "element_ids"};
        for (const auto& item : lc.items()) {
            if (!known.count(item.key())) {
                throw std::invalid_argument("load case has unknown key '" + item.key() + "'");
            }
        }
        if (lc.contains("self_weight") && !lc["self_weight"].is_boolean()) {
            throw std::invalid_argument("load-case self_weight must be true or false");
        }
        if (!lc.contains("element_ids")) continue;
        if (!lc["element_ids"].is_array() || lc["element_ids"].empty()) {
            throw std::invalid_argument("load-case element_ids must be a list of element ids");
        }
        for (const nlohmann::json& id : lc["element_ids"]) {
            if (!id.is_string() || !element_ids.count(id.get<std::string>())) {
                throw std::invalid_argument("load case names unknown element " + id.dump());
            }
        }
    }

    if (d.contains("supports")) {
        if (!d["supports"].is_array()) throw std::invalid_argument("supports must be an array");
        for (const auto& s : d["supports"]) {
            if (!s.is_object()) throw std::invalid_argument("each support must be an object");
            StructuralSupport support;
            support.element_id = strip(s.value("element_id", ""));
            if (!element_ids.count(support.element_id)) {
                throw std::invalid_argument("support references unknown element_id '" +
                                            support.element_id + "'");
            }
            const std::string end = lower(strip(s.value("end", "")));
            if (end != "i" && end != "j") {
                throw std::invalid_argument("support end must be 'i' or 'j'");
            }
            support.at_j = end == "j";
            if (!s.contains("restraints")) {
                throw std::invalid_argument("support for element '" + support.element_id +
                                            "' requires restraints");
            }
            parse_dof_set(s["restraints"], support.restrained, 0,
                          "support for element '" + support.element_id + "'");
            if (std::none_of(support.restrained.begin(), support.restrained.end(),
                             [](bool v) { return v; })) {
                throw std::invalid_argument("support for element '" + support.element_id +
                                            "' restrains no DOFs");
            }
            doc.supports.push_back(std::move(support));
        }
    }
    return doc;
}

std::string load_case_kind(const nlohmann::json& load_case) {
    const std::string kind = lower(load_case.value("kind", std::string("dead")));
    if (kind != "dead" && kind != "live" && kind != "wind" && kind != "snow") {
        throw std::invalid_argument("unsupported load-case kind '" + kind + "'");
    }
    return kind;
}

std::pair<std::array<double, 3>, std::array<double, 3>> element_endpoints(
    const StructuralElement& el) {
    const auto& m = el.transform;
    auto apply = [&m](double x, double y, double z) {
        return std::array<double, 3>{
            m[0] * x + m[1] * y + m[2] * z + m[3],
            m[4] * x + m[5] * y + m[6] * z + m[7],
            m[8] * x + m[9] * y + m[10] * z + m[11],
        };
    };
    return {apply(0.0, 0.0, 0.0), apply(0.0, 0.0, el.length_mm)};
}

// ---------------------------------------------------------------- materials

MaterialProps material_properties(const std::string& material) {
    // Existing family defaults retain their historical structural values.
    // Catalog alloy values below use the nominal E and nu in materials/registry.json;
    // G is the isotropic elastic shear modulus.
    static const std::pair<const char*, MaterialProps> kMaterials[] = {
        {"cedar", {6894.76, 430.92, 0.30}},
        {"df", {11000.0, 690.0, 0.30}},
        {"spf", {9500.0, 590.0, 0.30}},
        {"steel", {200000.0, 77000.0, 0.30}},
        {"concrete", {25000.0, 10400.0, 0.20}},
        {"aluminum", {69000.0, 26000.0, 0.33}},
    };
    const std::string key = lower(strip(material));
    if (key == "6061-t6" || key == "6061" || key == "aluminum_6061_t6" ||
        key == "alu_6061" || key == "aluminium 6061-t6" ||
        key == "aluminum 6061-t6" || key == "aluminium" || key == "al" ||
        key == "alu") return kMaterials[5].second;
    const auto isotropic = [](double E, double nu) {
        return MaterialProps{E, E / (2.0 * (1.0 + nu)), nu};
    };
    if (key == "7075-t6" || key == "aluminum_7075_t6" || key == "alu_7075_t6")
        return isotropic(71700.0, 0.33);
    if (key == "1018" || key == "steel_1018" || key == "aisi 1018")
        return isotropic(200000.0, 0.29);
    if (key == "304" || key == "stainless_304")
        return isotropic(193000.0, 0.29);
    if (key == "360-brass" || key == "brass_c360" || key == "c360" || key == "brass")
        return isotropic(97000.0, 0.34);
    if (key == "acrylic" || key == "acrylic_pmma")
        return isotropic(3200.0, 0.37);
    if (key == "polycarbonate")
        return isotropic(2300.0, 0.37);
    for (const auto& [fam, props] : kMaterials) {
        if (key == fam) return props;
    }
    if (key == "steel_a36" || key == "steel_a992") return kMaterials[3].second;
    for (const char* w : {"cedar", "df", "spf", "douglas", "fir", "lumber", "wood"}) {
        if (starts_with(key, w)) {
            if (starts_with(key, "cedar")) return kMaterials[0].second;
            if (starts_with(key, "spf")) return kMaterials[2].second;
            return kMaterials[1].second;
        }
    }
    if (starts_with(key, "concrete_")) return kMaterials[4].second;
    throw std::invalid_argument("unsupported structural material '" + material +
                                "'; no structural elastic properties are available");
}

double material_density_kg_m3(const std::string& material) {
    if (is_wood_material(material)) return 560.0;  // Douglas fir at 19 % moisture, the heaviest here
    const std::string key = lower(strip(material));
    if (key.find("7075") != std::string::npos) return 2810.0;
    for (const auto& [prefix, density] : std::initializer_list<std::pair<const char*, double>>{
             {"stainless", 8000.0}, {"304", 8000.0}, {"steel", 7850.0}, {"1018", 7850.0},
             {"aisi 1018", 7850.0}, {"concrete", 2400.0}, {"brass", 8500.0}, {"360-brass", 8500.0},
             {"c360", 8500.0}, {"al", 2710.0}, {"6061", 2710.0},
             {"acrylic", 1190.0}, {"polycarbonate", 1200.0}}) {
        if (starts_with(key, prefix)) return density;
    }
    return 0.0;
}

// ---------------------------------------------------------------- sections

namespace {

// Metric catalogue shorthand → (overall depth, flange width, web, flange) mm.
const std::pair<const char*, std::array<double, 4>> kNamedIShapes[] = {
    {"W150X100", {148.0, 100.0, 4.3, 7.0}},
    {"W200X100", {200.0, 100.0, 5.5, 8.0}},
    {"W250X150", {250.0, 150.0, 6.5, 9.0}},
    {"W310X165", {310.0, 165.0, 7.5, 11.8}},
};

std::vector<double> dims_of(const std::string& text) {
    static const std::regex sequence(
        R"(\s*(?:\d+(?:\.\d*)?|\.\d+)(?:E[+-]?\d+)?(?:\s*X\s*(?:\d+(?:\.\d*)?|\.\d+)(?:E[+-]?\d+)?)*\s*)");
    static const std::regex number(R"((?:\d+(?:\.\d*)?|\.\d+)(?:E[+-]?\d+)?)");
    if (!std::regex_match(text, sequence)) return {};
    std::vector<double> out;
    try {
        for (std::sregex_iterator it(text.begin(), text.end(), number), end; it != end; ++it) {
            out.push_back(std::stod(it->str()));
        }
    } catch (const std::out_of_range&) {
        throw std::invalid_argument("section dimensions are outside the representable range");
    }
    return out;
}

void require_dims(const std::vector<double>& dims, const std::string& name) {
    for (double d : dims) {
        if (!std::isfinite(d) || d <= 0.0) {
            throw std::invalid_argument("section '" + name +
                                        "' dimensions must be finite and greater than zero");
        }
    }
}

// (A, Iy, Iz, J, Smajor, Sminor), with section height along local y.
std::array<double, 6> rect_props(double w, double h) {
    const double A = w * h;
    const double Iz = w * h * h * h / 12.0;
    const double Iy = h * w * w * w / 12.0;
    const double a = h >= w ? h : w;
    const double b = h >= w ? w : h;
    const double J =
        a * b * b * b *
        (1.0 / 3.0 - 0.21 * (b / a) * (1.0 - b * b * b * b / (12.0 * a * a * a * a)));
    return {A, Iy, Iz, J, Iz / (h / 2.0), Iy / (w / 2.0)};
}

std::array<double, 6> hollow_rect_props(double w, double h, double t,
                                        const std::string& name) {
    if (2.0 * t >= std::min(w, h)) {
        throw std::invalid_argument("hollow section '" + name +
                                    "' wall thickness must be less than half its smallest side");
    }
    const double wi = w - 2.0 * t;
    const double hi = h - 2.0 * t;
    const double A = w * h - wi * hi;
    const double Iz = (w * h * h * h - wi * hi * hi * hi) / 12.0;
    const double Iy = (h * w * w * w - hi * wi * wi * wi) / 12.0;
    // Thin-wall closed-section St Venant constant, using median-line dimensions.
    const double wm = w - t, hm = h - t;
    const double J = 2.0 * t * wm * wm * hm * hm / (wm + hm);
    return {A, Iy, Iz, J, Iz / (h / 2.0), Iy / (w / 2.0)};
}

std::array<double, 6> circular_hollow_props(double od, double t,
                                            const std::string& name) {
    if (2.0 * t >= od) {
        throw std::invalid_argument("circular section '" + name +
                                    "' wall thickness must be less than its radius");
    }
    constexpr double pi = 3.14159265358979323846;
    const double id = od - 2.0 * t;
    const double A = pi * (od * od - id * id) / 4.0;
    const double I = pi * (od * od * od * od - id * id * id * id) / 64.0;
    return {A, I, I, 2.0 * I, I / (od / 2.0), I / (od / 2.0)};
}

std::array<double, 6> circular_solid_props(double diameter) {
    constexpr double pi = 3.14159265358979323846;
    const double d2 = diameter * diameter;
    const double I = pi * d2 * d2 / 64.0;
    return {pi * d2 / 4.0, I, I, 2.0 * I, 2.0 * I / diameter, 2.0 * I / diameter};
}

std::array<double, 6> hex_solid_props(double flats) {
    // Flats parallel to local z: height is flats, width is 2*flats/sqrt(3).
    constexpr double root3 = 1.73205080756887729353;
    const double d2 = flats * flats;
    const double A = root3 * d2 / 2.0;
    const double I = 5.0 * root3 * d2 * d2 / 144.0;
    // Saint-Venant torsion approximation for a regular hexagon, not the polar moment.
    const double J = 0.133 * A * d2;
    return {A, I, I, J, 2.0 * I / flats, root3 * I / flats};
}

std::array<double, 6> i_props(double h, double b, double tw, double tf,
                              const std::string& name) {
    if (2.0 * tf >= h || tw >= b) {
        throw std::invalid_argument("I-section '" + name +
                                    "' web/flange dimensions do not fit its envelope");
    }
    const double hw = h - 2.0 * tf;
    const double A = 2.0 * b * tf + hw * tw;
    const double Iz = b * h * h * h / 12.0 - (b - tw) * hw * hw * hw / 12.0;
    const double Iy = 2.0 * (tf * b * b * b / 12.0) + hw * tw * tw * tw / 12.0;
    const double J = (2.0 * b * tf * tf * tf + hw * tw * tw * tw) / 3.0;
    return {A, Iy, Iz, J, Iz / (h / 2.0), Iy / (b / 2.0)};
}

}  // namespace

SectionProps section_properties(const std::string& section_name, const std::string& material,
                                const std::string& element_type) {
    (void)element_type;
    const MaterialProps mp = material_properties(material);
    const std::string key = upper(strip(section_name));
    if (key.empty()) throw std::invalid_argument("section_name must not be empty");

    SectionProps out;
    out.E = mp.E;
    out.G = mp.G;
    out.nu = mp.nu;
    if (const auto aisc = get_aisc_section(key)) {
        auto value = [&aisc](const char* name) { return (*aisc)[name].get<double>(); };
        out.A = value("A");
        out.Iy = value("Iy");
        out.Iz = value("Ix");
        out.J = value("J");
        out.S_major = value("Sx");
        out.S_minor = value("Sy");
        const char series = key[key.find(':') == std::string::npos ? 0 : key.find(':') + 1];
        if (series == 'W' || series == 'S') {  // a channel can also buckle by twisting
            out.shape = "I";
            out.Z_major = value("Zx");
            out.Z_minor = value("Zy");
            out.Cw = value("Cw");
            out.d = value("d");
            out.bf = value("bf");
            out.tf = value("tf");
            out.tw = value("tw");
        }
        return out;
    }
    const bool wood = is_wood_material(material);
    // Stiffness of a piece of wood depends on whether it is lumber or a timber.
    auto rectangle = [&](double w, double h) {
        const auto r = rect_props(w, h);
        out.A = r[0];
        out.Iy = r[1];
        out.Iz = r[2];
        out.J = r[3];
        out.S_major = r[4];
        out.S_minor = r[5];
        out.shape = "rect";
        out.d = h;
        out.bf = w;
        if (wood) {
            out.E = wood_values(material, w, h).e;
            out.G = out.E / 16.0;
        }
        return out;
    };
    if (wood) {
        if (const auto lumber = get_lumber_section(key)) {
            return rectangle((*lumber)["b_actual_mm"].get<double>(),
                             (*lumber)["d_actual_mm"].get<double>());
        }
    }
    const auto check_wood_size = [&](double w, double h) {
        if (wood && std::max(w, h) <= 24.0) {  // inches meant, but not a size in the table
            throw std::invalid_argument("lumber size '" + section_name + "' is not in the table; "
                                        "give the actual size in mm, such as 38x89");
        }
    };

    std::array<double, 6> p{};
    bool have = false;
    for (const auto& [name, dims] : kNamedIShapes) {
        if (key == name) {
            p = i_props(dims[0], dims[1], dims[2], dims[3], section_name);
            have = true;
            break;
        }
    }

    if (!have) {
        std::string body = key;
        enum class Shape { generic, i, hollow_rect, hollow_circle, round, hex, rect };
        Shape shape = Shape::generic;
        size_t required = 0;
        if (starts_with(key, "ROUND")) {
            shape = Shape::round; body = key.substr(5); required = 1;
        } else if (starts_with(key, "HEX")) {
            shape = Shape::hex; body = key.substr(3); required = 1;
        } else if (starts_with(key, "RECT")) {
            shape = Shape::rect; body = key.substr(4); required = 2;
        } else if (starts_with(key, "RHS") || starts_with(key, "HSS")) {
            shape = Shape::hollow_rect; body = key.substr(3); required = 3;
        } else if (starts_with(key, "CHS")) {
            shape = Shape::hollow_circle; body = key.substr(3); required = 2;
        } else if (starts_with(key, "PIPE")) {
            shape = Shape::hollow_circle; body = key.substr(4); required = 2;
        } else if (starts_with(key, "I")) {
            shape = Shape::i; body = key.substr(1); required = 4;
        } else if (starts_with(key, "W")) {
            throw std::invalid_argument("unknown steel section '" + section_name + "'");
        }
        const auto d = dims_of(body);
        if ((required && d.size() != required) ||
            (!required && d.size() != 2 && d.size() != 3)) {
            throw std::invalid_argument("section '" + section_name +
                                        "' requires valid dimensional section values in mm");
        }
        require_dims(d, section_name);
        if (shape == Shape::generic) shape = d.size() == 2 ? Shape::rect : Shape::hollow_rect;
        switch (shape) {
            case Shape::round:
                p = circular_solid_props(d[0]);
                out.shape = "round";
                break;
            case Shape::hex: p = hex_solid_props(d[0]); break;
            case Shape::hollow_circle:
                p = circular_hollow_props(d[0], d[1], section_name);
                out.shape = "tube";
                out.d = out.bf = d[0];
                out.tw = d[1];
                break;
            case Shape::hollow_rect:
                p = hollow_rect_props(d[0], d[1], d[2], section_name);
                out.shape = "box";
                out.bf = d[0];
                out.d = d[1];
                out.tw = d[2];
                break;
            case Shape::i: p = i_props(d[0], d[1], d[2], d[3], section_name); break;
            default: p = rect_props(d[0], d[1]); break;
        }
        for (double value : p) {
            if (!std::isfinite(value) || value <= 0.0) {
                throw std::invalid_argument("section '" + section_name +
                                            "' has non-finite or non-positive properties");
            }
        }
        if (shape == Shape::rect) {
            check_wood_size(d[0], d[1]);
            return rectangle(d[0], d[1]);
        }
    }
    out.A = p[0];
    out.Iy = p[1];
    out.Iz = p[2];
    out.J = p[3];
    out.S_major = p[4];
    out.S_minor = p[5];
    return out;
}

// ---------------------------------------------------------------- load combos

std::vector<std::pair<std::string, double>> LoadCombo::factors() const {
    std::vector<std::pair<std::string, double>> out;
    if (dead != 0.0) out.emplace_back("dead", dead);
    if (live != 0.0) out.emplace_back("live", live);
    if (wind != 0.0) out.emplace_back("wind", wind);
    if (snow != 0.0) out.emplace_back("snow", snow);
    return out;
}

namespace {

// dead, live, wind, snow, NDS load duration (2.3.2: 0.9 dead, 1.0 live, 1.15 snow, 1.6 wind)
const LoadCombo kStrength[] = {  // ASCE 7-16 2.3.1, combinations 1 to 5
    {"DEAD_ONLY", 1.4, 0.0, 0.0, 0.0},
    {"DEAD_LIVE", 1.2, 1.6, 0.0, 0.0},
    {"DEAD_LIVE_SNOW", 1.2, 1.6, 0.0, 0.5},
    {"DEAD_SNOW_LIVE", 1.2, 1.0, 0.0, 1.6},
    {"DEAD_SNOW_WIND", 1.2, 0.0, 0.5, 1.6},
    {"DEAD_WIND_LIVE_SNOW", 1.2, 1.0, 1.0, 0.5},
    {"UPLIFT_WIND", 0.9, 0.0, 1.0, 0.0},
};
const LoadCombo kAllowable[] = {  // ASCE 7-16 2.4.1, combinations 1 to 7
    {"ASD_DEAD", 1.0, 0.0, 0.0, 0.0, 0.9},
    {"ASD_DEAD_LIVE", 1.0, 1.0, 0.0, 0.0, 1.0},
    {"ASD_DEAD_SNOW", 1.0, 0.0, 0.0, 1.0, 1.15},
    {"ASD_DEAD_LIVE_SNOW", 1.0, 0.75, 0.0, 0.75, 1.15},
    {"ASD_DEAD_WIND", 1.0, 0.0, 0.6, 0.0, 1.6},
    {"ASD_DEAD_LIVE_WIND_SNOW", 1.0, 0.75, 0.45, 0.75, 1.6},
    {"ASD_UPLIFT_WIND", 0.6, 0.0, 0.6, 0.0, 1.6},
};
// Not an ASCE 7 combination; kept because documents ask for it by name.
const LoadCombo kLegacyWind = {"DEAD_LIVE_WIND", 1.2, 1.6, 0.5, 0.0};

// The combinations that still differ once the absent load kinds are dropped.
template <size_t N>
std::vector<LoadCombo> applicable(const LoadCombo (&table)[N], const std::set<std::string>& kinds) {
    std::vector<LoadCombo> out;
    for (LoadCombo c : table) {
        // Without its leading load, a combination only repeats a heavier one.
        const bool led_by_snow = c.snow == 1.6, led_by_wind = c.wind == 1.0;
        if ((led_by_snow && !kinds.count("snow")) || (led_by_wind && !kinds.count("wind"))) continue;
        if (!kinds.count("dead")) c.dead = 0.0;
        if (!kinds.count("live")) c.live = 0.0;
        if (!kinds.count("wind")) c.wind = 0.0;
        if (!kinds.count("snow")) c.snow = 0.0;
        const bool dead_alone = c.live == 0.0 && c.wind == 0.0 && c.snow == 0.0;
        if (dead_alone && (c.dead == 0.0 || !out.empty())) continue;  // the first is the largest
        c.load_duration = c.wind != 0.0 ? 1.6 : c.snow != 0.0 ? 1.15 : c.live != 0.0 ? 1.0 : 0.9;
        bool repeated = false;
        for (const LoadCombo& seen : out) {
            repeated = repeated || seen.factors() == c.factors();
        }
        if (!repeated) out.push_back(c);
    }
    return out;
}

}  // namespace

std::vector<LoadCombo> strength_combos(const std::set<std::string>& kinds) {
    return applicable(kStrength, kinds);
}

std::vector<LoadCombo> allowable_stress_combos(const std::set<std::string>& kinds) {
    return applicable(kAllowable, kinds);
}

LoadCombo get_combo(const std::string& name) {
    const std::string key = upper(strip(name));
    for (const LoadCombo& c : kStrength) {
        if (c.name == key) return c;
    }
    for (const LoadCombo& c : kAllowable) {
        if (c.name == key) return c;
    }
    if (key == kLegacyWind.name) return kLegacyWind;
    throw std::out_of_range("unknown load combo '" + name + "'");
}

}  // namespace chudware::structural
