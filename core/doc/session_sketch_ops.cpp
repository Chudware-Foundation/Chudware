// Sketch editing. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_ops_internal.h"

#include "doc/sketch_geom.h"
#include "geom/airfoil.h"
#include "geom/dress.h"
#include "sketch/sketch_define.h"
#include "util/expr.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <functional>
#include <future>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

// The session is available to sketch conversion only while apply_ops_locked runs.
thread_local Session* apply_session = nullptr;
// The sketch an interactive reply stops at (interactive_sketch_stop) while apply_ops_locked runs,
// else null: convert sources then resolve against the history through that sketch, the same
// rolled-back view the reply displays.
thread_local const std::string* apply_interactive_stop = nullptr;
static json op_sketch_delete_entity(json& doc, const json& op, const json& id_map);

// Sketch entities/constraints take PLAIN numbers, but models often wrap scalars as
// {"value":N,"expr":null} (the feature-param convention) -> "must be a number"
// validation rejects. Unwrap that exact shape to the bare number, recursively, so both
// conventions validate identically. Only the {value:number(,expr)} shape is unwrapped.
void unwrap_value_scalars(json& j) {
    if (j.is_object()) {
        if (j.contains("value") && j["value"].is_number() &&
            (j.size() == 1 || (j.size() == 2 && j.contains("expr")))) {
            j = j["value"];
            return;
        }
        for (auto& el : j.items()) unwrap_value_scalars(el.value());
    } else if (j.is_array()) {
        for (auto& el : j) unwrap_value_scalars(el);
    }
}

// A sketch point is [x, y]. Models also write it as an OBJECT — {"x":20,"y":8} or the
// sketch-space {"u":20,"v":8} — and every reader here takes a point only from an array,
// so an object point did not fail: it fell back to the default. A polygon whose center
// arrived as {"x":20,"y":8} was silently built at the ORIGIN, which is how seven patterned
// hexagons ended up stacked on one another (live 2026-07-28). Coerce the object forms into
// arrays before any reader runs; anything else is left exactly as written so the reader's
// own error still names it.
static void coerce_object_points(json& j) {
    if (j.is_array()) {
        for (auto& el : j) coerce_object_points(el);
        return;
    }
    if (!j.is_object()) return;
    for (const char* pair : {"xy", "uv"}) {
        const std::string a(1, pair[0]), b(1, pair[1]);
        if (j.size() == 2 && j.contains(a) && j.contains(b) &&
            j[a].is_number() && j[b].is_number()) {
            j = json::array({j[a].get<double>(), j[b].get<double>()});
            return;
        }
    }
    for (auto& el : j.items()) coerce_object_points(el.value());
}
// Normalize + expand ONE inline sketch entity into the concrete entities the geometry kernel
// understands. Applied on BOTH ingestion paths — the sketch_add_entity op AND a sketch feature's
// inline params.entities (op_add_feature) — so a hexagon / rectangle / airfoil / {value:N} scalar
// builds identically however the model phrases it. Convenience types (airfoil, regular polygon,
// rectangle) expand to several lines/splines; any other entity passes through. Every returned
// entity carries an "id" (the model's own if it supplied one — inline constraints reference it —
// else a fresh id) and a "construction" flag.
std::vector<json> expand_sketch_entity(json ent, IdGen& gen, json& relations) {
    unwrap_value_scalars(ent);  // accept {value:N} scalars in sketch entities
    coerce_object_points(ent);  // accept {"x":X,"y":Y} / {"u":U,"v":V} points

    // Weak-model shape: a spline's points arrive DOUBLE-WRAPPED [[[x,y],...]] — unwrap one level.
    if (ent.value("type", std::string()) == "spline" && ent.contains("points") &&
        ent["points"].is_array() && ent["points"].size() == 1 && ent["points"][0].is_array() &&
        !ent["points"][0].empty() && ent["points"][0][0].is_array()) {
        ent["points"] = ent["points"][0];
    }

    const bool constr = ent.value("construction", false);
    std::vector<json> out;
    auto add_relation = [&](const std::string& type, const json& refs) {
        relations.push_back(json{{"id", gen.next("c")}, {"type", type}, {"refs", refs}});
    };
    auto chain_relations = [&](bool closed) {
        for (std::size_t i = 0; i + 1 < out.size(); ++i)
            add_relation("coincident", {out[i]["id"].get<std::string>() + ".p2",
                                        out[i + 1]["id"].get<std::string>() + ".p1"});
        if (closed && !out.empty())
            add_relation("coincident", {out.back()["id"].get<std::string>() + ".p2",
                                        out.front()["id"].get<std::string>() + ".p1"});
    };
    auto rectangle_relations = [&](bool aligned) {
        chain_relations(true);
        if (aligned) {
            for (std::size_t i = 0; i < out.size(); ++i)
                add_relation(i % 2 ? "vertical" : "horizontal", json::array({out[i]["id"]}));
        } else {
            add_relation("parallel", {out[0]["id"], out[2]["id"]});
            add_relation("parallel", {out[1]["id"], out[3]["id"]});
            add_relation("perpendicular", {out[0]["id"], out[1]["id"]});
        }
    };
    if (ent.value("type", std::string()) == "polyline") {
        json points = ent.value("points", json::array());
        if (!points.is_array() || points.size() < 2)
            throw OpError("invalid_op", "polyline requires at least two points");
        bool closed = ent.value("closed", false);
        if (points.front() == points.back()) { closed = true; points.erase(points.end() - 1); }
        const std::size_t segments = points.size() - (closed ? 0 : 1);
        for (std::size_t i = 0; i < segments; ++i)
            out.push_back(json{{"id", gen.next("e")}, {"type", "line"}, {"construction", constr},
                               {"p1", points[i]}, {"p2", points[(i + 1) % points.size()]}});
        chain_relations(closed);
        return out;
    }

    // AIRFOIL convenience entity -> upper + lower splines (+ a trailing-edge line for an open TE).
    if (ent.value("type", std::string()) == "airfoil") {
        const std::string naca = ent.value("naca", std::string());
        const std::string dat = ent.value("dat", std::string());
        const double chord = ent.value("chord", 100.0);
        const double aoa = ent.value("aoa", 0.0);
        const int pts = ent.value("points", 60);
        const bool closedTE = ent.value("closedTE", true);
        chudware::geom::AirfoilProfile prof =
            chudware::geom::airfoil_profile(naca, dat, chord, aoa, pts, closedTE);
        if (!prof.error.empty()) throw OpError("invalid_op", "airfoil: " + prof.error);
        if (prof.upper.size() < 2 || prof.lower.size() < 2)
            throw OpError("invalid_op", "airfoil: profile produced too few points");
        auto push_spline = [&](const std::vector<std::array<double, 2>>& pl) {
            json s;
            s["type"] = "spline";
            json arr = json::array();
            for (const auto& q : pl) arr.push_back(json::array({q[0], q[1]}));
            s["points"] = arr;
            s["id"] = gen.next("e");
            s["construction"] = constr;
            out.push_back(std::move(s));
        };
        push_spline(prof.upper);  // LE -> TE (shares the LE point with `lower`)
        push_spline(prof.lower);  // LE -> TE
        if (!prof.sharpTE) {      // close the open trailing edge with a short line TE_u -> TE_l
            json ln;
            ln["type"] = "line";
            ln["p1"] = json::array({prof.upper.back()[0], prof.upper.back()[1]});
            ln["p2"] = json::array({prof.lower.back()[0], prof.lower.back()[1]});
            ln["id"] = gen.next("e");
            ln["construction"] = constr;
            out.push_back(std::move(ln));
        }
        return out;
    }

    // REGULAR POLYGON convenience entity -> N closed line segments (hexagons, nuts, bolt-heads,
    // prisms). A named n-gon implies its side count; an explicit "sides" overrides. Size from ONE
    // of across_flats (wrench size) / circumradius / inradius / diameter.
    {
        const std::string et = ent.value("type", std::string());
        auto named_sides = [](const std::string& t) -> int {
            if (t == "triangle" || t == "equilateral_triangle" || t == "trigon") return 3;
            if (t == "pentagon")                  return 5;
            if (t == "hexagon"   || t == "hex")   return 6;
            if (t == "heptagon"  || t == "septagon") return 7;
            if (t == "octagon"   || t == "oct")   return 8;
            if (t == "nonagon"   || t == "enneagon") return 9;
            if (t == "decagon")                   return 10;
            if (t == "hendecagon" || t == "undecagon") return 11;
            if (t == "dodecagon")                 return 12;
            return 0;
        };
        const int named = named_sides(et);
        if (et == "polygon" || et == "regular_polygon" || et == "ngon" || named > 0) {
            int n = named;
            for (const char* k : {"sides", "n", "num_sides", "count"})
                if (ent.contains(k) && ent[k].is_number_integer()) { n = ent[k].get<int>(); break; }
            if (n < 3) throw OpError("invalid_op",
                                     "polygon: needs 'sides' >= 3 (e.g. {\"type\":\"polygon\","
                                     "\"sides\":6,\"across_flats\":12})");
            double cx = 0.0, cy = 0.0;
            if (ent.contains("center") && ent["center"].is_array() && ent["center"].size() >= 2) {
                cx = ent["center"][0].get<double>();
                cy = ent["center"][1].get<double>();
            }
            const double apo = std::cos(M_PI / n);  // inradius / circumradius
            double R = 0.0;
            int sizes = 0;
            for (const char* k : {"circumradius", "radius", "r", "vertex_radius",
                                  "across_flats", "width_across_flats", "af", "wrench",
                                  "flats", "flat_to_flat", "width", "inradius", "apothem",
                                  "diameter"}) {
                if (!ent.contains(k)) continue;
                ++sizes;
                if (!ent[k].is_number())
                    throw OpError("invalid_op", std::string("polygon: size '") + k + "' must be numeric");
                const double v = ent[k].get<double>();
                const std::string key(k);
                if (key == "diameter") R = v * 0.5;
                else if (key == "inradius" || key == "apothem") R = v / apo;
                else if (key == "across_flats" || key == "width_across_flats" || key == "af" ||
                         key == "wrench" || key == "flats" || key == "flat_to_flat" || key == "width")
                    R = v * 0.5 / apo;
                else R = v;
            }
            if (sizes != 1)
                throw OpError("invalid_op", "polygon: specify exactly one size key");
            if (!std::isfinite(R) || !(R > 0.0))
                throw OpError("invalid_op",
                              "polygon: needs a size — 'across_flats' (wrench size), 'circumradius', "
                              "or 'inradius' (mm)");
            double rot = 0.0;
            for (const char* k : {"rotation", "angle"})
                if (ent.contains(k) && ent[k].is_number()) { rot = ent[k].get<double>(); break; }
            rot *= M_PI / 180.0;
            std::vector<std::array<double, 2>> verts;
            for (int i = 0; i < n; ++i) {
                double a = rot + 2.0 * M_PI * i / n;
                verts.push_back({cx + R * std::cos(a), cy + R * std::sin(a)});
            }
            for (int i = 0; i < n; ++i) {
                const auto& a = verts[i];
                const auto& b = verts[(i + 1) % n];
                json ln;
                ln["type"] = "line";
                ln["p1"] = json::array({a[0], a[1]});
                ln["p2"] = json::array({b[0], b[1]});
                ln["id"] = gen.next("e");
                ln["construction"] = constr;
                out.push_back(std::move(ln));
            }
            chain_relations(true);
            for (std::size_t i = 1; i < out.size(); ++i)
                add_relation("equal", {out[0]["id"], out[i]["id"]});
            if (n >= 4) {
                const std::string circle = gen.next("e");
                for (int i = 0; i < n; ++i)
                    add_relation("point_on", {out[i]["id"].get<std::string>() + ".p1", circle});
                out.push_back({{"id", circle}, {"type", "circle"}, {"center", {cx, cy}},
                               {"radius", R}, {"construction", true}});
            }
            return out;
        }
    }

    // RECTANGLE convenience entity -> 4 closed CCW line segments. Models emit this constantly
    // (center+width+height); expanding here kills the old "not a sketch entity type" reject loop.
    // Forms:
    //   center:  {"type":"rectangle","center":[x,y],"width":W,"height":H}  (center defaults [0,0])
    //   corners: {"type":"rectangle","corner1":[x1,y1],"corner2":[x2,y2]}
    // width/height accept bare numbers or {"value":N,"expr":null} (unwrap_value_scalars above).
    // Aliases: "rect". Optional "rotation" degrees about center (center-form only).
    {
        const std::string et = ent.value("type", std::string());
        if (et == "rectangle" || et == "rect") {
            auto getnum = [&](std::initializer_list<const char*> keys, double* o) -> bool {
                for (const char* k : keys)
                    if (ent.contains(k) && ent[k].is_number()) {
                        *o = ent[k].get<double>();
                        return true;
                    }
                return false;
            };
            auto is_xy = [](const json& j) -> bool {
                return j.is_array() && j.size() >= 2 && j[0].is_number() && j[1].is_number();
            };
            double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
            bool have_box = false;

            // Two-corner form first (corner1/corner2, or p1/p2, or min/max).
            json c1 = json(), c2 = json();
            if (ent.contains("corner1") && is_xy(ent["corner1"])) c1 = ent["corner1"];
            else if (ent.contains("p1") && is_xy(ent["p1"])) c1 = ent["p1"];
            else if (ent.contains("min") && is_xy(ent["min"])) c1 = ent["min"];
            if (ent.contains("corner2") && is_xy(ent["corner2"])) c2 = ent["corner2"];
            else if (ent.contains("p2") && is_xy(ent["p2"])) c2 = ent["p2"];
            else if (ent.contains("max") && is_xy(ent["max"])) c2 = ent["max"];
            if (!c1.is_null() && !c2.is_null()) {
                x0 = std::min(c1[0].get<double>(), c2[0].get<double>());
                x1 = std::max(c1[0].get<double>(), c2[0].get<double>());
                y0 = std::min(c1[1].get<double>(), c2[1].get<double>());
                y1 = std::max(c1[1].get<double>(), c2[1].get<double>());
                have_box = true;
            } else {
                // Center + width/height form (the common model emission).
                double cx = 0.0, cy = 0.0;
                if (ent.contains("center") && is_xy(ent["center"])) {
                    cx = ent["center"][0].get<double>();
                    cy = ent["center"][1].get<double>();
                }
                double w = 0.0, h = 0.0;
                const bool got_w = getnum({"width", "w", "dx", "length"}, &w);
                const bool got_h = getnum({"height", "h", "dy", "depth"}, &h);
                if (!got_w || !got_h) {
                    throw OpError(
                        "invalid_op",
                        "rectangle: expected center-form "
                        "{\"type\":\"rectangle\",\"center\":[x,y],\"width\":W,\"height\":H} "
                        "or two-corner form "
                        "{\"type\":\"rectangle\",\"corner1\":[x1,y1],\"corner2\":[x2,y2]} "
                        "(width/height may be bare numbers or {\"value\":N,\"expr\":null})");
                }
                if (!(w > 0.0) || !(h > 0.0)) {
                    throw OpError("invalid_op",
                                  "rectangle: width and height must be > 0 (got width=" +
                                      std::to_string(w) + ", height=" + std::to_string(h) + ")");
                }
                double rot = 0.0;
                for (const char* k : {"rotation", "angle"})
                    if (ent.contains(k) && ent[k].is_number()) {
                        rot = ent[k].get<double>();
                        break;
                    }
                const double hw = w * 0.5, hh = h * 0.5;
                if (std::fabs(rot) < 1e-12) {
                    x0 = cx - hw;
                    x1 = cx + hw;
                    y0 = cy - hh;
                    y1 = cy + hh;
                    have_box = true;
                } else {
                    // Rotated about center: emit verts directly (axis-aligned box path skipped).
                    rot *= M_PI / 180.0;
                    const double cr = std::cos(rot), sr = std::sin(rot);
                    auto rotp = [&](double lx, double ly) -> std::array<double, 2> {
                        return {cx + lx * cr - ly * sr, cy + lx * sr + ly * cr};
                    };
                    // CCW from bottom-left in local frame.
                    const std::array<double, 2> v0 = rotp(-hw, -hh);
                    const std::array<double, 2> v1 = rotp(+hw, -hh);
                    const std::array<double, 2> v2 = rotp(+hw, +hh);
                    const std::array<double, 2> v3 = rotp(-hw, +hh);
                    const std::array<double, 2> verts[4] = {v0, v1, v2, v3};
                    for (int i = 0; i < 4; ++i) {
                        const auto& a = verts[i];
                        const auto& b = verts[(i + 1) % 4];
                        json ln;
                        ln["type"] = "line";
                        ln["p1"] = json::array({a[0], a[1]});
                        ln["p2"] = json::array({b[0], b[1]});
                        ln["id"] = gen.next("e");
                        ln["construction"] = constr;
                        out.push_back(std::move(ln));
                    }
                    rectangle_relations(false);
                    return out;
                }
            }
            if (!have_box || !(x1 > x0) || !(y1 > y0)) {
                throw OpError(
                    "invalid_op",
                    "rectangle: degenerate box — width and height must be > 0 "
                    "(center-form needs width/height; corner-form needs distinct corners)");
            }
            // CCW winding: BL -> BR -> TR -> TL -> BL (consistent with polygon expand).
            const std::array<double, 2> verts[4] = {
                {x0, y0}, {x1, y0}, {x1, y1}, {x0, y1},
            };
            for (int i = 0; i < 4; ++i) {
                const auto& a = verts[i];
                const auto& b = verts[(i + 1) % 4];
                json ln;
                ln["type"] = "line";
                ln["p1"] = json::array({a[0], a[1]});
                ln["p2"] = json::array({b[0], b[1]});
                ln["id"] = gen.next("e");
                ln["construction"] = constr;
                out.push_back(std::move(ln));
            }
            rectangle_relations(true);
            return out;
        }
    }

    // Ordinary entity: keep a CANONICAL e<N> id. Models often emit "l0"/"p1"/etc.;
    // schema validate requires e\d+, so rewrite non-canonical ids here and stash the
    // original under "_alias" so sketch_add_entity can remap later constraint refs.
    if (!ent.contains("id") || !ent["id"].is_string() ||
        ent["id"].get<std::string>().empty()) {
        ent["id"] = gen.next("e");
    } else {
        const std::string raw = ent["id"].get<std::string>();
        static const std::regex kEntIdRe("^e\\d+$");
        if (std::regex_match(raw, kEntIdRe)) {
            gen.note(raw);  // record it so an id-less sibling can't collide
        } else {
            ent["_alias"] = raw;
            ent["id"] = gen.next("e");
        }
    }
    if (!ent.contains("construction")) ent["construction"] = false;
    out.push_back(std::move(ent));
    return out;
}
// Build alias -> canonical-eN map from entities that still carry "_alias" (or
// already-stripped ones that were registered into id_map as bare alias keys).
// Also strips residual "_alias" keys so they never reach validate/schema.
static std::map<std::string, std::string> sketch_entity_aliases(json& sk) {
    std::map<std::string, std::string> m;
    if (!sk.contains("params") || !sk["params"].is_object()) return m;
    if (!sk["params"].contains("entities") || !sk["params"]["entities"].is_array()) return m;
    for (json& e : sk["params"]["entities"]) {
        if (!e.is_object()) continue;
        if (e.contains("_alias") && e["_alias"].is_string() &&
            e.contains("id") && e["id"].is_string()) {
            m[e["_alias"].get<std::string>()] = e["id"].get<std::string>();
            e.erase("_alias");
        }
    }
    return m;
}

