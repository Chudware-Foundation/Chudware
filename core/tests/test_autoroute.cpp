// mega-28 E28 — autorouter honours min clearance (no sub-clearance pad/track pairs).
// Pure JSON, OCCT-free; links chudware_ecad only.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "ecad/autoroute.h"
#include "ecad/drc.h"
#include "ecad/schema.h"
#include "ecad/session.h"
#include "ecad/zonefill.h"

#include <chrono>
#include <cmath>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#include <nlohmann/json.hpp>
#include <doctest/doctest.h>

using nlohmann::json;
using chudware::ecad::autoroute;
using chudware::ecad::run_drc;

namespace {

json smd_pad(const std::string& pid, double x, double y, const std::string& net,
             double w = 0.3, double h = 0.8) {
    return json{{"id", pid},
                {"number", "1"},
                {"pos", json::array({x, y})},
                {"angle", 0.0},
                {"shape", "rect"},
                {"size", json::array({w, h})},
                {"type", "smd"},
                {"layers", json::array({"F.Cu"})},
                {"drill", nullptr},
                {"net", net}};
}

json fp(const std::string& fid, double x, double y, const json& pads) {
    return json{{"id", fid},
                {"fpid", "T:FP"},
                {"ref", fid},
                {"value", ""},
                {"pos", json::array({x, y})},
                {"angle", 0.0},
                {"side", "top"},
                {"pads", pads},
                {"graphics", json::array()},
                {"model_3d", nullptr},
                {"attr", "smd"},
                {"linked_symbol", nullptr}};
}

json rect_outline(double w, double h) {
    json shapes = json::array();
    shapes.push_back(json{{"type", "line"}, {"p1", json::array({0.0, 0.0})}, {"p2", json::array({w, 0.0})}});
    shapes.push_back(json{{"type", "line"}, {"p1", json::array({w, 0.0})}, {"p2", json::array({w, h})}});
    shapes.push_back(json{{"type", "line"}, {"p1", json::array({w, h})}, {"p2", json::array({0.0, h})}});
    shapes.push_back(json{{"type", "line"}, {"p1", json::array({0.0, h})}, {"p2", json::array({0.0, 0.0})}});
    return json{{"shapes", shapes}};
}

// Two QFN-like footprints with interleaved nets — the mega-24..27 clearance stress shape.
json tight_ic_board() {
    json b = chudware::ecad::schema::new_board("e28");
    b["rules"]["clearance"] = 0.2;
    b["net_classes"]["default"] = json{{"clearance", 0.2},
                                       {"track_width", 0.15},
                                       {"via_diameter", 0.8},
                                       {"via_drill", 0.4}};
    for (const char* n : {"3V3", "GND", "N$2", "N$9", "N$10", "SIG"}) {
        bool have = false;
        for (const auto& nn : b["nets"])
            if (nn.value("name", std::string()) == n) have = true;
        if (!have) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    }
    b["outline"] = rect_outline(80.0, 60.0);
    const double pin_pitch = 0.5;
    const double side = pin_pitch * 2 + 1.0;
    auto pads_for = [&](const std::string& prefix, const std::vector<std::string>& cycle) {
        json pads = json::array();
        for (int i = 0; i < 2; ++i) {
            double x = -0.5 * pin_pitch + i * pin_pitch;
            pads.push_back(smd_pad(prefix + "b" + std::to_string(i), x, -side / 2.0,
                                   cycle[static_cast<size_t>(i) % cycle.size()]));
        }
        for (int i = 0; i < 2; ++i) {
            double x = -0.5 * pin_pitch + i * pin_pitch;
            pads.push_back(smd_pad(prefix + "t" + std::to_string(i), x, side / 2.0,
                                   cycle[static_cast<size_t>(i + 2) % cycle.size()]));
        }
        return pads;
    };
    std::vector<std::string> cycle{"3V3", "GND", "N$2", "N$9", "N$10", "SIG"};
    b["footprints"] = json::array({fp("U1", 20.0, 30.0, pads_for("u1", cycle)),
                                   fp("U2", 40.0, 30.0, pads_for("u2", cycle))});
    return b;
}

int clearance_errors(const json& board) {
    json viols = run_drc(board);
    int n = 0;
    for (const auto& v : viols) {
        if (v.value("rule", std::string()) == "clearance" &&
            v.value("severity", std::string()) == "error")
            ++n;
    }
    return n;
}

json apply_route(const json& board, const json& res) {
    json routed = board;
    if (!routed.contains("tracks") || !routed["tracks"].is_array()) routed["tracks"] = json::array();
    if (!routed.contains("vias") || !routed["vias"].is_array()) routed["vias"] = json::array();
    for (const auto& t : res.at("tracks")) routed["tracks"].push_back(t);
    for (const auto& v : res.at("vias")) routed["vias"].push_back(v);
    return routed;
}

// CPU seconds this thread has used: a time bound that other load on the machine does not
// break.
double thread_cpu_s() {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
    auto secs = [](const FILETIME& t) {
        return (double)(((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime) / 1e7;
    };
    return secs(kernel) + secs(user);
#else
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

// The LED demo board an agent placed in the hosted app: ESP32-C3 module, USB-C with ESD
// protection, buck and LDO, a level shifter and four LED arm connectors on 28 x 28 mm, two
// layers, GND pours on both. One capacitor that sat on three other parts was moved aside.
json led_board() {
    std::ifstream f(std::string(CHUDWARE_TEST_DATA_DIR) + "/autoroute_led_board.json");
    REQUIRE_MESSAGE(f.good(), "autoroute_led_board.json not found at CHUDWARE_TEST_DATA_DIR");
    std::stringstream ss;
    ss << f.rdbuf();
    return json::parse(ss.str());
}

json led_board_opts() {
    // what the agent asked for on this board
    return json{{"pitch", 0.2}, {"min_clearance", 0.2}, {"ripup_passes", 4},
                {"time_budget_s", 300}};
}

std::vector<json> drc_errors(const json& board) {
    std::vector<json> out;
    for (const auto& v : run_drc(board))
        if (v.value("severity", std::string()) == "error") out.push_back(v);
    return out;
}

}  // namespace

TEST_CASE("autoroute: the LED demo board routes within its CPU bound, DRC clean") {
    const json b = led_board();
    const double t0 = thread_cpu_s();
    const json res = autoroute(b, led_board_opts());
    const double cpu = thread_cpu_s() - t0;
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK_MESSAGE(cpu < 15.0, "autoroute took " << cpu << " s of CPU");
    CHECK_FALSE(rep["timed_out"].get<bool>());
    CHECK(rep["pour_stitches"].get<int>() > 0);
    const double before = rep["airwires_before"].get<double>();
    const double after = rep["airwires_after"].get<double>();
    CHECK_MESSAGE(after <= 0.1 * before, after << " of " << before << " connections left open");

    // every net left open says why
    std::set<std::string> explained;
    const std::set<std::string> codes{"pad_unreachable", "blocked", "congested", "time_budget",
                                      "placement"};
    for (const auto& d : rep["failed_detail"]) {
        CHECK_FALSE(d.value("reason", std::string()).empty());
        CHECK(codes.count(d.value("code", std::string())) == 1);
        explained.insert(d["net"].get<std::string>());
    }
    for (const auto& n : rep["failed"]) CHECK(explained.count(n.get<std::string>()) == 1);

    // what it routed is legal
    const json routed = chudware::ecad::fill_zones(apply_route(b, res));
    const auto errors = drc_errors(routed);
    CHECK_MESSAGE(errors.empty(), json(errors).dump());
}

TEST_CASE("autoroute: a pour net is stitched to its pour, not routed pad to pad") {
    json b = chudware::ecad::schema::new_board("pour");
    b["outline"] = rect_outline(30.0, 20.0);
    b["nets"].push_back(json{{"name", "GND"}, {"class", "default"}});
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("U1", 6.0, 10.0, json::array({smd_pad("g1", 0.0, -1.0, "GND", 1.0, 1.0),
                                         smd_pad("s1", 0.0, 1.0, "SIG", 1.0, 1.0)})),
        fp("U2", 24.0, 10.0, json::array({smd_pad("g2", 0.0, -1.0, "GND", 1.0, 1.0),
                                          smd_pad("s2", 0.0, 1.0, "SIG", 1.0, 1.0)})),
    });
    // a GND pour over the whole back
    b["zones"] = json::array({json{{"id", "z1"},
                                   {"net", "GND"},
                                   {"layer", "B.Cu"},
                                   {"clearance", 0.3},
                                   {"polygon", json::array({json::array({0.5, 0.5}),
                                                            json::array({29.5, 0.5}),
                                                            json::array({29.5, 19.5}),
                                                            json::array({0.5, 19.5})})}}});
    const json res = autoroute(b, json{{"pitch", 0.25}});
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK(rep["failed"].empty());
    CHECK(rep["pour_stitches"].get<int>() == 2);
    // each GND pad drops to the pour through its own via; no GND track spans the board
    for (const auto& t : res["tracks"])
        if (t["net"] == "GND")
            CHECK(std::abs(t["p1"][0].get<double>() - t["p2"][0].get<double>()) < 5.0);
    const json routed = chudware::ecad::fill_zones(apply_route(b, res));
    CHECK(chudware::ecad::ratsnest(routed).empty());
    CHECK(drc_errors(routed).empty());
}

TEST_CASE("autoroute: skip_nets leaves a pour net unstitched; sheet-path power names count") {
    // #431: a skipped pour net still got stitch vias, and "/VM" (KiCad's name for VM on the
    // root sheet) was not seen as a power net.
    json b = chudware::ecad::schema::new_board("pour-skip");
    b["outline"] = rect_outline(30.0, 20.0);
    for (const char* n : {"/GND", "/VM"}) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("U1", 6.0, 10.0, json::array({smd_pad("g1", 0.0, -1.0, "/GND", 1.0, 1.0),
                                         smd_pad("s1", 0.0, 1.5, "/VM", 1.0, 1.0)})),
        fp("U2", 24.0, 10.0, json::array({smd_pad("g2", 0.0, -1.0, "/GND", 1.0, 1.0),
                                          smd_pad("s2", 0.0, 1.5, "/VM", 1.0, 1.0)})),
    });
    b["zones"] = json::array({json{{"id", "z1"},
                                   {"net", "/GND"},
                                   {"layer", "B.Cu"},
                                   {"clearance", 0.3},
                                   {"polygon", json::array({json::array({0.5, 0.5}),
                                                            json::array({29.5, 0.5}),
                                                            json::array({29.5, 19.5}),
                                                            json::array({0.5, 19.5})})}}});
    const json res = autoroute(b, json{{"pitch", 0.25}, {"skip_nets", json::array({"/GND"})}});
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK(rep["pour_stitches"].get<int>() == 0);
    for (const char* k : {"tracks", "vias"})
        for (const auto& t : res[k]) CHECK(t["net"] != "/GND");
    CHECK(rep["routed"] == json::array({"/VM"}));
    REQUIRE(rep["power_nets"].contains("/VM"));
    CHECK(rep["power_nets"]["/VM"].get<double>() > 0.3);
}

