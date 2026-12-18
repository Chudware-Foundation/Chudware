#include "ecad/kicad_frame.h"

#include "ecad/kicad_libs.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace chudware::ecad::kicad {
using nlohmann::json;
namespace {

std::string node_tag(const json& n) {
    return n.is_array() && !n.empty() && n[0].is_string() ? n[0].get<std::string>() : "";
}
// Index of the first child with this tag, 0 when absent.
std::size_t child_index(const json& n, const std::string& key) {
    for (std::size_t i = 1; n.is_array() && i < n.size(); ++i)
        if (node_tag(n[i]) == key) return i;
    return 0;
}
const json* child(const json& n, const std::string& key) {
    const std::size_t i = child_index(n, key);
    return i ? &n[i] : nullptr;
}
double number(const json& n, std::size_t i) {
    return n.is_array() && n.size() > i && n[i].is_number() ? n[i].get<double>() : 0.0;
}
std::string text(const json& n, std::size_t i) {
    return n.is_array() && n.size() > i && n[i].is_string() ? n[i].get<std::string>() : "";
}
bool is_text(const std::string& kind) { return kind == "property" || kind == "fp_text"; }
bool is_framed(const std::string& kind) {
    return kind == "pad" || kind == "property" || kind.rfind("fp_", 0) == 0;
}

// Degrees in [0, 360) without the noise of adding and subtracting the same angle.
double normal(double degrees) {
    double a = std::fmod(std::round(degrees * 1e9) / 1e9, 360.0);
    if (a < 0.0) a += 360.0;
    a = std::round(a * 1e9) / 1e9;
    return a >= 360.0 ? 0.0 : a;
}
// Whether two angles agree, for pads whose copper looks the same after `period` degrees.
bool agrees(double a, double b, double period = 360.0) {
    return std::abs(std::remainder(a - b, period)) < 1e-3;
}

double file_angle(double local, const FootprintFrame& f, bool is_text_node) {
    if (!f.back) return f.angle + local;
    return f.angle - local + (is_text_node ? 180.0 : 0.0);  // KiCad flips text upside down
}
double local_angle(double file, const FootprintFrame& f, bool is_text_node) {
    if (!f.back) return file - f.angle;
    return f.angle - file + (is_text_node ? 180.0 : 0.0);
}

// Turn geometry over the x axis, as KiCad's flip does.
void mirror_y(json& n) {
    static const std::set<std::string> points{"at", "start", "end", "mid", "center",
                                              "xy", "offset", "rect_delta"};
    const std::string kind = node_tag(n);
    if (points.count(kind) && n.size() > 2 && n[2].is_number() && n[2] != 0)
        n[2] = -n[2].get<double>();
    for (std::size_t i = 1; i < n.size(); ++i) {
        if (n[i].is_array()) mirror_y(n[i]);
        else if (kind == "chamfer" && n[i].is_string()) {
            const std::string corner = n[i].get<std::string>();
            if (corner.rfind("top_", 0) == 0) n[i] = "bottom_" + corner.substr(4);
            else if (corner.rfind("bottom_", 0) == 0) n[i] = "top_" + corner.substr(7);
        }
    }
}

void swap_layers(json& n) {
    const std::string kind = node_tag(n);
    for (std::size_t i = 1; i < n.size(); ++i) {
        if (n[i].is_array()) swap_layers(n[i]);
        else if ((kind == "layer" || kind == "layers") && n[i].is_string())
            n[i] = opposite_layer(n[i].get<std::string>());
    }
}

// Text on the back reads through the board: (effects ... (justify ... mirror)).
void swap_text_mirror(json& part) {
    const std::size_t at = child_index(part, "effects");
    if (!at) return;
    json& effects = part[at];
    const std::size_t j = child_index(effects, "justify");
    if (!j) {
        effects.push_back(json::array({"justify", "mirror"}));
        return;
    }
    json& justify = effects[j];
    for (std::size_t i = 1; i < justify.size(); ++i)
        if (justify[i] == "mirror") {
            justify.erase(i);
            if (justify.size() == 1) effects.erase(j);
            return;
        }
    justify.push_back("mirror");
}

void set_at_angle(json& at, double angle) {
    if (!at.is_array() || at.size() < 3) return;  // no position to turn
    if (at.size() > 3 && at[3].is_number()) at[3] = angle;
    else if (angle != 0.0) at.insert(at.begin() + 3, angle);
}

// ------------------------------------------------------------ boards by older versions

struct PadSeat { std::string number; double x, y, angle; };  // as a board file stores them

std::vector<PadSeat> pad_seats(const json& footprint) {
    std::vector<PadSeat> out;
    for (const json& part : footprint) {
        if (node_tag(part) != "pad") continue;
        const json* at = child(part, "at");
        const json none = json::array();
        const json& place = at ? *at : none;
        out.push_back({part.size() > 1 && part[1].is_string() ? part[1].get<std::string>() : "",
                       number(place, 1), number(place, 2), number(place, 3)});
    }
    return out;
}

class Library {
public:
    const std::vector<PadSeat>& pads(const std::string& fpid) {
        const auto it = cache_.find(fpid);
        if (it != cache_.end()) return it->second;
        std::vector<PadSeat> found;
        if (const auto node = kicad_libs::footprint_sexpr(fpid)) found = pad_seats(*node);
        return cache_.emplace(fpid, std::move(found)).first->second;
    }
private:
    std::map<std::string, std::vector<PadSeat>> cache_;
};

// The footprint angle the pads of an unchanged library footprint were last turned to, when
// they all agree on one. KiCad sorts pads of one number by position, so a flip reorders them.
std::optional<double> angle_from_library(const std::vector<PadSeat>& pads,
                                         const std::vector<PadSeat>& library, bool back) {
    if (pads.empty() || pads.size() != library.size()) return std::nullopt;
    const auto same_place = [&](const PadSeat& p, const PadSeat& l) {
        return p.number == l.number && std::abs(p.x - l.x) <= 1e-3 &&
               std::abs(p.y - (back ? -l.y : l.y)) <= 1e-3;
    };
    const auto turn = [&](const PadSeat& p, const PadSeat& l) {
        return normal(back ? p.angle + l.angle : p.angle - l.angle);
    };
    const auto all_at = [&](double angle) {
        std::vector<bool> used(library.size());
        for (const PadSeat& p : pads) {
            std::size_t i = 0;
            while (i < library.size() && (used[i] || !same_place(p, library[i]) ||
                                          !agrees(turn(p, library[i]), angle))) ++i;
            if (i == library.size()) return false;
            used[i] = true;
        }
        return true;
    };
    for (const PadSeat& l : library)
        if (same_place(pads[0], l) && all_at(turn(pads[0], l))) return turn(pads[0], l);
    return std::nullopt;
}

// The same from the footprint's texts, which KiCad turns with it: the half turn they share.
std::optional<double> angle_from_texts(const json& footprint) {
    std::optional<double> angle;
    for (const json& part : footprint) {
        if (!is_text(node_tag(part)) || text(part, 1).rfind("Chudware.", 0) == 0) continue;
        const json* at = child(part, "at");
        if (!at) continue;
        if (!angle) angle = number(*at, 3);
        else if (!agrees(*angle, number(*at, 3), 180.0)) return std::nullopt;
    }
    return angle;
}

struct Seat { double angle; bool confirmed; };

// The angle the pads are turned to in the file. Older versions turned a KiCad footprint
// without turning its pads, so it can differ from the footprint's own.
Seat pads_turned_to(const std::vector<PadSeat>& pads, const std::vector<PadSeat>& library,
                    const std::optional<double>& texts, const FootprintFrame& frame) {
    const auto any_pad_at = [&](double angle) {
        for (const PadSeat& p : pads)
            if (agrees(p.angle, angle, 180.0)) return true;
        return false;
    };
    if (const auto found = angle_from_library(pads, library, frame.back)) {
        // One pad turned on its own in KiCad looks the same, unless the texts turned with it.
        if (agrees(*found, frame.angle) || pads.size() > 1 ||
            (texts && agrees(*found, *texts, 180.0)))
            return {*found, true};
        return {frame.angle, false};
    }
    if (pads.empty()) return {frame.angle, true};
    if (texts && !agrees(*texts, frame.angle, 180.0) && any_pad_at(*texts))
        return {*texts, false};
    // Pads that all lie along or across the part would look the same after a missed half turn.
    const bool parallel = std::all_of(pads.begin(), pads.end(), [&](const PadSeat& p) {
        return agrees(p.angle, frame.angle, 180.0);
    });
    return {frame.angle, parallel || (any_pad_at(frame.angle) && texts &&
                                      agrees(*texts, frame.angle, 180.0))};
}

// Chudware appended the placement of its own footprints after the library's pads, or put it
// before the layer; KiCad always writes layer, placement, pads.
bool placed_by_chudware(const json& footprint) {
    const std::size_t at = child_index(footprint, "at"), pad = child_index(footprint, "pad");
    return at && (at < child_index(footprint, "layer") || (pad && at > pad));
}

// Older versions wrote the placement of a part they moved or turned with a decimal angle
// ("90.0"); KiCad writes "90", or nothing for 0. A part still placed as KiCad wrote it was not
// turned here, so its pads are where KiCad left them.
bool placement_rewritten(const json& footprint) {
    const json* at = child(footprint, "at");
    return at && at->size() > 3 && (*at)[3].is_number_float();
}

// Everything but the pads' copper moves with the part: what the pads connect to is there.
void reseat(json& footprint, const FootprintFrame& from, const FootprintFrame& to, bool layers) {
    for (json& part : footprint) reframe(part, from, to, layers && node_tag(part) != "pad");
}

std::string reference(const json& footprint) {
    for (const json& part : footprint) {
        const std::string name = text(part, 1);
        if (is_text(node_tag(part)) && (name == "Reference" || name == "reference"))
            return text(part, 2);
    }
    return text(footprint, 1);
}

// Older versions changed a footprint's side and nothing else: its pads, texts and graphics are
// all still on the side it came from. Through-hole pads are on every copper layer, so for them
// the texts and graphics tell.
bool half_flipped(const json& footprint, bool back) {
    const std::string here = back ? "B." : "F.", there = back ? "F." : "B.";
    bool left_there = false;
    for (const json& part : footprint) {
        const std::string kind = node_tag(part);
        if (!is_framed(kind) || (is_text(kind) && text(part, 1).rfind("Chudware.", 0) == 0)) continue;
        for (const char* key : {"layer", "layers"}) {
            const json* layers = child(part, key);
            if (!layers) continue;
            for (std::size_t i = 1; i < layers->size(); ++i) {
                const std::string layer = text(*layers, i);
                if (layer.rfind(here, 0) == 0) return false;
                if (layer.rfind(there, 0) == 0) left_there = true;
            }
        }
    }
    return left_there;
}

// Pads on one side's copper only, which a through-hole pad never is.
bool pads_on(const json& footprint, const std::string& side) {
    for (const json& part : footprint) {
        if (node_tag(part) != "pad") continue;
        if (const json* layers = child(part, "layers"))
            for (std::size_t i = 1; i < layers->size(); ++i)
                if (text(*layers, i).rfind(side, 0) == 0) return true;
    }
    return false;
}

void warn(std::vector<std::string>& warnings, const std::vector<std::string>& refs,
          const std::string& what) {
    if (refs.empty()) return;
    std::string list;
    for (std::size_t i = 0; i < refs.size() && i < 20; ++i) list += (i ? ", " : "") + refs[i];
    if (refs.size() > 20) list += " and " + std::to_string(refs.size() - 20) + " more";
    warnings.push_back(what + ": " + list);
}

const char* const kUnconfirmed =
    "Saved by an older Chudware, and the pad direction could not be checked against the "
    "KiCad library. Compare these parts with their datasheet before ordering";
const char* const kWrongSide =
    "Moved to the other side by an older Chudware, which left the pads on the first side's "
    "copper. Set the side of these parts again to move the pads, then check their routing";

}  // namespace