// Rewrite constraint refs that name a modeler alias (e.g. "l5", "l0.end") onto the
// canonical eN id minted at entity-add time. Unknown refs are left alone so the
// solver/validate path can still emit a precise error.
static void remap_constraint_refs(json& c, const std::map<std::string, std::string>& aliases,
                           const json& id_map) {
    if (!c.contains("refs") || !c["refs"].is_array()) return;
    for (json& rref : c["refs"]) {
        if (!rref.is_string()) continue;
        std::string s = rref.get<std::string>();
        // Prefer batch placeholders already resolved by resolve_placeholders_deep.
        if (!s.empty() && s[0] == '$' && id_map.contains(s)) {
            rref = id_map[s];
            continue;
        }
        std::string base = s, sub;
        auto dot = s.find('.');
        if (dot != std::string::npos) {
            base = s.substr(0, dot);
            sub = s.substr(dot);  // includes leading '.'
        }
        auto it = aliases.find(base);
        if (it != aliases.end()) {
            rref = it->second + sub;
            continue;
        }
        // Also accept bare alias keys stashed on id_map by sketch_add_entity.
        if (id_map.contains(base) && id_map[base].is_string()) {
            rref = id_map[base].get<std::string>() + sub;
        }
    }
}

static void op_sketch_add_entity(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    json ent;
    if (op.contains("entity") && op["entity"].is_object()) {
        ent = op["entity"];
    } else if (op.contains("type") && op["type"].is_string()) {
        // Lenient FLAT form: models emit {op:sketch_add_entity, sketch, type, center,
        // radius, ...} with entity fields at the top level instead of nested under
        // "entity" — an unguarded op.at("entity") crashed the whole op batch (json
        // out_of_range), the root cause of failed tube/prism/sketch builds. Hoist the
        // top-level fields (minus op/sketch routing keys) so both forms behave the same.
        ent = json::object();
        for (auto& [k, v] : op.items())
            if (k != "op" && k != "sketch") ent[k] = v;
    } else {
        throw OpError("invalid_op",
                      "sketch_add_entity: 'entity' object (or a top-level 'type') required");
    }
    std::vector<json> new_ents = expand_sketch_entity(std::move(ent), gen, sk["params"]["constraints"]);
    for (json& e : new_ents) {
        // Register modeler alias -> canonical id so later constraints can resolve "l5".
        if (e.contains("_alias") && e["_alias"].is_string() &&
            e.contains("id") && e["id"].is_string()) {
            id_map[e["_alias"].get<std::string>()] = e["id"].get<std::string>();
            e.erase("_alias");
        }
        sk["params"]["entities"].push_back(std::move(e));
    }
    // Front id is the primary entity for $N / $self; multi-entity expands
    // (polygon/rectangle/airfoil) expose siblings as $N#k.
    std::string eid;
    if (!new_ents.empty()) {
        const std::size_t n = new_ents.size();
        const std::size_t total = sk["params"]["entities"].size();
        eid = sk["params"]["entities"][total - n].value("id", std::string());
        id_map["$" + std::to_string(idx)] = eid;
        for (std::size_t k = 1; k < n; ++k)
            id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] =
                sk["params"]["entities"][total - n + k].value("id", std::string());
    } else {
        id_map["$" + std::to_string(idx)] = std::string();
    }
    // Inline constraints: "$self" -> the new entity id; ids cN.
    if (op.contains("constraints") && op["constraints"].is_array()) {
        auto aliases = sketch_entity_aliases(sk);
        for (const json& c0 : op["constraints"]) {
            json c = c0;
            c.erase("auto");  // Inline user/agent intent is explicit.
            // resolve $self (and $self.sub) in refs to the new entity id.
            if (c.contains("refs") && c["refs"].is_array()) {
                for (json& rref : c["refs"]) {
                    if (rref.is_string()) {
                        std::string s = rref.get<std::string>();
                        if (s == "$self") rref = eid;
                        else if (s.rfind("$self.", 0) == 0) rref = eid + s.substr(5);
                    }
                }
                resolve_placeholders_deep(c["refs"], id_map);
                remap_constraint_refs(c, aliases, id_map);
            }
            c["id"] = gen.next("c");
            sk["params"]["constraints"].push_back(c);
        }
    }
}

static void op_sketch_add_constraint(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    json c;
    if (op.contains("constraint") && op["constraint"].is_object()) {
        c = op["constraint"];
    } else if (op.contains("type") && op["type"].is_string()) {
        // Lenient FLAT form: {op:sketch_add_constraint, sketch, type, entities, ...}
        // with constraint fields at the top level instead of nested under "constraint"
        // (same json-crash class as sketch_add_entity — broke concentric/coincident in
        // grok's tube/prism builds). Hoist top-level fields minus the routing keys.
        c = json::object();
        for (auto& [k, v] : op.items())
            if (k != "op" && k != "sketch") c[k] = v;
    } else {
        throw OpError("invalid_op",
                      "sketch_add_constraint: 'constraint' object (or a top-level 'type') required");
    }
    // Unwrap auxiliary scalar fields without destroying a dimension expression.
    const json authored_value = c.value("value", json());
    unwrap_value_scalars(c);
    if (authored_value.is_object()) c["value"] = authored_value;
    // Dimensional constraints store bare numeric values in the schema's dim shape.
    if (c.contains("type") && c["type"].is_string()) {
        const std::string ct = c["type"].get<std::string>();
        if ((ct == "distance" || ct == "length" || ct == "angle" || ct == "radius" ||
             ct == "diameter" || ct == "rotate_point" || ct == "signed_distance") &&
            c.contains("value") && c["value"].is_number()) {
            c["value"] = json{{"value", c["value"].get<double>()}, {"expr", nullptr}};
        }
    }
    resolve_placeholders_deep(c, id_map);
    // Remap modeler entity aliases (l0/l5/...) onto canonical eN ids BEFORE validate
    // and before the solver sees the constraint. Without this, "l5" fails schema
    // (handle must be e\d+) and "distance{refs:[l5]}" never reaches the length path.
    {
        auto aliases = sketch_entity_aliases(sk);
        remap_constraint_refs(c, aliases, id_map);
    }
    // Defensive arity check at the op boundary so a bad model reply becomes a clean
    // OpError instead of a later solver crash. Mirrors CONSTRAINT_SPECS lo bounds.
    if (c.contains("type") && c["type"].is_string()) {
        const std::string ctype = c["type"].get<std::string>();
        std::size_t nrefs = 0;
        if (c.contains("refs") && c["refs"].is_array()) nrefs = c["refs"].size();
        auto bad = [&](std::size_t need, const char* why) {
            std::string got;
            if (c.contains("refs") && c["refs"].is_array()) {
                for (std::size_t i = 0; i < c["refs"].size(); ++i) {
                    if (i) got += ", ";
                    if (c["refs"][i].is_string())
                        got += "'" + c["refs"][i].get<std::string>() + "'";
                    else
                        got += c["refs"][i].dump();
                }
            }
            if (got.empty()) got = "(none)";
            throw OpError("invalid_op",
                          std::string(ctype) + " constraint needs " + std::to_string(need) +
                              " ref(s) (got " + std::to_string(nrefs) + "): " + got +
                              (why ? std::string(" — ") + why : std::string()));
        };
        if (ctype == "coincident" || ctype == "parallel" || ctype == "perpendicular" ||
            ctype == "tangent" || ctype == "collinear" || ctype == "equal" ||
            ctype == "concentric" || ctype == "coradial" || ctype == "midpoint" ||
            ctype == "point_on" || ctype == "angle" || ctype == "signed_distance") {
            if (nrefs < 2) bad(2, nullptr);
        } else if (ctype == "symmetric" || ctype == "rotate_point") {
            if (nrefs < 3) bad(3, nullptr);
        } else if (ctype == "equal_offset") {
            if (nrefs < 4) bad(4, nullptr);
        } else if (ctype == "fix" || ctype == "radius" || ctype == "diameter" ||
                   ctype == "length") {
            if (nrefs < 1) bad(1, nullptr);
        } else if (ctype == "horizontal" || ctype == "vertical") {
            if (nrefs < 1) bad(1, nullptr);
        } else if (ctype == "distance") {
            // 1 ref = line length (bare line/slot); 2 refs = point-point / point-line.
            if (nrefs < 1)
                bad(2, "distance needs 2 geometric refs, or 1 bare line for length");
            if (nrefs == 1 && c["refs"][0].is_string()) {
                const std::string h = c["refs"][0].get<std::string>();
                if (h.find('.') != std::string::npos)
                    bad(2, "single-ref distance is only valid on a bare line/slot");
            }
        }
    }
    // A `fix` pins the AUTHORED coordinates. The readback shows the SOLVED geometry,
    // and the two can differ (seeds 0.03 mm apart that coincident constraints close to
    // 1e-11 mm). Pinning the stale seeds made "fix every entity" unsolvable and rolled
    // back the batch (6-axis trace 2026-10-10, sketch f61). Move the seeds to the solved
    // geometry first, so the fix locks the current shape. A sketch that does not solve
    // keeps its authored seeds, and the compile error then names the conflict.
    if (c.value("type", std::string()) == "fix" && sk.contains("params") &&
        sk["params"].is_object())
        chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc));
    const std::string cid = gen.next("c");
    c["id"] = cid;
    c.erase("auto");
    sk["params"]["constraints"].push_back(c);
    id_map["$" + std::to_string(idx)] = cid;
}