TEST_CASE("autoroute: a stitch to a plane is no wider than the pad it leaves") {
    // #436: a 2.5 mm power class stitched its 0.4 mm pads to the plane with 2.5 mm tracks.
    json b = chudware::ecad::schema::new_board("stitch-width");
    b["outline"] = rect_outline(30.0, 20.0);
    b["net_classes"]["power_12v"] = json{{"clearance", 0.15}, {"track_width", 2.5}};
    b["nets"].push_back(json{{"name", "/VM"}, {"class", "power_12v"}});
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("U1", 6.0, 10.0, json::array({smd_pad("v1", 0.0, 0.0, "/VM", 1.5, 0.4),
                                         smd_pad("s1", 0.0, 0.65, "SIG", 1.5, 0.4)})),
        fp("U2", 24.0, 10.0, json::array({smd_pad("v2", 0.0, 0.0, "/VM", 1.5, 0.4),
                                          smd_pad("s2", 0.0, 0.65, "SIG", 1.5, 0.4)})),
    });
    b["zones"] = json::array({json{{"id", "z1"},
                                   {"net", "/VM"},
                                   {"layer", "B.Cu"},
                                   {"clearance", 0.3},
                                   {"polygon", json::array({json::array({0.5, 0.5}),
                                                            json::array({29.5, 0.5}),
                                                            json::array({29.5, 19.5}),
                                                            json::array({0.5, 19.5})})}}});
    const json res = autoroute(b, json{{"pitch", 0.1}});
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK(rep["pour_stitches"].get<int>() == 2);
    CHECK(rep["drc_removed"].empty());
    for (const auto& t : res["tracks"])
        if (t["net"] == "/VM") CHECK(t["width"].get<double>() <= 0.4 + 1e-9);
    const json routed = chudware::ecad::fill_zones(apply_route(b, res));
    CHECK(clearance_errors(routed) == 0);
}

