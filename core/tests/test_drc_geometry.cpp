// Focused geometry tests for PCB DRC: arc copper, filled zones, pad outlines, net-class rules
// and keepouts.
// Pure JSON, OCCT-free; links chudware_ecad only.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "ecad/drc.h"
#include "ecad/dfm.h"
#include "ecad/kicad.h"
#include "ecad/ops.h"
#include "ecad/schema.h"
#include "ecad/session.h"
#include "ecad/zonefill.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

using nlohmann::json;
using namespace chudware::ecad;

namespace {

const double kTwentyDegrees = std::acos(-1.0) / 9.0;

json board() {
    json b = schema::new_board("DRC geometry");
    b["nets"] = json::array({json{{"name", "A"}, {"class", "default"}},
                              json{{"name", "B"}, {"class", "default"}},
                              json{{"name", "GND"}, {"class", "default"}},
                              json{{"name", "VCC"}, {"class", "default"}}});
    return b;
}

json pad(const std::string& id, const std::string& net, double x, double y,
         double size = 0.4) {
    return json{{"id", id},
                {"net", net},
                {"type", "smd"},
                {"shape", "circle"},
                {"pos", json::array({x, y})},
                {"size", json::array({size, size})},
                {"layers", json::array({"F.Cu"})},
                {"angle", 0.0}};
}

void add_pad(json& b, const json& p, const std::string& footprint_id = "fp1") {
    b["footprints"].push_back(json{{"id", footprint_id},
                                    {"pos", json::array({0.0, 0.0})},
                                    {"angle", 0.0},
                                    {"side", "top"},
                                    {"pads", json::array({p})}});
}

json quarter_arc(const std::string& id, const std::string& net, double radius,
                 double width = 0.4) {
    return json{{"id", id},
                {"net", net},
                {"layer", "F.Cu"},
                {"width", width},
                {"kind", "arc"},
                {"p1", json::array({radius, 0.0})},
                {"p2", json::array({0.0, radius})},
                {"center", json::array({0.0, 0.0})},
                {"a0", 0.0},
                {"a1", 90.0}};
}

json zone(const std::string& id, const std::string& net, double x0, double y0,
          double x1, double y1) {
    json poly = json::array({json::array({x0, y0}), json::array({x1, y0}),
                             json::array({x1, y1}), json::array({x0, y1})});
    return json{{"id", id},
                {"net", net},
                {"layer", "F.Cu"},
                {"fill", "solid"},
                {"clearance", 0.2},
                {"polygon", poly},
                {"filled_polys", json::array({poly})}};
}

bool has_rule(const json& violations, const std::string& rule) {
    for (const auto& v : violations)
        if (v.value("rule", std::string()) == rule) return true;
    return false;
}


// Sample the returned copper, including keyholed voids, rather than inspecting
// broad-phase ranges. Test samples sit at cell centres, never on traced edges.
bool filled_at(const json& polys, double x, double y) {
    for (const auto& poly : polys) {
        bool inside = false;
        for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
            const double xi = poly[i][0].get<double>(), yi = poly[i][1].get<double>();
            const double xj = poly[j][0].get<double>(), yj = poly[j][1].get<double>();
            if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi)
                inside = !inside;
        }
        if (inside) return true;
    }
    return false;
}

void check_fill_cells(const json& polys, const std::vector<std::string>& expected) {
    for (size_t r = 0; r < expected.size(); ++r)
        for (size_t c = 0; c < expected[r].size(); ++c) {
            CAPTURE(r);
            CAPTURE(c);
            CHECK(filled_at(polys, -3.5 + c, -3.5 + r) == (expected[r][c] == '#'));
        }
}
}  // namespace

// A part with a 3.4 x 2 mm courtyard, turned by `angle`.
json courtyard_part(const std::string& id, const std::string& ref, double x, double y,
                    double angle) {
    const double c[4][2] = {{-1.7, -1.0}, {1.7, -1.0}, {1.7, 1.0}, {-1.7, 1.0}};
    json graphics = json::array();
    for (int i = 0; i < 4; ++i)
        graphics.push_back(json{{"type", "line"},
                                {"layer", "F.CrtYd"},
                                {"width", 0.05},
                                {"p1", json::array({c[i][0], c[i][1]})},
                                {"p2", json::array({c[(i + 1) % 4][0], c[(i + 1) % 4][1]})}});
    return json{{"id", id},
                {"ref", ref},
                {"pos", json::array({x, y})},
                {"angle", angle},
                {"side", "top"},
                {"pads", json::array({pad(id + "p", "A", -1.0, 0.0, 0.6)})},
                {"graphics", graphics}};
}

bool warns(const json& warnings, const std::string& text) {
    for (const auto& w : warnings)
        if (w.is_string() && w.get<std::string>().find(text) != std::string::npos) return true;
    return false;
}

TEST_CASE("DRC flags two parts placed on each other, turned ones included") {
    json b = board();
    b["footprints"].push_back(courtyard_part("fp1", "C1", 0.0, 0.0, 0.0));
    // turned a quarter, its courtyard reaches 1.0 mm left of its centre: into C1's
    b["footprints"].push_back(courtyard_part("fp2", "C2", 2.5, 0.0, 90.0));
    b["footprints"].push_back(courtyard_part("fp3", "C3", 10.0, 0.0, 0.0));
    int overlaps = 0;
    for (const auto& x : run_drc(b))
        if (x["rule"] == "courtyard_overlap") {
            ++overlaps;
            CHECK(x["severity"].get<std::string>() == "error");
            CHECK(x["message"].get<std::string>().find("C1 and C2") != std::string::npos);
        }
    CHECK(overlaps == 1);
}

TEST_CASE("a footprint edit that lands a part on another warns, naming both") {
    json b = board();
    b["footprints"].push_back(courtyard_part("fp1", "C1", 0.0, 0.0, 0.0));
    b["footprints"].push_back(courtyard_part("fp3", "C3", 10.0, 0.0, 0.0));
    const json moved = apply_ops(b, json::array({json{{"op", "pcb_edit_footprint"},
                                                      {"id", "fp3"},
                                                      {"pos", json::array({1.0, 0.5})}}}));
    CHECK(warns(moved["warnings"], "C3 now overlaps C1"));
    // moving it clear again, or editing something else, says nothing about overlaps
    const json clear = apply_ops(moved["doc"], json::array({json{{"op", "pcb_edit_footprint"},
                                                                 {"id", "fp3"},
                                                                 {"pos", json::array({20.0, 0.0})}}}));
    CHECK_FALSE(warns(clear["warnings"], "overlaps"));
    const json renamed = apply_ops(moved["doc"], json::array({json{{"op", "pcb_edit_footprint"},
                                                                   {"id", "fp1"},
                                                                   {"value", "10u"}}}));
    CHECK_FALSE(warns(renamed["warnings"], "overlaps"));
}

TEST_CASE("footprint-local pad ids and via ids do not collapse disconnected terminals") {
    json b = board();
    add_pad(b, pad("p1", "GND", 0.0, 0.0), "fp1");
    add_pad(b, pad("p1", "GND", 10.0, 0.0), "fp2");
    const json air = ratsnest(b);
    REQUIRE(air.size() == 1);
    CHECK(air[0]["p1"] == json::array({0.0, 0.0}));
    CHECK(air[0]["p2"] == json::array({10.0, 0.0}));
    CHECK(has_rule(run_drc(b), "unrouted"));

    // A via named like a pad must not electrically join that pad by identity.
    b["vias"].push_back(json{{"id", "p1"}, {"net", "GND"},
                              {"at", json::array({20.0, 0.0})}});
    CHECK(ratsnest(b).size() == 2);
}

TEST_CASE("malformed pad positions fail validation and geometry refuses them safely") {
    json b = board();
    json missing = pad("p1", "GND", 0.0, 0.0);
    missing.erase("pos");
    add_pad(b, missing);
    const auto errors = schema::validate_board(b);
    REQUIRE(std::find(errors.begin(), errors.end(),
                      "footprints[0].pads[0].pos: must be [x,y]") != errors.end());
    CHECK_THROWS_WITH(schema::pad_world(b["footprints"][0], missing),
                      "pad.pos: must be [x,y]");

    const json symbol = {{"pos", json::array({0.0, 0.0})}};
    CHECK_THROWS_WITH(schema::pin_world(symbol, json::object()),
                      "pin.pos: must be [x,y]");
    missing["pos"] = json::array({0.0});
    CHECK_THROWS_WITH(schema::pad_world(b["footprints"][0], missing),
                      "pad.pos: must be [x,y]");

    const json created = ecad_new("pcb", "Bad pad");
    b["id"] = created["doc_id"];
    try {
        ecad_swap_doc(created["doc_id"].get<std::string>(), b, 0, json::array());
        FAIL("invalid pad accepted");
    } catch (const OpError& error) {
        CHECK(error.code == "invalid_op");
        CHECK(std::string(error.what()).find("pads[0].pos") != std::string::npos);
    }
    ecad_close(created["doc_id"].get<std::string>());
}


TEST_CASE("final zone fill survives response compilation and session state") {
    const json created = ecad_new("pcb", "Fine fill");
    const std::string id = created["doc_id"].get<std::string>();
    json b = ecad_session_doc(id);
    b["zones"].push_back(json{{"id", "z1"}, {"net", "GND"}, {"layer", "F.Cu"},
                                {"polygon", json::array({json::array({0.0, 0.0}),
                                                          json::array({3.0, 0.0}),
                                                          json::array({3.0, 3.0})})},
                                {"filled_polys", json::array()}});
    const json expected = fill_zones(b, 0.1)["zones"][0]["filled_polys"];
    const json coarse = fill_zones(b, 0.25)["zones"][0]["filled_polys"];
    REQUIRE(!expected.empty());
    REQUIRE(expected != coarse);
    const json placed = ecad_swap_doc(id, b, created["revision"].get<long>(), json::array());
    const json filled = ecad_fill_zones(id, nullptr, placed["revision"].get<long>());
    CHECK(filled["tree"]["zones"][0]["filled_polys"] == expected);
    CHECK(ecad_session_doc(id)["zones"][0]["filled_polys"] == expected);
    CHECK(!filled.contains("warnings"));

    b["outline"] = json{{"closed", true}, {"shapes", json::array({json{
        {"type", "circle"}, {"center", json::array({50.0, 50.0})}, {"radius", 5.0}}})}};
    const json moved = ecad_swap_doc(id, b, filled["revision"].get<long>(), json::array());
    const json none = ecad_fill_zones(id, nullptr, moved["revision"].get<long>());
    CHECK(none["fill_summary"]["zones_filled"] == 0);
    REQUIRE(none["warnings"].size() == 1);
    CHECK(none["warnings"][0].get<std::string>().find("has no copper") != std::string::npos);
    ecad_close(id);
}