static void op_sketch_fully_define(json& doc, const json& op, std::size_t idx, IdGen& gen,
                            json& id_map, json* reports) {
    if (!op.contains("sketch") || !op["sketch"].is_string() ||
        op["sketch"].get<std::string>().empty())
        throw OpError("invalid_op", "sketch_fully_define: 'sketch' must be a feature id",
                      {{"index", idx}});
    json& sketch = require_sketch_feature(doc, op, id_map);
    chudware::sketch::DefineOptions options;
    for (const char* key : {"relations", "dimensions", "round"})
        if (op.contains(key) && !op[key].is_boolean())
            throw OpError("invalid_op", std::string("sketch_fully_define: '") + key + "' must be boolean");
    options.relations = op.value("relations", true);
    options.dimensions = op.value("dimensions", true);
    options.round_dimensions = op.value("round", true);
    if (op.contains("anchor") && (!op["anchor"].is_string() ||
        (op["anchor"] != "origin" && op["anchor"] != "none")))
        throw OpError("invalid_op", "sketch_fully_define: anchor must be 'origin' or 'none'");
    options.anchor_origin = op.value("anchor", std::string("origin")) == "origin";
    if (op.contains("entities")) {
        if (!op["entities"].is_array())
            throw OpError("invalid_op", "sketch_fully_define: entities must be a list of entity ids");
        for (json entity : op["entities"]) {
            resolve_placeholders_deep(entity, id_map);
            if (!entity.is_string())
                throw OpError("invalid_op", "sketch_fully_define: entities must contain entity ids");
            const std::string id = entity.get<std::string>();
            bool found = false;
            for (const auto& e : sketch["params"]["entities"])
                if (e.value("id", std::string()) == id) { found = true; break; }
            if (!found)
                throw OpError("invalid_op", "sketch_fully_define: unknown entity '" + id + "'");
            options.only_entities.push_back(id);
        }
    }
    const auto result = chudware::sketch::fully_define(sketch["params"], env_from_doc(doc), options);
    gen.scan(doc);
    int dimensions = 0;
    for (std::size_t k = 0; k < result.constraints.size(); ++k) {
        json constraint = result.constraints[k];
        if (constraint.contains("value")) ++dimensions;
        const std::string id = gen.next("c");
        constraint["id"] = id;
        constraint["auto"] = true;
        sketch["params"]["constraints"].push_back(std::move(constraint));
        id_map["$" + std::to_string(idx) + (k ? "#" + std::to_string(k) : "")] = id;
    }
    if (reports) {
        json report = {{"index", idx}, {"op", "sketch_fully_define"},
                       {"sketch", sketch.value("id", std::string())},
                       {"relations_added", result.constraints.size() - dimensions},
                       {"dimensions_added", dimensions}, {"dof_before", result.dof_before},
                       {"dof_after", result.dof_after}, {"notes", result.notes}};
        if (result.rounded)
            report["rounded"] = {{"count", result.rounded}, {"max_delta", result.rounded_max_delta}};
        reports->push_back(std::move(report));
    }
}

// Convert Entities shares the cached whole-document projector with read-only previews.
// Sources: face boundaries, model edges/vertices, isolated edge-plane pierce points,
// datum planes/axes/origin, and world-lifted entities from another 2D sketch.
// Output defaults to construction geometry, fix-pinned and associative.
// Each params.external_refs record owns stable entity ids, preserving attached relations
// across refreshes. Dangling sources retain last-good geometry and become stale.
// Set associative:false for a one-shot copy, or fix:false to leave projected curves free.
static void op_sketch_convert(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    json refs = op.contains("refs") ? op["refs"] : json::array();
    resolve_placeholders_deep(refs, id_map);
    if (!refs.is_array() || refs.empty())
        throw OpError("invalid_op", "sketch_convert: 'refs' must be a non-empty list",
                      {{"reason", "bad refs"}});
    if (!apply_session) throw std::logic_error("sketch_convert requires an apply context");
    json rolled_back_doc;
    const json* compiled_doc = &doc;
    if (apply_interactive_stop) {
        rolled_back_doc = doc;
        rolled_back_doc["rollback_after"] = *apply_interactive_stop;
        compiled_doc = &rolled_back_doc;
    }
    CompileResult pre = compile_document(*compiled_doc, env_from_doc(*compiled_doc),
        inc_rebuild_enabled() ? apply_session->compile_cache.get() : nullptr,
        apply_session->display_quality);
    if (!pre.ok)
        throw OpError("rebuild_failed", "sketch_convert: source history did not rebuild",
                      {{"reason", "feature_failed"}});
    auto& context = apply_session->external_projection_cache;
    const auto plane = cached_external_sketch_plane(doc, sk, pre, context);
    json res;
    try {
        res = project_external_refs(doc, plane, refs, &pre, false, &context);
    } catch (const OpError&) {
        // An interactive session resolves sources on the history through this sketch. A
        // source made by a LATER feature does not exist there; name that instead of the
        // generic "selector does not match live geometry".
        if (apply_interactive_stop) {
            const std::size_t sketch_pos = history_position(doc, sk.value("id", std::string()));
            for (const json& ref : refs) {
                const json* sel = ref.is_object() && ref.contains("selector") ? &ref["selector"] : nullptr;
                if (!sel || !sel->is_object() || !(*sel).contains("owner_feature") ||
                    !(*sel)["owner_feature"].is_string()) continue;
                const std::string owner = (*sel)["owner_feature"].get<std::string>();
                const std::size_t owner_pos = history_position(doc, owner);
                if (owner_pos != std::string::npos && owner_pos > sketch_pos)
                    throw OpError("invalid_op",
                                  "sketch_convert: the selected geometry is made by feature '" +
                                      owner + "', which comes after this sketch in the history; a "
                                      "sketch can only reference geometry built before it. Move the "
                                      "sketch below '" + owner + "' or pick earlier geometry.",
                                  {{"reason", "future reference"}, {"owner_feature", owner}});
            }
        }
        throw;
    }
    const bool constr = op.value("construction", true);
    const bool fix = op.value("fix", true);
    const bool assoc = op.value("associative", true);
    std::vector<std::string> ids;
    for (json ent : res["entities"]) {
        ent["construction"] = constr;
        const std::string eid = gen.next("e");
        ent["id"] = eid;
        sk["params"]["entities"].push_back(std::move(ent));
        ids.push_back(eid);
        if (fix)
            sk["params"]["constraints"].push_back(
                json{{"type", "fix"}, {"refs", json::array({eid})}, {"id", gen.next("c")}});
    }
    if (ids.empty())
        throw OpError("convert_failed",
                      "sketch_convert: nothing projectable in refs (degenerate/seam edges?)",
                      {{"reason", "no entities"}});
    if (assoc) {
        // Record one external_ref per source ref; slice the flat entity-id list by the
        // per-source counts project_external_refs reports (sources[i].count).
        if (!sk["params"].contains("external_refs") || !sk["params"]["external_refs"].is_array())
            sk["params"]["external_refs"] = json::array();
        const json& sources = res["sources"];
        std::size_t pos = 0;
        for (std::size_t i = 0; i < refs.size() && i < sources.size(); ++i) {
            const int cnt = sources[i].value("count", 0);
            json eids = json::array();
            for (int k = 0; k < cnt && pos < ids.size(); ++k, ++pos) eids.push_back(ids[pos]);
            sk["params"]["external_refs"].push_back(
                json{{"id", gen.next("x")}, {"source", refs[i]}, {"construction", constr},
                     {"fix", fix}, {"entity_ids", std::move(eids)}, {"stale", false}});
        }
    }
    id_map["$" + std::to_string(idx)] = ids[0];
    for (std::size_t k = 1; k < ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = ids[k];
}

// Break the associative link of ONE external ref (SolidWorks "break link"):
// removes the ref record; the converted entities stay in the sketch as ordinary
// (still fix-pinned) geometry. {op:"sketch_break_external_ref", sketch:<fid>, id:"x<N>",
// delete_entities:false} — pass delete_entities:true to also remove the owned entities
// (cascading constraints that touch them, same as sketch_delete_entity).
static void op_sketch_break_external_ref(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string xid = op.value("id", std::string());
    if (!sk["params"].contains("external_refs") || !sk["params"]["external_refs"].is_array())
        throw OpError("invalid_op", "sketch_break_external_ref: sketch has no external refs",
                      {{"reason", "no external refs"}});
    json kept = json::array();
    json removed;
    for (const json& xr : sk["params"]["external_refs"]) {
        if (xr.value("id", std::string()) == xid) removed = xr;
        else kept.push_back(xr);
    }
    if (removed.is_null())
        throw OpError("invalid_op", "sketch_break_external_ref: no external ref '" + xid + "'",
                      {{"reason", "unknown external ref"}});
    sk["params"]["external_refs"] = kept;
    if (op.value("delete_entities", false) && removed.contains("entity_ids")) {
        for (const json& eid : removed["entity_ids"]) {
            if (!eid.is_string()) continue;
            json del{{"op", "sketch_delete_entity"}, {"sketch", op.value("sketch", std::string())},
                     {"id", eid.get<std::string>()}};
            op_sketch_delete_entity(doc, del, id_map);
        }
    }
}

// sketch_edit_entity: patch the fields of ONE existing sketch entity.
// Shape: {op, sketch, id?, entity:{id?, <fields>}} (the agent form; the patch is `entity`
// minus `id`), or {op, sketch, id, params:{<fields>}} (sketch_drag_commit + GUI form).
// The id comes from op.id or entity.id ($N placeholders and same-batch modeler aliases
// resolve). Every bad shape refuses by name: both patch carriers, a missing/unknown/
// conflicting id, an empty patch, a type change, or a key that is not a field of the
// entity. Live 2026-10-10 6-axis run: the handler read only op.params, so
// `entity:{id,p1,p2}` failed "no entity ''" and `{id, entity:{...}}` returned ok:true with
// a revision bump and NO change.
static void op_sketch_edit_entity(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string sketch_id = sk.value("id", std::string());
    const bool has_entity = op.contains("entity");
    const bool has_params = op.contains("params");
    if (has_entity && has_params)
        throw OpError("invalid_op",
                      "sketch_edit_entity: the op has both 'entity' and 'params'. "
                      "Put the changed fields in 'entity' only.",
                      {{"reason", "two_patches"}});
    const char* carrier = has_entity ? "entity" : "params";
    json patch_obj = json::object();
    if (has_entity || has_params) {
        patch_obj = op[carrier];
        if (!patch_obj.is_object())
            throw OpError("invalid_op",
                          std::string("sketch_edit_entity: '") + carrier +
                              "' must be an object of entity fields, for example "
                              "{\"id\":\"e1\",\"p2\":[60,0]}.",
                          {{"reason", "patch_not_object"}});
    }

    // Entity id: op.id and/or <carrier>.id. Both given and different -> refuse.
    auto read_id = [&](const json& raw, const std::string& where) -> std::string {
        json v = raw;
        resolve_placeholders_deep(v, id_map);
        if (!v.is_string() || v.get<std::string>().empty())
            throw OpError("invalid_op",
                          "sketch_edit_entity: " + where +
                              " must be an entity id string such as \"e1\".",
                          {{"reason", "bad_entity_id"}, {"got", raw}});
        std::string s = v.get<std::string>();
        // A modeler alias ("l5") that an earlier sketch_add_entity in this batch registered.
        if (id_map.contains(s) && id_map[s].is_string()) s = id_map[s].get<std::string>();
        return s;
    };
    std::string op_id, patch_id;
    if (op.contains("id")) op_id = read_id(op["id"], "'id'");
    if (patch_obj.contains("id")) patch_id = read_id(patch_obj["id"], std::string("'") + carrier + ".id'");
    if (!op_id.empty() && !patch_id.empty() && op_id != patch_id)
        throw OpError("invalid_op",
                      "sketch_edit_entity: 'id' is '" + op_id + "' but '" + carrier + ".id' is '" +
                          patch_id + "'. Give one entity id.",
                      {{"reason", "conflicting_entity_id"}, {"id", op_id}, {"entity_id", patch_id}});
    const std::string eid = op_id.empty() ? patch_id : op_id;
    if (eid.empty()) {
        auto key_list = [](const json& o) {
            std::string s;
            for (auto it = o.begin(); it != o.end(); ++it) s += (s.empty() ? "" : ", ") + it.key();
            return s.empty() ? std::string("(none)") : s;
        };
        std::string got = "The op has the keys: " + key_list(op);
        if (has_entity || has_params)
            got += std::string("; '") + carrier + "' has the keys: " + key_list(patch_obj);
        throw OpError("invalid_op",
                      "sketch_edit_entity: no entity id. " + got +
                          ". Put the entity id in 'id' or in 'entity.id'.",
                      {{"reason", "missing_entity_id"}});
    }

    json* target = nullptr;
    std::string known;
    std::size_t n_known = 0;
    for (json& e : sk["params"]["entities"]) {
        const std::string id = e.value("id", std::string());
        if (id == eid) { target = &e; break; }
        if (n_known < 24) known += (known.empty() ? "" : ", ") + id;
        ++n_known;
    }
    if (!target)
        throw OpError("invalid_op",
                      "sketch_edit_entity: sketch '" + sketch_id + "' has no entity '" + eid +
                          "'. " + (known.empty() ? std::string("The sketch has no entities.")
                                                 : "The sketch entities are: " + known +
                                                       (n_known > 24 ? ", ..." : "") +
                                                       ". Use one of these ids."),
                      {{"reason", "unknown_entity"}, {"entity", eid}, {"sketch", sketch_id}});

    const std::string etype = target->value("type", std::string());
    patch_obj.erase("id");
    if (patch_obj.contains("type")) {
        const json& t = patch_obj["type"];
        if (!t.is_string() || t.get<std::string>() != etype)
            throw OpError("invalid_op",
                          "sketch_edit_entity: entity '" + eid + "' is a " + etype +
                              ". This op cannot change the type to " + t.dump() +
                              ". Delete the entity and add a new one.",
                          {{"reason", "type_change"}, {"entity", eid}, {"type", etype}});
        patch_obj.erase("type");
    }
    if (patch_obj.empty())
        throw OpError("invalid_op",
                      "sketch_edit_entity: the patch for entity '" + eid +
                          "' has no fields to change. Put the changed fields in 'entity', "
                          "for example {\"id\":\"" + eid + "\",\"p1\":[0,0]}.",
                      {{"reason", "empty_patch"}, {"entity", eid}});

    // A stored entity already carries every required field of its type (validate_document
    // gates each batch), so its own keys + construction + the optional fields of the type
    // are the full vocabulary. Anything else is a typo or a field of another type.
    static const std::map<std::string, std::vector<std::string>> kOptionalFields = {
        {"text", {"font"}},
    };
    std::set<std::string> allowed{"construction"};
    for (auto it = target->begin(); it != target->end(); ++it)
        if (it.key() != "id" && it.key() != "type") allowed.insert(it.key());
    if (auto oit = kOptionalFields.find(etype); oit != kOptionalFields.end())
        allowed.insert(oit->second.begin(), oit->second.end());
    std::vector<std::string> bad;
    for (auto it = patch_obj.begin(); it != patch_obj.end(); ++it)
        if (!allowed.count(it.key())) bad.push_back(it.key());
    if (!bad.empty()) {
        std::string bad_s, ok_s;
        for (const auto& k : bad) bad_s += (bad_s.empty() ? "'" : ", '") + k + "'";
        for (const auto& k : allowed) ok_s += (ok_s.empty() ? "" : ", ") + k;
        throw OpError("invalid_op",
                      "sketch_edit_entity: " + bad_s + (bad.size() == 1 ? " is" : " are") +
                          " not a field of " + etype + " '" + eid + "'. A " + etype +
                          " accepts: " + ok_s + ".",
                      {{"reason", "unknown_entity_field"}, {"entity", eid}, {"fields", bad}});
    }
    patch(*target, patch_obj);
}

static json op_sketch_delete_entity(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    json id = op.value("id", json());
    resolve_placeholders_deep(id, id_map);
    if (!id.is_string() || id.get<std::string>().empty())
        throw OpError("invalid_op", "sketch_delete_entity requires an entity id");
    const std::string eid = id.get<std::string>();
    json kept = json::array();
    bool found = false;
    for (const json& e : sk["params"]["entities"])
        if (e.value("id", std::string()) == eid) found = true;
        else kept.push_back(e);
    if (!found)
        throw OpError("invalid_op", "sketch_delete_entity: unknown entity '" + eid + "'");
    sk["params"]["entities"] = std::move(kept);
    json constraints = json::array(), dropped = json::array();
    for (const json& c : sk["params"]["constraints"]) {
        bool touches = false;
        if (c.contains("refs") && c["refs"].is_array())
            for (const json& ref : c["refs"])
                if (ref.is_string()) {
                    const std::string s = ref.get<std::string>();
                    if (s == eid || s.rfind(eid + ".", 0) == 0) { touches = true; break; }
                }
        if (touches) dropped.push_back(c.value("id", std::string()));
        else constraints.push_back(c);
    }
    std::set<std::string> removed;
    for (const json& id : dropped) removed.insert(id.get<std::string>());
    json retained = json::array();
    for (const json& c : constraints) {
        if (removed.count(c.value("angle_ref", std::string())))
            dropped.push_back(c.value("id", std::string()));
        else retained.push_back(c);
    }
    sk["params"]["constraints"] = std::move(retained);
    return dropped;
}

static json op_sketch_delete_constraint(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    json id = op.value("id", json());
    resolve_placeholders_deep(id, id_map);
    if (!id.is_string() || id.get<std::string>().empty())
        throw OpError("invalid_op", "sketch_delete_constraint requires a constraint id");
    const std::string cid = id.get<std::string>();
    json kept = json::array(), dropped = json::array();
    bool found = false;
    for (const json& c : sk["params"]["constraints"]) {
        if (c.value("id", std::string()) == cid) {
            found = true;
            dropped.push_back(cid);
        } else if (c.value("angle_ref", std::string()) == cid) {
            dropped.push_back(c.value("id", std::string()));
        } else kept.push_back(c);
    }
    if (!found)
        throw OpError("invalid_op", "sketch_delete_constraint: unknown constraint '" + cid + "'");
    sk["params"]["constraints"] = std::move(kept);
    return dropped;
}

static void op_sketch_set_dim(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string cid = op.value("id", std::string());
    for (json& c : sk["params"]["constraints"]) {
        if (c.value("id", std::string()) == cid) {
            if (c.contains("angle_ref") &&
                ((op.contains("value") && !op["value"].is_null()) ||
                 (op.contains("expr") && !op["expr"].is_null()) ||
                 (op.contains("driven") && !op["driven"].is_null())))
                throw OpError("invalid_op", "sketch_set_dim: linked rotation follows " +
                              c["angle_ref"].get<std::string>() + "; edit the master dimension");
            if (op.contains("driven") && op["driven"] == true)
                for (const json& follower : sk["params"]["constraints"])
                    if (follower.value("angle_ref", std::string()) == cid)
                        throw OpError("invalid_op", "sketch_set_dim: a rotation master with followers must stay driving");
            // A constraint's `value` is a dim object {value, expr} (see validate_dim).
            // Any subset of {value|expr, placement, driven} may be supplied; expr wins
            // over value when both are present (mirrors the Python oracle).
            bool touched = false;
            if (op.contains("expr") && !op["expr"].is_null()) {
                double cur = (c.contains("value") && c["value"].is_object())
                                 ? c["value"].value("value", 0.0)
                                 : 0.0;
                c["value"] = json{{"value", cur}, {"expr", op["expr"]}};
                c.erase("auto");
                touched = true;
            } else if (op.contains("value") && !op["value"].is_null()) {
                c["value"] = json{{"value", op["value"].get<double>()}, {"expr", nullptr}};
                c.erase("auto");
                touched = true;
            }
            if (op.contains("placement")) {
                if (op["placement"].is_null()) {
                    c.erase("placement");
                } else if (op["placement"].is_array() && op["placement"].size() == 2) {
                    c["placement"] = json{op["placement"][0].get<double>(),
                                          op["placement"][1].get<double>()};
                } else {
                    throw OpError("invalid_op", "sketch_set_dim.placement must be [u, v] or null");
                }
                touched = true;
            }
            if (op.contains("driven") && !op["driven"].is_null()) {
                if (!op["driven"].is_boolean())
                    throw OpError("invalid_op", "sketch_set_dim.driven must be a bool");
                c["driven"] = op["driven"];
                touched = true;
            }
            if (!touched)
                throw OpError("invalid_op",
                              "sketch_set_dim requires 'value', 'expr', 'placement', or 'driven'");
            if (c.contains("value")) {
                const json value = c["value"];
                for (json& follower : sk["params"]["constraints"])
                    if (follower.value("angle_ref", std::string()) == cid)
                        follower["value"] = value;
            }
            return;
        }
    }
    throw OpError("invalid_op", "sketch_set_dim: no constraint '" + cid + "'");
}

static void op_sketch_toggle_construction(json& doc, const json& op, const json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string eid = op.value("id", std::string());
    for (json& e : sk["params"]["entities"])
        if (e.value("id", std::string()) == eid) {
            e["construction"] = !e.value("construction", false);
            return;
        }
    throw OpError("invalid_op", "sketch_toggle_construction: no entity '" + eid + "'");
}

// ----------------------------------------------------------- advanced sketch ops
// 2D tools (trim/extend/offset/fillet/chamfer/mirror/pattern/move) — port of the
// engine/doc/ops.py handlers over the engine/doc/sketch_geom curve math. Each mutates
// the sketch's entity + constraint lists and flows through the normal rebuild.
namespace sg = chudware::doc::sketchgeom;

constexpr double kDeg = 3.14159265358979323846 / 180.0;
constexpr double kRad = 180.0 / 3.14159265358979323846;

// A geom-only view of a stored entity (drops id/construction; sketch_geom shape).
static json geom_view(const json& ent) {
    json o = json::object();
    for (auto it = ent.begin(); it != ent.end(); ++it)
        if (it.key() != "id" && it.key() != "construction") o[it.key()] = it.value();
    return o;
}
static json stamp_entity(const json& geom, const std::string& eid, bool construction) {
    json o = geom;
    o["id"] = eid;
    o["construction"] = construction;
    return o;
}
std::string handle_base(const std::string& h) {
    auto p = h.find('.');
    return p == std::string::npos ? h : h.substr(0, p);
}
static void drop_constraints_touching(json& sk, const std::set<std::string>& eids) {
    json& cons = sk["params"]["constraints"];
    json kept = json::array();
    for (const json& c : cons) {
        bool touch = false;
        if (c.contains("refs") && c["refs"].is_array())
            for (const json& h : c["refs"])
                if (h.is_string() && eids.count(handle_base(h.get<std::string>()))) { touch = true; break; }
        if (!touch) kept.push_back(c);
    }
    cons = kept;
}

// --- trim constraint preservation ------------------------------------------
// The sub-handle part of a constraint ref ("e3.start" -> "start"; "e3" -> "").
static std::string handle_sub(const std::string& h) {
    auto p = h.find('.');
    return p == std::string::npos ? std::string() : h.substr(p + 1);
}
// The 2D point a POINT sub-handle refers to on a stored entity geom, or nullopt for
// whole-entity / scalar handles (parallel/tangent/radius/angle drag) that carry no point.
static std::optional<std::array<double, 2>> handle_point(const json& geom, const std::string& sub) {
    const std::string t = geom.value("type", std::string());
    if (t == "line") {
        std::array<double, 2> p1{geom["p1"][0], geom["p1"][1]};
        std::array<double, 2> p2{geom["p2"][0], geom["p2"][1]};
        if (sub == "p1" || sub == "start") return p1;
        if (sub == "p2" || sub == "end") return p2;
        if (sub == "mid") return std::array<double, 2>{(p1[0] + p2[0]) * 0.5, (p1[1] + p2[1]) * 0.5};
        return std::nullopt;
    }
    // circle / arc
    double cx = geom["center"][0], cy = geom["center"][1];
    if (sub.empty() || sub == "center") return std::array<double, 2>{cx, cy};
    if (t == "arc" && (sub == "start" || sub == "end")) {
        double r = geom.value("radius", 0.0);
        double ang = geom.value(sub, 0.0) * M_PI / 180.0;
        return std::array<double, 2>{cx + r * std::cos(ang), cy + r * std::sin(ang)};
    }
    return std::nullopt;  // rim / start_angle / end_angle scalar drag handles
}
// The named endpoints of a surviving span, for matching an old point handle to it.
struct SpanEnd { std::array<double, 2> p; std::string sub; };
static std::vector<SpanEnd> span_ends(const json& geom) {
    const std::string t = geom.value("type", std::string());
    if (t == "line")
        return {{{geom["p1"][0], geom["p1"][1]}, "p1"}, {{geom["p2"][0], geom["p2"][1]}, "p2"}};
    if (t == "arc") {
        auto s = handle_point(geom, "start"), e = handle_point(geom, "end");
        return {{*s, "start"}, {*e, "end"}};
    }
    return {};
}
static bool pt_near(const std::array<double, 2>& a, const std::array<double, 2>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1]) < 1e-6;
}

