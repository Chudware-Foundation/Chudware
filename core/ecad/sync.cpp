// Cross-document back-annotation — see sync.h. Faithful port of engine/ecad/sync.py.

#include "ecad/sync.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "ecad/library.h"
#include "ecad/ops.h"
#include "ecad/schema.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

// Space between footprints sync places, and between them and the board (mm).
constexpr double kPackGap = 1.0;
constexpr double kBoardGap = 5.0;

struct Extent {
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    bool empty() const { return x0 > x1; }
    void add(double x, double y) {
        x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
    void add_point(const json& p, double dx = 0, double dy = 0) {
        if (p.is_array() && p.size() >= 2 && p[0].is_number() && p[1].is_number())
            add(p[0].get<double>() + dx, p[1].get<double>() + dy);
    }
};

// A footprint's own extent (its frame, unturned): pads and drawn graphics.
Extent local_extent(const json& fp) {
    Extent e;
    if (fp.contains("pads") && fp["pads"].is_array())
        for (const json& pad : fp["pads"]) {
            if (!pad.contains("pos") || !pad["pos"].is_array() || pad["pos"].size() < 2) continue;
            double hw = 0.5, hh = 0.5;
            if (pad.contains("size") && pad["size"].is_array() && pad["size"].size() >= 2 &&
                pad["size"][0].is_number() && pad["size"][1].is_number()) {
                hw = pad["size"][0].get<double>() / 2;
                hh = pad["size"][1].get<double>() / 2;
            }
            const double x = pad["pos"][0].get<double>(), y = pad["pos"][1].get<double>();
            e.add(x - hw, y - hh);
            e.add(x + hw, y + hh);
        }
    if (fp.contains("graphics") && fp["graphics"].is_array())
        for (const json& g : fp["graphics"])
            for (const char* key : {"p1", "p2", "pos", "center", "start", "end"})
                if (g.contains(key)) e.add_point(g[key]);
    if (e.empty()) { e.add(-1, -1); e.add(1, 1); }
    return e;
}

Extent outline_extent(const json& board) {
    Extent e;
    if (board.contains("outline") && board["outline"].contains("shapes") &&
        board["outline"]["shapes"].is_array())
        for (const json& s : board["outline"]["shapes"])
            for (const char* key : {"p1", "p2", "pos", "center", "start", "end"})
                if (s.contains(key)) e.add_point(s[key]);
    return e;
}

Extent parts_extent(const json& board) {
    Extent e;
    if (board.contains("footprints") && board["footprints"].is_array())
        for (const json& fp : board["footprints"])
            if (fp.contains("pos")) e.add_point(fp["pos"]);
    return e;
}

// Lay the footprints at `indices` out in rows of a roughly square cluster from (ox, oy), as
// KiCad gathers new parts. A fixed 8-column grid stacked 291 parts in a column 460 mm long
// (#371); a re-added part went past the end of it, far from the board (#386).
void pack_cluster(json& footprints, const std::vector<std::size_t>& indices, double ox, double oy,
                  double max_row_width) {
    double area = 0, widest = 0;
    std::vector<Extent> boxes;
    for (std::size_t i : indices) {
        boxes.push_back(local_extent(footprints[i]));
        const Extent& b = boxes.back();
        area += (b.x1 - b.x0 + kPackGap) * (b.y1 - b.y0 + kPackGap);
        widest = std::max(widest, b.x1 - b.x0 + kPackGap);
    }
    double row_width = std::sqrt(area) * 1.2;
    if (max_row_width > 0) row_width = std::min(row_width, max_row_width);
    row_width = std::max(widest, row_width);
    double x = 0, y = 0, row_height = 0;
    for (std::size_t k = 0; k < indices.size(); ++k) {
        const Extent& b = boxes[k];
        const double w = b.x1 - b.x0 + kPackGap, h = b.y1 - b.y0 + kPackGap;
        if (x > 0 && x + w > row_width) {
            x = 0;
            y += row_height;
            row_height = 0;
        }
        footprints[indices[k]]["pos"] = json::array({ox + x - b.x0, oy + y - b.y0});
        x += w;
        row_height = std::max(row_height, h);
    }
}

std::string as_str(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null()) return "";
    return v.dump();
}

