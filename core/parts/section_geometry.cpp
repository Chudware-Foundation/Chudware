#include "parts/section_geometry.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "structural/sections.h"

namespace chudware::parts {
namespace {

using Point = std::array<double, 2>;

json dim(double value) {
    return {{"value", value}, {"expr", nullptr}};
}

// Keep a single, closed editable wire, with independent critical dimensions
// and geometric relations instead of fixing each line's coordinates.
class Outline {
public:
    template <std::size_t N>
    explicit Outline(const std::array<Point, N>& points) {
        for (std::size_t i = 0; i < N; ++i) {
            const Point& a = points[i];
            const Point& b = points[(i + 1) % N];
            const std::string id = "e" + std::to_string(i + 1);
            const std::string next = "e" + std::to_string((i + 1) % N + 1);
            entities_.push_back({{"id", id}, {"type", "line"},
                                 {"p1", {a[0], a[1]}}, {"p2", {b[0], b[1]}}});
            relation("coincident", json::array({id + ".p2", next + ".p1"}));
            relation(a[1] == b[1] ? "horizontal" : "vertical", json::array({id}));
        }
    }

    void relation(const char* type, json refs) {
        constraints_.push_back({{"id", next_id()}, {"type", type}, {"refs", std::move(refs)}});
    }

    void length(const char* entity, double value) {
        constraints_.push_back({{"id", next_id()}, {"type", "length"},
                                {"refs", json::array({entity})}, {"value", dim(value)}});
    }

    void distance(const char* first, const char* second, const char* axis, double value) {
        constraints_.push_back({{"id", next_id()}, {"type", "distance"},
                                {"refs", json::array({first, second})},
                                {"axis", axis}, {"value", dim(value)}});
    }