// Rewrite every constraint that referenced the trimmed entity `eid` onto whichever
// surviving span still carries the referenced point, instead of blindly dropping them
// (the old behaviour spiked DOF). survivors = (id, geom) for each span, in emit order;
// survivors[0].id == eid. A constraint is dropped only when its point vanished with the
// removed span. Whole-entity direction/center refs stay on `eid` (span[0] is co-geometric).
static void remap_constraints_after_trim(json& sk, const std::string& eid, const json& old_geom,
                                  const std::vector<std::pair<std::string, json>>& survivors) {
    json& cons = sk["params"]["constraints"];
    json kept = json::array();
    for (json c : cons) {
        if (!c.contains("refs") || !c["refs"].is_array()) { kept.push_back(c); continue; }
        bool drop = false;
        for (json& hh : c["refs"]) {
            if (!hh.is_string()) continue;
            std::string h = hh.get<std::string>();
            if (handle_base(h) != eid) continue;
            std::string sub = handle_sub(h);
            auto p = handle_point(old_geom, sub);
            // Whole-entity / scalar handles (direction, center, radius, angle): span[0]
            // keeps id `eid` and the same line direction / centre+radius, so these stay valid.
            if (!p || sub.empty() || sub == "center") continue;
            // Point handle: find the survivor whose endpoint still sits at that point.
            bool matched = false;
            for (const auto& [sid, geom] : survivors) {
                for (const SpanEnd& se : span_ends(geom)) {
                    if (pt_near(se.p, *p)) { hh = sid + "." + se.sub; matched = true; break; }
                }
                if (matched) break;
            }
            if (!matched) { drop = true; break; }  // the referenced point was trimmed away
        }
        if (!drop) kept.push_back(c);
    }
    cons = kept;
}
static json* find_sketch_entity(json& sk, const std::string& eid) {
    for (json& e : sk["params"]["entities"])
        if (e.value("id", std::string()) == eid) return &e;
    return nullptr;
}
[[noreturn]] static void unsupported_entity(std::size_t idx, const std::string& op_name,
                                     const std::string& etype) {
    throw OpError("unsupported_entity",
                  "op[" + std::to_string(idx) + "]: " + op_name +
                      " does not support entity type '" + etype + "'",
                  {{"index", idx}, {"reason", "unsupported entity '" + etype + "'"}});
}

static void op_sketch_trim(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string eid = op.value("entity", std::string());
    json& ents = sk["params"]["entities"];
    json* target = find_sketch_entity(sk, eid);
    if (!target) throw OpError("invalid_op", "sketch_trim: entity '" + eid + "' not found");
    if (!op.contains("point") || !op["point"].is_array() || op["point"].size() != 2)
        throw OpError("invalid_op", "sketch_trim requires 'point': [u, v]");
    double px = op["point"][0].get<double>(), py = op["point"][1].get<double>();
    // Keep the trimmed-away span as construction geometry instead of deleting it, so its
    // reference relations survive (SolidWorks "keep as construction geometry" trim option).
    const bool keep_construction = op.value("keep_construction", false);
    std::size_t pos = 0;
    for (std::size_t i = 0; i < ents.size(); ++i)
        if (ents[i].value("id", std::string()) == eid) { pos = i; break; }
    bool construction = target->value("construction", false);
    json old_geom = geom_view(*target);
    // Cutters: EVERY other line/circle/arc — construction geometry included — matching the GUI
    // power-trim preview (sketch_mode.cpp trimDoomedSpan). Excluding construction here made the
    // engine trim past a construction boundary the preview had already cut at (over-trim
    // regression); non-curve entities (points/text/splines) can't bound a trim, so skip them
    // exactly as the preview does rather than letting split_entity reject the whole op.
    std::vector<json> others;
    for (const json& e : ents) {
        if (e.value("id", std::string()) == eid) continue;
        const std::string t = e.value("type", std::string());
        if (t == "line" || t == "circle" || t == "arc") others.push_back(geom_view(e));
    }
    sg::SplitResult split;
    try {
        split = sg::split_entity_ex(old_geom, others, px, py);
    } catch (const sg::UnsupportedEntity& exc) {
        throw OpError("unsupported_entity",
                      "op[" + std::to_string(idx) + "]: sketch_trim involves an unsupported entity (" +
                          exc.etype + ")",
                      {{"index", idx}, {"reason", "unsupported entity '" + exc.etype + "'"}});
    }
    if (split.survivors.empty()) {
        // No interior crossing: the whole entity is doomed.
        if (keep_construction && split.removed) {
            // Demote it to construction in place — geometry unchanged, so every constraint
            // that referenced it stays valid.
            (*target)["construction"] = true;
            id_map["$" + std::to_string(idx)] = eid;
            return;
        }
        json kept = json::array();
        for (const json& e : ents)
            if (e.value("id", std::string()) != eid) kept.push_back(e);
        ents = kept;
        drop_constraints_touching(sk, {eid});
        id_map["$" + std::to_string(idx)] = "";
        return;
    }
    // Emit the survivors: survivors[0] keeps `eid`, the rest get fresh ids.
    std::vector<json> new_ents;
    std::vector<std::pair<std::string, json>> survivor_ids;  // (id, geom) for constraint remap
    new_ents.push_back(stamp_entity(split.survivors[0], eid, construction));
    survivor_ids.emplace_back(eid, split.survivors[0]);
    std::vector<std::string> extra_ids;
    for (std::size_t i = 1; i < split.survivors.size(); ++i) {
        std::string neid = gen.next("e");
        extra_ids.push_back(neid);
        new_ents.push_back(stamp_entity(split.survivors[i], neid, construction));
        survivor_ids.emplace_back(neid, split.survivors[i]);
    }
    // Optionally re-emit the doomed span as construction geometry (keeps it defined against
    // the surrounding sketch instead of destroying it).
    std::string kept_con_id;
    if (keep_construction && split.removed) {
        kept_con_id = gen.next("e");
        new_ents.push_back(stamp_entity(*split.removed, kept_con_id, true));
    }
    json spliced = json::array();
    for (std::size_t i = 0; i < ents.size(); ++i) {
        if (i == pos)
            for (const json& ne : new_ents) spliced.push_back(ne);
        else
            spliced.push_back(ents[i]);
    }
    ents = spliced;
    // Preserve relations: re-anchor constraints onto the surviving spans by geometry rather
    // than dropping every ref to `eid` (that blind drop was the DOF-explosion regression).
    remap_constraints_after_trim(sk, eid, old_geom, survivor_ids);
    id_map["$" + std::to_string(idx)] = eid;
    for (std::size_t k = 0; k < extra_ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k + 1)] = extra_ids[k];
    if (!kept_con_id.empty())
        id_map["$" + std::to_string(idx) + "#c"] = kept_con_id;
}