TEST_CASE("autoroute: a track wider than its pad keeps clearance where it leaves the pad's centre") {
    // #436: a cell on the pad was taken as the route's end, and the stub from the pad's centre
    // to it was never checked: a 2.5 mm track's end at a 1 mm pad's centre overlapped a
    // neighbouring net's track by 0.35 mm.
    json b = chudware::ecad::schema::new_board("wide-stub");
    b["outline"] = rect_outline(30.0, 20.0);
    b["net_classes"]["power_12v"] = json{{"clearance", 0.15}, {"track_width", 2.5}};
    b["nets"].push_back(json{{"name", "VM"}, {"class", "power_12v"}});
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("C1", 6.0, 10.0, json::array({smd_pad("a", 0.0, 0.0, "VM", 1.0, 1.45)})),
        fp("C2", 24.0, 10.0, json::array({smd_pad("b", 0.0, 0.0, "VM", 1.0, 1.45)})),
    });
    // another net's track passing 1.1 mm above the first pad's centre: clear of the pad, and
    // of its far side, but not of a 2.5 mm track's end at the centre
    b["tracks"].push_back(json{{"id", "t1"}, {"kind", "segment"}, {"net", "SIG"}, {"layer", "F.Cu"},
                               {"width", 0.2}, {"p1", {1.0, 8.9}}, {"p2", {11.0, 8.9}}});
    const json res = autoroute(b, json{{"pitch", 0.25}, {"drc_check", false}});
    INFO(res["report"].dump());
    CHECK(clearance_errors(apply_route(b, res)) == 0);
}