// engine/ecad/sync.py::_is_power_component
bool is_power_component(const json& comp) {
           std::string ref = as_str(comp.value("ref", json("")));
    std::string libid = as_str(comp.value("libid", json("")));
    return ref.rfind("#PWR", 0) == 0 || ref.rfind("#", 0) == 0 || libid.rfind("power:", 0) == 0;
}

// engine/ecad/sync.py::_on_board (missing key => on board)
bool on_board(const json& comp) {
    if (comp.contains("on_board")) return comp["on_board"].is_boolean() ? comp["on_board"].get<bool>()
                                                                        : !comp["on_board"].is_null();
    return true;
}

// engine/ecad/sync.py::_placeable
bool placeable(const json& comp) {
    if (comp.value("dnp", false)) return false;
    if (!on_board(comp)) return false;
    if (is_power_component(comp)) return false;
    if (!comp.contains("footprint") || !comp["footprint"].is_string()) return false;
    std::string fpid = comp["footprint"].get<std::string>();
    // bool(fpid.strip())
    std::string trimmed = fpid;
    auto notspace = [](unsigned char c) { return !std::isspace(c); };
    trimmed.erase(trimmed.begin(), std::find_if(trimmed.begin(), trimmed.end(), notspace));
    trimmed.erase(std::find_if(trimmed.rbegin(), trimmed.rend(), notspace).base(), trimmed.end());
    return !trimmed.empty();
}

// engine/ecad/sync.py::_ensure_net — register `net` in board["nets"] if missing.
bool ensure_net(json& board, const std::string& net) {
    if (net.empty()) return false;
    if (board.contains("nets") && board["nets"].is_array()) {
        for (const auto& n : board["nets"])
            if (n.is_object() && n.value("name", std::string()) == net) return false;
    }
    if (!board.contains("nets") || !board["nets"].is_array()) board["nets"] = json::array();
    board["nets"].push_back(json{{"name", net}, {"class", "default"}});
    return true;
}

// engine/ecad/sync.py::_fp_for_ref — find an existing board footprint (linked_symbol first, then ref).
json* fp_for_ref(json& board, const std::string& ref, const std::string& sym_id) {
    if (!board.contains("footprints") || !board["footprints"].is_array()) return nullptr;
    if (!sym_id.empty()) {
        for (auto& fp : board["footprints"])
            if (fp.is_object() && fp.contains("linked_symbol") && fp["linked_symbol"].is_string() &&
                fp["linked_symbol"].get<std::string>() == sym_id)
                return &fp;
    }
    if (!ref.empty()) {
        for (auto& fp : board["footprints"])
            if (fp.is_object() && fp.value("ref", std::string()) == ref) return &fp;
    }
    return nullptr;
}

// engine/ecad/sync.py::_pad_pin_key
std::string pad_pin_key(const json& pad) {
    if (pad.contains("pin") && !pad["pin"].is_null()) {
        std::string p = as_str(pad["pin"]);
        if (!p.empty()) return p;
    }
    return as_str(pad.value("number", json("")));
}

// engine/ecad/sync.py::_bind_pads -> (changed, bound). Mutates pads + registers nets.
std::pair<int, int> bind_pads(json& pads, const json& comp_pins, json& board,
                              const std::set<std::string>& no_connect) {
    int changed = 0, bound = 0;
    for (auto& pad : pads) {
        std::string key = pad_pin_key(pad);
        json new_net = nullptr;
        if (comp_pins.is_object() && comp_pins.contains(key)) {
            const json& net = comp_pins[key];
            // A pin flagged no-connect, alone on its net, is no copper to route (#372).
            if (net.is_string() && !net.get<std::string>().empty() &&
                !no_connect.count(net.get<std::string>()))
                new_net = net;
        }
        if (!new_net.is_null()) {
            ensure_net(board, new_net.get<std::string>());
            ++bound;
        }
        json cur = pad.contains("net") ? pad["net"] : json(nullptr);
        if (cur != new_net) {
            pad["net"] = new_net;
            ++changed;
        }
    }
    return {changed, bound};
}