static void op_sketch_extend(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    (void)gen;
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string eid = op.value("entity", std::string());
    json* target = find_sketch_entity(sk, eid);
    if (!target) throw OpError("invalid_op", "sketch_extend: entity '" + eid + "' not found");
    const std::string end = op.value("end", std::string());
    if (end != "start" && end != "end")
        throw OpError("invalid_op", "sketch_extend requires 'end': 'start' | 'end'");
    std::vector<json> others;
    for (const json& e : sk["params"]["entities"])
        if (e.value("id", std::string()) != eid && !e.value("construction", false))
            others.push_back(geom_view(e));
    std::optional<json> new_geom;
    try {
        new_geom = sg::extend_entity(geom_view(*target), end, others);
    } catch (const sg::UnsupportedEntity& exc) {
        throw OpError("unsupported_entity",
                      "op[" + std::to_string(idx) + "]: sketch_extend involves an unsupported entity (" +
                          exc.etype + ")",
                      {{"index", idx}, {"reason", "unsupported entity '" + exc.etype + "'"}});
    }
    if (!new_geom)
        throw OpError("extend_no_target",
                      "op[" + std::to_string(idx) + "]: sketch_extend found nothing to extend '" + eid + "' to",
                      {{"index", idx}, {"reason", "no target ahead of the extended end"}});
    std::string id = (*target)["id"].get<std::string>();
    bool construction = target->value("construction", false);
    json updated = *new_geom;
    updated["id"] = id;
    updated["construction"] = construction;
    *target = updated;
    id_map["$" + std::to_string(idx)] = eid;
}

// Evaluate dimensional op inputs using the same equation environment as the
// solver and retain the authored expression in the driving constraint.
static std::pair<double, json> sketch_op_dimension(const json& doc, const json& op, const char* key) {
    if (!op.contains(key))
        throw OpError("invalid_op", std::string("missing numeric '") + key + "'");
    const json& input = op[key];
    json dim = input.is_number() ? json{{"value", input}, {"expr", nullptr}} : input;
    if (!dim.is_object() || !dim.contains("value") || !dim["value"].is_number() ||
        (dim.contains("expr") && !dim["expr"].is_null() && !dim["expr"].is_string()))
        throw OpError("invalid_op", std::string("'") + key + "' must be a number or {value:number,expr:string|null}");
    if (!dim.contains("expr")) dim["expr"] = nullptr;
    double value = dim["value"].get<double>();
    if (dim["expr"].is_string() && !dim["expr"].get<std::string>().empty()) {
        std::map<std::string, double> env;
        const json values = env_from_doc(doc);
        for (const auto& [name, v] : values.items())
            if (v.is_number()) env[name] = v.get<double>();
        try {
            value = chudware::util::evaluate(dim["expr"].get<std::string>(), env);
        } catch (const std::exception& e) {
            throw OpError("invalid_op", std::string("'") + key + "' expression: " + e.what());
        }
    }
    if (!std::isfinite(value))
        throw OpError("invalid_op", std::string("'") + key + "' must evaluate to a finite number");
    return {value, dim};
}

static void require_parametric_op_solved(const json& doc, const json& sketch, const char* operation) {
    const auto solved = chudware::sketch::solve_sketch(sketch["params"], env_from_doc(doc), std::nullopt);
    if (!solved.skipped.empty())
        throw OpError("sketch_constraint_failed", std::string(operation) + ": constraint " +
                      solved.skipped.front().first + " was skipped: " + solved.skipped.front().second);
    if (!solved.converged || !solved.conflicting.empty())
        throw OpError("sketch_constraint_failed", std::string(operation) +
                      ": generated constraints cannot be solved: " +
                      chudware::sketch::nonconvergence_reason(sketch["params"], solved));
}

static void op_sketch_offset(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities") || !op["entities"].is_array() || op["entities"].empty())
        throw OpError("invalid_op", "sketch_offset requires a non-empty 'entities' id list");
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("offset_failed", "sketch_offset: existing sketch does not solve");
    auto [distance, distance_dim] = sketch_op_dimension(doc, op, "distance");
    if (distance <= 0)
        throw OpError("invalid_op", "sketch_offset requires a positive distance");
    if (!op.contains("side") || !op["side"].is_array() || op["side"].size() != 2 ||
        !op["side"][0].is_number() || !op["side"][1].is_number())
        throw OpError("invalid_op", "sketch_offset requires numeric 'side': [u, v]");
    double sx = op["side"][0].get<double>(), sy = op["side"][1].get<double>();
    std::vector<json> chain;
    for (const json& e_id : op["entities"]) {
        json* ent = find_sketch_entity(sk, e_id.get<std::string>());
        if (!ent)
            throw OpError("invalid_op", "sketch_offset: entity '" + e_id.get<std::string>() + "' not found");
        const std::string type = ent->value("type", std::string());
        if (type != "line" && type != "arc" && type != "circle")
            throw OpError("unsupported_entity", "sketch_offset supports lines, arcs, and circles");
        if (type == "circle" && op["entities"].size() != 1)
            throw OpError("invalid_op", "sketch_offset: a circle must be offset separately");
        chain.push_back(geom_view(*ent));
    }
    auto endpoint = [](const json& entity, bool start) -> std::array<double, 2> {
        if (entity["type"] == "line") {
            const json& p = entity[start ? "p1" : "p2"];
            return {p[0].get<double>(), p[1].get<double>()};
        }
        const double a = entity[start ? "start" : "end"].get<double>() * M_PI / 180.0;
        const double r = entity["radius"].get<double>();
        return {entity["center"][0].get<double>() + r * std::cos(a),
                entity["center"][1].get<double>() + r * std::sin(a)};
    };
    auto joined = [&](const json& a, const json& b) {
        const auto p = endpoint(a, false), q = endpoint(b, true);
        return std::hypot(p[0] - q[0], p[1] - q[1]) <= 1e-5;
    };
    for (std::size_t i = 1; i < chain.size(); ++i)
        if (!joined(chain[i - 1], chain[i]))
            throw OpError("invalid_op", "sketch_offset requires an ordered connected chain");
    std::vector<json> out;
    bool closed = false;
    try {
        out = sg::offset_chain(chain, distance, sx, sy);
        closed = sg::chain_is_closed(chain);
    } catch (const sg::UnsupportedEntity& exc) {
        throw OpError("unsupported_entity",
                      "op[" + std::to_string(idx) + "]: sketch_offset involves an unsupported entity (" +
                          exc.etype + ")",
                      {{"index", idx}, {"reason", "unsupported entity '" + exc.etype + "'"}});
    }
    if (out.size() > 1) {
        for (std::size_t i = 1; i < out.size(); ++i)
            if (!joined(out[i - 1], out[i]))
                throw OpError("offset_failed", "sketch_offset cannot join the requested offset spans");
        if (closed && !joined(out.back(), out.front()))
            throw OpError("offset_failed", "sketch_offset cannot close the requested offset chain");
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (chain[i]["type"] != "line") continue;
        const auto a = endpoint(chain[i], true), b = endpoint(chain[i], false);
        const auto p = endpoint(out[i], true), q = endpoint(out[i], false);
        const double ux = b[0] - a[0], uy = b[1] - a[1], vx = q[0] - p[0], vy = q[1] - p[1];
        const double ul = std::hypot(ux, uy), vl = std::hypot(vx, vy);
        if (ul < 1e-10 || vl < 1e-10 || std::abs(ux * vy - uy * vx) > 1e-7 * ul * vl ||
            std::abs(std::abs(ux * (p[1] - a[1]) - uy * (p[0] - a[0])) / ul - distance) >
                1e-6 * std::max(1.0, distance))
            throw OpError("offset_failed", "sketch_offset cannot preserve the requested parallel distance");
    }
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    std::vector<std::string> new_ids;
    std::vector<std::string> new_types;
    for (const json& span : out) {
        std::string neid = gen.next("e");
        new_ids.push_back(neid);
        new_types.push_back(span.value("type", std::string()));
        ents.push_back(stamp_entity(span, neid, false));
    }
    auto end_handle = [&](std::size_t i, const std::string& which) -> std::string {
        if (new_types[i] == "line") return new_ids[i] + (which == "start" ? ".p1" : ".p2");
        return new_ids[i] + "." + which;
    };
    int n = (int)new_ids.size();
    int joints = (closed && n > 1) ? n : n - 1;
    for (int i = 0; i < joints; ++i) {
        int a = i, b = (i + 1) % n;
        cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                        {"refs", {end_handle(a, "end"), end_handle(b, "start")}}});
    }
    auto relation = [&](const char* type, json refs) {
        cons.push_back({{"id", gen.next("c")}, {"type", type}, {"refs", std::move(refs)}});
    };
    std::string distance_link;
    for (int i = 0; i < n; ++i) {
        const std::string source = op["entities"][i].get<std::string>();
        const std::string link = gen.next("e");
        if (new_types[i] == "line") {
            const auto a = endpoint(chain[i], true), b = endpoint(chain[i], false);
            const auto q = endpoint(out[i], true);
            const double length = std::hypot(b[0] - a[0], b[1] - a[1]);
            const double nx = -(b[1] - a[1]) / length, ny = (b[0] - a[0]) / length;
            const double shift = (q[0] - a[0]) * nx + (q[1] - a[1]) * ny;
            ents.push_back({{"id", link}, {"type", "line"}, {"construction", true},
                            {"p1", {a[0], a[1]}}, {"p2", {a[0] + nx * shift, a[1] + ny * shift}}});
            relation("coincident", {source + ".p1", link + ".p1"});
            relation("point_on", {link + ".p2", new_ids[i]});
            relation("perpendicular", {source, link});
            relation("parallel", {source, new_ids[i]});
        } else {
            relation("concentric", {source, new_ids[i]});
            const double cx = chain[i]["center"][0].get<double>();
            const double cy = chain[i]["center"][1].get<double>();
            const double a = new_types[i] == "arc" ? chain[i]["start"].get<double>() * M_PI / 180.0 : 0.0;
            const double r1 = chain[i]["radius"].get<double>(), r2 = out[i]["radius"].get<double>();
            ents.push_back({{"id", link}, {"type", "line"}, {"construction", true},
                            {"p1", {cx + r1 * std::cos(a), cy + r1 * std::sin(a)}},
                            {"p2", {cx + r2 * std::cos(a), cy + r2 * std::sin(a)}}});
            relation("point_on", {link + ".p1", source});
            relation("point_on", {link + ".p2", new_ids[i]});
            relation("point_on", {source + ".center", link});
        }
        if (distance_link.empty()) {
            distance_link = link;
            cons.push_back({{"id", gen.next("c")}, {"type", "distance"}, {"refs", {link}},
                            {"value", distance_dim}});
        } else {
            relation("equal", {distance_link, link});
        }
    }
    if (!closed && new_types[0] != "circle") {
        for (const auto& [i, start] : std::vector<std::pair<int, bool>>{{0, true}, {n - 1, false}}) {
            const std::string source = op["entities"][i].get<std::string>();
            const std::string suffix = new_types[i] == "line" ? (start ? ".p1" : ".p2")
                                                                : (start ? ".start" : ".end");
            auto end_point = [&](const json& entity) -> json {
                if (new_types[i] == "line") return entity[start ? "p1" : "p2"];
                const double a = entity[start ? "start" : "end"].get<double>() * M_PI / 180.0;
                const double r = entity["radius"].get<double>();
                return json::array({entity["center"][0].get<double>() + r * std::cos(a),
                                    entity["center"][1].get<double>() + r * std::sin(a)});
            };
            const std::string link = gen.next("e");
            ents.push_back({{"id", link}, {"type", "line"}, {"construction", true},
                            {"p1", end_point(chain[i])}, {"p2", end_point(out[i])}});
            relation("coincident", {source + suffix, link + ".p1"});
            relation("coincident", {new_ids[i] + suffix, link + ".p2"});
            if (new_types[i] == "line") relation("perpendicular", {source, link});
            else relation("point_on", {source + ".center", link});
        }
    }
    require_parametric_op_solved(doc, sk, "sketch_offset");
    id_map["$" + std::to_string(idx)] = new_ids.empty() ? std::string() : new_ids[0];
    for (std::size_t k = 1; k < new_ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = new_ids[k];
}

// Map a geom end name ('start'|'end') to a line's point handle ('p1'|'p2').
static std::string line_end_handle(const std::string& eid, const std::string& which) {
    return eid + (which == "start" ? ".p1" : ".p2");
}
static void set_line_end(json& ent, const std::string& which, const json& ptj) {
    ent[which == "start" ? "p1" : "p2"] = {ptj[0].get<double>(), ptj[1].get<double>()};
}
// Drop any constraint that JOINED the two corner endpoints to each other.
static void drop_corner_join(json& sk, const std::string& h1, const std::string& h2) {
    json& cons = sk["params"]["constraints"];
    json kept = json::array();
    for (const json& c : cons) {
        bool has1 = false, has2 = false;
        if (c.contains("refs") && c["refs"].is_array())
            for (const json& r : c["refs"])
                if (r.is_string()) {
                    if (r.get<std::string>() == h1) has1 = true;
                    if (r.get<std::string>() == h2) has2 = true;
                }
        if (has1 && has2 && c.value("type", std::string()) == "coincident") continue;
        kept.push_back(c);
    }
    cons = kept;
}