std::string opposite_layer(const std::string& layer) {
    if (layer.rfind("F.", 0) == 0) return "B." + layer.substr(2);
    if (layer.rfind("B.", 0) == 0) return "F." + layer.substr(2);
    return layer;
}

double pad_file_angle(double local, const FootprintFrame& frame) {
    return normal(file_angle(local, frame, false));
}

FootprintFrame footprint_frame(const json& footprint) {
    FootprintFrame frame;
    if (const json* at = child(footprint, "at")) frame.angle = number(*at, 3);
    if (const json* layer = child(footprint, "layer")) frame.back = text(*layer, 1).rfind("B", 0) == 0;
    return frame;
}

void reframe(json& part, const FootprintFrame& from, const FootprintFrame& to, bool layers) {
    const std::string kind = node_tag(part);
    if (from == to || !is_framed(kind)) return;
    if (from.back != to.back) {
        mirror_y(part);
        if (layers) {
            swap_layers(part);
            if (is_text(kind)) swap_text_mirror(part);
        }
    }
    if (const std::size_t i = kind == "pad" || is_text(kind) ? child_index(part, "at") : 0;
        i && part[i].size() > 2)
        set_at_angle(part[i], normal(file_angle(
            local_angle(number(part[i], 3), from, is_text(kind)), to, is_text(kind))));
    // Outlines of a text's glyphs at its old place; KiCad draws them again.
    if (const std::size_t i = child_index(part, "render_cache")) part.erase(i);
}