// Copy the component's fields to the footprint, as KiCad's "Update PCB from Schematic" does,
// so LCSC/MPN reach the board and its parity check (#383). Returns whether any changed.
bool merge_fields(json& fp, const json& comp) {
    if (!comp.contains("fields") || !comp["fields"].is_object()) return false;
    if (!fp.contains("fields") || !fp["fields"].is_object()) fp["fields"] = json::object();
    bool changed = false;
    for (const auto& [name, value] : comp["fields"].items()) {
        if (name.rfind("ki_", 0) == 0 || value.is_null()) continue;
        if (!fp["fields"].contains(name) || fp["fields"][name] != value) {
            fp["fields"][name] = value;
            changed = true;
        }
    }
    return changed;
}

// engine/ecad/sync.py::_new_footprint
json new_footprint(schema::IdAllocator& ids, const json& comp, const json& fpdef, double px, double py) {
    std::string fid = ids.next("fp");
    json pads = fpdef.contains("pads") && !fpdef["pads"].is_null() ? fpdef["pads"] : json::array();
    std::string value = as_str(comp.value("value", json("")));
    if (value.empty()) value = as_str(fpdef.value("value", json("")));
    json footprint{
        {"id", fid},
        {"fpid", as_str(comp.value("footprint", json("")))},
        {"ref", as_str(comp.value("ref", json("")))},
        {"value", value},
        {"pos", json::array({px, py})},
        {"angle", 0.0},
        {"side", "top"},
        {"pads", pads},
        {"graphics", fpdef.contains("graphics") && !fpdef["graphics"].is_null() ? fpdef["graphics"]
                                                                                : json::array()},
        {"attr", fpdef.contains("attr") ? fpdef["attr"] : json("smd")},
        {"linked_symbol", as_str(comp.value("sym", json("")))},
    };
    if (fpdef.contains("attr_flags")) footprint["attr_flags"] = fpdef["attr_flags"];
    merge_fields(footprint, comp);
    return footprint;
}

}  // namespace