// A corner about to be trimmed keeps whatever was located or sized by it. Left on the trimmed
// lines, a 50 mm side rounded at both ends still has to measure 50 mm, so the solver pushes the
// corners apart and the rectangle grows by two radii. References to the corner move to a
// construction point at the sharp corner, and a line's own size to a construction line that
// still runs the full length. Call after drop_corner_join and before relating the new entity.
static void keep_sharp_corner(json& sk, IdGen& gen, const json& corner, std::string corner_id,
                       const std::array<std::pair<std::string, std::string>, 2>& lines) {
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    const std::size_t existing = cons.size();
    auto relation = [&](const char* type, json refs) {
        cons.push_back({{"id", gen.next("c")}, {"type", type}, {"refs", std::move(refs)}});
    };
    auto corner_ref = [&]() -> const std::string& {
        if (corner_id.empty()) {
            corner_id = gen.next("e");
            ents.push_back({{"id", corner_id}, {"type", "point"}, {"construction", true},
                            {"p", corner}});
            relation("point_on", {corner_id, lines[0].first});
            relation("point_on", {corner_id, lines[1].first});
        }
        return corner_id;
    };
    for (const auto& [line, end] : lines) {
        const std::string trimmed = line_end_handle(line, end);
        const std::string far_end = end == "start" ? "end" : "start";
        std::string full;
        for (std::size_t i = 0; i < existing; ++i) {
            if (!cons[i].contains("refs") || !cons[i]["refs"].is_array()) continue;
            const std::string type = cons[i].value("type", std::string());
            const std::size_t count = cons[i]["refs"].size();
            const bool sizes_line = type == "length" || (type == "distance" && count == 1) ||
                                    type == "equal" || type == "midpoint" || type == "symmetric";
            for (std::size_t k = 0; k < count; ++k) {
                if (!cons[i]["refs"][k].is_string()) continue;
                const std::string ref = cons[i]["refs"][k].get<std::string>();
                std::string moved;
                if (ref == trimmed) {
                    moved = corner_ref();
                } else if (ref == line + ".mid" || (ref == line && sizes_line)) {
                    if (full.empty()) {
                        const std::string sharp = corner_ref();
                        full = gen.next("e");
                        const json far_point =
                            (*find_sketch_entity(sk, line))[far_end == "start" ? "p1" : "p2"];
                        ents.push_back({{"id", full}, {"type", "line"}, {"construction", true},
                                        {"p1", far_point}, {"p2", corner}});
                        relation("coincident", {full + ".p1", line_end_handle(line, far_end)});
                        relation("coincident", {full + ".p2", sharp});
                    }
                    moved = full + ref.substr(line.size());
                } else {
                    continue;
                }
                cons[i]["refs"][k] = moved;
            }
        }
    }
}

static void op_sketch_fillet(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map,
                      json* op_reports) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string e1id = op.value("e1", std::string()), e2id = op.value("e2", std::string());
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("fillet_failed", "sketch_fillet: existing sketch does not solve");
    json* e1 = find_sketch_entity(sk, e1id);
    json* e2 = find_sketch_entity(sk, e2id);
    if (!e1 || !e2)
        throw OpError("invalid_op", "sketch_fillet requires existing 'e1' and 'e2' entity ids");
    if (e1id == e2id)
        throw OpError("invalid_op", "sketch_fillet: e1 and e2 must be different entities");
    auto [radius, radius_dim] = sketch_op_dimension(doc, op, "radius");
    const double requested_radius = radius;
    constexpr double min_radius = 1e-6;
    radius = std::max(radius, min_radius);
    for (json* ent : {e1, e2})
        if (ent->value("type", std::string()) != "line")
            unsupported_entity(idx, "sketch_fillet supports line-line corners only — got", ent->value("type", std::string()));
    json res;
    const json geom1 = geom_view(*e1), geom2 = geom_view(*e2);
    try {
        res = sg::fillet_corner(geom1, geom2, radius);
    } catch (const sg::GeomError& exc) {
        if (exc.reason != "radius too large for this corner")
            throw OpError("fillet_failed", "op[" + std::to_string(idx) + "]: sketch_fillet — " + exc.reason,
                          {{"index", idx}, {"reason", exc.reason}});
        double low = min_radius;
        try {
            res = sg::fillet_corner(geom1, geom2, low);
        } catch (const sg::GeomError& small) {
            throw OpError("fillet_failed", "sketch_fillet: no valid radius: " + small.reason);
        }
        double high = low;
        while (high < radius) {
            const double next = std::min(radius, high * 2.0);
            try {
                json candidate = sg::fillet_corner(geom1, geom2, next);
                low = next;
                res = std::move(candidate);
                high = next;
                if (next == radius) break;
            } catch (const sg::GeomError&) {
                high = next;
                break;
            }
        }
        for (int i = 0; i < 80; ++i) {
            const double mid = low + (high - low) * 0.5;
            if (mid == low || mid == high) break;
            try {
                json candidate = sg::fillet_corner(geom1, geom2, mid);
                low = mid;
                res = std::move(candidate);
            } catch (const sg::GeomError&) { high = mid; }
        }
        radius = low;
    }
    std::optional<double> expression_upper_bound;
    if (radius != requested_radius) {
        if (radius_dim["expr"].is_string() && !radius_dim["expr"].get<std::string>().empty()) {
            double upper = radius;
            if (requested_radius < min_radius) {
                double low = min_radius, high = min_radius;
                while (true) {
                    const double next = high * 2.0;
                    if (!std::isfinite(next))
                        throw OpError("fillet_failed", "sketch_fillet: cannot determine a finite radius limit");
                    try {
                        (void)sg::fillet_corner(geom1, geom2, next);
                        low = high = next;
                    } catch (const sg::GeomError&) {
                        high = next;
                        break;
                    }
                }
                for (int i = 0; i < 80; ++i) {
                    const double mid = low + (high - low) * 0.5;
                    if (mid == low || mid == high) break;
                    try { (void)sg::fillet_corner(geom1, geom2, mid); low = mid; }
                    catch (const sg::GeomError&) { high = mid; }
                }
                upper = low;
            }
            expression_upper_bound = upper;
            std::ostringstream bound;
            bound << std::setprecision(17) << upper;
            radius_dim["expr"] = "min(max((" + radius_dim["expr"].get<std::string>() +
                                 "),1e-6)," + bound.str() + ")";
        }
        radius_dim["value"] = radius;
    }
    const std::string moved1 = line_end_handle(e1id, res["end_a"].get<std::string>());
    const std::string moved2 = line_end_handle(e2id, res["end_b"].get<std::string>());
    for (const json& c : sk["params"]["constraints"]) {
        if (c.value("type", std::string()) != "fix" || !c.contains("refs") ||
            !c["refs"].is_array()) continue;
        for (const json& ref : c["refs"]) {
            if (!ref.is_string()) continue;
            const std::string h = ref.get<std::string>();
            // A fix is anchored to authored geometry. Rewriting a fixed line,
            // its midpoint, or the trimmed endpoint would silently move the fix.
            if (h == e1id || h == e2id || h == moved1 || h == moved2 ||
                h == e1id + ".mid" || h == e2id + ".mid")
                throw OpError("fillet_failed", "sketch_fillet: a trimmed point is fixed",
                              {{"index", idx}, {"constraint", c.value("id", std::string())}});
        }
    }
    const json corner = (*e1)[res["end_a"] == "start" ? "p1" : "p2"];
    drop_corner_join(sk, line_end_handle(e1id, res["end_a"].get<std::string>()),
                     line_end_handle(e2id, res["end_b"].get<std::string>()));
    set_line_end(*e1, res["end_a"].get<std::string>(), res["ta"]);
    set_line_end(*e2, res["end_b"].get<std::string>(), res["tb"]);
    keep_sharp_corner(sk, gen, corner, {},
                      {{{e1id, res["end_a"].get<std::string>()},
                        {e2id, res["end_b"].get<std::string>()}}});
    const std::string aid = gen.next("e");
    json arc = res["arc"];
    arc["id"] = aid;
    arc["construction"] = false;
    sk["params"]["entities"].push_back(arc);
    json& cons = sk["params"]["constraints"];
    const std::size_t first_fillet_constraint = cons.size();
    cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                    {"refs", {aid + ".start", line_end_handle(e1id, res["end_a"].get<std::string>())}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                    {"refs", {aid + ".end", line_end_handle(e2id, res["end_b"].get<std::string>())}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "tangent"}, {"refs", {aid, e1id}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "tangent"}, {"refs", {aid, e2id}}});
    const std::string radius_cid = gen.next("c");
    cons.push_back({{"id", radius_cid}, {"type", "radius"}, {"refs", {aid}},
                    {"value", radius_dim}});
    // A fillet is one transaction: do not retain a tangency-only arc whose
    // radius the solver moved, or a partially registered conflicting relation.
    const auto solved = chudware::sketch::solve_sketch(sk["params"], env_from_doc(doc), std::nullopt);
    bool fillet_constraint_skipped = false;
    for (const auto& skipped : solved.skipped)
        for (std::size_t i = first_fillet_constraint; i < cons.size(); ++i)
            if (skipped.first == cons[i].value("id", std::string()))
                fillet_constraint_skipped = true;
    const bool radius_ok = solved.entities.contains(aid) &&
        solved.entities[aid].contains("radius") && solved.entities[aid]["radius"].is_number() &&
        std::abs(solved.entities[aid]["radius"].get<double>() - radius) <=
            1e-7 * std::max(1.0, radius);
    if (!solved.converged || !solved.conflicting.empty() || fillet_constraint_skipped || !radius_ok)
        throw OpError("fillet_failed", "sketch_fillet: requested radius conflicts with sketch constraints",
                      {{"index", idx}, {"reason", "radius or tangency constraints cannot be satisfied"}});
    if (op_reports && radius != requested_radius) {
        json report{{"index", idx}, {"op", "sketch_fillet"},
                    {"requested_radius", requested_radius}, {"applied_radius", radius},
                    {"reason", "radius clamped to the valid corner range"}};
        if (expression_upper_bound) {
            report["expression_clamp_min"] = min_radius;
            report["expression_clamp_max"] = *expression_upper_bound;
            report["bounds_basis"] = "corner geometry at operation time";
        }
        op_reports->push_back(std::move(report));
    }
    id_map["$" + std::to_string(idx)] = aid;
}

static void op_sketch_chamfer(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    const std::string e1id = op.value("e1", std::string()), e2id = op.value("e2", std::string());
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("chamfer_failed", "sketch_chamfer: existing sketch does not solve");
    json* e1 = find_sketch_entity(sk, e1id);
    json* e2 = find_sketch_entity(sk, e2id);
    if (!e1 || !e2)
        throw OpError("invalid_op", "sketch_chamfer requires existing 'e1' and 'e2' entity ids");
    if (e1id == e2id)
        throw OpError("invalid_op", "sketch_chamfer: e1 and e2 must be different entities");
    auto [distance, distance_dim] = sketch_op_dimension(doc, op, "distance");
    double distance2 = distance;
    json distance2_dim = distance_dim;
    if (op.contains("distance2") && !op["distance2"].is_null()) {
        auto second = sketch_op_dimension(doc, op, "distance2");
        distance2 = second.first;
        distance2_dim = second.second;
    }
    if (distance <= 0 || distance2 <= 0)
        throw OpError("invalid_op", "sketch_chamfer distances must be positive");
    for (json* ent : {e1, e2})
        if (ent->value("type", std::string()) != "line")
            unsupported_entity(idx, "sketch_chamfer supports line-line corners only — got", ent->value("type", std::string()));
    json res;
    try {
        res = sg::chamfer_corner(geom_view(*e1), geom_view(*e2), distance, distance2);
    } catch (const sg::GeomError& exc) {
        throw OpError("chamfer_failed", "op[" + std::to_string(idx) + "]: sketch_chamfer — " + exc.reason,
                      {{"index", idx}, {"reason", exc.reason}});
    }
    const json corner = (*e1)[res["end_a"] == "start" ? "p1" : "p2"];
    drop_corner_join(sk, line_end_handle(e1id, res["end_a"].get<std::string>()),
                     line_end_handle(e2id, res["end_b"].get<std::string>()));
    set_line_end(*e1, res["end_a"].get<std::string>(), res["ta"]);
    set_line_end(*e2, res["end_b"].get<std::string>(), res["tb"]);
    const std::string lid = gen.next("e");
    json line = {{"id", lid}, {"type", "line"}, {"construction", false},
                 {"p1", {res["ta"][0].get<double>(), res["ta"][1].get<double>()}},
                 {"p2", {res["tb"][0].get<double>(), res["tb"][1].get<double>()}}};
    sk["params"]["entities"].push_back(line);
    const std::string corner_id = gen.next("e");
    sk["params"]["entities"].push_back({{"id", corner_id}, {"type", "point"},
                                          {"construction", true}, {"p", corner}});
    keep_sharp_corner(sk, gen, corner, corner_id,
                      {{{e1id, res["end_a"].get<std::string>()},
                        {e2id, res["end_b"].get<std::string>()}}});
    json& cons = sk["params"]["constraints"];
    cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                    {"refs", {lid + ".p1", line_end_handle(e1id, res["end_a"].get<std::string>())}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                    {"refs", {lid + ".p2", line_end_handle(e2id, res["end_b"].get<std::string>())}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "point_on"}, {"refs", {corner_id, e1id}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "point_on"}, {"refs", {corner_id, e2id}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "distance"},
                    {"refs", {corner_id, lid + ".p1"}}, {"value", distance_dim}});
    cons.push_back({{"id", gen.next("c")}, {"type", "distance"},
                    {"refs", {corner_id, lid + ".p2"}}, {"value", distance2_dim}});
    require_parametric_op_solved(doc, sk, "sketch_chamfer");
    id_map["$" + std::to_string(idx)] = lid;
}

// ---- inline 2D transforms for mirror / pattern / move ----
const std::set<std::string> kMpSupported = {"line", "circle", "arc"};