    json extrude(const std::string& name, double length_mm) && {
        json ops = json::array();
        ops.push_back({{"op", "add_feature"},
                       {"feature", {{"type", "sketch"}, {"name", name + " profile"},
                                    {"params", {{"entities", std::move(entities_)},
                                                {"constraints", std::move(constraints_)}}},
                                    {"refs", {{"plane", "plane.top"}}}}}});
        // Select the whole profile, not a guessed point in the void of a channel.
        const json region{{"kind", "region"}, {"sketch", "$0"}, {"hint_index", 0}};
        ops.push_back({{"op", "add_feature"},
                       {"feature", {{"type", "extrude"}, {"name", name + " extrusion"},
                                    {"params", {{"mode", "new"}, {"end", "blind"},
                                                {"depth", dim(length_mm)}}},
                                    {"refs", {{"profile", json::array({region})}}}}}});
        return ops;
    }

private:
    std::string next_id() const { return "c" + std::to_string(constraints_.size() + 1); }
    json entities_ = json::array();
    json constraints_ = json::array();
};

std::string compact_upper(const std::string& text) {
    std::string result;
    result.reserve(text.size());
    for (unsigned char ch : text) {
        if (!std::isspace(ch)) result.push_back(static_cast<char>(std::toupper(ch)));
    }
    return result;
}

double required_dimension(const json& section, const char* key, const std::string& size) {
    const auto it = section.find(key);
    if (it == section.end() || !it->is_number())
        throw std::invalid_argument("section " + size + " is missing dimension " + key);
    const double value = it->get<double>();
    if (!std::isfinite(value) || value <= 0.0)
        throw std::invalid_argument("section " + size + " has invalid dimension " + key);
    return value;
}

double section_length(double requested, double default_basis) {
    const double result = requested == 0.0 ? 3.0 * default_basis : requested;
    if (!std::isfinite(result) || result <= 0.0)
        throw std::invalid_argument("section length must be positive and finite");
    return result;
}

void center_outline(Outline& outline, const char* vertical_midpoint) {
    outline.relation("point_on", json::array({"e1.mid", "axis.v"}));
    outline.relation("point_on", json::array({vertical_midpoint, "axis.h"}));
}

json feature(const char* type, const std::string& name, json params, json refs = json()) {
    json out{{"type", type}, {"name", name}, {"params", std::move(params)}};
    if (!refs.is_null()) out["refs"] = std::move(refs);
    return {{"op", "add_feature"}, {"feature", std::move(out)}};
}

json cylinder(const std::string& name, double diameter, double height, double x, double y,
              double z, const char* mode) {
    return feature("cylinder", name, {{"radius", dim(diameter / 2.0)}, {"height", dim(height)},
                                      {"at", {x, y, z}}, {"centered", false},
                                      {"mode", mode}, {"merge", true}});
}

// A closed polygon swept along +Z. `mode` is "new" for the body, "cut" for a void.
void prism(json& ops, const std::string& name, const std::vector<Point>& points, double height,
           const char* mode) {
    json entities = json::array(), constraints = json::array();
    const std::size_t n = points.size();
    Point centre{0.0, 0.0};
    for (std::size_t i = 0; i < n; ++i) {
        const Point& a = points[i];
        const Point& b = points[(i + 1) % n];
        centre[0] += a[0] / n;
        centre[1] += a[1] / n;
        const std::string id = "e" + std::to_string(i + 1);
        entities.push_back({{"id", id}, {"type", "line"}, {"p1", a}, {"p2", b}});
        constraints.push_back({{"id", "c" + std::to_string(i + 1)}, {"type", "coincident"},
                               {"refs", {id + ".p2", "e" + std::to_string((i + 1) % n + 1) + ".p1"}}});
    }
    const std::string sketch = "$" + std::to_string(ops.size());
    ops.push_back(feature("sketch", name + " profile",
                          {{"entities", std::move(entities)}, {"constraints", std::move(constraints)}},
                          {{"plane", "plane.top"}}));
    const json region{{"kind", "region"}, {"sketch", sketch}, {"centroid", centre}, {"hint_index", 0}};
    ops.push_back(feature("extrude", name, {{"mode", mode}, {"end", "blind"}, {"depth", dim(height)}},
                          {{"profile", json::array({region})}}));
}

// "0.125in", "25mm", "0.125inx0.5in", "25mmx2mm-wall" -> millimetres.
std::vector<double> stock_sizes(const std::string& text) {
    std::vector<double> out;
    const char* at = text.c_str();
    while (*at) {
        char* end = nullptr;
        const double value = std::strtod(at, &end);
        const bool inches = end != at && end[0] == 'i' && end[1] == 'n';
        const bool metric = end != at && end[0] == 'm' && end[1] == 'm';
        if ((!inches && !metric) || !std::isfinite(value) || value <= 0.0) return {};
        out.push_back(inches ? value * 25.4 : value);
        at = end + 2;
        if (std::string(at) == "-wall") return out;
        if (*at == 'x') {
            ++at;
            if (!*at) return {};
        } else if (*at) return {};
    }
    return out;
}

PartBuild stock_build(const std::string& name, const std::string& shape, double length, json ops,
                      json specs, const char* basis, json omissions) {
    PartBuild result;
    result.name = name;
    result.ops = std::move(ops);
    specs["section_type"] = shape;
    specs["profile_basis"] = basis;
    specs["omissions"] = std::move(omissions);
    const std::string size = specs["standard"].get<std::string>() + ":" +
                             specs["designation"].get<std::string>();
    result.meta = {{"family", "section_profile"}, {"size", size}, {"length_mm", length},
                   {"geometry_quality", "idealized_catalog_profile"}, {"specs", std::move(specs)}};
    return result;
}

PartBuild build_raw_stock(const std::string& shape, const std::string& rest, double length_mm,
                          double width_mm) {
    // rest is "<material>:<shape>:<size>"
    const std::string middle = ":" + shape + ":";
    const std::size_t split = rest.find(middle);
    const std::string material = split == std::string::npos ? "" : rest.substr(0, split);
    const std::vector<double> mm =
        split == std::string::npos ? std::vector<double>{} : stock_sizes(rest.substr(split + middle.size()));
    const bool two = shape == "FLAT-BAR" || shape == "ROUND-TUBE";
    if (material.empty() || mm.size() != (two ? 2u : 1u))
        throw std::invalid_argument("unknown raw stock size: " + shape + ":" + rest);

    json ops = json::array();
    json specs{{"standard", shape}, {"designation", rest}, {"material", material}};
    double length = length_mm;
    const std::string name =
        (shape == "ROUND-BAR" ? "Round Bar " : shape == "HEX-BAR" ? "Hex Bar "
         : shape == "FLAT-BAR" ? "Flat Bar " : shape == "ROUND-TUBE" ? "Round Tube " : "Plate ") +
        material + " " + rest.substr(split + middle.size());
    if (shape == "PLATE-SHEET") {
        length = length_mm == 0.0 ? 300.0 : length_mm;
        const double width = width_mm == 0.0 ? 300.0 : width_mm;
        specs["thickness_mm"] = mm[0];
        specs["width_mm"] = width;
        const std::array<Point, 4> points{{{-length / 2, -width / 2}, {length / 2, -width / 2},
                                           {length / 2, width / 2}, {-length / 2, width / 2}}};
        Outline outline(points);
        outline.length("e1", length);
        outline.length("e2", width);
        center_outline(outline, "e2.mid");
        ops = std::move(outline).extrude(name, mm[0]);
    } else if (shape == "ROUND-BAR") {
        length = section_length(length_mm, std::max(mm[0], 30.0));
        specs["diameter_mm"] = mm[0];
        ops.push_back(cylinder("bar", mm[0], length, 0, 0, 0, "boss"));
    } else if (shape == "HEX-BAR") {
        length = section_length(length_mm, std::max(mm[0], 30.0));
        specs["across_flats_mm"] = mm[0];
        std::vector<Point> points;
        for (int i = 0; i < 6; ++i) {
            const double angle = (30.0 + 60.0 * i) * 3.14159265358979323846 / 180.0;
            points.push_back({mm[0] / std::sqrt(3.0) * std::cos(angle),
                              mm[0] / std::sqrt(3.0) * std::sin(angle)});
        }
        prism(ops, name, points, length, "new");
    } else if (shape == "FLAT-BAR") {
        length = section_length(length_mm, std::max(mm[1], 30.0));
        specs["thickness_mm"] = mm[0];
        specs["width_mm"] = mm[1];
        const double w = mm[1] / 2.0, t = mm[0] / 2.0;
        const std::array<Point, 4> points{{{-w, -t}, {w, -t}, {w, t}, {-w, t}}};
        Outline outline(points);
        outline.length("e1", mm[1]);
        outline.length("e2", mm[0]);
        center_outline(outline, "e2.mid");
        ops = std::move(outline).extrude(name, length);
    } else {  // ROUND-TUBE
        const double bore = mm[0] - 2.0 * mm[1];
        if (bore <= 0.0) throw std::invalid_argument("tube wall is thicker than its radius: " + name);
        length = section_length(length_mm, std::max(mm[0], 30.0));
        specs["od_mm"] = mm[0];
        specs["wall_mm"] = mm[1];
        ops.push_back(cylinder("tube", mm[0], length, 0, 0, 0, "boss"));
        ops.push_back(cylinder("bore", bore, length + 2.0, 0, 0, -1.0, "cut"));
    }
    // Stock grades the material registry knows. The rest stay unset and say so.
    static const std::map<std::string, const char*> kMaterials = {
        {"6061-T6", "aluminum_6061_t6"}, {"7075-T6", "aluminum_7075_t6"}, {"1018", "steel_1018"},
        {"4140", "steel_4140_annealed"}, {"304", "stainless_304"},
        {"316", "stainless_astm_a312_tp316"}, {"360-brass", "brass_c360"},
        {"hdpe", "hdpe_generic_sheet"}, {"acrylic", "acrylic_pmma"}, {"polycarbonate", "polycarbonate"}};
    json omissions = json::array({"corner radii and manufacturing tolerances"});
    const auto known = kMaterials.find(material);
    if (known != kMaterials.end()) {
        ops.push_back({{"op", "set_material"}, {"key", known->second}});
        specs["material_key"] = known->second;
    } else {
        omissions.push_back("material " + material + " is not in the registry; the part has none set");
    }
    return stock_build(name, shape, length, std::move(ops), std::move(specs),
                       "nominal stock size, sharp corners", std::move(omissions));
}

// Nominal slot dimensions shared by interchangeable framing of each size, mm.
// Makers differ in corner radii, hollows and web thickness.
struct SlotProfile {
    const char* series;
    double module;         // one slotted cell
    int cells;             // along +Y
    double opening, lip;   // slot mouth width and depth
    double cavity, depth;  // widest T width, and slot depth from the face
    double bore;           // end-tap hole
};
constexpr SlotProfile kSlotProfiles[] = {
    {"2020", 20.0, 1, 6.2, 1.8, 11.0, 6.1, 4.2},  {"2040", 20.0, 2, 6.2, 1.8, 11.0, 6.1, 4.2},
    {"3030", 30.0, 1, 8.2, 2.0, 16.5, 9.0, 6.8},  {"3060", 30.0, 2, 8.2, 2.0, 16.5, 9.0, 6.8},
    {"4040", 40.0, 1, 8.2, 4.5, 20.0, 12.25, 6.8}, {"4080", 40.0, 2, 8.2, 4.5, 20.0, 12.25, 6.8},
    {"1010", 25.4, 1, 6.5, 2.2, 14.8, 6.9, 5.2},  {"1515", 38.1, 1, 8.1, 3.4, 20.6, 11.4, 6.7},
};

PartBuild build_t_slot(const std::string& series, double length_mm) {
    const auto p = std::find_if(std::begin(kSlotProfiles), std::end(kSlotProfiles),
                                [&](const SlotProfile& row) { return series == row.series; });
    if (p == std::end(kSlotProfiles))
        throw std::invalid_argument("unknown T-slot series: " + series);
    const double h = p->module / 2.0;
    const double length = section_length(length_mm, std::max(p->module, 50.0));
    // The T tapers towards the core, leaving a diagonal web (1.5 mm at 20 mm) to each corner.
    const double web = 1.5 * p->module / 20.0 / std::sqrt(2.0);
    const double mouth = p->opening / 2.0, half = p->cavity / 2.0, floor = h - p->depth;
    const double inner = std::min(half, floor - web);

    // Slot outline for the face a distance h along +X of a cell centred on (0, cy),
    // counter-clockwise; `turn` rotates it by quarter turns.
    const std::vector<Point> slot{{h, -mouth}, {h - p->lip, -mouth}, {h - p->lip, -half},
                                  {half + web, -half}, {floor, -inner}, {floor, inner},
                                  {half + web, half}, {h - p->lip, half}, {h - p->lip, mouth},
                                  {h, mouth}};
    std::vector<Point> outline;
    const auto add_slot = [&](int turn, double cy) {
        for (Point q : slot) {
            for (int i = 0; i < turn; ++i) q = {-q[1], q[0]};
            outline.push_back({q[0], q[1] + cy});
        }
    };
    const double first = -(p->cells - 1) * h, last = -first;
    outline.push_back({h, first - h});
    for (int i = 0; i < p->cells; ++i) add_slot(0, first + 2.0 * h * i);
    outline.push_back({h, last + h});
    add_slot(1, last);
    outline.push_back({-h, last + h});
    for (int i = p->cells - 1; i >= 0; --i) add_slot(2, first + 2.0 * h * i);
    outline.push_back({-h, first - h});
    add_slot(3, first);

    const std::string name = "T-Slot Extrusion " + series;
    json ops = json::array();
    prism(ops, name, outline, length, "new");
    for (int i = 0; i < p->cells; ++i)
        ops.push_back(cylinder("end tap bore " + std::to_string(i + 1), p->bore, length + 2.0, 0,
                               first + 2.0 * h * i, -1.0, "cut"));
    if (p->cells == 2) {  // the closed chamber between the two cells
        const double y0 = h - floor, y1 = h - half - web;
        prism(ops, "centre chamber",
              {{-inner, -y0}, {inner, -y0}, {half, -y1}, {half, y1},
               {inner, y0}, {-inner, y0}, {-half, y1}, {-half, -y1}},
              length, "cut");
    }
    return stock_build(name, "T-SLOT", length, std::move(ops),
                       {{"standard", "T-SLOT"}, {"designation", series}, {"slot_mm", p->opening},
                        {"width_mm", p->module}, {"height_mm", p->module * p->cells}},
                       "nominal interchangeable framing profile with straight-sided T slots",
                       json::array({"corner radii, maker-specific hollows and web thickness",
                                    "6105-T5 is not in the material registry; the part has none set"}));
}

}  // namespace

PartBuild build_section_geometry(const std::string& size, double length_mm, double width_mm) {
    if (!std::isfinite(length_mm) || length_mm < 0.0)
        throw std::invalid_argument("section length must be positive and finite");
    if (!std::isfinite(width_mm) || width_mm < 0.0)
        throw std::invalid_argument("section width must be positive and finite");
    const std::size_t first = size.find(':');
    const std::string shape = size.substr(0, first);
    const std::string rest = first == std::string::npos ? std::string() : size.substr(first + 1);
    if (width_mm != 0.0 && shape != "PLATE-SHEET")
        throw std::invalid_argument("width_mm applies only to plate and sheet");
    if (shape == "ROUND-BAR" || shape == "HEX-BAR" || shape == "FLAT-BAR" ||
        shape == "ROUND-TUBE" || shape == "PLATE-SHEET")
        return build_raw_stock(shape, rest, length_mm, width_mm);
    if (shape == "T-SLOT") return build_t_slot(rest, length_mm);

    const std::size_t separator = size.find(':');
    if (separator == std::string::npos || size.find(':', separator + 1) != std::string::npos)
        throw std::invalid_argument("section size must be <standard>:<designation>");
    const std::string standard = compact_upper(size.substr(0, separator));
    const std::string key = compact_upper(size.substr(separator + 1));
    if (standard.empty() || key.empty())
        throw std::invalid_argument("section size must be <standard>:<designation>");
    if (standard != "AISC360" && standard != "NDS")
        throw std::invalid_argument("unsupported section standard: " + standard);

    std::string designation = key;
    std::replace(designation.begin(), designation.end(), 'X', 'x');
    const std::string canonical_size = standard + ":" + designation;
    const auto found = standard == "AISC360" ? structural::get_aisc_section(key)
                                              : structural::get_lumber_section(key);
    if (!found)
        throw std::invalid_argument("section not found in structural catalog: " + canonical_size);
    const json& catalog = *found;
    json specs;
    json ops;
    double length;

    if (standard == "AISC360") {
        // Only W/S I-sections and C channels are represented by these catalog
        // fields. Refuse a future catalog entry with an unsupported prefix.
        if (key.size() < 2 || !std::isdigit(static_cast<unsigned char>(key[1])) ||
            (key[0] != 'W' && key[0] != 'S' && key[0] != 'C'))
            throw std::invalid_argument("unsupported AISC section profile: " + designation);
        const double d = required_dimension(catalog, "d", canonical_size);
        const double bf = required_dimension(catalog, "bf", canonical_size);
        const double tf = required_dimension(catalog, "tf", canonical_size);
        const double tw = required_dimension(catalog, "tw", canonical_size);
        if (tw >= bf || tf >= d / 2.0)
            throw std::invalid_argument("section " + canonical_size + " has degenerate flange or web dimensions");
        length = section_length(length_mm, d);
        const double left = -bf / 2.0, right = bf / 2.0;
        const double bottom = -d / 2.0, top = d / 2.0;
        const bool channel = key[0] == 'C';
        if (channel) {
            const double web = left + tw;
            const std::array<Point, 8> points{{
                {left, bottom}, {right, bottom}, {right, bottom + tf},
                {web, bottom + tf}, {web, top - tf}, {right, top - tf},
                {right, top}, {left, top},
            }};
            Outline outline(points);
            outline.length("e1", bf);
            outline.length("e2", tf);
            outline.length("e8", d);
            outline.distance("e1.p1", "e3.p2", "h", tw);
            outline.relation("equal", json::array({"e1", "e7"}));
            outline.relation("equal", json::array({"e2", "e6"}));
            center_outline(outline, "e8.mid");
            ops = std::move(outline).extrude(canonical_size, length);
        } else {
            const double web = tw / 2.0;
            const std::array<Point, 12> points{{
                {left, bottom}, {right, bottom}, {right, bottom + tf},
                {web, bottom + tf}, {web, top - tf}, {right, top - tf},
                {right, top}, {left, top}, {left, top - tf},
                {-web, top - tf}, {-web, bottom + tf}, {left, bottom + tf},
            }};
            Outline outline(points);
            outline.length("e1", bf);
            outline.length("e2", tf);
            outline.distance("e1.p1", "e7.p2", "v", d);
            outline.distance("e4.p1", "e10.p1", "h", tw);
            outline.relation("equal", json::array({"e2", "e6"}));
            outline.relation("equal", json::array({"e2", "e8"}));
            outline.relation("equal", json::array({"e2", "e12"}));
            outline.relation("equal", json::array({"e1", "e7"}));
            outline.relation("equal", json::array({"e3", "e5"}));
            outline.relation("equal", json::array({"e3", "e11"}));
            center_outline(outline, "e4.mid");
            ops = std::move(outline).extrude(canonical_size, length);
        }
        json omissions = json::array({"rolled root and toe radii",
                                      "manufacturing tolerances and material grade"});
        if (key[0] == 'C' || key[0] == 'S')
            omissions.push_back("tapered flange surfaces");
        specs = {{"standard", standard}, {"designation", designation},
                 {"section_type", channel ? "channel" : "i_section"},
                 {"d", d}, {"bf", bf}, {"tf", tf}, {"tw", tw},
                 {"source", "core/structural/data_aisc.h: curated AISC W/S/C section table (mm)"},
                 {"profile_basis", "idealized parallel flanges and sharp corners using catalog dimensions"},
                 {"idealized_profile_area_mm2", (d - 2.0 * tf) * tw + 2.0 * bf * tf},
                 {"catalog_properties", catalog}, {"omissions", std::move(omissions)}};
    } else {
        const double b = required_dimension(catalog, "b_actual_mm", canonical_size);
        const double d = required_dimension(catalog, "d_actual_mm", canonical_size);
        length = section_length(length_mm, std::max(b, d));
        const std::array<Point, 4> points{{
            {-b / 2.0, -d / 2.0}, {b / 2.0, -d / 2.0},
            {b / 2.0, d / 2.0}, {-b / 2.0, d / 2.0},
        }};
        Outline outline(points);
        outline.length("e1", b);
        outline.length("e2", d);
        center_outline(outline, "e2.mid");
        ops = std::move(outline).extrude(canonical_size, length);
        specs = {{"standard", standard}, {"designation", designation},
                 {"section_type", "rectangle"}, {"b_actual_mm", b}, {"d_actual_mm", d},
                 {"source", "core/structural/data_lumber.h: NDS/PS 20 dressed S4S table (mm)"},
                 {"profile_basis", "sharp-cornered rectangle using catalog dimensions rounded to mm"},
                 {"idealized_profile_area_mm2", b * d}, {"catalog_properties", catalog},
                 {"omissions", json::array({"edge rounding", "manufacturing tolerances and material grade"})}};
    }

    PartBuild result;
    result.name = canonical_size;
    result.ops = std::move(ops);
    result.meta = {{"family", "section_profile"}, {"size", canonical_size},
                   {"length_mm", length}, {"geometry_quality", "idealized_catalog_profile"},
                   {"specs", std::move(specs)}};
    return result;
}

}  // namespace chudware::parts