json update_board_from_sch(const json& board_in, const json& netlist, const json& place_origin,
                           bool prune) {
    json work = board_in;  // deep copy (value semantics)
    schema::IdAllocator ids(work);
    json components = netlist.contains("components") && netlist["components"].is_array()
                          ? netlist["components"]
                          : json::array();
    // Netlists supplied directly need the same lossless-sync guarantee as session
    // schematic documents: one board footprint cannot represent two components.
    std::set<std::string> component_refs;
    for (const auto& component : components) {
        if (!component.is_object() || !component.contains("ref") ||
            !component["ref"].is_string()) continue;
        const std::string ref = component["ref"].get<std::string>();
        if (!ref.empty() && !component_refs.insert(ref).second)
            throw OpError("schematic_ref_conflict",
                          "ecad_update_from_sch refused: duplicate component ref '" + ref + "'",
                          {{"rule", "duplicate_ref"}, {"ref", ref}});
    }

    json report = {{"added", json::array()}, {"updated", json::array()}, {"removed", json::array()},
                   {"swapped", json::array()}, {"not_swapped", json::array()},
                   {"unresolved", json::array()}, {"nets_bound", 0}, {"linked_sch", nullptr}};

    // Record the back-link to the schematic if the netlist carries a doc id.
    json sch_id_j = netlist.contains("id") ? netlist["id"]
                    : netlist.contains("doc_id") ? netlist["doc_id"]
                                                 : json(nullptr);
    if (sch_id_j.is_string() && !sch_id_j.get<std::string>().empty()) {
        work["linked_sch"] = sch_id_j;
        report["linked_sch"] = sch_id_j;
    }

    std::set<std::string> no_connect;
    if (netlist.contains("no_connect_nets") && netlist["no_connect_nets"].is_array())
        for (const auto& net : netlist["no_connect_nets"])
            if (net.is_string()) no_connect.insert(net.get<std::string>());

    // Refs the schematic still owns (placeable components).
    std::set<std::string> sch_refs;
    for (const auto& c : components)
        if (placeable(c)) sch_refs.insert(as_str(c.value("ref", json(""))));

    double ox = 0.0, oy = 0.0;
    const Extent outline = outline_extent(work), parts = parts_extent(work);
    double max_row_width = 0;
    if (place_origin.is_array() && place_origin.size() == 2) {
        ox = place_origin[0].get<double>();
        oy = place_origin[1].get<double>();
    } else {
        json origin = work.contains("origin") && !work["origin"].is_null() ? work["origin"]
                                                                           : json::array({0.0, 0.0});
        if (!origin.is_array() || origin.size() < 2) origin = json::array({0.0, 0.0});
        ox = origin[0].get<double>();
        oy = origin[1].get<double>();
        if (parts.empty() && !outline.empty()) {
            // A board with an outline and no parts yet: lay them out on it, from a corner.
            ox = outline.x0 + kBoardGap;
            oy = outline.y0 + kBoardGap;
            max_row_width = outline.x1 - outline.x0 - 2 * kBoardGap;
        } else if (!parts.empty() || !outline.empty()) {
            // Parts already placed: beside the board and them, never on top of them.
            Extent all = outline;
            if (!parts.empty()) { all.add(parts.x0, parts.y0); all.add(parts.x1, parts.y1); }
            ox = all.x1 + kBoardGap;
            oy = all.y0;
        }
    }
    std::vector<std::size_t> placed_new;

    // pass 1: add/update footprints + bind pads. Sort components by (ref, sym) — deterministic.
    std::vector<json> sorted_comps(components.begin(), components.end());
    std::stable_sort(sorted_comps.begin(), sorted_comps.end(), [](const json& a, const json& b) {
        std::string ar = as_str(a.value("ref", json(""))), br = as_str(b.value("ref", json("")));
        if (ar != br) return ar < br;
        return as_str(a.value("sym", json(""))) < as_str(b.value("sym", json("")));
    });
    int nets_bound = 0;
    std::vector<std::string> added, updated;
    for (const auto& comp : sorted_comps) {
        if (!placeable(comp)) continue;
        std::string ref = as_str(comp.value("ref", json("")));
        std::string sym_id = comp.contains("sym") ? as_str(comp["sym"]) : std::string();
        std::string fpid = as_str(comp.value("footprint", json("")));
        json comp_pins = comp.contains("pins") && comp["pins"].is_object() ? comp["pins"]
                                                                           : json::object();
        json* fp = fp_for_ref(work, ref, sym_id);
        if (fp == nullptr) {
            // ADD
            json fpdef = library::resolve_footprint(fpid);
            if (!fpdef.is_object()) {
                report["unresolved"].push_back(json::array({ref, fpid}));
                continue;
            }
            json new_fp = new_footprint(ids, comp, fpdef, ox, oy);
            if (!work.contains("footprints") || !work["footprints"].is_array())
                work["footprints"] = json::array();
            placed_new.push_back(work["footprints"].size());
            work["footprints"].push_back(std::move(new_fp));
            // bind pads on the just-appended footprint (a reference into work)
            json& stored = work["footprints"].back();
            auto cb = bind_pads(stored["pads"], comp_pins, work, no_connect);
            nets_bound += cb.second;
            added.push_back(ref);
        } else {
            // UPDATE
            bool dirty = false;
            // The schematic names another footprint: swap it in place, as KiCad's "Update PCB
            // from Schematic" does with "replace footprints", keeping the id, position, angle
            // and side. Only the reference and value used to be refreshed, so a changed
            // library id was reported as updated and never applied (#386).
            const std::string old_fpid = as_str(fp->value("fpid", json("")));
            if (!fpid.empty() && fpid != old_fpid) {
                json fpdef = library::resolve_footprint(fpid);
                if (!fpdef.is_object()) {
                    // Not "unresolved": that list adds a footprint, and this ref has one.
                    report["not_swapped"].push_back({{"ref", ref}, {"from", old_fpid}, {"to", fpid}});
                } else {
                    (*fp)["fpid"] = fpid;
                    (*fp)["pads"] = fpdef.contains("pads") && !fpdef["pads"].is_null()
                                        ? fpdef["pads"] : json::array();
                    (*fp)["graphics"] = fpdef.contains("graphics") && !fpdef["graphics"].is_null()
                                            ? fpdef["graphics"] : json::array();
                    (*fp)["attr"] = fpdef.contains("attr") ? fpdef["attr"] : json("smd");
                    if (fpdef.contains("attr_flags")) (*fp)["attr_flags"] = fpdef["attr_flags"];
                    else fp->erase("attr_flags");
                    match_side_layers(*fp);
                    // Written fresh from the new library footprint; the KiCad node read from
                    // the file describes the old one. The uuid stays, so KiCad sees one part.
                    for (const char* key : {"kicad_tag", "kicad_extra", "kicad_original"})
                        fp->erase(key);
                    report["swapped"].push_back({{"ref", ref}, {"from", old_fpid}, {"to", fpid}});
                    dirty = true;
                }
            }
            if (as_str(fp->value("ref", json(""))) != ref) {
                (*fp)["ref"] = ref;
                dirty = true;
            }
            std::string new_val = as_str(comp.value("value", json("")));
            if (!new_val.empty() && as_str(fp->value("value", json(""))) != new_val) {
                (*fp)["value"] = new_val;
                dirty = true;
            }
            if (!sym_id.empty()) {
                json cur_link = fp->contains("linked_symbol") ? (*fp)["linked_symbol"] : json(nullptr);
                if (!(cur_link.is_string() && cur_link.get<std::string>() == sym_id)) {
                    (*fp)["linked_symbol"] = sym_id;
                    dirty = true;
                }
            }
            if (merge_fields(*fp, comp)) dirty = true;
            json& pads = (*fp).contains("pads") && (*fp)["pads"].is_array()
                             ? (*fp)["pads"]
                             : ((*fp)["pads"] = json::array());
            auto cb = bind_pads(pads, comp_pins, work, no_connect);
            nets_bound += cb.second;
            if (cb.first != 0 || dirty) updated.push_back(ref);
        }
    }
    if (!placed_new.empty()) pack_cluster(work["footprints"], placed_new, ox, oy, max_row_width);
    // pass 2: footprints whose ref is no longer in the schematic.
    json survivors = json::array();
    std::vector<std::string> removed;
    if (work.contains("footprints") && work["footprints"].is_array()) {
        for (const auto& fp : work["footprints"]) {
                   std::string ref = as_str(fp.value("ref", json("")));
            if (!ref.empty() && sch_refs.find(ref) == sch_refs.end()) {
                removed.push_back(ref);
                if (prune) continue;  // drop it
            }
            survivors.push_back(fp);
        }
    }
    work["footprints"] = survivors;
    // sorted(set(...)) for added/updated/removed; sorted(list-of-lists) for unresolved.
    auto sorted_unique = [](std::vector<std::string> v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        json arr = json::array();
        for (const auto& s : v) arr.push_back(s);
        return arr;
    };
    report["added"] = sorted_unique(added);
    report["updated"] = sorted_unique(updated);
    report["removed"] = sorted_unique(removed);
    report["nets_bound"] = nets_bound;
    // sorted(report["unresolved"]) — list of [ref, fpid] pairs; Python sorts lists lexicographically.
    std::vector<json> unres(report["unresolved"].begin(), report["unresolved"].end());
    std::sort(unres.begin(), unres.end(), [](const json& a, const json& b) {
        // element-wise string compare of the two-element arrays
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            std::string as = a[i].is_string() ? a[i].get<std::string>() : a[i].dump();
            std::string bs = b[i].is_string() ? b[i].get<std::string>() : b[i].dump();
            if (as != bs) return as < bs;
        }
        return a.size() < b.size();
    });
    json unres_arr = json::array();
    for (const auto& u : unres) unres_arr.push_back(u);
    report["unresolved"] = unres_arr;

    return json{{"mutated_board", work}, {"report", report}};
}

}  // namespace chudware::ecad