static std::array<double, 2> reflect_point(const json& ptj, const std::array<double, 2>& A,
                                    const std::array<double, 2>& B) {
    double ax = A[0], ay = A[1], bx = B[0], by = B[1];
    double dx = bx - ax, dy = by - ay, L2 = dx * dx + dy * dy;
    if (L2 < 1e-18)
        throw OpError("mirror_failed", "mirror line is degenerate (zero length)",
                      {{"reason", "degenerate mirror line"}});
    double pxv = ptj[0].get<double>(), pyv = ptj[1].get<double>();
    double px0 = pxv - ax, py0 = pyv - ay;
    double t = (px0 * dx + py0 * dy) / L2;
    double fx = ax + t * dx, fy = ay + t * dy;
    return {2.0 * fx - pxv, 2.0 * fy - pyv};
}
static double reflect_angle_deg(double ang, const std::array<double, 2>& A, const std::array<double, 2>& B) {
    double axis = std::atan2(B[1] - A[1], B[0] - A[0]);
    return (2.0 * axis - ang * kDeg) * kRad;
}
static json mirror_entity(const json& ent, const std::array<double, 2>& A, const std::array<double, 2>& B) {
    std::string t = ent.value("type", std::string());
    if (t == "line") {
        auto p1 = reflect_point(ent["p1"], A, B);
        auto p2 = reflect_point(ent["p2"], A, B);
        return {{"type", "line"}, {"p1", {p1[0], p1[1]}}, {"p2", {p2[0], p2[1]}}};
    }
    if (t == "circle") {
        auto c = reflect_point(ent["center"], A, B);
        return {{"type", "circle"}, {"center", {c[0], c[1]}}, {"radius", ent["radius"].get<double>()}};
    }
    if (t == "arc") {
        double a0 = reflect_angle_deg(ent["start"].get<double>(), A, B);
        double a1 = reflect_angle_deg(ent["end"].get<double>(), A, B);
        auto c = reflect_point(ent["center"], A, B);
        return {{"type", "arc"}, {"center", {c[0], c[1]}}, {"radius", ent["radius"].get<double>()},
                {"start", a1}, {"end", a0}, {"ccw", !ent.value("ccw", true)}};
    }
    throw OpError("unsupported_entity", "mirror/pattern does not support entity type '" + t + "'",
                  {{"reason", "unsupported entity '" + t + "'"}});
}
static json translate_entity(const json& geom, double dx, double dy) {
    json out = geom;
    std::string t = out.value("type", std::string());
    if (t == "line") {
        out["p1"] = {out["p1"][0].get<double>() + dx, out["p1"][1].get<double>() + dy};
        out["p2"] = {out["p2"][0].get<double>() + dx, out["p2"][1].get<double>() + dy};
    } else {
        out["center"] = {out["center"][0].get<double>() + dx, out["center"][1].get<double>() + dy};
    }
    return out;
}
static json rotate_entity(const json& geom, double cx, double cy, double ang_deg) {
    double a = ang_deg * kDeg, ca = std::cos(a), sa = std::sin(a);
    auto rot = [&](const json& p) -> json {
        double x = p[0].get<double>() - cx, y = p[1].get<double>() - cy;
        return json::array({cx + x * ca - y * sa, cy + x * sa + y * ca});
    };
    json out = geom;
    std::string t = out.value("type", std::string());
    if (t == "line") {
        out["p1"] = rot(out["p1"]);
        out["p2"] = rot(out["p2"]);
    } else {
        out["center"] = rot(out["center"]);
        if (t == "arc") {
            out["start"] = out["start"].get<double>() + ang_deg;
            out["end"] = out["end"].get<double>() + ang_deg;
        }
    }
    return out;
}
// Point-handle pairs whose symmetric relation keeps a<->b mirrored, + radius-equal flag.
static std::pair<std::vector<std::pair<std::string, std::string>>, bool>
symmetric_pairs(const std::string& etype, const std::string& a, const std::string& b) {
    if (etype == "line")
        return {{{a + ".p1", b + ".p1"}, {a + ".p2", b + ".p2"}}, false};
    if (etype == "circle")
        return {{{a + ".center", b + ".center"}}, true};
    if (etype == "arc")
        return {{{a + ".center", b + ".center"}, {a + ".start", b + ".start"}, {a + ".end", b + ".end"}}, true};
    return {{}, false};
}

static void op_sketch_mirror_entities(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities") || !op["entities"].is_array() || op["entities"].empty())
        throw OpError("invalid_op", "sketch_mirror_entities requires a non-empty 'entities' id list");
    const std::string line_id = op.value("line", std::string());
    if (line_id.empty())
        throw OpError("invalid_op", "sketch_mirror_entities requires a 'line' (mirror line entity id)");
    json* axis = find_sketch_entity(sk, line_id);
    if (!axis)
        throw OpError("invalid_op", "sketch_mirror_entities: mirror line '" + line_id + "' not found");
    if (axis->value("type", std::string()) != "line")
        throw OpError("unsupported_entity", "sketch_mirror_entities: the mirror line must be a line entity",
                      {{"reason", "mirror line is a '" + axis->value("type", std::string()) + "'"}});
    std::array<double, 2> A = {(*axis)["p1"][0].get<double>(), (*axis)["p1"][1].get<double>()};
    std::array<double, 2> B = {(*axis)["p2"][0].get<double>(), (*axis)["p2"][1].get<double>()};
    std::vector<json> sources;
    for (const json& e_id : op["entities"]) {
        const std::string sid = e_id.get<std::string>();
        if (sid == line_id)
            throw OpError("invalid_op", "sketch_mirror_entities: cannot mirror the mirror line itself");
        json* ent = find_sketch_entity(sk, sid);
        if (!ent)
            throw OpError("invalid_op", "sketch_mirror_entities: entity '" + sid + "' not found");
        if (!kMpSupported.count(ent->value("type", std::string())))
            unsupported_entity(idx, "sketch_mirror_entities", ent->value("type", std::string()));
        sources.push_back(*ent);
    }
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    std::vector<std::string> new_ids;
    for (const json& ent : sources) {
        json geom = mirror_entity(ent, A, B);
        std::string neid = gen.next("e");
        new_ids.push_back(neid);
        ents.push_back(stamp_entity(geom, neid, ent.value("construction", false)));
        auto [pairs, needs_equal] = symmetric_pairs(ent.value("type", std::string()),
                                                    ent.value("id", std::string()), neid);
        for (auto& [ha, hb] : pairs)
            cons.push_back({{"id", gen.next("c")}, {"type", "symmetric"}, {"refs", {ha, hb, line_id}}});
        if (needs_equal)
            cons.push_back({{"id", gen.next("c")}, {"type", "equal"},
                            {"refs", {ent.value("id", std::string()), neid}}});
    }
    id_map["$" + std::to_string(idx)] = new_ids.empty() ? std::string() : new_ids[0];
    for (std::size_t k = 1; k < new_ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = new_ids[k];
}

static void sketch_circular_pattern(json& doc, json& sk, const json& op, std::size_t idx,
                             IdGen& gen, json& id_map, bool rotation = false) {
    if (!op.contains("count") || !op["count"].is_number_integer() || op["count"].get<int>() < 2)
        throw OpError("invalid_op", "sketch_pattern_entities requires an integer count >= 2");
    if (!op.contains("center") || !op["center"].is_array() || op["center"].size() != 2)
        throw OpError("invalid_op", "circular pattern requires center [x,y]");
    const int count = op["count"].get<int>();
    const json center_args{{"cx", op["center"][0]}, {"cy", op["center"][1]}};
    auto [cx, cx_dim] = sketch_op_dimension(doc, center_args, "cx");
    auto [cy, cy_dim] = sketch_op_dimension(doc, center_args, "cy");
    auto [angle, angle_dim] = sketch_op_dimension(doc, op, "angle");
    const bool full = std::abs(std::abs(angle) - 360.0) < 1e-9;
    const bool equal_spacing = op.value("equal_spacing", full);
    const double step = angle / (equal_spacing ? count : 1);
    if (!std::isfinite(cx) || !std::isfinite(cy) || (!rotation && std::abs(step) < 1e-9))
        throw OpError("invalid_op", "circular pattern step must be nonzero");
    for (int i = 1; !rotation && i < count; ++i)
        if (std::abs(std::remainder(step * i, 360.0)) < 1e-9)
            throw OpError("invalid_op", "circular pattern would stack copies; use equal_spacing for a full turn");
    json signed_step_dim = {{"value", step}, {"expr", nullptr}};
    if (angle_dim["expr"].is_string() && !angle_dim["expr"].get<std::string>().empty()) {
        std::string expr = angle_dim["expr"].get<std::string>();
        if (equal_spacing) expr = "(" + expr + ")/" + std::to_string(count);
        signed_step_dim["expr"] = expr;
    }
    std::vector<json> sources;
    for (const json& eid : op["entities"]) {
        json* ent = find_sketch_entity(sk, eid.get<std::string>());
        if (!ent) throw OpError("invalid_op", "circular pattern source not found");
        if (!kMpSupported.count(ent->value("type", std::string())))
            unsupported_entity(idx, "sketch_pattern_entities", ent->value("type", std::string()));
        if (!rotation && ent->value("type", std::string()) == "circle" &&
            std::hypot((*ent)["center"][0].get<double>() - cx,
                       (*ent)["center"][1].get<double>() - cy) < 1e-9)
            throw OpError("invalid_op", "circular pattern would stack a circle centered on the pattern center");
        if (!rotation && ent->value("type", std::string()) == "line") {
            const json& a = (*ent)["p1"];
            const json& b = (*ent)["p2"];
            if (std::hypot((a[0].get<double>() + b[0].get<double>()) * 0.5 - cx,
                           (a[1].get<double>() + b[1].get<double>()) * 0.5 - cy) < 1e-9)
                for (int i = 1; i < count; ++i)
                    if (std::abs(std::remainder(step * i, 180.0)) < 1e-9)
                        throw OpError("invalid_op", "circular pattern would stack a centered line");
        }
        sources.push_back(*ent);
    }
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    auto relation = [&](const char* type, json refs) {
        cons.push_back({{"id", gen.next("c")}, {"type", type}, {"refs", std::move(refs)}});
    };
    const std::string center = gen.next("e");
    ents.push_back({{"id", center}, {"type", "point"}, {"p", {cx, cy}}, {"construction", true}});
    if (cx_dim["expr"].is_null() && cy_dim["expr"].is_null()) {
        relation("fix", {center});
    } else {
        auto center_dim = [&](char axis, double value, json dim) {
            if (value == 0.0 && dim["expr"].is_null()) {
                relation(axis == 'h' ? "vertical" : "horizontal", {"origin", center});
            } else {
                dim["value"] = std::abs(value);
                if (value < 0 && dim["expr"].is_string())
                    dim["expr"] = "-(" + dim["expr"].get<std::string>() + ")";
                cons.push_back({{"id", gen.next("c")}, {"type", "distance"},
                                {"refs", {"origin", center}}, {"axis", std::string(1, axis)},
                                {"value", dim}});
            }
        };
        center_dim('h', cx, cx_dim);
        center_dim('v', cy, cy_dim);
    }
    auto handles_for = [](const std::string& type) {
        if (type == "line") return std::vector<std::string>{".p1", ".p2"};
        if (type == "circle") return std::vector<std::string>{".center"};
        return std::vector<std::string>{".center", ".start", ".end"};
    };
    std::vector<std::string> previous;
    for (const json& source : sources) previous.push_back(source["id"].get<std::string>());
    std::vector<std::string> new_ids;
    std::string angle_master;
    for (int i = 1; i < count; ++i) {
        for (std::size_t j = 0; j < sources.size(); ++j) {
            const json& source = sources[j];
            const std::string type = source["type"].get<std::string>();
            const json placed = rotate_entity(geom_view(source), cx, cy, step * i);
            const std::string copy = gen.next("e");
            new_ids.push_back(copy);
            ents.push_back(stamp_entity(placed, copy, source.value("construction", false)));
            for (const std::string& handle : handles_for(type)) {
                const std::string cid = gen.next("c");
                json rotation_constraint{{"id", cid}, {"type", "rotate_point"},
                                         {"refs", {previous[j] + handle, copy + handle, center}},
                                         {"value", signed_step_dim}};
                if (angle_master.empty()) angle_master = cid;
                else rotation_constraint["angle_ref"] = angle_master;
                cons.push_back(std::move(rotation_constraint));
            }
            if (type == "circle") relation("equal", {previous[j], copy});
            previous[j] = copy;
        }
    }
    if (!rotation) require_parametric_op_solved(doc, sk, "sketch_pattern_entities");
    id_map["$" + std::to_string(idx)] = new_ids[0];
    for (std::size_t i = 1; i < new_ids.size(); ++i)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(i)] = new_ids[i];
}

static void op_sketch_pattern_entities(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities") || !op["entities"].is_array() || op["entities"].empty())
        throw OpError("invalid_op", "sketch_pattern_entities requires a non-empty 'entities' id list");
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("pattern_failed", "sketch_pattern_entities: existing sketch does not solve");
    const std::string mode = op.value("mode", std::string());
    if (mode == "circular") {
        sketch_circular_pattern(doc, sk, op, idx, gen, id_map);
        return;
    }
    if (mode != "linear")
        throw OpError("invalid_op", "sketch_pattern_entities requires mode 'linear' or 'circular'");
    if (!op.contains("count") || !op["count"].is_number_integer() || op["count"].get<int>() < 2)
        throw OpError("invalid_op", "sketch_pattern_entities requires an integer 'count' >= 2");
    if (!op.contains("dir") || !op["dir"].is_array() || op["dir"].size() != 2 ||
        !op["dir"][0].is_number() || !op["dir"][1].is_number())
        throw OpError("invalid_op", "sketch_pattern_entities requires 'dir': [dx, dy]");
    auto [spacing, spacing_dim] = sketch_op_dimension(doc, op, "spacing");
    if (spacing <= 0) throw OpError("invalid_op", "sketch_pattern_entities requires positive spacing");
    double nx = op["dir"][0].get<double>(), ny = op["dir"][1].get<double>();
    const double len = std::hypot(nx, ny);
    if (!std::isfinite(len) || len < 1e-12)
        throw OpError("invalid_op", "sketch_pattern_entities requires a finite nonzero direction");
    nx /= len; ny /= len;
    std::vector<json> sources;
    for (const json& eid : op["entities"]) {
        json* ent = find_sketch_entity(sk, eid.get<std::string>());
        if (!ent) throw OpError("invalid_op", "sketch_pattern_entities: source not found");
        const std::string type = ent->value("type", std::string());
        if (!kMpSupported.count(type))
            unsupported_entity(idx, "sketch_pattern_entities", type);
        sources.push_back(*ent);
    }
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    const std::string direction = gen.next("e");
    ents.push_back({{"id", direction}, {"type", "line"}, {"construction", true},
                    {"p1", {0.0, 0.0}}, {"p2", {nx, ny}}});
    cons.push_back({{"id", gen.next("c")}, {"type", "fix"}, {"refs", {direction}}});
    std::vector<std::string> previous, new_ids;
    std::string spacing_link;
    for (const json& source : sources) previous.push_back(source["id"].get<std::string>());
    for (int step = 1; step < op["count"].get<int>(); ++step) {
        for (std::size_t j = 0; j < sources.size(); ++j) {
            const json& source = sources[j];
            const std::string type = source["type"].get<std::string>();
            json placed = translate_entity(geom_view(source), nx * spacing * step, ny * spacing * step);
            const std::string copy = gen.next("e");
            new_ids.push_back(copy);
            ents.push_back(stamp_entity(placed, copy, source.value("construction", false)));
            const std::vector<std::string> handles = type == "line" ? std::vector<std::string>{".p1", ".p2"} :
                type == "circle" ? std::vector<std::string>{".center"} :
                                   std::vector<std::string>{".center", ".start", ".end"};
            for (const std::string& suffix : handles) {
                json p;
                if (suffix == ".start" || suffix == ".end") {
                    const double a = source[suffix == ".start" ? "start" : "end"].get<double>() * M_PI / 180.0;
                    const double r = source["radius"].get<double>();
                    p = json::array({source["center"][0].get<double>() + r * std::cos(a),
                                     source["center"][1].get<double>() + r * std::sin(a)});
                } else {
                    const char* key = suffix == ".center" ? "center" : suffix == ".p1" ? "p1" : "p2";
                    p = source[key];
                }
                p[0] = p[0].get<double>() + nx * spacing * (step - 1);
                p[1] = p[1].get<double>() + ny * spacing * (step - 1);
                json q = p;
                q[0] = q[0].get<double>() + nx * spacing;
                q[1] = q[1].get<double>() + ny * spacing;
                const std::string link = gen.next("e");
                ents.push_back({{"id", link}, {"type", "line"}, {"construction", true},
                                {"p1", p}, {"p2", q}});
                cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                                {"refs", {previous[j] + suffix, link + ".p1"}}});
                cons.push_back({{"id", gen.next("c")}, {"type", "coincident"},
                                {"refs", {copy + suffix, link + ".p2"}}});
                cons.push_back({{"id", gen.next("c")}, {"type", "parallel"}, {"refs", {direction, link}}});
                if (spacing_link.empty()) {
                    spacing_link = link;
                    cons.push_back({{"id", gen.next("c")}, {"type", "distance"}, {"refs", {link}},
                                    {"value", spacing_dim}});
                } else {
                    cons.push_back({{"id", gen.next("c")}, {"type", "equal"}, {"refs", {spacing_link, link}}});
                }
            }
            if (type == "circle")
                cons.push_back({{"id", gen.next("c")}, {"type", "equal"}, {"refs", {previous[j], copy}}});
            previous[j] = copy;
        }
    }
    require_parametric_op_solved(doc, sk, "sketch_pattern_entities");
    id_map["$" + std::to_string(idx)] = new_ids[0];
    for (std::size_t k = 1; k < new_ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = new_ids[k];
}