TEST_CASE("a pour keeps its clearance to circles boxes and segments and no more than it must") {
    json b = board();
    b["rules"]["clearance"] = 0.5;
    b["net_classes"]["default"]["clearance"] = 0.5;
    const json z = zone("z1", "GND", -4.0, -4.0, 4.0, 4.0);

    SUBCASE("circle") { add_pad(b, pad("p1", "VCC", -0.5, -0.5, 1.0)); }
    SUBCASE("box with unequal half extents") {
        json p = pad("p1", "VCC", -0.5, -0.5);
        p["shape"] = "rect";
        p["size"] = json::array({1.0, 3.0});
        add_pad(b, p);
    }
    SUBCASE("diagonal track") {
        b["tracks"].push_back(json{{"id", "t1"}, {"net", "VCC"}, {"layer", "F.Cu"},
                                   {"kind", "segment"}, {"width", 0.5},
                                   {"p1", json::array({-2.5, -1.5})},
                                   {"p2", json::array({0.5, 1.5})}});
    }
    SUBCASE("pad outside the zone that still reaches into it") {
        add_pad(b, pad("p1", "VCC", -4.5, -0.5, 1.5));
    }
    SUBCASE("track of no length") {
        b["tracks"].push_back(json{{"id", "t1"}, {"net", "VCC"}, {"layer", "F.Cu"},
                                   {"kind", "segment"}, {"width", 1.0},
                                   {"p1", json::array({-0.5, -0.5})},
                                   {"p2", json::array({-0.5, -0.5})}});
    }
    for (const double res : {0.1, 0.25}) {
        CAPTURE(res);
        json poured = b;
        poured["zones"].push_back(z);
        poured["zones"][0]["filled_polys"] = fill_zone(b, z, res);
        REQUIRE(!poured["zones"][0]["filled_polys"].empty());
        CHECK(!has_rule(run_drc(poured), "zone_clearance"));
        // Asking for one more cell of room must fail, or the pour gave away copper.
        poured["rules"]["clearance"] = 0.5 + 2.0 * res;
        poured["net_classes"]["default"]["clearance"] = 0.5 + 2.0 * res;
        CHECK(has_rule(run_drc(poured), "zone_clearance"));
    }
}

TEST_CASE("filling many pours goes through the board's copper once") {
    json b = board();
    for (int i = 0; i < 1500; ++i) {
        const std::string n = std::to_string(i);
        b["nets"].push_back(json{{"name", "N" + n}, {"class", "default"}});
        add_pad(b, pad("p" + n, "N" + n, 2.0 * (i % 50), 2.0 * (i / 50)), "fp" + n);
    }
    auto seconds = [&](int pours) {
        json poured = b;
        for (int i = 0; i < pours; ++i)
            poured["zones"].push_back(zone("z" + std::to_string(i), "GND", 3.0 * i, 0.0, 3.0 * i + 2.0, 2.0));
        double best = std::numeric_limits<double>::infinity();
        for (int i = 0; i < 3; ++i) {
            const std::clock_t start = std::clock();
            const json filled = fill_zones(poured, 0.25);
            best = std::min(best, double(std::clock() - start) / CLOCKS_PER_SEC);
            for (const json& z : filled["zones"]) REQUIRE(!z["filled_polys"].empty());
        }
        return best;
    };
    // Each pour used to read every pad and look its net up again, so 30 took 25 times as long.
    CHECK(seconds(30) < 6.0 * seconds(1));
}

TEST_CASE("pour_islands counts the pads in a pour or within reach of its edge") {
    std::mt19937 random(7);
    std::uniform_real_distribution<double> at(-3.0, 13.0);
    for (int k = 0; k < 40; ++k) {
        json ring = json::array();
        for (int i = 0; i < 12; ++i) ring.push_back(json::array({at(random), at(random)}));
        json b = board();
        b["zones"].push_back(zone("z1", "GND", 0.0, 0.0, 10.0, 10.0));
        b["zones"][0]["filled_polys"] = json::array({ring});
        int expected = 0;
        for (int i = 0; i < 40; ++i) {
            const double x = at(random), y = at(random);
            add_pad(b, pad("p" + std::to_string(i), "GND", x, y), "fp" + std::to_string(i));
            bool inside = false, close = false;
            for (size_t e = 0; e < ring.size(); ++e) {
                const double ax = ring[e][0], ay = ring[e][1];
                const double bx = ring[(e + 1) % 12][0], by = ring[(e + 1) % 12][1];
                if ((ay > y) != (by > y) && x < (bx - ax) * (y - ay) / (by - ay) + ax) inside = !inside;
                Shape edge;
                edge.kind = "seg";
                edge.p1 = {ax, ay};
                edge.p2 = {bx, by};
                close = close || point_shape_distance(edge, {x, y}) <= std::hypot(0.4, 0.4) / 2.0 + 1.0;
            }
            expected += inside || close;
        }
        REQUIRE(pour_islands(b, json::array())["GND"]["pads_on_pour"] == expected);
    }
}

TEST_CASE("a pour keeps the larger class clearance of the copper it surrounds") {
    json b = board();
    b["net_classes"]["hv"] = json{{"clearance", 0.8}};
    b["nets"][3]["class"] = "hv";
    add_pad(b, pad("p1", "VCC", 0.0, 0.0, 1.0));
    const json z = zone("z1", "GND", -4.0, -4.0, 4.0, 4.0);
    b["zones"].push_back(z);
    b["zones"][0]["filled_polys"] = fill_zone(b, z, 0.1);
    REQUIRE(!b["zones"][0]["filled_polys"].empty());
    CHECK(!has_rule(run_drc(b), "zone_clearance"));
    b["net_classes"]["hv"]["clearance"] = 1.1;
    CHECK(has_rule(run_drc(b), "zone_clearance"));
}

TEST_CASE("zone thermal clipping retains pad copper and all four spokes") {
    json b = board();
    json p = pad("p1", "GND", -0.5, -0.5, 1.0);
    p["type"] = "tht";
    p["drill"] = 0.4;
    add_pad(b, p);
    json z = zone("z1", "GND", -4.0, -4.0, 4.0, 4.0);
    z["thermal"] = json{{"gap", 2.0}, {"spoke_width", 1.0}};
    check_fill_cells(fill_zone(b, z, 1.0),
                     {"########", "##.#.###", "#..#..##", "########",
                      "#..#..##", "##.#.###", "########", "########"});

    // Zero gap must not carve copper, even with no spokes.
    z["thermal"] = json{{"gap", 0.0}, {"spoke_width", 0.0}};
    check_fill_cells(fill_zone(b, z, 1.0), std::vector<std::string>(8, "########"));
}

TEST_CASE("zone clipping includes sub-cell obstacles and excludes partial-grid centres outside the zone") {
    json b = board();
    b["rules"]["clearance"] = 0.0625;
    b["net_classes"]["default"]["clearance"] = 0.0625;
    add_pad(b, pad("p1", "VCC", -1.0, -0.5, 0.125));
    json z = zone("z1", "GND", -1.25, -0.75, 2.0, 1.0);
    z["clearance"] = 0.0625;
    const json polys = fill_zone(b, z, 0.5);
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 7; ++c) {
            CAPTURE(r);
            CAPTURE(c);
            const bool expected = r < 3 && c < 6 && (r != 0 || c != 0);
            CHECK(filled_at(polys, -1.0 + c * 0.5, -0.5 + r * 0.5) == expected);
        }

    // Zero required clearance intentionally does not carve even overlapping
    // copper: the final predicate is strictly distance < required.
    b["rules"]["clearance"] = 0.0;
    b["net_classes"]["default"]["clearance"] = 0.0;
    z["clearance"] = 0.0;
    CHECK(filled_at(fill_zone(b, z, 0.5), -1.0, -0.5));
}

TEST_CASE("thermal spoke boundaries remain copper at inclusive half width") {
    json b = board();
    json p = pad("p1", "GND", -1.0, -1.0, 0.5);
    p["type"] = "tht";
    p["drill"] = 0.2;
    add_pad(b, p);
    json z = zone("z1", "GND", -4.0, -4.0, 4.0, 4.0);
    z["thermal"] = json{{"gap", 2.0}, {"spoke_width", 1.0}};
    check_fill_cells(fill_zone(b, z, 1.0),
                     {"########", "#.##.###", "########", "########",
                      "#.##.###", "########", "########", "########"});
}

TEST_CASE("zone clipping treats huge and nonfinite obstacle bounds conservatively") {
    const double inf = std::numeric_limits<double>::infinity();
    json z = zone("z1", "GND", -4.0, -4.0, 4.0, 4.0);
    for (const double size : {std::numeric_limits<double>::max(), inf}) {
        CAPTURE(size);
        json b = board();
        add_pad(b, pad("p1", "VCC", 0.0, 0.0, size));
        CHECK(fill_zone(b, z, 1.0).empty());
    }

    json b = board();
    add_pad(b, pad("p1", "VCC", 1e300, -1e300, 1.0));
    check_fill_cells(fill_zone(b, z, 1.0), std::vector<std::string>(8, "########"));
    b["footprints"].clear();
    add_pad(b, pad("p1", "VCC", 0.0, 0.0, 1.0));
    z["clearance"] = inf;
    CHECK(fill_zone(b, z, 1.0).empty());

    b["footprints"].clear();
    json p = pad("p1", "GND", -0.5, -0.5, 1.0);
    p["type"] = "tht";
    p["drill"] = 0.4;
    add_pad(b, p);
    z["clearance"] = 0.2;
    z["thermal"] = json{{"gap", inf}, {"spoke_width", 0.0}};
    check_fill_cells(fill_zone(b, z, 1.0),
                     {"...#....", "...#....", "...#....", "########",
                      "...#....", "...#....", "...#....", "...#...."});

    // Preserve the original nonfinite thermal predicate, not just the ordinary
    // finite annulus: hypot(NaN, dy) does not reject distant rows by r_gap.
    b["footprints"][0]["pos"][0] = std::numeric_limits<double>::quiet_NaN();
    z["thermal"] = json{{"gap", 0.25}, {"spoke_width", 0.0}};
    check_fill_cells(fill_zone(b, z, 1.0),
                     {"........", "........", "........", "########",
                      "........", "........", "........", "........"});
}