TEST_CASE("pour_islands: a track across a pour's layer splits it, and the open pads show") {
    // #439: signals routed on a pour layer cut the pour into islands; say so per net.
    json b = chudware::ecad::schema::new_board("islands");
    b["outline"] = rect_outline(30.0, 20.0);
    for (const char* n : {"GND", "SIG"}) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("U1", 5.0, 10.0, json::array({smd_pad("g1", 0.0, 0.0, "GND", 1.0, 1.0)})),
        fp("U2", 25.0, 10.0, json::array({smd_pad("g2", 0.0, 0.0, "GND", 1.0, 1.0)})),
    });
    b["zones"] = json::array({json{{"id", "z1"},
                                   {"net", "GND"},
                                   {"layer", "F.Cu"},
                                   {"clearance", 0.3},
                                   {"polygon", json::array({json::array({0.5, 0.5}),
                                                            json::array({29.5, 0.5}),
                                                            json::array({29.5, 19.5}),
                                                            json::array({0.5, 19.5})})}}});
    json whole = chudware::ecad::fill_zones(b);
    json one = chudware::ecad::pour_islands(whole, chudware::ecad::ratsnest(whole));
    INFO(one.dump());
    CHECK(one["GND"]["islands"] == 1);
    CHECK(one["GND"]["airwires"] == 0);
    CHECK(one["GND"]["pads_on_pour"] == 2);

    b["tracks"].push_back(json{{"id", "t1"}, {"kind", "segment"}, {"net", "SIG"}, {"layer", "F.Cu"},
                               {"width", 0.5}, {"p1", {15.0, 0.0}}, {"p2", {15.0, 20.0}}});
    json cut = chudware::ecad::fill_zones(b);
    json two = chudware::ecad::pour_islands(cut, chudware::ecad::ratsnest(cut));
    INFO(two.dump());
    CHECK(two["GND"]["islands"] == 2);
    CHECK(two["GND"]["islands_without_pads"] == 0);
    CHECK(two["GND"]["airwires"] == 1);
}

namespace {
json tht_pad(const std::string& pid, const std::string& net) {
    return json{{"id", pid},       {"number", "1"},          {"pos", json::array({0.0, 0.0})},
                {"angle", 0.0},    {"shape", "circle"},      {"size", json::array({1.6, 1.6})},
                {"type", "tht"},   {"layers", {"*.Cu"}},     {"drill", {{"diameter", 0.8}}},
                {"net", net}};
}

// A 4-layer board whose In2.Cu carries a VM pour in a band from top to bottom edge, with a VM
// pad at each end of it, and a SIG net to route across the band.
json band_pour_board(double band_w) {
    json b = chudware::ecad::schema::new_board("band");
    b["stackup"]["copper_layers"] = 4;
    b["outline"] = rect_outline(30.0, 20.0);
    for (const char* n : {"VM", "SIG"}) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    b["footprints"] = json::array({fp("J1", 4.0, 10.0, json::array({tht_pad("s1", "SIG")})),
                                   fp("J2", 26.0, 10.0, json::array({tht_pad("s2", "SIG")})),
                                   fp("J3", 15.0, 2.0, json::array({tht_pad("v1", "VM")})),
                                   fp("J4", 15.0, 18.0, json::array({tht_pad("v2", "VM")}))});
    const double x0 = 15.0 - band_w / 2.0, x1 = 15.0 + band_w / 2.0;
    b["zones"] = json::array({json{{"id", "z1"},
                                   {"net", "VM"},
                                   {"layer", "In2.Cu"},
                                   {"clearance", 0.3},
                                   {"polygon", json::array({json::array({x0, 0.5}),
                                                            json::array({x1, 0.5}),
                                                            json::array({x1, 19.5}),
                                                            json::array({x0, 19.5})})}}});
    return b;
}

int tracks_on(const json& res, const std::string& net, const std::string& layer) {
    int n = 0;
    for (const auto& t : res["tracks"]) n += t["net"] == net && t["layer"] == layer;
    return n;
}
}  // namespace