bool upgrade_board_file(json& tree, std::vector<std::string>& warnings) {
    const json *generator = child(tree, "generator"), *version = child(tree, "generator_version");
    if (!generator || text(*generator, 1) != "chudware" ||
        (version && text(*version, 1) != "10.0"))
        return false;
    bool changed = false;
    Library library;
    std::vector<std::string> unconfirmed, wrong_side;
    for (json& footprint : tree) {
        if (node_tag(footprint) != "footprint") continue;
        const FootprintFrame frame = footprint_frame(footprint);
        const bool native = placed_by_chudware(footprint);
        const bool half = half_flipped(footprint, frame.back);
        FootprintFrame from, to = frame;  // a native part's pads are still in the library's frame
        if (!native) from = {frame.angle, half ? !frame.back : frame.back};
        if (!native && placement_rewritten(footprint)) {
            const Seat seat = pads_turned_to(pad_seats(footprint), library.pads(text(footprint, 1)),
                                             angle_from_texts(footprint), {frame.angle, from.back});
            if (!seat.confirmed) unconfirmed.push_back(reference(footprint));
            from.angle = agrees(seat.angle, frame.angle) ? frame.angle : seat.angle;
        }
        if (half && pads_on(footprint, frame.back ? "F." : "B."))
            wrong_side.push_back(reference(footprint));
        // A back side was shown mirrored left to right, which is KiCad's flip plus half a turn.
        if (frame.back && !from.back) to.angle = normal(frame.angle + 180.0);
        if (to != frame) set_at_angle(footprint[child_index(footprint, "at")], to.angle);
        reseat(footprint, from, to, half);
        changed = changed || from != to || half;
        if (native) {
            // Put the placement where KiCad does, so the footprint reads as KiCad's from now on.
            const std::size_t at = child_index(footprint, "at");
            json place = footprint[at];
            footprint.erase(at);
            const std::size_t layer = child_index(footprint, "layer");
            footprint.insert(footprint.begin() + (layer ? layer + 1 : 2), std::move(place));
        }
    }
    warn(warnings, unconfirmed, kUnconfirmed);
    warn(warnings, wrong_side, kWrongSide);
    return changed;
}