TEST_CASE("arc-track copper participates in clearance DRC") {
    json b = board();
    b["tracks"].push_back(quarter_arc("t_arc", "A", 10.0));
    const double q = 10.35 / std::sqrt(2.0);
    add_pad(b, pad("p_b", "B", q, q));

    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("arc capsules cover the swept copper between chord endpoints") {
    json b = board();
    b["rules"]["clearance"] = 0.0;
    b["net_classes"]["default"]["clearance"] = 0.0;
    b["tracks"].push_back(quarter_arc("t_arc", "A", 10.0));
    // At 45 degrees the 10-degree tessellation has no vertex. The real 0.2 mm
    // track radius overlaps this 0.1 mm pad radius by 0.01 mm; bare chords miss it.
    const double q = 10.29 / std::sqrt(2.0);
    add_pad(b, pad("p_b", "B", q, q, 0.2));

    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("an arc track connects its endpoint terminals in the ratsnest") {
    json b = board();
    add_pad(b, pad("p1", "A", 10.0, 0.0), "fp1");
    add_pad(b, pad("p2", "A", 0.0, 10.0), "fp2");
    b["tracks"].push_back(quarter_arc("t_arc", "A", 10.0));

    CHECK(ratsnest(b).empty());
    CHECK(!has_rule(run_drc(b), "unrouted"));
}

TEST_CASE("arc tessellation does not reach distant copper") {
    json b = board();
    b["tracks"].push_back(quarter_arc("t_arc", "A", 10.0));
    add_pad(b, pad("p_far", "B", 20.0, 20.0));

    CHECK(!has_rule(run_drc(b), "clearance"));
}

TEST_CASE("different-net pours keep the higher priority copper and the larger clearance") {
    json b = board();
    auto plane = zone("plane", "GND", 0, 0, 10, 10);
    auto inner = zone("inner", "VCC", 3, 3, 7, 7);
    inner["priority"] = 2;
    inner["clearance"] = 0.6;
    b["zones"] = json::array({plane, inner});
    REQUIRE(has_rule(run_drc(b), "zone_clearance"));
    CHECK_FALSE(zone_short(b).empty());
    for (double resolution : {0.1, 0.25}) {
        const json poured = fill_zones(b, resolution);
        const auto& z = poured.at("zones");
        CHECK(filled_at(z[1]["filled_polys"], 5.05, 5.05));
        CHECK_FALSE(filled_at(z[0]["filled_polys"], 5.05, 5.05));
        CHECK_FALSE(filled_at(z[0]["filled_polys"], 2.55, 5.05));
        CHECK(filled_at(z[0]["filled_polys"], 1.05, 5.05));
        CHECK_FALSE(has_rule(run_drc(poured), "zone_clearance"));
        CHECK(zone_short(poured).empty());
        CHECK(fill_zones(poured, resolution) == poured);
    }
}

TEST_CASE("equal priorities use board order without clipping other layers or the same net") {
    json b = board();
    const auto a = zone("first", "GND", 0, 0, 4, 4);
    auto other = zone("second", "VCC", 2, 0, 6, 4);
    bool separate = true;
    SUBCASE("partial overlap") {}
    SUBCASE("same net") { other["net"] = "GND"; separate = false; }
    SUBCASE("other layer") { other["layer"] = "B.Cu"; separate = false; }
    b["zones"] = json::array({a, other});
    const json poured = fill_zones(b);
    const auto& z = poured.at("zones");
    CHECK(filled_at(z[0]["filled_polys"], 3.05, 1.05));
    CHECK(filled_at(z[1]["filled_polys"], 3.05, 1.05) == !separate);
    CHECK(filled_at(z[1]["filled_polys"], 5.05, 1.05));
    CHECK_FALSE(has_rule(run_drc(poured), "zone_clearance"));
}

TEST_CASE("stale zone copper overlapping another net raises zone_clearance") {
    json b = board();
    b["zones"].push_back(zone("z_gnd", "GND", 0.0, 0.0, 10.0, 10.0));
    add_pad(b, pad("p_gnd", "GND", 1.0, 1.0), "fp_gnd");
    add_pad(b, pad("p_vcc", "VCC", 5.0, 5.0), "fp_vcc");

    CHECK(has_rule(run_drc(b), "zone_clearance"));
}

TEST_CASE("zone_clearance measures a near miss outside the polygon edge") {
    json b = board();
    b["zones"].push_back(zone("z_gnd", "GND", 0.0, 0.0, 10.0, 10.0));
    add_pad(b, pad("p_gnd", "GND", 1.0, 1.0), "fp_gnd");
    // Radius 0.1 leaves a 0.15 mm edge gap to the filled polygon; required is 0.2 mm.
    add_pad(b, pad("p_vcc", "VCC", 10.25, 5.0, 0.2), "fp_vcc");

    CHECK(has_rule(run_drc(b), "zone_clearance"));
}

TEST_CASE("a filled polygon disconnected from its own net raises zone_island") {
    json b = board();
    b["zones"].push_back(zone("z_float", "GND", 0.0, 0.0, 2.0, 2.0));
    add_pad(b, pad("p_gnd", "GND", 10.0, 10.0));

    CHECK(has_rule(run_drc(b), "zone_island"));
}

TEST_CASE("nets of different classes keep the larger class clearance") {
    json b = board();
    b["rules"]["clearance"] = 0.05;
    b["net_classes"]["hv"] = json{{"clearance", 0.6}};
    b["net_classes"]["fine"] = json{{"clearance", 0.05}};
    b["nets"][0]["class"] = "hv";
    b["nets"][1]["class"] = "fine";
    b["nets"][2]["class"] = "fine";
    const auto add = [&](const char* id, const char* net, double y) {
        b["tracks"].push_back(json{{"id", id}, {"net", net}, {"layer", "F.Cu"}, {"width", 0.2},
                                   {"kind", "segment"}, {"p1", json::array({0.0, y})},
                                   {"p2", json::array({10.0, y})}});
    };
    add("t1", "A", 0.0);
    add("t2", "B", 0.7);   // 0.5 mm of air
    CHECK(has_rule(run_drc(b), "clearance"));
    b["tracks"][1]["p1"][1] = b["tracks"][1]["p2"][1] = 0.85;
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    add("t3", "GND", 1.12);   // 0.07 mm between two nets of the 0.05 mm class
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    // The board's clearance is a floor under every class, as KiCad's minimum clearance is.
    b["rules"]["clearance"] = 0.1;
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("a gap short of the clearance by no more than KiCad's DRC epsilon passes") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    const auto add = [&](const char* id, const char* net, double y) {
        b["tracks"].push_back(json{{"id", id}, {"net", net}, {"layer", "F.Cu"}, {"width", 0.2},
                                   {"kind", "segment"}, {"p1", json::array({0.0, y})},
                                   {"p2", json::array({10.0, y})}});
    };
    add("t1", "A", 0.0);
    add("t2", "B", 0.3996);  // 0.1996 mm of air
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    b["tracks"][1]["p1"][1] = b["tracks"][1]["p2"][1] = 0.399;
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("an arc track is measured as the arc, not its coarse chords") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    // A quarter arc of radius 0.5 is cut into 10 degree chords grown by their sagitta, about
    // 1.9 um here, so at a chord end (20 degrees) they reach past the arc. A pad 0.201 mm
    // outside the arc's copper must pass.
    b["tracks"].push_back(quarter_arc("t_arc", "A", 0.5, 0.2));
    const double r = 0.5 + 0.1 + 0.201 + 0.2;  // pad centre distance from the arc centre
    const double c = std::cos(kTwentyDegrees), s = std::sin(kTwentyDegrees);
    add_pad(b, pad("p_out", "B", r * c, r * s, 0.4));
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    b["footprints"][0]["pads"][0]["pos"] = json::array({(r - 0.01) * c, (r - 0.01) * s});
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("an unplated hole without a ring is not copper, a plated slot's ring runs along it") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    b["rules"]["annular_ring_min"] = 0.3;
    json hole = pad("h1", "", 0.0, 0.0, 3.0);
    hole["type"] = "np_tht";
    hole["net"] = nullptr;
    hole["layers"] = json::array({"*.Cu", "*.Mask"});
    hole["drill"] = json{{"diameter", 3.0}, {"shape", "round"}};
    add_pad(b, hole, "fp1");
    b["tracks"].push_back(json{{"id", "t1"}, {"net", "A"}, {"layer", "F.Cu"}, {"width", 0.2},
                               {"kind", "segment"}, {"p1", json::array({-5.0, 1.6})},
                               {"p2", json::array({5.0, 1.6})}});
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    // With a ring it is copper again.
    b["footprints"][0]["pads"][0]["size"] = json::array({3.2, 3.2});
    CHECK(has_rule(run_drc(b), "clearance"));

    json slot = pad("p1", "B", 20.0, 0.0);
    slot["type"] = "tht";
    slot["shape"] = "roundrect";
    slot["size"] = json::array({4.3, 1.7});
    slot["layers"] = json::array({"*.Cu", "*.Mask"});
    slot["drill"] = json{{"diameter", 3.6}, {"width", 1.0}, {"shape", "oval"}};
    json c = board();
    c["rules"]["annular_ring_min"] = 0.3;
    add_pad(c, slot, "fp2");
    CHECK_FALSE(has_rule(run_drc(c), "annular_ring"));  // 0.35 mm on both axes
    c["footprints"][0]["pads"][0]["size"] = json::array({4.1, 1.7});
    CHECK(has_rule(run_drc(c), "annular_ring"));  // 0.25 mm along the slot
}

TEST_CASE("a slot is drilled along its length, not as a round hole of its length") {
    json b = board();
    b["rules"]["hole_to_hole_min"] = 0.25;
    json slot = pad("h1", "", 0.0, 0.0, 4.0);
    slot["type"] = "np_tht";
    slot["net"] = nullptr;
    slot["size"] = json::array({4.0, 1.5});
    slot["layers"] = json::array({"*.Cu", "*.Mask"});
    slot["drill"] = json{{"diameter", 4.0}, {"width", 1.5}, {"shape", "oval"}};
    add_pad(b, slot, "fp1");
    // A via 0.3 mm beside the slot's flank, well inside the round hole of the slot's length.
    b["vias"].push_back(json{{"id", "v1"}, {"net", "A"}, {"at", json::array({0.0, 1.2})},
                             {"diameter", 0.5}, {"drill", 0.3},
                             {"layers", json::array({"F.Cu", "B.Cu"})}});
    CHECK_FALSE(has_rule(run_drc(b), "hole_to_hole"));
    // Turned a quarter, the slot runs through the via.
    b["footprints"][0]["pads"][0]["angle"] = 90.0;
    CHECK(has_rule(run_drc(b), "hole_to_hole"));
}

TEST_CASE("two pads of a footprint stacked on one hole are one hole") {
    json b = board();
    b["rules"]["hole_to_hole_min"] = 0.25;
    json through = pad("p1", "A", 0.0, 0.0, 1.7);
    through["type"] = "tht";
    through["layers"] = json::array({"*.Cu", "*.Mask"});
    through["drill"] = json{{"diameter", 1.0}, {"shape", "round"}};
    add_pad(b, through, "fp1");
    through["id"] = "p2";
    b["footprints"][0]["pads"].push_back(through);
    CHECK_FALSE(has_rule(run_drc(b), "hole_to_hole"));
    b["footprints"][0]["pads"][1]["pos"] = json::array({0.5, 0.0});
    CHECK(has_rule(run_drc(b), "hole_to_hole"));
}

TEST_CASE("compliant arc zone track and via produce no violations") {
    json b = board();
    b["nets"].push_back(json{{"name", "PWR"}, {"class", "power"}});
    b["net_classes"]["power"] = json{{"clearance", 0.2},
                                         {"track_width", 0.5},
                                         {"via_diameter", 0.8},
                                         {"via_drill", 0.4}};
    b["tracks"].push_back(quarter_arc("t_arc", "A", 5.0));
    b["tracks"].push_back(json{{"id", "t_power"},
                                  {"net", "PWR"},
                                  {"layer", "F.Cu"},
                                  {"width", 0.6},
                                  {"kind", "segment"},
                                  {"p1", json::array({40.0, 40.0})},
                                  {"p2", json::array({45.0, 40.0})}});
    b["vias"].push_back(json{{"id", "v_power"},
                                {"net", "PWR"},
                                {"at", json::array({30.0, 30.0})},
                                {"diameter", 0.9},
                                {"drill", 0.5},
                                {"layers", json::array({"F.Cu", "B.Cu"})}});
    b["zones"].push_back(zone("z_gnd", "GND", 10.0, 10.0, 20.0, 20.0));
    add_pad(b, pad("p_gnd", "GND", 15.0, 15.0, 0.6));

    CHECK(run_drc(b).empty());
}

// --------------------------------------------------------------------------
// Ratsnest differential harness. ratsnest() keeps one cached candidate edge per
// remaining component and only measures the component it just added; the
// reference below is the straightforward version it replaced, which re-sorted
// both sides and recomputed the whole component cross product every round. The
// two must agree exactly — tie-breaks included — so the fixtures deliberately
// contain mirrored layouts whose candidate distances are bit-for-bit equal.
namespace {

struct RefTerminal {
    std::string id;
    double x = 0.0;
    double y = 0.0;
};
using RefComponent = std::vector<RefTerminal>;

RefComponent solo(const std::string& id, double x, double y) {
    return RefComponent{{id, x, y}};
}

std::string term_id(int n) {
    const std::string digits = std::to_string(n);
    return "p" + std::string(digits.size() < 3 ? 3 - digits.size() : 0, '0') + digits;
}

// Reference Prim over pre-grouped components: components ranked by their
// smallest terminal id, terminals inside a component ordered by id, each round's
// edge chosen row-major over (in-tree component, remaining component) and
// row-major over the terminal cross product, keeping the FIRST strict minimum.
json reference_ratsnest(const std::string& net, std::vector<RefComponent> comps) {
    for (RefComponent& c : comps)
        std::sort(c.begin(), c.end(),
                  [](const RefTerminal& a, const RefTerminal& b) { return a.id < b.id; });
    std::sort(comps.begin(), comps.end(), [](const RefComponent& a, const RefComponent& b) {
        return a.front().id < b.front().id;
    });

    json out = json::array();
    if (comps.size() < 2) return out;

    auto comp_dist = [&](size_t ca, size_t cb) {
        double best = std::numeric_limits<double>::infinity();
        const RefTerminal* bta = nullptr;
        const RefTerminal* btb = nullptr;
        for (const RefTerminal& ta : comps[ca])
            for (const RefTerminal& tb : comps[cb]) {
                const double d = std::hypot(ta.x - tb.x, ta.y - tb.y);
                if (d < best) {
                    best = d;
                    bta = &ta;
                    btb = &tb;
                }
            }
        return std::make_tuple(best, bta, btb);
    };

    std::vector<size_t> in_tree{0};
    std::vector<size_t> remaining;
    for (size_t i = 1; i < comps.size(); ++i) remaining.push_back(i);
    while (!remaining.empty()) {
        double best = std::numeric_limits<double>::infinity();
        size_t best_to = 0;
        const RefTerminal* bta = nullptr;
        const RefTerminal* btb = nullptr;
        for (const size_t fr : in_tree)
            for (const size_t to : remaining) {
                const auto [d, ta, tb] = comp_dist(fr, to);
                if (d < best) {
                    best = d;
                    best_to = to;
                    bta = ta;
                    btb = tb;
                }
            }
        out.push_back(json{{"net", net},
                           {"p1", json::array({bta->x, bta->y})},
                           {"p2", json::array({btb->x, btb->y})}});
        in_tree.insert(std::upper_bound(in_tree.begin(), in_tree.end(), best_to), best_to);
        remaining.erase(std::find(remaining.begin(), remaining.end(), best_to));
    }

    std::sort(out.begin(), out.end(), [](const json& a, const json& b) {
        const std::vector<double> a1{a["p1"][0].get<double>(), a["p1"][1].get<double>()};
        const std::vector<double> b1{b["p1"][0].get<double>(), b["p1"][1].get<double>()};
        if (a1 != b1) return a1 < b1;
        const std::vector<double> a2{a["p2"][0].get<double>(), a["p2"][1].get<double>()};
        const std::vector<double> b2{b["p2"][0].get<double>(), b["p2"][1].get<double>()};
        return a2 < b2;
    });
    return out;
}

// A board whose net-`net` terminals are exactly `comps`: one pad per terminal,
// plus a track chain per multi-pad component whose endpoints sit exactly on those
// pads, which is what fuses them into a single ratsnest component. Every pad sits
// on its own grid cell, so nothing else can merge; if the grouping came out
// different the differential comparison fails. The links are arcs because only a
// straight track can be joined part-way along, and random chains do cross.
json board_from_components(const std::string& net, const std::vector<RefComponent>& comps) {
    json b = board();
    json pads = json::array();
    json tracks = json::array();
    int track_index = 0;
    for (const RefComponent& c : comps) {
        for (const RefTerminal& t : c) pads.push_back(pad(t.id, net, t.x, t.y));
        for (size_t i = 1; i < c.size(); ++i)
            tracks.push_back(json{{"id", "t" + std::to_string(track_index++)},
                                  {"net", net},
                                  {"layer", "F.Cu"},
                                  {"width", 0.2},
                                  {"kind", "arc"},
                                  {"p1", json::array({c[i - 1].x, c[i - 1].y})},
                                  {"p2", json::array({c[i].x, c[i].y})}});
    }
    b["footprints"].push_back(json{{"id", "fp1"},
                                   {"pos", json::array({0.0, 0.0})},
                                   {"angle", 0.0},
                                   {"side", "top"},
                                   {"pads", pads}});
    b["tracks"] = tracks;
    return b;
}

}  // namespace

TEST_CASE("ratsnest matches the reference Prim over randomized net layouts") {
    std::mt19937 rng(20240613u);
    for (int iteration = 0; iteration < 40; ++iteration) {
        const int component_count = 2 + static_cast<int>(rng() % 6);
        std::vector<RefComponent> comps;
        std::set<std::pair<int, int>> used;
        int total = 0;
        for (int c = 0; c < component_count; ++c) {
            const size_t size = 1 + static_cast<size_t>(rng() % 3);
            RefComponent comp;
            while (comp.size() < size) {
                const int gx = static_cast<int>(rng() % 24);
                const int gy = static_cast<int>(rng() % 24);
                if (!used.insert({gx, gy}).second) continue;
                // A 0.5 mm grid keeps pads apart while making many candidate
                // distances exactly equal, which is what exercises the tie-break.
                comp.push_back({std::string(), gx * 0.5, gy * 0.5});
                ++total;
            }
            comps.push_back(std::move(comp));
        }
        std::vector<std::string> ids;
        ids.reserve(static_cast<size_t>(total));
        for (int i = 0; i < total; ++i) ids.push_back(term_id(i));
        std::shuffle(ids.begin(), ids.end(), rng);  // component ranking varies too
        size_t next = 0;
        for (RefComponent& c : comps)
            for (RefTerminal& t : c) t.id = ids[next++];

        const json b = board_from_components("A", comps);
        CHECK(ratsnest(b) == reference_ratsnest("A", comps));
    }
}

TEST_CASE("ratsnest tie-breaks match the reference on mirrored layouts") {
    std::vector<std::vector<RefComponent>> fixtures;
    // Square: all four sides measure exactly 10 mm, both diagonals exactly equal.
    fixtures.push_back(std::vector<RefComponent>{solo("p000", 0.0, 0.0), solo("p001", 10.0, 0.0),
                                                 solo("p002", 0.0, 10.0),
                                                 solo("p003", 10.0, 10.0)});
    // Star: the centre pad is exactly 5 mm from four mirrored satellites.
    fixtures.push_back(std::vector<RefComponent>{solo("p000", 0.0, 0.0), solo("p001", 5.0, 0.0),
                                                 solo("p002", -5.0, 0.0), solo("p003", 0.0, 5.0),
                                                 solo("p004", 0.0, -5.0)});
    // Mirrored two-pad components: both component pairs measure exactly 10 mm and
    // each of those measurements has two equidistant terminal pairs.
    fixtures.push_back(std::vector<RefComponent>{
        RefComponent{{"p000", 0.0, 0.0}, {"p001", 0.0, 1.0}},
        RefComponent{{"p002", 10.0, 0.0}, {"p003", 10.0, 1.0}},
        RefComponent{{"p004", -10.0, 0.0}, {"p005", -10.0, 1.0}}});
    // Same geometry with the ids rotated, so the component ranking mirrors too.
    fixtures.push_back(std::vector<RefComponent>{
        RefComponent{{"p004", 0.0, 0.0}, {"p005", 0.0, 1.0}},
        RefComponent{{"p000", 10.0, 0.0}, {"p001", 10.0, 1.0}},
        RefComponent{{"p002", -10.0, 0.0}, {"p003", -10.0, 1.0}}});
    // Diagonal mirror pinning the FROM-side tie-break: p003 ends up exactly
    // equidistant from p001 and p002 (the deltas are each other's transpose), and
    // p002 joins the tree BEFORE the lower-ranked p001, so the airwire must be
    // drawn from p001 — the tie-break is on component rank, not on join order.
    fixtures.push_back(std::vector<RefComponent>{solo("p000", 0.0, 4.0), solo("p001", 10.0, 0.0),
                                                 solo("p002", 0.0, 10.0),
                                                 solo("p003", 20.0, 20.0)});
    // Mirrored pair of pairs sharing one equidistant bridge candidate.
    fixtures.push_back(std::vector<RefComponent>{
        RefComponent{{"p003", -4.0, 0.0}, {"p002", -4.0, 4.0}},
        RefComponent{{"p001", 4.0, 0.0}, {"p000", 4.0, 4.0}}, solo("p004", 0.0, 8.0),
        solo("p005", 0.0, -8.0)});
    // Transposed deltas pinning the TO-side tie-break: p003 and p004 are exactly
    // the same distance from p001 (deltas (1.5,1.0) and (1.0,1.5)), and taking the
    // higher-ranked one first yields a different spanning tree, so the round must
    // pick the lower-ranked component.
    fixtures.push_back(std::vector<RefComponent>{solo("p000", 3.5, 0.0), solo("p001", 3.0, 1.0),
                                                 solo("p002", 2.5, 3.5), solo("p003", 1.5, 2.0),
                                                 solo("p004", 2.0, 2.5)});

    for (const std::vector<RefComponent>& comps : fixtures) {
        const json b = board_from_components("A", comps);
        const json wires = ratsnest(b);
        CHECK(wires.size() == comps.size() - 1);  // the fixture grouping survived
        CHECK(wires == reference_ratsnest("A", comps));
    }
}

TEST_CASE("the first nets entry for a name defines its net class") {
    json b = board();
    // The net-class index is built once per run; like the linear scan it replaced,
    // the first entry wins. 'power' allows the 0.5 mm gap, 'tight' would not.
    b["nets"].push_back(json{{"name", "PWR"}, {"class", "power"}});
    b["nets"].push_back(json{{"name", "PWR"}, {"class", "tight"}});
    b["rules"]["clearance"] = 0.1;
    b["net_classes"]["power"] = json{{"clearance", 0.2}};
    b["net_classes"]["tight"] = json{{"clearance", 1.0}};
    for (const auto& [id, net, y] : {std::tuple{"t_power", "PWR", 0.0}, {"t_other", "A", 0.7}})
        b["tracks"].push_back(json{{"id", id},
                                   {"net", net},
                                   {"layer", "F.Cu"},
                                   {"width", 0.2},
                                   {"kind", "segment"},
                                   {"p1", json::array({0.0, y})},
                                   {"p2", json::array({5.0, y})}});

    CHECK(!has_rule(run_drc(b), "clearance"));
}

TEST_CASE("KiCad pad layer sets resolve in validation, DRC, ratsnest, and DFM") {
    json b = board();
    b["stackup"]["copper_layers"] = 4;
    json front = pad("p1", "A", 0, 0, 1.0);
    front["layers"] = json::array({"*.Cu", "*.Mask", "*.Paste", "*.SilkS"});
    json back = pad("p2", "A", 10, 0, 1.0);
    back["layers"] = json::array({"B.Cu", "B.Mask"});
    add_pad(b, front, "fp1");
    add_pad(b, back, "fp2");
    CHECK(schema::validate_board(b).empty());
    const auto all = schema::pad_copper_layers(front, 4);
    CHECK((all == std::set<std::string>{"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"}));
    CHECK(schema::pad_has_layer(front, "F.Mask"));
    CHECK(schema::pad_has_layer(front, "B.Mask"));
    CHECK(schema::pad_has_layer(front, "F.SilkS"));
    json outer = front;
    outer["layers"] = json::array({"F&B.Cu", "*.Mask"});
    CHECK((schema::pad_copper_layers(outer, 4) == std::set<std::string>{"F.Cu", "B.Cu"}));
    CHECK_FALSE(schema::pad_has_layer(outer, "In1.Cu"));
    json contact = front;
    contact["type"] = "connector";
    contact["layers"] = json::array({"B.Cu", "B.Mask"});
    CHECK((schema::pad_copper_layers(contact, 4) == std::set<std::string>{"B.Cu"}));
    contact["layers"] = json::array({"B.Mask"});
    CHECK(schema::pad_copper_layers(contact, 4) == all);

    b["tracks"].push_back(json{{"id", "t1"}, {"net", "A"}, {"layer", "B.Cu"},
                                {"width", 0.25}, {"kind", "segment"},
                                {"p1", {0, 0}}, {"p2", {10, 0}}});
    CHECK(ratsnest(b).empty());
    b["footprints"][0]["pads"][0]["layers"] = json::array({"F.Cu", "F.Mask"});
    CHECK(ratsnest(b).size() == 1);
    b["footprints"][0]["pads"][0]["layers"] = front["layers"];

    json expanded = b;
    expanded["footprints"][0]["pads"][0]["layers"] =
        json::array({"F.Cu", "In1.Cu", "In2.Cu", "B.Cu", "F.Mask", "B.Mask",
                     "F.Paste", "B.Paste", "F.SilkS", "B.SilkS"});
    CHECK(copper_shapes(b)[0].layers == copper_shapes(expanded)[0].layers);
    CHECK(run_dfm(b) == run_dfm(expanded));
    const json z = zone("z1", "GND", -2, -2, 12, 2);
    CHECK(fill_zone(b, z, 0.5) == fill_zone(expanded, z, 0.5));

    b["footprints"][0]["pads"][0]["layers"] = json::array({"*.NotALayer"});
    CHECK_FALSE(schema::validate_board(b).empty());
}

namespace {
json track(const std::string& id, const std::string& net, double x1, double y1, double x2,
           double y2, const std::string& layer = "F.Cu") {
    return json{{"id", id}, {"net", net}, {"kind", "segment"}, {"layer", layer}, {"width", 0.2},
                {"p1", json::array({x1, y1})}, {"p2", json::array({x2, y2})}};
}
}  // namespace

TEST_CASE("a track that ends on a pad off its centre connects to it") {
    json b = board();
    add_pad(b, pad("p1", "A", 0.0, 0.0, 1.0), "fp1");
    add_pad(b, pad("p1", "A", 10.0, 0.0, 1.0), "fp2");
    b["tracks"].push_back(track("t1", "A", 0.3, 0.1, 9.8, -0.2));
    CHECK(ratsnest(b).empty());
    b["tracks"][0]["p2"] = json::array({9.0, 0.0});  // stops short of the pad
    CHECK(ratsnest(b).size() == 1);
}

TEST_CASE("a track that joins part-way along another connects to it") {
    json b = board();
    add_pad(b, pad("p1", "A", 0.0, 0.0), "fp1");
    add_pad(b, pad("p1", "A", 10.0, 0.0), "fp2");
    add_pad(b, pad("p1", "A", 5.0, 5.0), "fp3");
    b["tracks"].push_back(track("t1", "A", 0.0, 0.0, 10.0, 0.0));
    b["tracks"].push_back(track("t2", "A", 5.0, 5.0, 5.0, 0.0));
    CHECK(ratsnest(b).empty());
    b["tracks"][1]["layer"] = "B.Cu";  // passes over it on the other side
    CHECK(ratsnest(b).size() == 1);
}

TEST_CASE("a filled pour connects the pads, vias and tracks it touches") {
    json b = board();
    add_pad(b, pad("p1", "GND", 2.0, 2.0, 1.0), "fp1");
    add_pad(b, pad("p1", "GND", 8.0, 8.0, 1.0), "fp2");
    add_pad(b, pad("p1", "GND", 14.0, 5.0, 1.0), "fp3");
    b["zones"].push_back(json{{"id", "z1"}, {"net", "GND"}, {"layer", "F.Cu"},
                              {"polygon", json::array({json::array({0.0, 0.0}), json::array({10.0, 0.0}),
                                                       json::array({10.0, 10.0}), json::array({0.0, 10.0})})},
                              {"filled_polys", json::array()}});
    CHECK(ratsnest(b).size() == 2);  // not poured yet: the outline alone joins nothing
    b = fill_zones(b, 0.1);
    CHECK(ratsnest(b).size() == 1);  // fp3 sits outside it
    b["tracks"].push_back(track("t1", "GND", 14.0, 5.0, 9.0, 5.0));
    CHECK(ratsnest(b).empty());
    // A track of another net right across the pour cuts it in two.
    b["tracks"].push_back(track("t2", "B", -1.0, 5.0, 11.0, 5.0));
    b["tracks"].erase(0);
    CHECK(ratsnest(fill_zones(b, 0.1)).size() == 2);
    // A pour on the far side does not reach a surface pad without a via.
    b["tracks"] = json::array();
    b["zones"][0]["layer"] = "B.Cu";
    CHECK(ratsnest(fill_zones(b, 0.1)).size() == 2);
}

TEST_CASE("an unplated hole has no annular ring to check") {
    json b = board();
    json hole = pad("p1", "", 0.0, 0.0, 3.2);
    hole["net"] = nullptr;
    hole["drill"] = json{{"diameter", 3.2}};
    hole["type"] = "np_tht";
    add_pad(b, hole);
    CHECK(!has_rule(run_drc(b), "annular_ring"));
    b["footprints"][0]["pads"][0]["type"] = "tht";
    CHECK(has_rule(run_drc(b), "annular_ring"));
}

TEST_CASE("a via that overlaps a pad off its centre connects to it") {
    json b = board();
    add_pad(b, pad("p1", "A", 0.0, 0.0, 1.0), "fp1");
    b["vias"].push_back(json{{"id", "v1"}, {"net", "A"}, {"at", json::array({0.1, 0.05})},
                             {"diameter", 0.6}, {"drill", 0.3}});
    CHECK(ratsnest(b).empty());
    b["vias"][0]["at"] = json::array({1.0, 0.0});  // clear of it
    CHECK(ratsnest(b).size() == 1);
}

TEST_CASE("a pour as big as the board stays back from the board edge") {
    json b = board();
    b["rules"]["edge_clearance"] = 0.3;
    const std::vector<json> corners{json::array({-5.0, -5.0}), json::array({5.0, -5.0}),
                                    json::array({5.0, 5.0}), json::array({-5.0, 5.0})};
    b["outline"] = json{{"shapes", json::array()}};
    for (int i = 0; i < 4; ++i)
        b["outline"]["shapes"].push_back(
            json{{"type", "line"}, {"p1", corners[i]}, {"p2", corners[(i + 1) % 4]}});
    const json polys = fill_zone(b, zone("z1", "GND", -5.0, -5.0, 5.0, 5.0), 0.1);
    CHECK(filled_at(polys, 0.0, 0.0));
    CHECK(filled_at(polys, 4.5, 0.0));
    CHECK_FALSE(filled_at(polys, 4.75, 0.0));
    CHECK_FALSE(filled_at(polys, 0.0, -4.75));
}

TEST_CASE("an oval pad is as wide as it is, not as wide as it is long") {
    json b = board();
    json slot = pad("p1", "A", 0.0, 0.0);
    slot["shape"] = "oval";
    slot["size"] = json::array({1.0, 3.0});
    add_pad(b, slot, "fp1");
    add_pad(b, pad("p2", "B", 1.5, 0.0, 1.0), "fp2");  // 0.5 mm from its side
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    b["footprints"][0]["pads"][0]["angle"] = 90.0;  // now end-on, and overlapping
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("a through via named by its end layers is copper on the inner layers too") {
    json b = board();
    b["stackup"]["copper_layers"] = 4;
    json via{{"id", "v1"}, {"net", "A"}, {"at", json::array({5.0, 5.0})}, {"diameter", 0.6},
             {"drill", 0.3}, {"layers", json::array({"F.Cu", "B.Cu"})}};
    b["vias"].push_back(via);
    b["tracks"].push_back(json{{"id", "t1"}, {"kind", "segment"}, {"net", "B"},
                               {"layer", "In1.Cu"}, {"width", 0.25},
                               {"p1", json::array({0.0, 5.0})}, {"p2", json::array({10.0, 5.0})}});
    CHECK(has_rule(run_drc(b), "clearance"));
    b["vias"][0]["layers"] = json::array({"In2.Cu", "B.Cu"});  // a blind via stops short of it
    CHECK(!has_rule(run_drc(b), "clearance"));

    b["tracks"].clear();
    b["vias"][0] = via;
    json plane = zone("z_gnd", "GND", 0.0, 0.0, 10.0, 10.0);
    plane["layer"] = "In1.Cu";
    b["zones"].push_back(plane);
    CHECK(has_rule(run_drc(b), "zone_clearance"));
    b["zones"][0]["filled_polys"] = fill_zone(b, plane, 0.1);
    CHECK(!has_rule(run_drc(b), "zone_clearance"));  // the pour now keeps clear of the barrel

    b["vias"][0]["net"] = "GND";
    b["zones"][0]["filled_polys"] = fill_zone(b, plane, 0.1);
    CHECK(!has_rule(run_drc(b), "zone_island"));  // and a via of its own net ties it in
}

TEST_CASE("pours a hair inside and outside the clearance are told apart") {
    for (const double gap : {0.15, 0.25}) {
        json b = board();
        b["zones"].push_back(zone("z1", "GND", 0.0, 0.0, 10.0, 10.0));
        b["zones"].push_back(zone("z2", "VCC", 10.0 + gap, 4.0, 14.0, 6.0));
        CAPTURE(gap);
        CHECK(has_rule(run_drc(b), "zone_clearance") == (gap < 0.2));
    }
}

TEST_CASE("a KiCad outline with rounded corners closes, and its pour fills") {
    const std::string source = R"((kicad_pcb (version 20240108) (generator "t")
      (general (thickness 1.6)) (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
      (net 0 "") (net 1 "GND")
      (gr_arc (start 0 2) (mid 0.585786 0.585786) (end 2 0) (layer "Edge.Cuts") (width 0.1))
      (gr_line (start 2 0) (end 20 0) (layer "Edge.Cuts") (width 0.1))
      (gr_line (start 20 0) (end 20 10) (layer "Edge.Cuts") (width 0.1))
      (gr_line (start 20 10) (end 0 10) (layer "Edge.Cuts") (width 0.1))
      (gr_line (start 0 10) (end 0 2) (layer "Edge.Cuts") (width 0.1))
      (arc (start 5 5) (mid 6 4) (end 7 5) (width 0.2) (layer "F.Cu") (net 1))
      (zone (net 1) (net_name "GND") (layer "B.Cu") (hatch edge 0.5)
        (connect_pads (clearance 0.2)) (min_thickness 0.2) (fill yes)
        (polygon (pts (xy 0 0) (xy 20 0) (xy 20 10) (xy 0 10))))))";
    const json b = kicad::import_kicad_pcb(source);
    const json& corner = b["outline"]["shapes"][0];
    CHECK(corner["radius"].get<double>() == doctest::Approx(2.0).epsilon(1e-5));
    CHECK(std::abs(corner["a1"].get<double>() - corner["a0"].get<double>()) ==
          doctest::Approx(90.0).epsilon(1e-4));
    const json& track = b["tracks"][0];
    CHECK(track["center"][0].get<double>() == doctest::Approx(6.0));
    CHECK(track["center"][1].get<double>() == doctest::Approx(-5.0));
    CHECK(std::abs(track["a1"].get<double>() - track["a0"].get<double>()) == doctest::Approx(180.0));

    const json filled = fill_zone(b, b["zones"][0], 0.1);
    REQUIRE(filled.size() == 1);
    double area = 0.0;
    for (std::size_t i = 0; i < filled[0].size(); ++i) {
        const json &p = filled[0][i], &q = filled[0][(i + 1) % filled[0].size()];
        area += p[0].get<double>() * q[1].get<double>() - q[0].get<double>() * p[1].get<double>();
    }
    CHECK(std::abs(area) / 2.0 > 170.0);  // 20 x 10 less the edge gap
    CHECK(std::abs(area) / 2.0 < 200.0);
}

TEST_CASE("overlapping pours never tie, so KiCad keeps the small one") {
    auto add = [](const std::string& net, const json& polygon) {
        return json{{"op", "pcb_add_zone"}, {"net", net}, {"layer", "F.Cu"}, {"polygon", polygon}};
    };
    const json plane = {{0, 0}, {30, 0}, {30, 20}, {0, 20}};
    const json small = {{8, 6}, {16, 6}, {16, 12}, {8, 12}};
    const json smaller = {{9, 7}, {12, 7}, {12, 10}, {9, 10}};
    auto priority = [](const json& b, int i) { return b["zones"][i].value("priority", 0); };

    json b = apply_ops(board(), json::array({add("A", smaller), add("VCC", small), add("GND", plane)}))["doc"];
    CHECK(priority(b, 0) > priority(b, 1));
    CHECK(priority(b, 1) > priority(b, 2));

    // An order someone chose stays, and pours that are apart or share a net are left alone.
    json chosen = add("GND", plane);
    chosen["priority"] = 5;
    b = apply_ops(board(), json::array({add("VCC", small), chosen}))["doc"];
    CHECK(priority(b, 0) == 0);
    CHECK(priority(b, 1) == 5);
    b = apply_ops(board(), json::array({add("VCC", small), add("VCC", plane)}))["doc"];
    CHECK(priority(b, 0) == 0);

    chosen["priority"] = -1;
    CHECK_THROWS(apply_ops(board(), json::array({chosen})));

    b = apply_ops(board(), json::array({add("VCC", small), add("GND", plane)}))["doc"];
    kicad::assign_uuids(b);
    json reopened = kicad::import_kicad_pcb(kicad::write_kicad_pcb(b));
    CHECK(priority(reopened, 0) == priority(b, 0));
    CHECK(priority(reopened, 0) > priority(reopened, 1));
    reopened["zones"][0]["priority"] = 7;
    CHECK(priority(kicad::import_kicad_pcb(kicad::write_kicad_pcb(reopened)), 0) == 7);
}
TEST_CASE("a pour keeps clear of copper kept from KiCad") {
    json b = board();
    auto kicad_zone = zone("z1", "GND", 0, 0, 10, 10);
    kicad_zone["kicad_extra"] = json::array();
    kicad_zone["filled_polys"] = json::array({{{1, 1}, {6, 1}, {6, 6}, {1, 6}}});
    auto ours = zone("z2", "VCC", 3, 3, 9, 9);
    ours["priority"] = 1;
    ours["filled_polys"] = json::array();
    b["zones"] = json::array({kicad_zone, ours});
    const json poured = fill_zones(b, 0.1, true);
    CHECK(poured["zones"][0] == kicad_zone);
    CHECK(filled_at(poured["zones"][1]["filled_polys"], 8.05, 8.05));
    CHECK_FALSE(filled_at(poured["zones"][1]["filled_polys"], 5.05, 5.05));
    CHECK_FALSE(has_rule(run_drc(poured), "zone_clearance"));
    CHECK(zone_short(poured).empty());
}

TEST_CASE("a raised priority is named, and zones without a net are left alone") {
    json b = board();
    b["nets"] = json::array({{{"name", "GND"}, {"class", "default"}}, {{"name", "VCC"}, {"class", "default"}}});
    b["zones"] = json::array({zone("z1", "VCC", 3, 3, 7, 7), zone("z2", "GND", 0, 0, 10, 10)});
    b["zones"][1]["net"] = nullptr;
    const json add = {{"op", "pcb_add_zone"}, {"net", "GND"}, {"layer", "F.Cu"},
                      {"polygon", {{0, 0}, {9, 0}, {9, 9}, {0, 9}}}};
    json result = apply_ops(b, json::array({add}));
    REQUIRE(result["warnings"].size() == 1);
    CHECK(result["warnings"][0].get<std::string>().find("zone z1 (VCC, F.Cu) to 1") != std::string::npos);
    CHECK_FALSE(result["doc"]["zones"][1].contains("priority"));

    json tie = add;
    tie["polygon"] = {{4, 4}, {5, 4}, {5, 5}, {4, 5}};
    CHECK(apply_ops(b, json::array({tie}))["warnings"].empty());  // only its own, and it asked for none
    tie["priority"] = 0;
    CHECK(apply_ops(b, json::array({tie}))["warnings"].size() == 1);
}

namespace {

json rect_pad(const std::string& id, const std::string& net, double x, double y, double w,
              double h, double angle, const std::string& shape = "rect", double ratio = 0.0) {
    json p = pad(id, net, x, y);
    p["shape"] = shape;
    p["size"] = json::array({w, h});
    p["angle"] = angle;
    p["roundrect_ratio"] = ratio;
    return p;
}

json straight(const std::string& id, const std::string& net, double x0, double y0, double x1,
              double y1, double width = 0.2, const std::string& layer = "F.Cu") {
    return json{{"id", id}, {"net", net}, {"layer", layer}, {"width", width}, {"kind", "segment"},
                {"p1", json::array({x0, y0})}, {"p2", json::array({x1, y1})}};
}

// A KiCad rule area as the importer keeps it: the raw node, in KiCad's +y-down frame.
json rule_area(const std::string& uuid, const std::vector<std::string>& layers, double x0,
               double y0, double x1, double y1, const std::string& tracks,
               const std::string& vias, const std::string& pads, const std::string& pour) {
    json layer_node = json::array({"layers"});
    for (const auto& layer : layers) layer_node.push_back(layer);
    return json::array(
        {"zone", json::array({"net", 0}), json::array({"net_name", ""}), layer_node,
         json::array({"uuid", uuid}), json::array({"hatch", "edge", 0.5}),
         json::array({"connect_pads", json::array({"clearance", 0})}),
         json::array({"min_thickness", 0.25}),
         json::array({"keepout", json::array({"tracks", tracks}), json::array({"vias", vias}),
                      json::array({"pads", pads}), json::array({"copperpour", pour}),
                      json::array({"footprints", "allowed"})}),
         json::array({"polygon",
                      json::array({"pts", json::array({"xy", x0, -y0}), json::array({"xy", x1, -y0}),
                                   json::array({"xy", x1, -y1}), json::array({"xy", x0, -y1})})})});
}

int count_rule(const json& violations, const std::string& rule) {
    int n = 0;
    for (const auto& v : violations)
        if (v.value("rule", std::string()) == rule) ++n;
    return n;
}

}  // namespace

TEST_CASE("a turned rectangular pad is checked as the turned rectangle, not its bounding box") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    // A 2 x 0.4 mm pad turned 45 degrees: its bounding box reaches (+-0.85, +-0.85), but the
    // copper near that corner is far away.
    add_pad(b, rect_pad("p_rot", "A", 0.0, 0.0, 2.0, 0.4, 45.0));
    b["tracks"].push_back(straight("t_corner", "B", 0.6, -2.0, 0.6, -0.3, 0.2));
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    // Along the pad's long axis the copper is really there.
    b["tracks"][0] = straight("t_axis", "B", 0.85, 0.5, 2.0, 0.5, 0.2);
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("a footprint's turn carries a rectangular pad's outline") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    add_pad(b, rect_pad("p1", "A", 1.0, 0.0, 1.0, 0.2, 0.0));
    b["footprints"][0]["angle"] = 90.0;  // the pad now stands at (0, 1), 0.2 wide and 1 tall
    // Clear of the turned pad, though inside the clearance of an unturned one.
    b["tracks"].push_back(straight("t1", "B", 0.36, 0.0, 0.36, 2.0, 0.1));
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    // Near the turned pad's end, which an unturned pad would not reach.
    b["tracks"][0] = straight("t1", "B", 0.25, 1.45, 1.0, 1.45, 0.1);
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("a rounded rectangle's corners are round for clearance") {
    json b = board();
    b["rules"]["clearance"] = 0.2;
    // Two 1 x 1 mm pads, corner radius 0.25 mm, corner to corner 0.1 mm apart on the diagonal
    // as boxes; the rounding opens that to about 0.31 mm.
    add_pad(b, rect_pad("p1", "A", 0.0, 0.0, 1.0, 1.0, 0.0, "roundrect", 0.25), "fp1");
    add_pad(b, rect_pad("p2", "B", 1.0 + 0.1 / std::sqrt(2.0), 1.0 + 0.1 / std::sqrt(2.0), 1.0,
                        1.0, 0.0, "roundrect", 0.25),
            "fp2");
    CHECK_FALSE(has_rule(run_drc(b), "clearance"));
    b["footprints"][0]["pads"][0]["roundrect_ratio"] = 0.0;
    b["footprints"][1]["pads"][0]["roundrect_ratio"] = 0.0;
    CHECK(has_rule(run_drc(b), "clearance"));
}

TEST_CASE("a net class's track width and via size are defaults, not DRC minimums") {
    json b = board();
    b["rules"]["track_width_min"] = 0.1;
    b["rules"]["via_diameter_min"] = 0.4;
    b["rules"]["via_drill_min"] = 0.2;
    b["nets"].push_back(json{{"name", "PWR"}, {"class", "power"}});
    b["net_classes"]["power"] = json{{"clearance", 0.2}, {"track_width", 0.5},
                                     {"via_diameter", 0.8}, {"via_drill", 0.4}};
    b["tracks"].push_back(straight("t_power", "PWR", 0.0, 0.0, 5.0, 0.0, 0.3));
    b["vias"].push_back(json{{"id", "v_power"}, {"net", "PWR"}, {"at", json::array({10.0, 10.0})},
                             {"diameter", 0.6}, {"drill", 0.3},
                             {"layers", json::array({"F.Cu", "B.Cu"})}});
    CHECK_FALSE(has_rule(run_drc(b), "track_width"));
    CHECK_FALSE(has_rule(run_drc(b), "via_size"));
    // The board's minimums are what the check holds copper to.
    b["rules"]["track_width_min"] = 0.4;
    b["rules"]["via_diameter_min"] = 0.7;
    const json violations = run_drc(b);
    CHECK(has_rule(violations, "track_width"));
    CHECK(count_rule(violations, "via_size") == 1);
}

TEST_CASE("KiCad rule areas are read with their layers and switches") {
    json b = board();
    b["kicad"] = json{{"extra", json::array({rule_area("ka", {"F.Cu"}, 0, 0, 4, 4, "not_allowed",
                                                       "allowed", "allowed", "not_allowed")})}};
    json footprint_area = rule_area("kb", {"*.Cu"}, 10, 10, 12, 12, "allowed", "not_allowed",
                                    "not_allowed", "allowed");
    add_pad(b, pad("p1", "A", 20.0, 20.0));
    b["footprints"][0]["kicad_extra"] = json::array({json::array({"layer", "F.Cu"}), footprint_area});
    const auto areas = keepout_areas(b);
    REQUIRE(areas.size() == 2);
    CHECK(areas[0].uuid == "ka");
    CHECK(areas[0].footprint.empty());
    CHECK(areas[0].layers == std::set<std::string>{"F.Cu"});
    CHECK(areas[0].tracks);
    CHECK_FALSE(areas[0].vias);
    CHECK(areas[0].pour);
    CHECK(areas[0].polygon.front() == std::pair{0.0, 0.0});
    CHECK(areas[0].polygon[2] == std::pair{4.0, 4.0});
    CHECK(areas[1].footprint == "fp1");
    CHECK(areas[1].layers == std::set<std::string>{"F.Cu", "B.Cu"});
    CHECK(areas[1].vias);
    CHECK(areas[1].pads);
    CHECK_FALSE(areas[1].tracks);
}

TEST_CASE("the quick check reports copper inside a keepout") {
    json b = board();
    b["kicad"] = json{{"extra", json::array({rule_area("ka", {"F.Cu"}, 0, 0, 4, 4, "not_allowed",
                                                       "not_allowed", "not_allowed",
                                                       "not_allowed")})}};
    // Outside, on another layer, or merely touching the edge: allowed.
    b["tracks"].push_back(straight("t_out", "A", 5.0, 1.0, 8.0, 1.0));
    b["tracks"].push_back(straight("t_back", "A", 1.0, 1.0, 3.0, 1.0, 0.2, "B.Cu"));
    b["tracks"].push_back(straight("t_edge", "A", 4.1, 0.0, 4.1, 4.0));
    CHECK_FALSE(has_rule(run_drc(b), "keepout"));
    // Crossing it, inside it, a via inside, a pad inside, a pour inside.
    b["tracks"].push_back(straight("t_cross", "A", -1.0, 2.0, 1.0, 2.0));
    b["tracks"].push_back(straight("t_in", "B", 1.0, 3.0, 3.0, 3.0));
    b["vias"].push_back(json{{"id", "v_in"}, {"net", "A"}, {"at", json::array({2.0, 2.0})},
                             {"diameter", 0.6}, {"drill", 0.3},
                             {"layers", json::array({"F.Cu", "B.Cu"})}});
    add_pad(b, pad("p_in", "B", 3.0, 0.5));
    b["zones"].push_back(zone("z_in", "GND", 3.0, 3.0, 6.0, 6.0));
    const json violations = run_drc(b);
    std::set<std::string> flagged;
    for (const auto& v : violations)
        if (v["rule"] == "keepout") flagged.insert(v["items"][0].get<std::string>());
    CHECK(flagged == std::set<std::string>{"t_cross", "t_in", "v_in", "p_in", "z_in"});
}

TEST_CASE("a keepout's switches decide what it reports, and a footprint's own pads are allowed") {
    json b = board();
    json area = rule_area("kb", {"F.Cu"}, 0, 0, 4, 4, "allowed", "not_allowed", "not_allowed",
                          "allowed");
    add_pad(b, pad("p_own", "A", 1.0, 1.0), "fp1");
    b["footprints"][0]["kicad_extra"] = json::array({area});
    add_pad(b, pad("p_other", "B", 3.0, 3.0), "fp2");
    b["tracks"].push_back(straight("t_in", "B", 1.0, 2.0, 3.0, 2.0));
    b["zones"].push_back(zone("z_in", "GND", 3.5, 0.0, 6.0, 1.0));
    std::set<std::string> flagged;
    for (const auto& v : run_drc(b))
        if (v["rule"] == "keepout") flagged.insert(v["items"][0].get<std::string>());
    CHECK(flagged == std::set<std::string>{"p_other"});
}

TEST_CASE("the pour leaves a keepout that forbids copper pours empty") {
    json b = board();
    b["rules"]["clearance"] = 0.0;
    b["rules"]["edge_clearance"] = 0.0;
    b["kicad"] = json{{"extra", json::array({rule_area("ka", {"F.Cu"}, 2, 2, 4, 4, "allowed",
                                                       "allowed", "allowed", "not_allowed")})}};
    json z = zone("z1", "GND", 0.0, 0.0, 6.0, 6.0);
    z["clearance"] = 0.0;
    z["filled_polys"] = json::array();
    const json polys = fill_zone(b, z, 0.1);
    CHECK(filled_at(polys, 1.05, 1.05));
    CHECK_FALSE(filled_at(polys, 3.05, 3.05));
    CHECK(filled_at(polys, 5.05, 5.05));
    b["zones"].push_back(z);
    b["zones"][0]["filled_polys"] = polys;
    CHECK_FALSE(has_rule(run_drc(b), "keepout"));
    // The same area on the back layer leaves the front pour alone.
    b["kicad"]["extra"][0][3] = json::array({"layers", "B.Cu"});
    CHECK(filled_at(fill_zone(b, z, 0.1), 3.05, 3.05));
}

TEST_CASE("acid traps are acute joints on one layer, not stacked or crossing-layer tracks") {
    json b = board();
    // The same route on both layers out of one via: not a trap.
    b["tracks"].push_back(straight("t_front", "A", 0.0, 0.0, 5.0, 0.0, 0.2, "F.Cu"));
    b["tracks"].push_back(straight("t_back", "A", 0.0, 0.0, 5.0, 1.0, 0.2, "B.Cu"));
    // A short piece lying along a longer one (KiCad leaves these after edits): no wedge.
    b["tracks"].push_back(straight("t_long", "A", 10.0, 0.0, 15.0, 0.0));
    b["tracks"].push_back(straight("t_short", "A", 10.0, 0.0, 12.0, 0.0));
    const json clean = run_dfm(b, json(nullptr));
    CHECK_FALSE(has_rule(clean, "acid_trap"));
    // A real acute joint on one layer still is.
    b["tracks"].push_back(straight("t_acute", "A", 0.0, 0.0, 5.0, 1.0, 0.2, "F.Cu"));
    CHECK(has_rule(run_dfm(b, json(nullptr)), "acid_trap"));
}

TEST_CASE("DFM names thin silk once per library footprint and pads as REF.PAD") {
    // #385: 1584 silk_min_width warnings for KiCad stock footprints (0.12 mm silk), and
    // mask_sliver "between pads 'p1' and 'p2'" with no part named.
    json b = schema::new_board("dfm");
    const json silk = {{"type", "line"}, {"layer", "F.SilkS"}, {"width", 0.12},
                       {"p1", {0, 0}}, {"p2", {1, 0}}};
    auto smd = [](const std::string& id, const std::string& number, double x) {
        return json{{"id", id}, {"number", number}, {"shape", "rect"}, {"pos", {x, 0}},
                    {"size", {0.5, 0.5}}, {"layers", {"F.Cu", "F.Mask", "F.Paste"}}};
    };
    for (int i = 0; i < 3; ++i)
        b["footprints"].push_back({
            {"id", "fp" + std::to_string(i)}, {"fpid", "Resistor_SMD:R_0402"},
            {"ref", "R" + std::to_string(i + 1)}, {"pos", {i * 10.0, 0}}, {"angle", 0},
            {"side", "top"}, {"graphics", {silk, silk}},
            {"pads", {smd("p" + std::to_string(2 * i), "1", -0.29),
                      smd("p" + std::to_string(2 * i + 1), "2", 0.29)}}});
    const json found = run_dfm(b, json(nullptr));
    std::vector<json> thin, sliver;
    for (const json& v : found) {
        if (v["rule"] == "silk_min_width") thin.push_back(v);
        if (v["rule"] == "mask_sliver") sliver.push_back(v);
    }
    REQUIRE(thin.size() == 1);
    const std::string message = thin[0]["message"];
    CHECK(message.find("Resistor_SMD:R_0402: 2 silk stroke(s)") != std::string::npos);
    CHECK(message.find("on 3 part(s): R1, R2, R3") != std::string::npos);
    REQUIRE(sliver.size() == 3);
    CHECK(sliver[0]["message"].get<std::string>().find("between pads R1.1 and R1.2") !=
          std::string::npos);
}

TEST_CASE("mask slivers keep pad order across wide rotated pads and ignore the other side") {
    json b = board();
    auto opening = [](const std::string& id, double x, double y) {
        json p = pad(id, "A", x, y);
        p["layers"] = {"*.Cu", "*.Mask"};
        return p;
    };
    // The right pad comes first in the document. Several unrelated openings
    // lie between the two left edges when ordered by x.
    json wide = opening("a", -3.0, -1.0);
    wide["shape"] = "rect";
    wide["size"] = {0.2, 8.0};
    wide["angle"] = 90.0;
    json pads = json::array({opening("z", 1.25, -1.0), wide});
    for (int i = 0; i < 6; ++i)
        pads.push_back(opening("p" + std::to_string(i), -6.0 + i, 4.0));
    b["footprints"].push_back({{"ref", "J1"}, {"pos", {0, 0}}, {"pads", pads}});
    b["footprints"].push_back({{"ref", "J2"}, {"pos", {0, 0}}, {"side", "bottom"},
                               {"pads", {opening("z", 1.25, 1.0)}}});
    const json found = run_dfm(b);
    REQUIRE(found.size() == 1);
    CHECK(found[0]["items"] == json::array({"a", "z"}));
    CHECK(found[0]["locs"] == json::array({{1.25, -1.0, "F.Cu"}, {-3.0, -1.0, "F.Cu"}}));
    CHECK(found[0]["message"] ==
          "soldermask sliver 0.05mm between pads J1.z and J1.a (< 0.1mm minimum)");
    CHECK(run_dfm(b, {{"mask_sliver_min", 0.05}}).empty());
}

TEST_CASE("mask slivers use exact circle gaps even at large coordinates") {
    json b = board();
    const double x = std::ldexp(1.0, 52);  // Adjacent representable x values are 1 mm apart.
    json a = pad("a", "A", x, 0.0, 0.96);
    json c = pad("c", "A", x + 1.0, 0.0, 0.96);
    json diagonal = pad("d", "A", x + 2.0, 1.0, 0.96);
    for (auto* p : {&a, &c, &diagonal}) (*p)["layers"] = {"F.Cu", "F.Mask"};
    b["footprints"].push_back({{"pos", {0, 0}}, {"pads", {a, c, diagonal}}});
    const json found = run_dfm(b);
    REQUIRE(found.size() == 1);
    CHECK(found[0]["items"] == json::array({"a", "c"}));
    CHECK(run_dfm(b, {{"mask_sliver_min", 0.04}}).empty());
}

TEST_CASE("mask slivers still compare pads with unusable bounds") {
    json b = board();
    json a = pad("a", "A", 0, 0, -0.6);
    json c = pad("c", "A", 0, 0, 0.7);
    a["layers"] = c["layers"] = {"F.Cu", "F.Mask"};
    b["footprints"].push_back({{"pos", {0, 0}}, {"pads", {a, c}}});
    // A negative radius gives inverted bounds, but the original circle gap is zero.
    const json found = run_dfm(b);
    REQUIRE(found.size() == 1);
    CHECK(found[0]["items"] == json::array({"a", "c"}));
}

TEST_CASE("clearance identifies each footprint even when local pad ids repeat") {
    json b = board();
    for (int i = 0; i < 4; ++i) {
        json p = pad(i % 2 ? "p2" : "p1", i % 2 ? "A" : "B", i / 2 * 5.0, 0.0);
        p["number"] = i % 2 ? "2" : "A1";
        add_pad(b, p, "fp" + std::to_string(i));
        b["footprints"].back()["ref"] = "U" + std::to_string(i + 1);
    }
    std::set<std::string> messages;
    for (const auto& v : run_drc(b)) {
        if (v.at("rule") != "clearance") continue;
        CHECK(v.at("items") == json::array({"p1", "p2"}));
        messages.insert(v.at("message").get<std::string>());
    }
    REQUIRE(messages.size() == 2);
    CHECK(messages.begin()->find("U1.A1") != std::string::npos);
    CHECK(messages.begin()->find("U2.2") != std::string::npos);
    CHECK(messages.rbegin()->find("U3.A1") != std::string::npos);
    CHECK(messages.rbegin()->find("U4.2") != std::string::npos);
}