TEST_CASE("autoroute: a signal on a pour's inner layer keeps off the pour when it can (#439)") {
    // HandCtl: with In2.Cu (the VM and 3V3 pours) opened to signals, the tracks there cut the
    // pours into islands and the pour nets' stitched pads were left apart. B.Cu costs a
    // horizontal route a little more than In2.Cu, so without a price on the pour SIG cuts
    // straight across it.
    const json b = band_pour_board(20.0);
    const json opts = {{"pitch", 0.25}, {"layers", {"In2.Cu", "B.Cu"}}};
    const json res = autoroute(b, opts);
    INFO(res["report"].dump());
    CHECK(res["report"]["routed"].size() == 2);
    CHECK(res["report"]["open_pours"] == json{{"In2.Cu", {"VM"}}});
    CHECK(tracks_on(res, "SIG", "In2.Cu") == 0);
    const json filled = chudware::ecad::fill_zones(apply_route(b, res));
    const json isl = chudware::ecad::pour_islands(filled, chudware::ecad::ratsnest(filled));
    INFO(isl.dump());
    CHECK(isl["VM"]["islands"] == 1);
    CHECK(isl["VM"]["airwires"] == 0);

    // pour_cost=0 is the old behaviour: across the pour, which splits in two
    json old_opts = opts;
    old_opts["pour_cost"] = 0.0;
    const json old = autoroute(b, old_opts);
    CHECK(tracks_on(old, "SIG", "In2.Cu") > 0);
    const json old_filled = chudware::ecad::fill_zones(apply_route(b, old));
    CHECK(chudware::ecad::pour_islands(old_filled, chudware::ecad::ratsnest(old_filled))["VM"]["islands"] == 2);
}

TEST_CASE("autoroute: a signal with no other way still crosses a pour's inner layer") {
    // The pour cost only steers: a connection that can only be made across the pour is made.
    const json b = band_pour_board(20.0);
    const json res = autoroute(b, json{{"pitch", 0.25}, {"layers", {"In2.Cu"}}});
    INFO(res["report"].dump());
    CHECK(res["report"]["failed"].empty());
    CHECK(tracks_on(res, "SIG", "In2.Cu") > 0);
}

TEST_CASE("autoroute: a stub across its own pad keeps clear of a via beside the pad") {
    // #439: a stub no wider than its pad was not checked, as if it stayed on the pad. To a
    // cell at the pad's edge its own edge reaches past the pad: on HandCtl a 0.2 mm stitch
    // stub came 0.147 mm from another net's via that kept 0.15 mm from the pad, and the DRC
    // check took the stitch out again. Here the straight stub to the cell nearest the goal
    // passes 0.135 mm from the via.
    json b = chudware::ecad::schema::new_board("stub");
    b["outline"] = rect_outline(30.0, 20.0);
    b["rules"]["clearance"] = 0.15;
    b["net_classes"]["default"] = json{{"clearance", 0.15}, {"track_width", 0.2},
                                       {"via_diameter", 0.6}, {"via_drill", 0.3}};
    for (const char* n : {"SIG", "GND"}) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("U1", 10.0, 10.0, json::array({smd_pad("a", 0.0, 0.0, "SIG", 1.6, 0.5)})),
        fp("U2", 20.0, 12.0, json::array({smd_pad("b", 0.0, 0.0, "SIG", 1.0, 1.0)})),
    });
    // another net's via 0.151 mm off the pad's top edge
    b["vias"] = json::array({json{{"id", "g1"}, {"net", "GND"}, {"at", {10.41, 10.701}},
                                  {"diameter", 0.6}, {"drill", 0.3}, {"layers", {"F.Cu", "B.Cu"}},
                                  {"type", "through"}}});
    const json res = autoroute(b, json{{"pitch", 0.25}, {"drc_check", false}, {"fine_pass", false}});
    INFO(res.dump());
    CHECK(res["report"]["routed"].size() == 1);
    CHECK(clearance_errors(apply_route(b, res)) == 0);
}