void upgrade_board_document(json& doc, std::vector<std::string>& warnings) {
    if (!doc.contains("footprints") || !doc["footprints"].is_array()) return;
    Library library;
    std::vector<std::string> unconfirmed, wrong_side;
    for (json& fp : doc["footprints"]) {
        if (!fp.is_object() || fp.contains("kicad_extra")) continue;
        FootprintFrame frame;
        if (fp.contains("angle") && fp["angle"].is_number()) frame.angle = fp["angle"].get<double>();
        frame.back = fp.contains("side") && fp["side"] == "bottom";
        // Only the KiCad importer of that time recorded a 3D model on a placed footprint.
        if (!fp.contains("model_3d")) {
            // Shown mirrored left to right: today's flip plus half a turn.
            if (!frame.back) continue;
            fp["angle"] = normal(frame.angle + 180.0);
            if (fp.contains("pads") && fp["pads"].is_array() &&
                std::any_of(fp["pads"].begin(), fp["pads"].end(), [](const json& pad) {
                    const json layers = pad.value("layers", json::array());
                    return std::find(layers.begin(), layers.end(), "F.Cu") != layers.end() &&
                           std::find(layers.begin(), layers.end(), "B.Cu") == layers.end();
                })) wrong_side.push_back(fp.value("ref", std::string("?")));
            if (fp.contains("graphics") && fp["graphics"].is_array())
                for (json& graphic : fp["graphics"])
                    if (graphic.contains("layer") && graphic["layer"].is_string() &&
                        graphic["layer"].get<std::string>().rfind("F.", 0) == 0)
                        graphic["layer"] = opposite_layer(graphic["layer"]);
            continue;
        }
        if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
        std::vector<PadSeat> pads;
        for (const json& pad : fp["pads"]) {
            const json pos = pad.value("pos", json::array());
            pads.push_back({pad.value("number", std::string()), number(pos, 0), -number(pos, 1),
                            pad.contains("angle") && pad["angle"].is_number()
                                ? pad["angle"].get<double>() : 0.0});
        }
        const Seat seat = pads_turned_to(pads, library.pads(fp.value("fpid", std::string())),
                                         std::nullopt, frame);
        if (!seat.confirmed) unconfirmed.push_back(fp.value("ref", std::string("?")));
        const FootprintFrame from{seat.angle, frame.back};
        const auto flip = [&](json& holder, const char* key) {
            if (frame.back && holder.contains(key) && holder[key].is_array() &&
                holder[key].size() == 2 && holder[key][1].is_number())
                holder[key][1] = -holder[key][1].get<double>();
        };
        for (std::size_t i = 0; i < pads.size(); ++i) {
            json& pad = fp["pads"][i];
            pad["angle"] = normal(local_angle(pads[i].angle, from, false));
            flip(pad, "pos");
            if (pad.contains("drill") && pad["drill"].is_object()) flip(pad["drill"], "offset");
        }
        if (fp.contains("graphics") && fp["graphics"].is_array())
            for (json& graphic : fp["graphics"]) {
                for (const char* key : {"p1", "p2", "mid", "center", "pos"}) flip(graphic, key);
                if (frame.back && graphic.contains("pts") && graphic["pts"].is_array())
                    for (json& p : graphic["pts"])
                        if (p.is_array() && p.size() == 2 && p[1].is_number())
                            p[1] = -p[1].get<double>();
            }
    }
    warn(warnings, unconfirmed, kUnconfirmed);
    warn(warnings, wrong_side, kWrongSide);
}

}  // namespace chudware::ecad::kicad