// Keep a snapshot's placement and orientation, but leave its size free so
// authored length/radius dimensions on the transformed entity remain editable.
static void anchor_transform_reference(json& entities, json& constraints, IdGen& gen,
                                const json& source, const std::string& reference,
                                bool pin_position = true) {
    const std::string type = source.value("type", std::string());
    if (pin_position)
        constraints.push_back({{"id", gen.next("c")}, {"type", "fix"},
                               {"refs", {reference + (type == "line" ? ".p1" : ".center")}}});
    auto fixed_direction = [&](const json& a, const json& b) {
        const std::string id = gen.next("e");
        entities.push_back({{"id", id}, {"type", "line"}, {"construction", true},
                            {"p1", a}, {"p2", b}});
        constraints.push_back({{"id", gen.next("c")}, {"type", "fix"}, {"refs", {id}}});
        return id;
    };
    if (type == "line") {
        const std::string direction = fixed_direction(source["p1"], source["p2"]);
        constraints.push_back({{"id", gen.next("c")}, {"type", "parallel"},
                               {"refs", {reference, direction}}});
    } else if (type == "arc") {
        const json center = source["center"];
        const double cx = center[0].get<double>(), cy = center[1].get<double>();
        const double r = source["radius"].get<double>();
        for (const char* end : {"start", "end"}) {
            const double angle = source[end].get<double>() * M_PI / 180.0;
            const json point = json::array({cx + r * std::cos(angle), cy + r * std::sin(angle)});
            const std::string direction = fixed_direction(center, point);
            constraints.push_back({{"id", gen.next("c")}, {"type", "point_on"},
                                   {"refs", {reference + "." + end, direction}}});
        }
    }
}

static void op_sketch_move(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities") || !op["entities"].is_array() || op["entities"].empty())
        throw OpError("invalid_op", "sketch_move requires a non-empty 'entities' id list");
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("move_failed", "sketch_move: existing sketch does not solve");
    auto [dx, dx_dim] = sketch_op_dimension(doc, op, "dx");
    auto [dy, dy_dim] = sketch_op_dimension(doc, op, "dy");
    bool copy_flag = false;
    if (op.contains("copy")) {
        if (!op["copy"].is_boolean()) throw OpError("invalid_op", "sketch_move 'copy' must be a bool");
        copy_flag = op["copy"].get<bool>();
    }
    std::vector<std::string> source_ids;
    for (const json& e_id : op["entities"]) {
        json* ent = find_sketch_entity(sk, e_id.get<std::string>());
        if (!ent)
            throw OpError("invalid_op", "sketch_move: entity '" + e_id.get<std::string>() + "' not found");
        if (!kMpSupported.count(ent->value("type", std::string())))
            unsupported_entity(idx, "sketch_move", ent->value("type", std::string()));
        source_ids.push_back(e_id.get<std::string>());
    }
    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    std::vector<std::string> results;
    std::pair<std::string, std::string> horizontal_master, vertical_master;
    auto offset_relation = [&](const std::string& a, const std::string& b, char axis, const json& dim) {
        auto& master = axis == 'h' ? horizontal_master : vertical_master;
        if (master.first.empty()) {
            master = {a, b};
            cons.push_back({{"id", gen.next("c")}, {"type", "signed_distance"},
                            {"refs", {a, b}}, {"axis", std::string(1, axis)}, {"value", dim}});
        } else {
            cons.push_back({{"id", gen.next("c")}, {"type", "equal_offset"},
                            {"refs", {a, b, master.first, master.second}}, {"axis", std::string(1, axis)}});
        }
    };
    for (const std::string& sid : source_ids) {
        const json original = *find_sketch_entity(sk, sid);
        const std::string type = original["type"].get<std::string>();
        const json moved = translate_entity(geom_view(original), dx, dy);
        std::string anchor = sid, target = sid;
        if (copy_flag) {
            target = gen.next("e");
            ents.push_back(stamp_entity(moved, target, original.value("construction", false)));
        } else {
            anchor = gen.next("e");
            ents.push_back(stamp_entity(geom_view(original), anchor, true));
            anchor_transform_reference(ents, cons, gen, original, anchor);
            json* ent = find_sketch_entity(sk, sid);
            for (auto it = moved.begin(); it != moved.end(); ++it) (*ent)[it.key()] = it.value();
        }
        const auto handles = type == "line" ? std::vector<std::string>{".p1", ".p2"} :
                             type == "circle" ? std::vector<std::string>{".center"} :
                             std::vector<std::string>{".center", ".start", ".end"};
        for (const std::string& h : handles) {
            offset_relation(anchor + h, target + h, 'h', dx_dim);
            offset_relation(anchor + h, target + h, 'v', dy_dim);
        }
        if (type == "circle")
            cons.push_back({{"id", gen.next("c")}, {"type", "equal"}, {"refs", {anchor, target}}});
        results.push_back(target);
    }
    require_parametric_op_solved(doc, sk, "sketch_move");
    id_map["$" + std::to_string(idx)] = results[0];
    for (std::size_t k = 1; k < results.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = results[k];
}

// Entity id owning a constraint ref token ("e3" -> "e3", "e3.p1" -> "e3").
static std::string ref_entity_id(const std::string& ref) {
    auto dot = ref.find('.');
    return dot == std::string::npos ? ref : ref.substr(0, dot);
}

// Rotate a selection about (cx, cy). Whole-selection axis locks are converted
// to relative orientation, allowing later edits to the driving angle. Relations
// straddling the selection remain for the solver to reconcile.
static void op_sketch_rotate(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities") || !op["entities"].is_array() || op["entities"].empty())
        throw OpError("invalid_op", "sketch_rotate requires a non-empty 'entities' id list");
    if (!chudware::sketch::adopt_solved_coordinates(sk["params"], env_from_doc(doc)))
        throw OpError("rotate_failed", "sketch_rotate: existing sketch does not solve");
    auto [cx, cx_dim] = sketch_op_dimension(doc, op, "cx");
    auto [cy, cy_dim] = sketch_op_dimension(doc, op, "cy");
    auto [angle, angle_dim] = sketch_op_dimension(doc, op, "angle");
    bool copy_flag = false;
    if (op.contains("copy")) {
        if (!op["copy"].is_boolean()) throw OpError("invalid_op", "sketch_rotate 'copy' must be a bool");
        copy_flag = op["copy"].get<bool>();
    }
    std::vector<std::string> source_ids;
    for (const json& e_id : op["entities"]) {
        json* ent = find_sketch_entity(sk, e_id.get<std::string>());
        if (!ent)
            throw OpError("invalid_op", "sketch_rotate: entity '" + e_id.get<std::string>() + "' not found");
        if (!kMpSupported.count(ent->value("type", std::string())))
            unsupported_entity(idx, "sketch_rotate", ent->value("type", std::string()));
        source_ids.push_back(e_id.get<std::string>());
    }

    json& ents = sk["params"]["entities"];
    json& cons = sk["params"]["constraints"];
    json inputs = json::array();
    const std::set<std::string> moved(source_ids.begin(), source_ids.end());
    bool externally_anchored = false;
    if (!copy_flag) {
        for (const json& c : cons) {
            if (!c.contains("refs") || !c["refs"].is_array()) continue;
            bool inside = false, outside = false;
            for (const json& r : c["refs"]) {
                if (!r.is_string()) continue;
                if (moved.count(ref_entity_id(r.get<std::string>()))) inside = true;
                else outside = true;
            }
            externally_anchored |= inside && outside;
        }
    }
    if (copy_flag) {
        for (const std::string& sid : source_ids) inputs.push_back(sid);
    } else {
        std::string first_handle;
        json first_point;
        for (const std::string& sid : source_ids) {
            const json source = *find_sketch_entity(sk, sid);
            const std::string ghost = gen.next("e");
            ents.push_back(stamp_entity(geom_view(source), ghost, true));
            anchor_transform_reference(ents, cons, gen, source, ghost, !externally_anchored);
            if (externally_anchored) {
                const bool line = source.value("type", std::string()) == "line";
                const std::string handle = ghost + (line ? ".p1" : ".center");
                const json point = source[line ? "p1" : "center"];
                if (first_handle.empty()) {
                    first_handle = handle;
                    first_point = point;
                } else {
                    for (int axis = 0; axis < 2; ++axis)
                        cons.push_back({{"id", gen.next("c")}, {"type", "signed_distance"},
                                        {"refs", {first_handle, handle}},
                                        {"axis", axis == 0 ? "h" : "v"},
                                        {"value", {{"value", point[axis].get<double>() -
                                                            first_point[axis].get<double>()},
                                                   {"expr", nullptr}}}});
                }
            }
            inputs.push_back(ghost);
        }
    }
    json pattern{{"entities", inputs}, {"count", 2}, {"center", {cx_dim, cy_dim}},
                 {"angle", angle_dim}, {"equal_spacing", false}};
    const std::size_t first_new_constraint = cons.size();
    sketch_circular_pattern(doc, sk, pattern, idx, gen, id_map, true);
    if (copy_flag) {
        require_parametric_op_solved(doc, sk, "sketch_rotate");
        return;
    }
    for (std::size_t i = 0; i < source_ids.size(); ++i) {
        const std::string key = "$" + std::to_string(idx) + (i ? "#" + std::to_string(i) : "");
        const std::string copy = id_map[key].get<std::string>();
        const json placed = geom_view(*find_sketch_entity(sk, copy));
        json* target = find_sketch_entity(sk, source_ids[i]);
        for (auto it = placed.begin(); it != placed.end(); ++it) (*target)[it.key()] = it.value();
        for (std::size_t j = first_new_constraint; j < cons.size(); ++j) {
            if (!cons[j].contains("refs")) continue;
            for (json& ref : cons[j]["refs"]) {
                if (!ref.is_string()) continue;
                const std::string text = ref.get<std::string>();
                if (text == copy || text.rfind(copy + ".", 0) == 0)
                    ref = source_ids[i] + text.substr(copy.size());
            }
        }
        for (auto it = ents.begin(); it != ents.end(); ++it)
            if (it->value("id", std::string()) == copy) { ents.erase(it); break; }
        id_map[key] = source_ids[i];
    }

    // The transform links drive orientation. Preserve axis-aligned relations as
    // reference annotations, so editing the rotation angle remains possible.
    const double quarter_turns = angle / 90.0;
    const bool axis_aligned = std::abs(quarter_turns - std::round(quarter_turns)) < 1e-9;
    const bool swap_axes = std::abs(std::remainder(std::round(quarter_turns), 2.0)) > 0.5;
    json kept = json::array();
    for (json& c : cons) {
        const std::string ctype = c.value("type", std::string());
        const bool hv = ctype == "horizontal" || ctype == "vertical";
        bool wholly_inside = hv && c.contains("refs") && c["refs"].is_array() && !c["refs"].empty();
        if (wholly_inside)
            for (const auto& r : c["refs"])
                if (!r.is_string() || !moved.count(ref_entity_id(r.get<std::string>()))) {
                    wholly_inside = false;
                    break;
                }
        if (hv && wholly_inside) {
            if (!axis_aligned) continue;
            if (swap_axes) c["type"] = ctype == "horizontal" ? "vertical" : "horizontal";
            c["driven"] = true;
        }
        kept.push_back(c);
    }
    cons = std::move(kept);
    require_parametric_op_solved(doc, sk, "sketch_rotate");
    id_map["$" + std::to_string(idx)] = source_ids.empty() ? std::string() : source_ids[0];
}

bool apply_sketch_op(const std::string& k, json& doc, const json& op, std::size_t idx,
                     IdGen& gen, json& id_map, json* op_reports) {
    if (k == "sketch_add_entity")               op_sketch_add_entity(doc, op, idx, gen, id_map);
    else if (k == "sketch_add_constraint")      op_sketch_add_constraint(doc, op, idx, gen, id_map);
    else if (k == "sketch_edit_entity")         op_sketch_edit_entity(doc, op, id_map);
    else if (k == "sketch_delete_entity" || k == "sketch_delete_constraint") {
        const auto sketch_id = require_sketch_feature(doc, op, id_map).value("id", std::string());
        json dropped = k == "sketch_delete_entity"
            ? op_sketch_delete_entity(doc, op, id_map)
            : op_sketch_delete_constraint(doc, op, id_map);
        if (op_reports)
            op_reports->push_back({{"index", idx}, {"op", k}, {"sketch", sketch_id},
                                   {"id", op.value("id", json())}, {"dropped_constraints", dropped}});
    }
    else if (k == "sketch_set_dim")             op_sketch_set_dim(doc, op, id_map);
    else if (k == "sketch_toggle_construction") op_sketch_toggle_construction(doc, op, id_map);
    else if (k == "sketch_convert")             op_sketch_convert(doc, op, idx, gen, id_map);
    else if (k == "sketch_fully_define")        op_sketch_fully_define(doc, op, idx, gen, id_map, op_reports);
    else if (k == "sketch_break_external_ref")  op_sketch_break_external_ref(doc, op, id_map);
    else if (k == "sketch_trim")                op_sketch_trim(doc, op, idx, gen, id_map);
    else if (k == "sketch_extend")              op_sketch_extend(doc, op, idx, gen, id_map);
    else if (k == "sketch_offset")              op_sketch_offset(doc, op, idx, gen, id_map);
    else if (k == "sketch_fillet")              op_sketch_fillet(doc, op, idx, gen, id_map, op_reports);
    else if (k == "sketch_chamfer")             op_sketch_chamfer(doc, op, idx, gen, id_map);
    else if (k == "sketch_mirror_entities")     op_sketch_mirror_entities(doc, op, idx, gen, id_map);
    else if (k == "sketch_pattern_entities")    op_sketch_pattern_entities(doc, op, idx, gen, id_map);
    else if (k == "sketch_move")                op_sketch_move(doc, op, idx, gen, id_map);
    else if (k == "sketch_rotate")              op_sketch_rotate(doc, op, idx, gen, id_map);
    else return false;
    return true;
}

}  // namespace session_detail

}  // namespace chudware::doc