TEST_CASE("autoroute: pads of two nets on top of each other are reported as placement") {
    json b = chudware::ecad::schema::new_board("overlap");
    b["outline"] = rect_outline(30.0, 20.0);
    for (const char* n : {"A", "B"}) b["nets"].push_back(json{{"name", n}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("R1", 5.0, 10.0, json::array({smd_pad("a1", 0.0, 0.0, "A", 1.0, 1.0)})),
        fp("R2", 5.4, 10.0, json::array({smd_pad("b1", 0.0, 0.0, "B", 1.0, 1.0)})),
        fp("R3", 25.0, 6.0, json::array({smd_pad("a2", 0.0, 0.0, "A", 1.0, 1.0)})),
        fp("R4", 25.0, 14.0, json::array({smd_pad("b2", 0.0, 0.0, "B", 1.0, 1.0)})),
    });
    const json res = autoroute(b, json{{"pitch", 0.25}});
    INFO(res["report"].dump());
    REQUIRE_FALSE(res["report"]["failed_detail"].empty());
    for (const auto& d : res["report"]["failed_detail"]) {
        CHECK(d["code"] == "placement");
        CHECK(d["reason"].get<std::string>().find("overlaps") != std::string::npos);
    }
}

TEST_CASE("autoroute: the time budget cuts a run short and says so") {
    const json b = led_board();
    json opts = led_board_opts();
    opts["time_budget_s"] = 0.05;
    const double t0 = thread_cpu_s();
    const json res = autoroute(b, opts);
    const double cpu = thread_cpu_s() - t0;
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK(rep["timed_out"].get<bool>());
    CHECK(cpu < 5.0);
    bool budget_reason = false;
    for (const auto& d : rep["failed_detail"])
        budget_reason = budget_reason || d["code"] == "time_budget";
    CHECK(budget_reason);
    // what it routed before the cut is still legal
    CHECK(drc_errors(chudware::ecad::fill_zones(apply_route(b, res))).empty());
}

TEST_CASE("autoroute: a second autoroute of a board in flight is refused as busy") {
    using namespace chudware::ecad;
    const std::string id = ecad_new("pcb", "busy")["doc_id"].get<std::string>();
    struct Close {
        std::string id;
        ~Close() { ecad_close(id); }
    } close{id};
    ecad_swap_doc(id, led_board(), -1, json::array());

    json first;
    std::string first_error;
    std::thread worker([&] {
        try {
            first = ecad_autoroute(id, led_board_opts(), -1);
        } catch (const OpError& e) {
            first_error = e.code;
        }
    });
    // the first run takes seconds; ask again while it is in flight
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::string second_error;
    try {
        ecad_autoroute(id, led_board_opts(), -1);
    } catch (const OpError& e) {
        second_error = e.code;
    }
    worker.join();
    CHECK(second_error == "busy");
    CHECK(first_error.empty());
    // the run that went through left its routing on the board
    CHECK_FALSE(first.is_null());
}

TEST_CASE("autoroute: routed geometry respects 0.2mm clearance (E28)") {
    json board = tight_ic_board();
    json res = autoroute(board, json{{"pitch", 0.25}, {"min_clearance", 0.2}});
    REQUIRE(res.contains("tracks"));
    REQUIRE(res.contains("report"));
    json routed = apply_route(board, res);
    const int n_err = clearance_errors(routed);
    CHECK_MESSAGE(n_err == 0, "expected 0 clearance DRC errors, got " << n_err
                               << " report=" << res["report"].dump());
    CHECK(res["report"].contains("routed"));
    CHECK_FALSE(res["report"]["routed"].empty());
}

TEST_CASE("autoroute: segment pairs keep edge gap >= min_clearance (E28 spacing)") {
    json board = chudware::ecad::schema::new_board("e28gap");
    board["rules"]["clearance"] = 0.2;
    board["net_classes"]["default"] = json{{"clearance", 0.2},
                                           {"track_width", 0.25},
                                           {"via_diameter", 0.8},
                                           {"via_drill", 0.4}};
    for (const char* n : {"A", "B"})
        board["nets"].push_back(json{{"name", n}, {"class", "default"}});
    board["outline"] = rect_outline(40.0, 30.0);
    board["footprints"] = json::array({
        fp("fp1", 8.0, 15.0,
           json::array({smd_pad("p1", 0.0, 2.0, "A", 0.6, 0.6),
                        smd_pad("p2", 0.0, -2.0, "B", 0.6, 0.6)})),
        fp("fp2", 32.0, 15.0,
           json::array({smd_pad("p3", 0.0, 2.0, "A", 0.6, 0.6),
                        smd_pad("p4", 0.0, -2.0, "B", 0.6, 0.6)})),
    });
    json res = autoroute(board, json{{"pitch", 0.25}, {"min_clearance_mm", 0.2}});
    json routed = apply_route(board, res);
    CHECK(clearance_errors(routed) == 0);
}

TEST_CASE("autoroute: a finer grid that misses the pad centres still gets out of a fine-pitch part") {
    // 0.5 mm pitch pads centred 0.05 mm off every 0.1 mm grid line counted from the board edge.
    json b = chudware::ecad::schema::new_board("offgrid");
    b["outline"] = rect_outline(20.0, 12.0);
    json near_pads = json::array(), far_pads = json::array();
    for (int i = 0; i < 5; ++i) {
        const std::string net = "N" + std::to_string(i);
        b["nets"].push_back(json{{"name", net}, {"class", "default"}});
        near_pads.push_back(smd_pad("a" + std::to_string(i), i * 0.5, 0.0, net));
        far_pads.push_back(smd_pad("b" + std::to_string(i), i * 2.0, 0.0, net, 1.0, 1.0));
    }
    b["footprints"] = json::array({fp("U1", 9.05, 3.05, near_pads), fp("J1", 6.0, 9.0, far_pads)});
    const json res = autoroute(b, json{{"pitch", 0.1}});
    INFO(res["report"].dump());
    CHECK(res["report"]["routed"].size() == 5);
    const json checks = run_drc(apply_route(b, res));
    CHECK_MESSAGE(checks.empty(), checks.dump());
}

TEST_CASE("autoroute: a track keeps the larger clearance of a neighbour's net class") {
    json b = chudware::ecad::schema::new_board("hv");
    b["net_classes"]["hv"] = json{{"clearance", 1.5}, {"track_width", 0.3}};
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    b["nets"].push_back(json{{"name", "HV"}, {"class", "hv"}});
    b["outline"] = rect_outline(30.0, 20.0);
    b["footprints"] = json::array({
        fp("fp1", 5.0, 10.0, json::array({smd_pad("p1", 0.0, 0.0, "SIG")})),
        fp("fp2", 25.0, 10.0, json::array({smd_pad("p2", 0.0, 0.0, "SIG")})),
        // In the straight path, and another to route to.
        fp("fp3", 15.0, 10.0, json::array({smd_pad("p3", 0.0, 0.0, "HV")})),
        fp("fp4", 15.0, 16.0, json::array({smd_pad("p4", 0.0, 0.0, "HV")})),
    });
    const json res = autoroute(b, json{{"pitch", 0.25}});
    INFO(res["report"].dump());
    CHECK(res["report"]["routed"].size() == 2);
    const json routed = apply_route(b, res);
    CHECK_MESSAGE(clearance_errors(routed) == 0, run_drc(routed).dump());
}

TEST_CASE("autoroute: a wide class track necks down to leave a fine-pitch pad") {
    // #433: a 0.5 mm motor track could not leave a 0.4 mm HTSSOP pad between two others at
    // 0.65 mm pitch (0.5 width + 0.25 clearance > 0.45 space), so it failed pad_unreachable.
    // It now leaves at the pad's width and widens once clear of the neighbours.
    auto board = [] {
        json b = chudware::ecad::schema::new_board("neck");
        b["outline"] = rect_outline(30.0, 20.0);
        b["net_classes"]["motor"] = json{{"clearance", 0.25}, {"track_width", 0.5}};
        b["nets"].push_back(json{{"name", "OUT"}, {"class", "motor"}});
        for (const char* n : {"GND", "VM"}) b["nets"].push_back(json{{"name", n}, {"class", "motor"}});
        b["footprints"] = json::array({
            fp("U1", 8.0, 10.0, json::array({smd_pad("p9", 0.0, -0.65, "GND", 1.5, 0.4),
                                            smd_pad("p10", 0.0, 0.0, "OUT", 1.5, 0.4),
                                            smd_pad("p11", 0.0, 0.65, "VM", 1.5, 0.4)})),
            fp("M1", 24.0, 10.0, json::array({smd_pad("m1", 0.0, 0.0, "OUT", 2.0, 2.0)})),
        });
        return b;
    };
    const json b = board();
    const json res = autoroute(b, json{{"pitch", 0.1}, {"only_nets", json::array({"OUT"})}});
    const json& rep = res["report"];
    INFO(rep.dump());
    CHECK(rep["routed"] == json::array({"OUT"}));
    REQUIRE_FALSE(rep["neckdowns"].empty());
    double wide = 0.0;
    for (const auto& t : res["tracks"]) wide = std::max(wide, t["width"].get<double>());
    CHECK(wide == doctest::Approx(0.5));  // the route itself keeps the class width
    for (const auto& n : rep["neckdowns"]) {
        CHECK(n["width"].get<double>() <= 0.4 + 1e-9);
        CHECK(n["length"].get<double>() < 3.0);
    }
    const json routed = apply_route(b, res);
    CHECK_MESSAGE(clearance_errors(routed) == 0, run_drc(routed).dump());

    // neckdown=false keeps the old answer
    const json off = autoroute(b, json{{"pitch", 0.1}, {"only_nets", json::array({"OUT"})},
                                       {"neckdown", false}});
    CHECK(off["report"]["routed"].empty());
}

TEST_CASE("autoroute: an edge contact is reached on its own side") {
    // KiCad calls it a `connect` pad. It has no hole, so a track on the other side misses it.
    json b = chudware::ecad::schema::new_board("edge");
    b["outline"] = rect_outline(30, 20);
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    json contact = smd_pad("p2", 0, 0, "SIG", 1.5, 1.5);
    contact["type"] = "connector";
    contact["layers"] = json::array({"B.Cu", "B.Mask"});
    b["footprints"].push_back(fp("R1", 25, 10, json::array({smd_pad("p1", 0, 0, "SIG", 1.5, 1.5)})));
    b["footprints"].push_back(fp("J1", 5, 10, json::array({contact})));
    b["tracks"].push_back(json{{"id", "t1"}, {"kind", "segment"}, {"net", "SIG"}, {"layer", "F.Cu"},
                               {"width", 0.25}, {"p1", {25, 10}}, {"p2", {5, 10}}});
    CHECK(chudware::ecad::ratsnest(b).size() == 1);

    b["tracks"] = json::array();
    const json routed = autoroute(b, json::object());
    REQUIRE(routed["tracks"].size() > 0);
    bool reached = false;
    for (const auto& via : routed["vias"]) reached = reached || via["net"] == "SIG";
    CHECK(reached);
}

TEST_CASE("autoroute: tracks and vias stay out of a KiCad keepout that forbids them") {
    json b = chudware::ecad::schema::new_board("keepout");
    b["outline"] = rect_outline(30.0, 20.0);
    b["nets"].push_back(json{{"name", "SIG"}, {"class", "default"}});
    b["footprints"] = json::array({
        fp("fp1", 5.0, 10.0, json::array({smd_pad("p1", 0.0, 0.0, "SIG")})),
        fp("fp2", 25.0, 10.0, json::array({smd_pad("p2", 0.0, 0.0, "SIG")})),
    });
    // Across the straight path on both layers, as the importer keeps it (KiCad +y-down).
    const auto area = [](double y0, double y1) {
        return json::array(
            {"zone", json::array({"net", 0}), json::array({"layers", "F.Cu", "B.Cu"}),
             json::array({"uuid", "k1"}),
             json::array({"keepout", json::array({"tracks", "not_allowed"}),
                          json::array({"vias", "not_allowed"}), json::array({"pads", "allowed"}),
                          json::array({"copperpour", "allowed"}),
                          json::array({"footprints", "allowed"})}),
             json::array({"polygon", json::array({"pts", json::array({"xy", 12, -y0}),
                                                  json::array({"xy", 18, -y0}),
                                                  json::array({"xy", 18, -y1}),
                                                  json::array({"xy", 12, -y1})})})});
    };
    b["kicad"] = json{{"extra", json::array({area(4.0, 16.0)})}};
    json res = autoroute(b, json{{"pitch", 0.25}});
    INFO(res["report"].dump());
    CHECK(res["report"]["routed"].size() == 1);
    json routed = apply_route(b, res);
    for (const auto& v : run_drc(routed)) CHECK_MESSAGE(v["rule"] != "keepout", v.dump());

    // Wall to wall it leaves no way through.
    b["kicad"]["extra"] = json::array({area(-1.0, 21.0)});
    res = autoroute(b, json{{"pitch", 0.25}});
    CHECK(res["report"]["routed"].empty());
    for (const auto& v : run_drc(apply_route(b, res))) CHECK(v["rule"] != "keepout");
}
